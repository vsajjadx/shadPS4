// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <ranges>
#include <thread>

#include "common/hack_features.h"
#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/polyfill_thread.h"
#include "common/recoverable.h"
#include "common/scm_rev.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/memory.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_depth_stencil_state.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 NumCompileWorkers() {
    // The real bottleneck on a cold cache isn't CPU threads, it's the GPU driver's own shader
    // compiler: NVIDIA's (and some others') contends heavily with itself under many concurrent
    // pipeline-creation calls, which can stall the driver badly enough to trip Windows' GPU
    // timeout (TDR) during a big first-run compile storm. Cap well below full hardware
    // concurrency so a 16+ thread CPU doesn't throw that many compiles at the driver at once;
    // this only slows down cold cache warm-up, not steady-state play once the cache is warm.
    const u32 hw_threads = std::max(std::thread::hardware_concurrency(), 2u);
    return std::clamp(hw_threads > 4 ? hw_threads - 4 : 2u, 2u, 8u);
}

struct PipelineCache::PendingTranslation {
    std::array<u32, Shader::ShaderParams::NumShaderUserData> user_data{};
    std::optional<Shader::Info> info;
    Shader::RuntimeInfo runtime_info{};
    Shader::Backend::Bindings start_binding{};
    std::span<const u32> code;
    size_t perm_idx{};
    std::optional<Shader::StageSpecialization> spec;
    ModuleBuild build;
    std::atomic_bool taken{};
    Common::BuildCompletion done;
};

PipelineCompileWorkers::PipelineCompileWorkers(u32 num_threads) {
    threads.reserve(num_threads);
    for (u32 i = 0; i < num_threads; ++i) {
        threads.emplace_back([this, i](std::stop_token stoken) { Run(stoken, i); });
    }
}

PipelineCompileWorkers::~PipelineCompileWorkers() {
    WaitIdle();
    for (auto& thread : threads) {
        thread.request_stop();
    }
    work_cv.notify_all();
    threads.clear();
}

void PipelineCompileWorkers::Submit(std::function<void()>&& task) {
    {
        std::scoped_lock lk{mutex};
        tasks.emplace(std::move(task));
        ++in_flight;
    }
    work_cv.notify_one();
}

void PipelineCompileWorkers::WaitIdle() {
    std::unique_lock lk{mutex};
    idle_cv.wait(lk, [this] { return in_flight == 0; });
}

void PipelineCompileWorkers::Run(std::stop_token stoken, u32 index) {
    Common::SetCurrentThreadName(fmt::format("shadPS4:PipelineCompile{}", index).c_str());
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lk{mutex};
            Common::CondvarWait(work_cv, lk, stoken, [this] { return !tasks.empty(); });
            if (tasks.empty()) {
                return;
            }
            task = std::move(tasks.front());
            tasks.pop();
        }
        task();
        {
            std::scoped_lock lk{mutex};
            --in_flight;
        }
        idle_cv.notify_all();
    }
}

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

// Lowered user clip planes ride the same emulation path as guest-exported distances, so the
// fragment side arms whenever the hardware vertex stage lowers them, keeping its input locations
// in sync with the shifted vertex outputs.
static bool NeedsClipDistanceEmulation(const AmdGpu::Regs& regs, const Shader::Profile& profile) {
    const bool lowers_user_clip_planes =
        regs.clipper_control.user_clip_plane_enable &&
        !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
    return ((regs.vs_output_control.clip_distance_enable &&
             !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
            lowers_user_clip_planes) &&
           profile.needs_clip_distance_emulation;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = runtime_infos[u32(l_stage)];
    const auto& regs = liverpool->regs;
    const auto BuildCommon = [&](const auto& program) {
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.dx10_clamp = program.settings.dx10_clamp;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.depth_before_shader = regs.depth_shader_control.depth_before_shader;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const u32 sample_bits = (1u << (1u << regs.aa_config.msaa_num_samples)) - 1u;
        std::array<u16, 4> aa_mask;
        for (u32 pixel = 0; pixel < 4; ++pixel) {
            aa_mask[pixel] = regs.aa_mask.pixel[pixel] & sample_bits;
        }
        info.hw.fs.aa_mask_per_pixel =
            !std::ranges::all_of(aa_mask, [&](u16 mask) { return mask == aa_mask[0]; });
        if (info.hw.fs.aa_mask_per_pixel) {
            info.hw.fs.aa_mask = aa_mask;
        }
        const auto mrt0_export_format = regs.color_export_format.GetFormat(0);
        const bool mrt0_alpha = mrt0_export_format >= AmdGpu::ShaderExportFormat::AR_32 &&
                                mrt0_export_format <= AmdGpu::ShaderExportFormat::ABGR_32;
        info.hw.fs.alpha_to_mask_enable =
            regs.alpha_to_mask.enable && !regs.depth_shader_control.alpha_to_mask_disable &&
            mrt0_alpha &&
            (regs.color_shader_mask.GetMask(0) & AmdGpu::ColorBufferMask::ComponentA) != 0;
        info.hw.fs.coverage_to_mask_enable = regs.depth_shader_control.coverage_to_mask_enable;
        if (info.hw.fs.alpha_to_mask_enable || info.hw.fs.coverage_to_mask_enable ||
            regs.depth_shader_control.mask_export_enable) {
            info.hw.fs.msaa_num_samples = regs.aa_config.msaa_num_samples;
        }
        if (regs.depth_shader_control.mask_export_enable) {
            info.hw.fs.mask_export_num_samples = regs.depth_eqaa.mask_export_num_samples;
        }
        if (info.hw.fs.alpha_to_mask_enable || info.hw.fs.coverage_to_mask_enable) {
            info.hw.fs.alpha_to_mask_num_samples =
                std::min<u32>(regs.depth_eqaa.alpha_to_mask_num_samples, 4);
            info.hw.fs.alpha_to_mask_eqaa_disable = regs.depth_eqaa.alpha_to_mask_eqaa_disable;
            u32 offsets = 0;
            for (u32 pixel = 0; pixel < 4; ++pixel) {
                offsets |= regs.alpha_to_mask.Offset(pixel) << (3 * pixel);
            }
            info.hw.fs.alpha_to_mask_offsets = offsets;
            info.hw.fs.mrt0_export_format = mrt0_export_format;
        }
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u16(ps_inputs[i].input_offset),
                .is_default = u16(ps_inputs[i].use_default),
                .is_flat = u16(ps_inputs[i].flat_shade),
                .default_value = u16(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = graphics_key.color_buffers[i];
        }
        info.hw.fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.props.dx10_clamp = cs_pgm.settings.dx10_clamp;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.is_indirect = draw_indirect_params.is_indirect;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes},
      compile_workers{NumCompileWorkers()} {
    const auto& vk12_props = instance.GetVk12Properties();
    // NVIDIA's shader compiler (seen on 617.14) raises a breakpoint exception when a shader with
    // RoundingModeRTZ contains an OpFDiv, killing the process. Use default rounding there instead.
    const bool rtz_usable = instance.GetDriverID() != vk::DriverId::eNvidiaProprietary;
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = rtz_usable && bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = rtz_usable && bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = rtz_usable && bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_shared_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatShared32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        .fast_shader_math = EmulatorSettings.IsFastShaderMath(),
        .support_bda = instance_.IsBufferDeviceAddressSupported(),
    };
    // Created before the warm-up so the preloaded pipelines share it with the ones compiled
    // at run time. It starts from the driver's data saved by an earlier session, so pipelines
    // built before come from the driver's cache instead of compiling again. (After HayatoG/iss_pc
    // BP08 and Mrsuss60/bloodborne_pc_windows_port b972798.)
    std::vector<u8> driver_cache_data;
    if (const auto path = DriverCachePath(); std::filesystem::exists(path)) {
        const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read};
        driver_cache_data.resize(file.GetSize());
        file.Read(driver_cache_data);
    }
    auto [cache_result, cache] = instance.GetDevice().createPipelineCacheUnique({
        .initialDataSize = driver_cache_data.size(),
        .pInitialData = driver_cache_data.data(),
    });
    if (cache_result != vk::Result::eSuccess && !driver_cache_data.empty()) {
        LOG_WARNING(Render_Vulkan, "Saved driver pipeline cache rejected: {}",
                    vk::to_string(cache_result));
        auto [empty_result, empty_cache] = instance.GetDevice().createPipelineCacheUnique({});
        cache_result = empty_result;
        cache = std::move(empty_cache);
    }
    ASSERT_MSG(cache_result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(cache_result));
    pipeline_cache = std::move(cache);

    WarmUp();
}

PipelineCache::~PipelineCache() {
    compile_workers.WaitIdle();
    if (num_new_pipelines != driver_cache_saved_pipelines) {
        SaveDriverCache();
    }
}

std::filesystem::path PipelineCache::DriverCachePath() const {
    // The driver checks the blob's header and ignores data of another GPU or driver version.
    const auto& uuid = instance.GetPipelineCacheUUID();
    std::string uuid_str;
    for (const u8 byte : uuid) {
        uuid_str += fmt::format("{:02x}", byte);
    }
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           fmt::format("vk_pipeline_cache_{:04x}_{:04x}_{}.bin", instance.GetVendorID(),
                       instance.GetDeviceID(), uuid_str);
}

void PipelineCache::SaveDriverCache() {
    const auto [result, data] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
    if (result != vk::Result::eSuccess || data.empty()) {
        return;
    }
    const auto path = DriverCachePath();
    auto temp_path = path;
    temp_path += ".tmp";
    {
        const Common::FS::IOFile file{temp_path, Common::FS::FileAccessMode::Create};
        if (file.WriteSpan(std::span<const u8>{data}) != data.size()) {
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temp_path, path, ec);
}

// A draw left out while its shaders or pipeline build goes unnoticed only when its pass is drawn
// again the next frame. One-off passes (light probes, exposure, full-screen effects), indirect
// draws and light frames such as loading screens are built at once instead.
// (After HayatoG/iss_pc BP07 and deadinside/bloodborne_pc 10baf9d.)
constexpr float MinFrameDraws = 50.0f;
constexpr u32 MinStreakFrames = 3;
constexpr size_t MaxTrackedStreaks = 4096;

// The GPU thread may spend this long building pipelines and shaders itself in each window. Once
// the budget is gone, repeated passes are built on the workers like in a busy scene (menus and
// videos have few draws, so the draw count alone never gets them there), and the picture keeps
// moving instead of stopping for every new pipeline.
constexpr std::chrono::milliseconds SyncStallWindow{500};
constexpr std::chrono::milliseconds SyncStallBudget{8};
constexpr std::chrono::microseconds SyncStallMinCall{1000};
// A build on the GPU thread this long is logged, so stutter can be traced to its pipeline.
constexpr std::chrono::microseconds SlowBuildLog{5000};

template <typename F>
struct ScopeExit {
    explicit ScopeExit(F&& func_) : func{std::move(func_)} {}
    ~ScopeExit() {
        func();
    }
    F func;
};

bool PipelineCache::SyncStallBudgetSpent() {
    const auto now = std::chrono::steady_clock::now();
    if (now - sync_stall_window_start > SyncStallWindow) {
        sync_stall_window_start = now;
        sync_stall_spent = {};
    }
    return sync_stall_spent >= SyncStallBudget;
}

void PipelineCache::NoteGpuThreadStall(std::chrono::steady_clock::time_point start, bool async,
                                       const char* what) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start);
    if (!async && elapsed >= SyncStallMinCall) {
        sync_stall_spent += elapsed;
    }
    if (elapsed >= SlowBuildLog) {
        LOG_WARNING(Render_Vulkan, "GPU thread stalled {:.1f} ms in {} ({})",
                    static_cast<double>(elapsed.count()) / 1000.0, what,
                    async ? "async" : "sync");
    }
}

bool PipelineCache::IsDrawSkippable() {
    constexpr u32 MinIndices = 12;

    const auto& regs = liverpool->regs;
    VAddr target = regs.depth_buffer.DepthAddress();
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) {
            target = regs.color_buffers[cb].Address();
            break;
        }
    }
    if (target_streaks.size() >= MaxTrackedStreaks) {
        target_streaks.clear();
    }
    const u32 frame = DebugState.GetFrameNum();
    auto& streak = target_streaks[target];
    if (streak.last_frame + 1 == frame) {
        ++streak.frames;
    } else if (streak.last_frame != frame) {
        streak.frames = 1;
    }
    streak.last_frame = frame;

    return !draw_indirect_params.is_indirect && regs.num_indices > MinIndices &&
           streak.frames >= MinStreakFrames &&
           (DebugState.GetDrawCallsAvg() >= MinFrameDraws || SyncStallBudgetSpent());
}

bool PipelineCache::IsDispatchSkippable() {
    // Compute output can feed vertex skinning, indirect arguments, or persistent
    // simulation state. There is no dependency analysis proving a dispatch dead,
    // so dropping it while its pipeline compiles corrupts subsequent guest work.
    return false;
}

template <typename PipelineType>
bool PipelineCache::AwaitPipeline(PipelineType* pipeline, bool skippable) {
    if (!pipeline->IsReady() && !skippable) {
        // A queued pipeline is built here rather than after every compile ahead of it.
        pipeline->TryBuild();
        pipeline->WaitUntilReady();
    }
    if (!pipeline->IsReady()) {
        // Most pipelines build in a few milliseconds (driver cache hits). Give a pending one a
        // short wait, within a small budget per 100 ms, so objects aren't left undrawn for frames
        // while still never stalling the GPU thread for a full compile.
        using namespace std::chrono;
        constexpr auto WaitPerPipeline = microseconds(3000);
        constexpr auto WaitBudget = microseconds(6000);
        const auto now = steady_clock::now();
        if (now - pending_wait_window_start > milliseconds(100)) {
            pending_wait_window_start = now;
            pending_wait_spent = {};
        }
        if (pending_wait_spent < WaitBudget) {
            const auto deadline = now + std::min(WaitPerPipeline, WaitBudget - pending_wait_spent);
            while (!pipeline->IsReady() && steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
            pending_wait_spent += duration_cast<microseconds>(steady_clock::now() - now);
        }
    }
    return pipeline->IsReady();
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    draw_indirect_params = params;
    draw_skippable = EmulatorSettings.IsAsyncPipelineCompilation() && IsDrawSkippable();
    // Whatever this call builds on the GPU thread counts against the stall budget.
    const auto call_start = std::chrono::steady_clock::now();
    const ScopeExit stall_accounting{
        [&] { NoteGpuThreadStall(call_start, draw_skippable, "graphics pipeline"); }};
    if (!RefreshGraphicsKey()) {
        return nullptr;
    }
    // Runs of draws share one pipeline: comparing with the previous key is cheaper than hashing
    // the key and probing the table again. (From the inFAMOUS PC port.)
    if (last_graphics_pipeline != nullptr && last_graphics_key == graphics_key) {
        return last_graphics_pipeline;
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);

        // With asynchronous compilation the guest-dependent part of the pipeline is set up here
        // and the driver compilation, which is what stalls the GPU thread for tens of
        // milliseconds, runs on a worker. Draws using it are skipped until it is ready.
        const bool async_build = draw_skippable;
        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
            runtime_infos, fetch_shader, modules, sdata, false, async_build);
        if (async_build) {
            auto* pipeline = it.value().get();
            compile_workers.Submit([pipeline] { pipeline->TryBuild(); });
        }

        RegisterPipelineData(graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    auto& m = modules[stage];
                    module_related_pipelines[m].emplace_back(graphics_key);
                }
            }
        }
    }
    GraphicsPipeline* pipeline = it->second.get();
    if (!AwaitPipeline(pipeline, draw_skippable)) {
        if ((num_pending_draws_skipped++ % 256) == 0) {
            LOG_INFO(Render_Vulkan, "Skipping draws while pipelines compile ({} so far)",
                     num_pending_draws_skipped);
        }
        return nullptr;
    }
    last_graphics_key = graphics_key;
    last_graphics_pipeline = pipeline;
    return pipeline;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    const bool skippable = EmulatorSettings.IsAsyncPipelineCompilation() && IsDispatchSkippable();
    const auto call_start = std::chrono::steady_clock::now();
    std::chrono::microseconds key_time{};
    std::chrono::microseconds await_time{};
    const ScopeExit stall_accounting{[&] {
        NoteGpuThreadStall(call_start, skippable, "compute pipeline");
        if (key_time + await_time >= SlowBuildLog) {
            LOG_WARNING(Render_Vulkan, "  compute phases: shader lookup {} us, pipeline wait {} us",
                        key_time.count(), await_time.count());
        }
    }};
    // The shader is translated on a worker too when the dispatch can wait for it.
    const bool key_ok = RefreshComputeKey(skippable);
    key_time = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - call_start);
    if (!key_ok) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);

        ComputePipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<ComputePipeline>(
            instance, scheduler, desc_heap, profile, *pipeline_cache, compute_key, *infos[0],
            modules[0], runtime_infos[u32(SwStage::Compute)].hw.cs,
            TakeComputeShaderBinary(infos[0]->pgm_hash, modules[0], compute_key), sdata, false,
            skippable);
        if (skippable) {
            auto* pipeline = it.value().get();
            compile_workers.Submit([pipeline] { pipeline->TryBuild(); });
        }
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    ComputePipeline* pipeline = it->second.get();
    const auto await_start = std::chrono::steady_clock::now();
    const bool compute_ready = AwaitPipeline(pipeline, skippable);
    await_time = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - await_start);
    if (!compute_ready && (num_pending_draws_skipped++ % 256) == 0) {
        LOG_INFO(Render_Vulkan, "Skipping dispatches while pipelines compile ({} so far)",
                 num_pending_draws_skipped);
    }
    return pipeline;
}

bool PipelineCache::RefreshGraphicsKey() {
    std::memset(&graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;

    const auto depth_stencil = GetEffectiveDepthStencilState(regs);
    const bool db_enabled = depth_stencil.needs_attachment;

    key.z_format = db_enabled && regs.depth_buffer.DepthValid()
                       ? regs.depth_buffer.z_info.format
                       : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = db_enabled && regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.sample_mask = ~0U;
    if (regs.mode_control.msaa_enable) {
        key.sample_mask = 0;
        for (const u16 pixel_mask : regs.aa_mask.pixel) {
            key.sample_mask |= pixel_mask;
        }
    }
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf ||
            !(regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb))) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        if (color_buffer.num_format == AmdGpu::NumberFormat::Srgb &&
            (color_buffer.data_format == AmdGpu::DataFormat::Format8 ||
             color_buffer.data_format == AmdGpu::DataFormat::Format8_8) &&
            (!bc.enable || col_buf.info.blend_bypass) &&
            key.logic_op == AmdGpu::ColorControl::LogicOp::Copy) {
            // An unblended UNORM attachment cannot perform the guest's sRGB store conversion.
            const auto format =
                LiverpoolToVK::SurfaceFormat(color_buffer.data_format, color_buffer.num_format);
            const auto target =
                instance.GetSupportedFormat(format, vk::FormatFeatureFlagBits2::eColorAttachment);
            color_buffer.encode_srgb =
                target == vk::Format::eR8Unorm || target == vk::Format::eR8G8Unorm;
        }
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages()) {
        return false;
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask =
            regs.color_target_mask.GetMask(cb) & regs.color_shader_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages() {
    const auto& regs = liverpool->regs;
    auto& key = graphics_key;
    fetch_shader = nullptr;

    // A shader program register pointing outside guest memory (GT Sport's dealership had a pixel
    // shader at 0x100) crashed the emulator reading the program. Skip such a draw, as the GPU
    // would fault on it rather than take the system down. Checked again only when an address
    // changes. (From shadGT FIX-027.)
    {
        static std::array<VAddr, 6> checked{};
        for (u32 stage = 0; stage < checked.size(); ++stage) {
            const auto* pgm = regs.ProgramForStage(stage);
            const VAddr address = pgm ? pgm->Address<VAddr>() : 0;
            if (!regs.stage_enable.IsStageEnabled(stage) || address == 0 ||
                address == checked[stage] ||
                Libraries::GnmDriver::IsEmbeddedShaderAddress(address)) {
                continue;
            }
            auto* memory = Core::Memory::Instance();
            if (!memory->IsValidMapping(address, 8) || !memory->IsMappedAddress(address)) {
                static std::atomic<u32> skipped{};
                if (const u32 n = ++skipped; n <= 20 || n % 500 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "Draw {} skipped: hardware stage {} program at {:#x} is not in "
                                "guest memory",
                                n, stage, address);
                }
                return false;
            }
            checked[stage] = address;
        }
    }

    Shader::Backend::Bindings binding{};
    bool stage_failed = false;
    if (EmulatorSettings.IsAsyncPipelineCompilation()) {
        CollectTranslations();
    }
    const bool async_translation = draw_skippable;

    // The process can end without destructors, so new pipelines are saved now and then.
    using namespace std::chrono_literals;
    if (const auto now = std::chrono::steady_clock::now();
        now - driver_cache_saved_at > 120s && num_new_pipelines != driver_cache_saved_pipelines) {
        driver_cache_saved_at = now;
        driver_cache_saved_pipelines = num_new_pipelines;
        compile_workers.Submit([this] { SaveDriverCache(); });
    }
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        std::tie(infos[stage_out_idx], modules[stage_out_idx], key.stage_hashes[stage_out_idx]) =
            GetProgram(stage_in, stage_out, params, binding, async_translation);
        if (!modules[stage_out_idx]) {
            stage_failed = true;
        }
        // A program still translating has no info yet, and the stages bound after it read it.
        return infos[stage_out_idx] != nullptr;
    };

    infos.fill(nullptr);
    modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = infos[static_cast<u32>(SwStage::Fragment)];
    if (!fs_info) {
        // Without a pixel shader the pipeline adds the discard fragment shader from this runtime
        // info. Keeping the previous draw's made that depend on the draw before (NVIDIA clip
        // distance emulation). (From the inFAMOUS Second Son PC port by HayatoG.)
        auto& fs_runtime = runtime_infos[static_cast<u32>(SwStage::Fragment)];
        fs_runtime = {};
        fs_runtime.hw.fs.clip_distance_emulation = NeedsClipDistanceEmulation(regs, profile);
    }
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (stage_failed) {
        return false;
    }

    const auto* vs_info = infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey(bool async) {
    if (EmulatorSettings.IsAsyncPipelineCompilation()) {
        CollectTranslations();
    }
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto params_start = std::chrono::steady_clock::now();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    const auto params_end = std::chrono::steady_clock::now();
    std::tie(infos[0], modules[0], compute_key.value) =
        GetProgram(HwStage::Compute, SwStage::Compute, cs_params, binding, async);
    const auto lookup_end = std::chrono::steady_clock::now();
    if (lookup_end - params_start >= SlowBuildLog) {
        LOG_WARNING(
            Render_Vulkan, "Compute shader {:#x}: binary metadata {} us, program lookup {} us",
            cs_params.hash,
            std::chrono::duration_cast<std::chrono::microseconds>(params_end - params_start)
                .count(),
            std::chrono::duration_cast<std::chrono::microseconds>(lookup_end - params_end).count());
    }
    return modules[0] != nullptr;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding,
                                              std::vector<u32>& compute_spirv) {
    return FinishModule(info, code, perm_idx,
                        BuildModule(pools, info, runtime_info, code, perm_idx, binding),
                        compute_spirv);
}

PipelineCache::ModuleBuild PipelineCache::BuildModule(Shader::Pools& build_pools,
                                                      Shader::Info& info,
                                                      Shader::RuntimeInfo& runtime_info,
                                                      std::span<const u32> code, size_t perm_idx,
                                                      Shader::Backend::Bindings& binding) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    auto module_profile = profile;
    if (info.hw_stage == HwStage::Compute) {
        module_profile.subgroup_size = runtime_info.hw.cs.subgroup_size;
    }
    ModuleBuild build{};
    try {
        // A shader the translator cannot handle no longer stops the emulator: a failed ASSERT or
        // UNREACHABLE in translation is thrown, the shader is reported once and the draws or
        // dispatches that use it are skipped. (From shadGT FIX-034.)
        Common::RecoverableScope recoverable;
        const auto ir_program =
            Shader::TranslateProgram(code, build_pools, info, runtime_info, module_profile);
        build.spv =
            Shader::Backend::SPIRV::EmitSPIRV(module_profile, runtime_info, ir_program, binding);
    } catch (const Common::RecoverableFailure& e) {
        build.failed = true;
        build.error = e.what();
        return build;
    }
    DumpShader(build.spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    build.patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    build.patched = build.patch && EmulatorSettings.IsPatchShaders();
    if (build.patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        build.module = CompileSPV(*build.patch, instance.GetDevice());
    } else {
        build.module = CompileSPV(build.spv, instance.GetDevice());
    }
    Vulkan::SetObjectName(instance.GetDevice(), build.module,
                          GetShaderName(info.hw_stage, info.pgm_hash, perm_idx));
    return build;
}

vk::ShaderModule PipelineCache::FinishModule(const Shader::Info& info, std::span<const u32> code,
                                             size_t perm_idx, ModuleBuild&& build,
                                             std::vector<u32>& compute_spirv) {
    if (build.failed) {
        if (failed_shaders.insert(info.pgm_hash).second) {
            LOG_ERROR(Render_Vulkan,
                      "{} shader {:#x} (permutation {}, {} dwords) could not be translated: {}; "
                      "draws that use it are skipped",
                      info.hw_stage, info.pgm_hash, perm_idx, code.size(), build.error);
        }
        return {};
    }

    if (info.hw_stage == HwStage::Compute) {
        compute_spirv = build.patched ? *build.patch : build.spv;
    }
    const auto& spv = build.spv;
    RegisterShaderBinary(std::move(build.spv), info.pgm_hash, perm_idx);

    if (EmulatorSettings.IsShaderCollect()) {
        const bool is_patched = build.patched;
        DebugState.CollectShader(GetShaderName(info.hw_stage, info.pgm_hash, perm_idx),
                                 info.sw_stage, build.module, spv, code,
                                 build.patch ? *build.patch : std::span<const u32>{}, is_patched);
    }
    return build.module;
}

std::vector<u32> PipelineCache::TakeComputeShaderBinary(u64 hash, vk::ShaderModule module,
                                                        const ComputePipelineKey& key) {
    auto& program = *program_cache.at(hash);
    for (size_t perm_idx = 0; perm_idx < program.modules.size(); ++perm_idx) {
        if (HashCombine(hash, perm_idx) == key.value) {
            auto& permutation = program.modules[perm_idx];
            ASSERT(permutation.module == module);
            ASSERT(!permutation.compute_spirv.empty());
            return std::move(permutation.compute_spirv);
        }
    }
    UNREACHABLE_MSG("Missing compute shader binary for pipeline {:#x}", key.value);
}

void PipelineCache::SubmitTranslation(HwStage hw_stage, SwStage sw_stage,
                                      const Shader::ShaderParams& params,
                                      const Shader::RuntimeInfo& runtime_info,
                                      const Shader::Backend::Bindings& start_binding,
                                      size_t perm_idx,
                                      std::optional<Shader::StageSpecialization> spec,
                                      std::span<const u32> flat_buf) {
    // The user data registers change with the next draw, so the worker reads a copy of them.
    auto job = std::make_shared<PendingTranslation>();
    std::ranges::copy(params.user_data, job->user_data.begin());
    job->info.emplace(hw_stage, sw_stage,
                      Shader::ShaderParams{
                          .user_data = job->user_data, .code = params.code, .hash = params.hash});
    job->info->flat_buf_snapshot.assign(flat_buf.begin(), flat_buf.end());
    job->runtime_info = runtime_info;
    job->start_binding = start_binding;
    job->code = params.code;
    job->perm_idx = perm_idx;
    job->spec = std::move(spec);

    pending_translations[params.hash].push_back(job);
    compile_workers.Submit([this, translation = std::move(job)] {
        thread_local Shader::Pools worker_pools;
        Shader::KeepSrtWalkersUnpatchedOnThisThread();
        RunTranslation(*translation, worker_pools);
    });
}

void PipelineCache::RunTranslation(PendingTranslation& translation, Shader::Pools& build_pools) {
    if (translation.taken.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto binding = translation.start_binding;
    translation.build = BuildModule(build_pools, *translation.info, translation.runtime_info,
                                    translation.code, translation.perm_idx, binding);
    if (!translation.spec) {
        translation.spec.emplace(*translation.info, translation.runtime_info, profile,
                                 translation.start_binding);
    }
    translation.done.Complete();
}

size_t PipelineCache::NewPermutationIndex(u64 hash, size_t num_modules) {
    // A permutation compiled in game takes an index no cached one has. Reusing the index of a
    // cached permutation the warm-up did not load overwrote it on disk, and the pipelines naming
    // it were rejected and compiled again in every session. (After HayatoG/iss_pc a88bbc13.)
    auto& next = next_permutation[hash];
    const size_t index = std::max(next, num_modules);
    next = index + 1;
    return index;
}

void PipelineCache::WaitTranslations(u64 hash) {
    const auto it = pending_translations.find(hash);
    if (it == pending_translations.end()) {
        return;
    }
    for (const auto& translation : it->second) {
        // A translation still queued is done here rather than after everything queued before it.
        RunTranslation(*translation, pools);
        translation->done.Wait();
    }
    CollectTranslations();
}

void PipelineCache::CollectTranslations() {
    for (auto it = pending_translations.begin(); it != pending_translations.end();) {
        auto& queue = it.value();
        // Permutations of a program are added in the order their indices were handed out.
        while (!queue.empty() && queue.front()->done.IsReady()) {
            auto& translation = *queue.front();
            const u64 hash = it->first;
            std::vector<u32> compute_spirv;
            const auto module =
                FinishModule(*translation.info, translation.code, translation.perm_idx,
                             std::move(translation.build), compute_spirv);

            auto [it_pgm, new_program] = program_cache.try_emplace(hash);
            if (new_program) {
                it_pgm.value() = std::make_unique<Program>();
                it_pgm.value()->info = std::move(*translation.info);
            }
            auto& program = *it_pgm.value();
            program.info.user_data = translation.user_data;
            if (module) {
                RegisterShaderMeta(program.info, translation.spec->fetch_shader_data,
                                   *translation.spec, HashCombine(hash, translation.perm_idx),
                                   translation.perm_idx);
            }
            program.InsertPermut(module, std::move(*translation.spec), translation.perm_idx,
                                 std::move(compute_spirv));
            program.info.user_data = {};
            queue.pop_front();
        }
        if (queue.empty()) {
            it = pending_translations.erase(it);
        } else {
            ++it;
        }
    }
}

PipelineCache::Result PipelineCache::GetProgram(HwStage hw_stage, SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding, bool async) {
    auto runtime_info = BuildRuntimeInfo(hw_stage, sw_stage);
    if (hw_stage == HwStage::Compute) {
        const auto limits = instance.GetComputeSubgroupLimits();
        auto& cs_info = runtime_info.hw.cs;
        const auto subgroup = SelectComputeSubgroupPolicy(limits, cs_info.workgroup_size);
        ASSERT_MSG(
            subgroup.has_value(),
            "No valid compute subgroup policy: revision={} shader_cache={} GPU={} driver={} "
            "shader={:#x} SPIR-V={:#x} local={}x{}x{} profile={} enabled={} compute_stage={} "
            "range={}..{} max_subgroups={} max_invocations={} max_local={}x{}x{}",
            Common::g_scm_rev, Common::g_shader_cache_hash, instance.GetModelName(),
            instance.GetDriverVersion(), params.hash, profile.supported_spirv,
            cs_info.workgroup_size[0], cs_info.workgroup_size[1], cs_info.workgroup_size[2],
            profile.subgroup_size, limits.size_control_enabled, limits.compute_required_size,
            limits.min_size, limits.max_size, limits.max_workgroup_subgroups,
            limits.max_workgroup_invocations, limits.max_workgroup_size[0],
            limits.max_workgroup_size[1], limits.max_workgroup_size[2]);
        cs_info.subgroup_size = subgroup->effective_size;
        cs_info.required_subgroup_size = subgroup->required_size;
        runtime_infos[u32(sw_stage)] = runtime_info;
    }
    if (!async) {
        // A shader built now must not race a translation already queued for it.
        WaitTranslations(params.hash);
    }
    if (async && !program_cache.contains(params.hash)) {
        if (!pending_translations.contains(params.hash)) {
            SubmitTranslation(hw_stage, sw_stage, params, runtime_info, binding,
                              NewPermutationIndex(params.hash, 0), std::nullopt, {});
        }
        if ((num_pending_translations_skipped++ % 256) == 0) {
            LOG_INFO(Render_Vulkan, "Skipping draws while shaders translate ({} so far)",
                     num_pending_translations_skipped);
        }
        return {};
    }
    auto [it_pgm, new_program] = program_cache.try_emplace(params.hash);
    if (new_program) {
        it_pgm.value() = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto& program = it_pgm.value();
        auto start = binding;
        const size_t perm_idx = NewPermutationIndex(params.hash, 0);
        std::vector<u32> compute_spirv;
        const auto module = CompileModule(program->info, runtime_info, params.code, perm_idx,
                                          binding, compute_spirv);
        auto spec = Shader::StageSpecialization(program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, perm_idx);

        if (module) {
            RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        }
        program->InsertPermut(module, std::move(spec), perm_idx, std::move(compute_spirv));
        if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
            fetch_shader = &fetch;
        }
        return std::make_tuple(&program->info, module, perm_hash);
    }

    auto& program = it_pgm.value();
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.null_image_mask.reset();
    info.RefreshFlatBuf();
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // Cached/queued permutations may leave holes. An unpopulated slot's default
    // specialization must never match a live shader request.
    auto it = std::ranges::find_if(program->modules, [&](const Program::Module& candidate) {
        return candidate.module && candidate.spec == spec;
    });
    if (it == program->modules.end() && Common::HackFeatures::isTheOrder1886 &&
        program->modules.size() >= Program::MaxPermutations / 2) {
        // The Order: 1886 uber-shaders (e.g. VS 0xad441fb1/0x8c8a4817/0xa8792bbb) sample up to
        // 32 layer textures whose types change from draw to draw. Compiling every combination
        // stalls gameplay for each new draw, so past a few permutations reuse the closest one
        // and bind the images it was not compiled for as null.
        Shader::ImageNullMask best_mask{};
        u32 best_differences = std::numeric_limits<u32>::max();
        for (auto m = program->modules.begin(); m != program->modules.end(); ++m) {
            Shader::ImageNullMask mask{};
            u32 differences{};
            if (m->spec.DiffersOnlyInSampledImages(spec, mask, differences) &&
                differences < best_differences) {
                it = m;
                best_mask = mask;
                best_differences = differences;
            }
        }
        info.null_image_mask = best_mask;
    }
    if (it == program->modules.end() && async) {
        auto& queue = pending_translations[params.hash];
        const bool queued = std::ranges::any_of(
            queue, [&](const auto& translation) { return *translation->spec == spec; });
        if (!queued) {
            SubmitTranslation(hw_stage, sw_stage, params, runtime_info, binding,
                              NewPermutationIndex(params.hash, program->modules.size()),
                              std::move(spec), info.flattened_ud_buf);
        }
        if ((num_pending_translations_skipped++ % 256) == 0) {
            LOG_INFO(Render_Vulkan, "Skipping draws while shaders translate ({} so far)",
                     num_pending_translations_skipped);
        }
        return {};
    }
    if (it == program->modules.end()) {
        perm_idx = NewPermutationIndex(params.hash, program->modules.size());
        perm_hash = HashCombine(params.hash, perm_idx);
        if (perm_idx >= 8) {
            // Many permutations of one shader usually means it specializes on garbage sharps.
            LOG_WARNING(Render_Vulkan, "{} shader {:#x} permutation {} differs in {}", hw_stage,
                        params.hash, perm_idx,
                        program->modules.back().spec.DescribeDifference(spec));
        }
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        std::vector<u32> compute_spirv;
        module =
            CompileModule(new_info, runtime_info, params.code, perm_idx, binding, compute_spirv);

        if (module) {
            RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        }
        program->InsertPermut(module, std::move(spec), perm_idx, std::move(compute_spirv));
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }
    return std::make_tuple(&program->info, module, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    compile_workers.WaitIdle();
    std::optional<vk::ShaderModule> new_module{};
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                if (program->info.hw_stage == HwStage::Compute) {
                    m.compute_spirv.assign(spv_code.begin(), spv_code.end());
                }
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                last_graphics_pipeline = nullptr;
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
