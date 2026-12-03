// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <limits>
#include <xxhash.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
/* TODO: Some games may use large numbers of image views (e.g. loading compressed textures with
 * block texel view looks at each individual level/layer). We could garbage collect on stale image
 * views to reduce this. */
static constexpr u32 MAX_IMAGE_VIEWS = (1u << 20u);
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

static u64 HashBackingMemory(VAddr virtual_addr, u64 size) {
    static constexpr std::array<u8, Core::GUEST_PAGE_SIZE> zeros{};
    auto* state = XXH3_createState();
    const auto& backing_pages = Core::Memory::Instance()->GetAddressSpace().BackingPages();
    XXH3_64bits_reset(state);
    while (size) {
        const u64 page = virtual_addr >> Core::GUEST_PAGE_BITS;
        const u64 offset_in_page = virtual_addr & (Core::GUEST_PAGE_SIZE - 1);
        const u64 hash_size = std::min<u64>(Core::GUEST_PAGE_SIZE - offset_in_page, size);
        if (auto* entry = backing_pages.find(page); entry && *entry) {
            XXH3_64bits_update(state, *entry + offset_in_page, hash_size);
        } else {
            XXH3_64bits_update(state, zeros.data(), hash_size);
        }
        size -= hash_size;
        virtual_addr += hash_size;
    }
    const u64 hash = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return hash;
}

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& page_manager_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, page_manager{page_manager_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() = default;

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    if (download_images.empty()) {
        return;
    }
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id);
    }
    download_images.clear();
    scheduler.Finish();
    scheduler.PopPendingOperations();
}

boost::container::small_vector<vk::BufferImageCopy, 8> TextureCache::GuestCopies(
    const Image& image) const {
    boost::container::small_vector<vk::BufferImageCopy, 8> copies;
    for (u32 mip = 0; mip < image.info.resources.levels; ++mip) {
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> mip, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[mip];
        copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {mip_pitch ? std::min<u32>(mip_pitch, width) : width,
                            mip_height ? std::min<u32>(mip_height, height) : height, depth},
        });
    }
    return copies;
}

/// Whether the image's texels read back as the bytes the guest stores for them.
static bool HoldsGuestTexels(const Image& image) {
    return image.info.num_samples == 1 && image.backing &&
           IsVulkanFormatCompatible(image.info.pixel_format, image.backing->image.image_ci.format);
}

// A block-compressed texture can be produced through an unsigned, uncompressed storage
// view of the same memory. Transfer the underlying bytes, not converted color values.
static bool IsStorageBlockAlias(const ImageInfo& target, const ImageInfo& source) {
    const bool raw_format = source.pixel_format == vk::Format::eR8G8B8A8Uint ||
                            source.pixel_format == vk::Format::eR16G16Uint ||
                            source.pixel_format == vk::Format::eR32Uint;
    return target.props.is_block && !source.props.is_block && raw_format &&
           !target.props.is_depth && !source.props.is_depth &&
           target.num_samples == 1 && source.num_samples == 1 &&
           target.type == AmdGpu::ImageType::Color2D && source.type == target.type &&
           target.resources.levels == 1 && source.resources.levels == 1 &&
           target.resources.layers == 1 && source.resources.layers == 1 &&
           target.size.depth == 1 && target.size == source.size && target.pitch == source.pitch &&
           target.guest_address == source.guest_address && target.guest_size != 0 &&
           target.tile_mode == AmdGpu::TileMode::Thin1DThin &&
           source.tile_mode == target.tile_mode && source.array_mode == target.array_mode &&
           source.bank_swizzle == target.bank_swizzle && source.alt_tile == target.alt_tile &&
           source.num_bits == 32 && (target.num_bits == 64 || target.num_bits == 128) &&
           target.mips_layout[0].pitch == source.mips_layout[0].pitch &&
           target.mips_layout[0].height == source.mips_layout[0].height &&
           u64{target.guest_size} * 16 * source.num_bits ==
               u64{source.guest_size} * target.num_bits;
}

/// The image that took over the contents of another holds them as recent as the other did.
static void InheritAliasSeq(Image& dst, const Image& src) {
    if (src.HasGpuValidData()) {
        dst.alias_write_seq = std::max(dst.alias_write_seq, src.alias_write_seq);
        dst.alias_sync_seq = std::max(dst.alias_sync_seq, src.alias_sync_seq);
    }
}

void TextureCache::WriteAliasToBuffer(ImageId image_id, VAddr begin, VAddr end) {
    Image& image = slot_images[image_id];
    const VAddr image_begin = image.info.guest_address;
    const VAddr image_end = image_begin + image.info.guest_size;
    begin = std::max(begin, image_begin);
    end = std::min(end, image_end);
    auto copies = GuestCopies(image);
    constexpr auto flags = ObtainBufferFlags::IsWritten | ObtainBufferFlags::IgnoreStreamBuffer |
                           ObtainBufferFlags::FromImages;
    if (begin == image_begin && end == image_end) {
        const auto [buffer, offset] =
            buffer_cache.ObtainBuffer(image_begin, image.info.guest_size, flags);
        tile_manager.TileImage(image, copies, buffer, offset);
        return;
    }
    // Only the layers that overlap the range need to be read back from the image.
    const u32 layers = image.info.resources.layers;
    if (image.info.resources.levels == 1 && layers > 1) {
        const u64 layer_size = image.info.mips_layout[0].size / layers;
        const u32 first = static_cast<u32>((begin - image_begin) / layer_size);
        const u32 last =
            std::min(static_cast<u32>((end - 1 - image_begin) / layer_size), layers - 1);
        copies[0].imageSubresource.baseArrayLayer = first;
        copies[0].imageSubresource.layerCount = last - first + 1;
        copies[0].bufferOffset += first * layer_size;
    }
    // TileImage acquires its own scratch buffer. Keep the output allocation held until
    // both the tiling dispatch and the copy have been recorded: an unsynchronized large
    // allocation can otherwise return the same buffer for input and output.
    const auto temp = runtime.GetStagingPool().Request(image.info.guest_size,
                                                       MemoryType::DeviceLocal, 256, true);
    tile_manager.TileImage(image, copies, temp.buffer, temp.offset);
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(begin, static_cast<u32>(end - begin), flags);
    const vk::BufferCopy copy{
        .srcOffset = temp.offset + (begin - image_begin),
        .dstOffset = offset,
        .size = end - begin,
    };
    runtime.CopyBuffer(temp.buffer, buffer, std::span{&copy, 1});
    runtime.GetStagingPool().FreeDeferred(temp);
}

void TextureCache::SyncAliasedImages(ImageId image_id, const ImageViewInfo& view) {
    Image& image = slot_images[image_id];
    if (image.info.guest_address == 0 || image.info.num_samples > 1) {
        return;
    }
    const VAddr image_begin = image.info.guest_address;
    const VAddr image_end = image_begin + image.info.guest_size;
    VAddr begin = image_begin;
    VAddr end = image_end;
    // Only the bound layers need what aliasing images wrote.
    const u32 layers = image.info.resources.layers;
    if (image.info.resources.levels == 1 && layers > 1 && view.range.extent.layers < layers) {
        const u64 layer_size = image.info.mips_layout[0].size / layers;
        begin += view.range.base.layer * layer_size;
        end = std::min<VAddr>(end, begin + view.range.extent.layers * layer_size);
    }
    const u64 own_seq = std::max(image.alias_write_seq, image.alias_sync_seq);
    SmallVector<ImageId, 8> writers;
    bool writers_exact = true;
    // An alias that the CPU or a buffer write overwrote since it was written holds stale data.
    ForEachImageInRegion(begin, end - begin, [&](ImageId id, Image& other) {
        if (id == image_id || other.alias_write_seq <= own_seq || !other.HasGpuValidData() ||
            other.info.num_samples > 1 || other.info.guest_address >= end ||
            other.info.guest_address + other.info.guest_size <= begin) {
            return;
        }
        if (other.usage.storage && IsStorageBlockAlias(image.info, other.info)) {
            writers.push_back(id);
            writers_exact &= HoldsGuestTexels(other);
            return;
        }
        // Other aliases of a different texel size may be unrelated transient surfaces.
        if (other.info.num_bits != image.info.num_bits) {
            return;
        }
        // Depth surfaces and surfaces of another tiling lay their memory out differently, so it
        // does not hold texels of this image.
        if (other.info.props.is_depth || image.info.props.is_depth ||
            other.info.tile_mode != image.info.tile_mode) {
            return;
        }
        // Tiled memory is laid out by the row pitch, so an alias holds texels of this image only
        // when it uses the same pitch and mips, and starts where this image starts or a whole
        // layer into it. A transient surface of another size that shares the memory would
        // otherwise be carried in with the wrong layout (scrambled blocks and black bands).
        if (other.info.pitch != image.info.pitch ||
            other.info.resources.levels != image.info.resources.levels) {
            return;
        }
        // Surfaces of one format and pitch at the same address that only differ in height are
        // separate surfaces the game keeps apart, such as a small and a tall lighting table;
        // carrying between them overwrote each with the other.
        if (other.info.guest_address == image_begin &&
            other.info.pixel_format == image.info.pixel_format &&
            other.info.size.width == image.info.size.width &&
            other.info.size.height != image.info.size.height) {
            return;
        }
        if (other.info.guest_address != image_begin) {
            const u64 layer_size = layers > 1 && image.info.resources.levels == 1
                                       ? image.info.mips_layout[0].size / layers
                                       : 0;
            if (layer_size == 0 || other.info.guest_address < image_begin ||
                (other.info.guest_address - image_begin) % layer_size != 0) {
                return;
            }
        }
        writers.push_back(id);
        writers_exact &= HoldsGuestTexels(other);
    });
    if (writers.empty()) {
        return;
    }
    // The whole image is reloaded, so what it wrote that guest memory lacks is written back first,
    // unless aliases written after it cover all of it.
    const bool own_written =
        image.alias_write_seq != 0 && True(image.flags & ImageFlagBits::GpuModified);
    if (own_written && (image.flags & ImageFlagBits::Dirty) == ImageFlagBits::MaybeCpuDirty) {
        // Whether the CPU rewrote it is only known once it is refreshed.
        return;
    }
    bool keep_own = own_written && False(image.flags & ImageFlagBits::Dirty);
    if (keep_own && begin == image_begin && end == image_end) {
        SmallVector<std::pair<VAddr, VAddr>, 8> spans;
        for (const ImageId id : writers) {
            const auto& other = slot_images[id].info;
            spans.emplace_back(other.guest_address, other.guest_address + other.guest_size);
        }
        std::ranges::sort(spans);
        VAddr covered = image_begin;
        for (const auto& [span_begin, span_end] : spans) {
            if (span_begin > covered) {
                break;
            }
            covered = std::max(covered, span_end);
        }
        keep_own = covered < image_end;
    }
    if (!writers_exact || (keep_own && !HoldsGuestTexels(image))) {
        return;
    }
    if (keep_own) {
        WriteAliasToBuffer(image_id, image_begin, image_end);
    }
    std::ranges::sort(writers, {}, [this](ImageId id) { return slot_images[id].alias_write_seq; });
    for (const ImageId id : writers) {
        WriteAliasToBuffer(id, begin, end);
    }
    image.flags |= ImageFlagBits::GpuDirty;
    image.alias_sync_seq = ++alias_seq;
}

void TextureCache::DownloadImageMemory(ImageId image_id, DownloadMemoryFlags flags) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const auto image_addr = image.info.guest_address;
    const auto image_size = image.info.guest_size;
    const auto image_mips = image.info.resources.levels;
    const auto is_sync = True(flags & DownloadMemoryFlags::Sync);
    const auto is_priority = True(flags & DownloadMemoryFlags::Priority);
    const auto discard_buffer_cache = True(flags & DownloadMemoryFlags::DiscardBufferCache);
    ASSERT(!(is_sync && is_priority));

    u32 copy_size = 0;
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image_mips; ++mip) {
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> mip, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[mip];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
        copy_size += mip_size;
    }
    if (buffer_copies.empty()) {
        return;
    }
    ASSERT(copy_size <= image.info.guest_size);
    const auto download =
        runtime.GetStagingPool().Request(copy_size, MemoryType::HostCached, 16, !is_sync);

    tile_manager.TileImage(image, buffer_copies, download.buffer, download.offset);

    const auto write_data = [this, image_addr, copy_size, download, discard_buffer_cache, is_sync] {
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image_addr), download.mapped,
                                                  copy_size);
        if (discard_buffer_cache) {
            buffer_cache.UnmarkRegionAsGpuModified(image_addr, copy_size, true);
        }
        if (!is_sync) {
            runtime.GetStagingPool().FreeDeferred(download);
        }
    };

    if (is_priority) {
        scheduler.DeferPriorityOperation(std::move(write_data));
    } else if (is_sync) {
        scheduler.Finish();
        write_data();
    } else {
        scheduler.DeferOperation(std::move(write_data));
    }
}

static u64 HashGuestMemory(VAddr addr, u64 size);

// Partially resident textures have no CPU mapping, so they are hashed through the backing pages.
static u64 HashImageMemory(VAddr addr, u64 size) {
    if (Core::Memory::Instance()->IsPrtRange(addr, size)) {
        return HashGuestMemory(addr, size);
    }
    return XXH3_64bits(std::bit_cast<const u8*>(addr), size);
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty)) {
        // Capture the baseline for a new Maybe interval. Repeated invalidations must
        // retain the bytes from before the image was untracked.
        image.cpu_hash = HashImageMemory(image.info.guest_address, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    // Mark the image at the written address, then follow images stored right after it
    // (e.g. the chroma planes after a luma plane).
    const VAddr end = address + max_size;
    VAddr next = address;
    while (next < end) {
        VAddr next_end = 0;
        ForEachImageWithAddress(next, [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != next) {
                return;
            }
            // Ensure image is reuploaded when accessed again.
            if (next != address) {
                LOG_WARNING(Render_Vulkan,
                            "GPU write at {:#x} (+{:#x}) also marks image {}x{} at {:#x}", address,
                            max_size, image.info.size.width, image.info.size.height, next);
            }
            image.flags |= ImageFlagBits::GpuDirty;
            next_end = std::max<VAddr>(next_end, next + image.info.guest_size);
        });
        next = next_end > next ? next_end : end;
    }
}

/// Hashes guest memory through the backing pages, which are never protected. Reading the guest
/// address directly faults on GPU modified pages when readbacks are enabled, and these hashes are
/// taken on the GPU thread, which then services its own readback fault or, if the range is
/// already being read back asynchronously, keeps faulting forever.
static u64 HashGuestMemory(VAddr addr, u64 size) {
    constexpr u64 ChunkSize = 16_KB;
    alignas(64) u8 chunk[ChunkSize];
    XXH3_state_t* const state = XXH3_createState();
    XXH3_64bits_reset(state);
    auto* memory = Core::Memory::Instance();
    while (size != 0) {
        const u64 chunk_size = std::min(size, ChunkSize - (addr % ChunkSize));
        memory->CopySparseMemory(addr, chunk, chunk_size);
        XXH3_64bits_update(state, chunk, chunk_size);
        addr += chunk_size;
        size -= chunk_size;
    }
    const u64 hash = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return hash;
}

void TextureCache::MarkAsMaybeGpuDirty(VAddr addr, size_t size) {
    ForEachImageInRegion(addr, size, [&](ImageId image_id, Image& image) {
        if (image.gpu_hash == 0) {
            // Read backing pages directly, without faulting through the guest readback path.
            image.gpu_hash = HashBackingMemory(image.info.guest_address, image.info.guest_size);
        }
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        FreeImage(id);
    }
    for (auto it = parked_images.begin(); it != parked_images.end();) {
        if (slot_images[it->second].Overlaps(cpu_addr, size)) {
            DeleteImage(it->second);
            it = parked_images.erase(it);
        } else {
            ++it;
        }
    }
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        auto new_info = requested_info;
        new_info.resources.levels =
            std::max(requested_info.resources.levels, cache_image.info.resources.levels);
        new_info.resources.layers =
            std::max(requested_info.resources.layers, cache_image.info.resources.layers);
        new_info.UpdateSize();
        auto new_image_id = TakeParkedImage(new_info);
        if (!new_image_id) {
            new_image_id = slot_images.Insert(instance, runtime, slot_image_views, new_info);
        }
        RegisterImage(new_image_id);

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        RefreshImage(cache_image);
        runtime.CopyColorAndDepth(&cache_image, &new_image);
        InheritAliasSeq(new_image, cache_image);

        // Guests often switch the same memory between depth and color every frame, so the cache
        // image is kept to be the target of the switch back.
        ParkImage(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

void TextureCache::FreeImage(ImageId image_id) {
    if (False(slot_images[image_id].flags & ImageFlagBits::Registered)) {
        // The image already left the cache (parked, or queued for deletion by its owner), so
        // unregistering it again would abort the emulator. Whoever unregistered it deletes it.
        LOG_WARNING(Render_Vulkan, "Ignoring free of an already unregistered image at {:#x}",
                    slot_images[image_id].info.guest_address);
        return;
    }
    {
        std::scoped_lock lk{slot_images[image_id].mutex};
        UntrackImage(image_id);
    }
    UnregisterImage(image_id);
    DeleteImage(image_id);
}

void TextureCache::ParkImage(ImageId image_id) {
    if (False(slot_images[image_id].flags & ImageFlagBits::Registered)) {
        LOG_WARNING(Render_Vulkan, "Ignoring park of an already unregistered image at {:#x}",
                    slot_images[image_id].info.guest_address);
        return;
    }
    {
        std::scoped_lock lk{slot_images[image_id].mutex};
        UntrackImage(image_id);
    }
    UnregisterImage(image_id);
    {
        std::unique_lock lk{download_images_mutex};
        download_images.erase(image_id);
    }
    const auto [it, inserted] =
        parked_images.try_emplace(slot_images[image_id].info.guest_address, image_id);
    if (!inserted) {
        DeleteImage(it->second);
        it.value() = image_id;
    }
}

ImageId TextureCache::TakeParkedImage(const ImageInfo& info) {
    const auto it = parked_images.find(info.guest_address);
    if (it == parked_images.end()) {
        return {};
    }
    const ImageId image_id = it->second;
    parked_images.erase(it);
    Image& image = slot_images[image_id];
    if (image.info.pixel_format != info.pixel_format || image.info.size != info.size ||
        image.info.resources != info.resources || image.info.num_samples != info.num_samples ||
        image.info.guest_size != info.guest_size || image.info.tile_mode != info.tile_mode) {
        DeleteImage(image_id);
        return {};
    }
    image.info = info;
    image.flags = ImageFlagBits::Dirty;
    image.alias_write_seq = 0;
    image.alias_sync_seq = 0;
    return image_id;
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        // Keep the storage producer alive until the sampled compressed view has synchronized it.
        if (cache_image.usage.storage && cache_image.HasGpuValidData() &&
            IsStorageBlockAlias(image_info, cache_image.info)) {
            return {merged_image_id, -1, -1};
        }
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            return {depth_image_id, -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        // Same surface described once with the base and once with the alternate (Neo) tiling:
        // render targets are never detiled from guest memory, so both name the same image.
        if (image_info.alt_tile != cache_image.info.alt_tile &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.size == cache_image.info.size &&
            image_info.pixel_format == cache_image.info.pixel_format) {
            return {merged_image_id ? merged_image_id : cache_image_id, -1, -1};
        }

        if (image_info.tile_mode != cache_image.info.tile_mode) {
            if (safe_to_delete) {
                FreeImage(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Same address and resources but a larger extent (e.g. a 3D texture whose depth grew, or
        // a garbage T# from an SRT walker failure in The Order: 1886). Nothing can be merged, so
        // drop the stale image like the tile mode mismatch above instead of aborting.
        LOG_WARNING(Render_Vulkan,
                    "Replacing image at {:#x} with unmergeable overlap: {}x{}x{} {} size {:#x} -> "
                    "{}x{}x{} {} size {:#x}",
                    image_info.guest_address, cache_image.info.size.width,
                    cache_image.info.size.height, cache_image.info.size.depth,
                    vk::to_string(cache_image.info.pixel_format), cache_image.info.guest_size,
                    image_info.size.width, image_info.size.height, image_info.size.depth,
                    vk::to_string(image_info.pixel_format), image_info.guest_size);
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                // We have a larger image created and a separate one, representing a subres of it
                // bound as render target. In this case we need to rebind render target.
                if (cache_image.binding.is_target) {
                    cache_image.binding.needs_rebind = 1u;
                    if (merged_image_id) {
                        GetImage(merged_image_id).binding.is_target = 1u;
                    }

                    FreeImage(cache_image_id);
                    return {merged_image_id, -1, -1};
                }

                // If we don't have an allocated image, we create one here
                // Otherwise it's later created from guest memory and the GPU data is lost
                // And reads/writes go to different images.
                if (!merged_image_id) {
                    merged_image_id =
                        slot_images.Insert(instance, runtime, slot_image_views, image_info);
                    RegisterImage(merged_image_id);
                    RefreshImage(slot_images[merged_image_id]);
                    TrackImage(merged_image_id);
                }
                auto& merged_image = slot_images[merged_image_id];
                runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                InheritAliasSeq(merged_image, cache_image);
                FreeImage(cache_image_id);
            }
        }
    }

    return {merged_image_id, -1, -1};
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
    RegisterImage(new_image_id);

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];

    // Only carry over the old contents when they hold GPU-written data that guest memory lacks.
    // A CPU-dirty source is stale (e.g. a streamed texture rewritten in a reused pool slot);
    // copying it would overwrite the fresh upload with old data.
    const bool src_has_gpu_data = src_image.HasGpuValidData();

    RefreshImage(new_image);
    if (src_has_gpu_data) {
        runtime.CopyImage(&src_image, &new_image);
        InheritAliasSeq(new_image, src_image);
    }

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    TrackImage(new_image_id);
    new_image.flags &= ~ImageFlagBits::Dirty;
    if (src_has_gpu_data) {
        runtime.CopyImage(&src_image, &new_image);
    }
    FreeImage(image_id);

    return new_image_id;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    const auto& info = desc.info;

    ASSERT(info.guest_address != 0);

    // A heavy frame looks the same few hundred textures up thousands of times. Exact matches
    // are remembered until the set of registered images changes. (From the inFAMOUS PC port.)
    FoundImage& found = found_images[((info.guest_address >> 12) ^ (info.guest_address >> 23) ^
                                      info.guest_size ^ (u64(info.pixel_format) << 3)) &
                                     (found_images.size() - 1)];
    if (found.generation == image_set_generation && found.guest_address == info.guest_address &&
        found.guest_size == info.guest_size && found.size == info.size &&
        found.pixel_format == info.pixel_format && found.type == info.type &&
        found.exact_fmt == exact_fmt) {
        Image& image = slot_images[found.image_id];
        image.tick_accessed_last = scheduler.CurrentTick();
        TouchImage(image);
        return found.image_id;
    }

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(info.guest_address, info.guest_size,
                         [&](ImageId image_id, Image& image) { image_ids.push_back(image_id); });

    // Dynamic resolution: the game describes the same surface (same address, format and layout)
    // with a new width and height from one frame to the next. Each size used to get an image of
    // its own, both stayed alive, and passes that wrote one size were read through the other, so
    // stale contents flickered in at the right and bottom edges. Keep a single image per surface:
    // a request for another size takes over the contents of the most recently used one.
    // The mip count may differ too: NHL 24 samples its 1920x1080 scene target with a full mip
    // chain while rendering the next frame into it as a single-level 1832x1032 target.
    {
        const auto is_resize_of = [&info](const ImageInfo& other) {
            return other.guest_address == info.guest_address && other.size != info.size &&
                   other.pixel_format == info.pixel_format && other.type == info.type &&
                   other.tile_mode == info.tile_mode && other.size.depth == 1 &&
                   info.size.depth == 1 && other.resources.layers == info.resources.layers &&
                   other.num_samples == info.num_samples && !info.props.is_block &&
                   !info.props.is_depth;
        };
        ImageId exact{};
        SmallVector<ImageId, 4> resized;
        for (const auto& cache_id : image_ids) {
            const auto& cache_info = slot_images[cache_id].info;
            if (cache_info.guest_address == info.guest_address && cache_info.size == info.size &&
                cache_info.pixel_format == info.pixel_format && cache_info.type == info.type &&
                cache_info.tile_mode == info.tile_mode) {
                exact = cache_id;
            } else if (is_resize_of(cache_info)) {
                resized.push_back(cache_id);
            }
        }
        if (!resized.empty()) {
            ImageId newest{};
            for (const auto& id : resized) {
                if (!newest ||
                    slot_images[id].tick_accessed_last > slot_images[newest].tick_accessed_last) {
                    newest = id;
                }
            }
            if (!exact) {
                exact = slot_images.Insert(instance, runtime, slot_image_views, info);
                RegisterImage(exact);
                if (slot_images[newest].HasGpuValidData()) {
                    // The surface lives on the GPU: guest memory holds stale data laid out for
                    // another size. Uploading it filled the area the copy below does not cover
                    // (the rows and columns a larger size adds) with huge HDR values, which NHL
                    // 24's bloom turned into the flickering lights and the lines on the fog.
                    // Start from zero instead (no light), then take over the shared area.
                    auto& created = slot_images[exact];
                    runtime.ClearImage(&created, SubresourceRange{.base = {}, .extent = created.info.resources},
                                      vk::ClearValue{});
                } else {
                    RefreshImage(slot_images[exact]);
                }
                TrackImage(exact);
            }
            auto& target = slot_images[exact];
            auto& source = slot_images[newest];
            if (source.tick_accessed_last >= target.tick_accessed_last &&
                source.HasGpuValidData()) {
                runtime.CopyImage(&source, &target);
                InheritAliasSeq(target, source);
                target.flags &= ~ImageFlagBits::Dirty;
            }
            for (const auto& id : resized) {
                auto& stale = slot_images[id];
                if (stale.binding.is_bound || stale.binding.is_target) {
                    stale.binding.needs_rebind = 1u;
                }
                FreeImage(id);
            }
            image_ids.erase(std::remove_if(image_ids.begin(), image_ids.end(),
                                           [&](ImageId id) {
                                               return std::ranges::find(resized, id) !=
                                                      resized.end();
                                           }),
                            image_ids.end());
            if (std::ranges::find(image_ids, exact) == image_ids.end()) {
                image_ids.push_back(exact);
            }
        }
    }

    ImageId image_id{};
    bool perfect_match = false;

    ImageId subrect_source{};
    // Check for a perfect match first
    for (const auto& cache_id : image_ids) {
        auto& cache_image = slot_images[cache_id];
        if (cache_image.info.guest_address != info.guest_address) {
            continue;
        }
        if (desc.IsSubrectTexture(cache_image.info) && cache_image.HasGpuValidData()) {
            subrect_source = cache_id;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            continue;
        }
        if (cache_image.info.size != info.size) {
            continue;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            continue;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            continue;
        }
        image_id = cache_id;
        perfect_match = true;
    }

    if (!image_id) {
        image_id = subrect_source;
    }

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        for (const auto& cache_id : image_ids) {
            view_mip = -1;
            view_slice = -1;

            const auto& merged_info = image_id ? slot_images[image_id].info : info;
            auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                ResolveOverlap(merged_info, desc.type, cache_id, image_id);
            if (overlap_image_id) {
                image_id = overlap_image_id;
                view_mip = overlap_view_mip;
                view_slice = overlap_view_slice;
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            // The image was clearly picked up wrong.
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        static std::unordered_set<u64> reported_new;
        ForEachImageWithAddress(info.guest_address, [&](ImageId other_id, Image& other) {
            const auto& o = other.info;
            if (o.guest_address != info.guest_address || o.pixel_format != info.pixel_format ||
                o.size == info.size || !reported_new.insert(info.guest_address).second) {
                return;
            }
            const bool in_ids = std::ranges::find(image_ids, other_id) != image_ids.end();
            LOG_WARNING(Render_Vulkan,
                        "New size of a cached surface at {:#x}: {}x{} vs {}x{} in_ids={} type {}/{} "
                        "tile {}/{} depth {}/{} block {}/{} levels {}/{} layers {}/{} samples {}/{} "
                        "guest_size {:#x}/{:#x} found_gen {}",
                        info.guest_address, info.size.width, info.size.height, o.size.width,
                        o.size.height, in_ids, u32(info.type), u32(o.type), u32(info.tile_mode),
                        u32(o.tile_mode), bool(info.props.is_depth), bool(o.props.is_depth),
                        bool(info.props.is_block), bool(o.props.is_block),
                        info.resources.levels, o.resources.levels, info.resources.layers,
                        o.resources.layers, info.num_samples, o.num_samples, info.guest_size,
                        o.guest_size, image_ids.size());
        });
        image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        RegisterImage(image_id);
    }

    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // Anything resolved through an overlap or created just now goes through the full path again.
    if (perfect_match && image.info.guest_address == info.guest_address) {
        found = {image_set_generation, info.guest_address, info.guest_size, info.size,
                 info.pixel_format,    info.type,          exact_fmt,       image_id};
    }

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.HasGpuValidData()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        Image& image = slot_images[image_ids[0]];
        TouchImage(image);
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                TouchImage(image);
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    if (desc.type != BindingType::Storage) {
        SyncAliasedImages(image_id, desc.view_info);
    }
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        image.alias_write_seq = ++alias_seq;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    UpdateImage(image_id);
    return image.FindView(desc.view_info);
}

void TextureCache::RegisterMeta(VAddr address, MetaDataInfo info) {
    const auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        surface_metas.emplace(address, info);
        return;
    }

    auto& registered = it->second;
    if (registered.type != info.type || registered.owner_uid != info.owner_uid) {
        registered = info;
        return;
    }

    // Preserve the current clear state when the same render target is rebound.
    registered.owner_id = info.owner_id;
    registered.num_samples = info.num_samples;
}

void TextureCache::UnregisterMeta(VAddr address, u64 owner_uid) {
    const auto it = surface_metas.find(address);
    if (it != surface_metas.end() && it->second.owner_uid == owner_uid) {
        surface_metas.erase(address);
    }
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc,
                                          bool sync_aliases) {
    if (sync_aliases) {
        SyncAliasedImages(image_id, desc.view_info);
    }
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.alias_write_seq = ++alias_seq;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    const VAddr cmask_addr = desc.info.meta_info.cmask_addr;
    if (image.info.meta_info.cmask_addr != cmask_addr) {
        UnregisterMeta(image.info.meta_info.cmask_addr, image.image_uid);
        image.info.meta_info.cmask_addr = cmask_addr;
    }
    if (cmask_addr) {
        RegisterMeta(cmask_addr, MetaDataInfo{
                                     .type = MetaType::CMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    const VAddr fmask_addr = desc.info.meta_info.fmask_addr;
    if (image.info.meta_info.fmask_addr != fmask_addr) {
        UnregisterMeta(image.info.meta_info.fmask_addr, image.image_uid);
        image.info.meta_info.fmask_addr = fmask_addr;
    }
    if (fmask_addr) {
        RegisterMeta(fmask_addr, MetaDataInfo{
                                     .type = MetaType::FMask,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                 });
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::NoteDepthDraw(ImageId image_id, bool reversed) {
    constexpr size_t MaxTrackedTargets = 16;
    const auto it = std::ranges::find(depth_draws, image_id, &DepthDraws::image_id);
    if (it != depth_draws.end()) {
        ++it->draws;
        it->reversed_draws += reversed;
    } else if (depth_draws.size() < MaxTrackedTargets) {
        depth_draws.push_back({image_id, 1, reversed ? 1u : 0u});
    }
}

std::optional<TextureCache::SceneDepth> TextureCache::PeekSceneDepth() const {
    const auto it = std::ranges::max_element(depth_draws, {}, &DepthDraws::draws);
    if (it == depth_draws.end() || !slot_images.IsAllocated(it->image_id)) {
        return std::nullopt;
    }
    return SceneDepth{it->image_id, it->reversed_draws * 2 > it->draws};
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc,
                                         bool sync_aliases) {
    if (sync_aliases) {
        SyncAliasedImages(image_id, desc.view_info);
    }
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.alias_write_seq = ++alias_seq;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    const VAddr htile_addr = desc.info.meta_info.htile_addr;
    if (image.info.meta_info.htile_addr != htile_addr) {
        UnregisterMeta(image.info.meta_info.htile_addr, image.image_uid);
        image.info.meta_info.htile_addr = htile_addr;
    }
    if (htile_addr) {
        RegisterMeta(htile_addr, MetaDataInfo{
                                     .type = MetaType::HTile,
                                     .owner_id = image_id,
                                     .owner_uid = image.image_uid,
                                     .num_samples = image.info.num_samples,
                                     .clear_mask = image.info.meta_info.htile_clear_mask,
                                     .htile_stencil = image.info.props.has_stencil != 0,
                                 });
    }

    AssociateStencil(image_id, desc.info);

    return image.FindView(desc.view_info, false);
}

void TextureCache::AssociateStencil(ImageId depth_id, const ImageInfo& depth_info) {
    if (depth_info.stencil_size == 0 || depth_info.stencil_addr == 0 ||
        depth_info.stencil_addr == depth_info.guest_address) {
        return;
    }
    ImageId stencil_id{};
    ForEachImageInRegion(
        depth_info.stencil_addr, depth_info.stencil_size, [&](ImageId image_id, Image& image) {
            if (image.info.guest_address != depth_info.stencil_addr) {
                return;
            }
            if (image.info.pixel_format == vk::Format::eUndefined ||
                Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                stencil_id = image_id;
            }
        });
    if (!stencil_id) {
        ImageInfo info{};
        info.guest_address = depth_info.stencil_addr;
        info.guest_size = depth_info.stencil_size;
        info.size = depth_info.size;
        stencil_id = slot_images.Insert(instance, runtime, slot_image_views, info);
        RegisterImage(stencil_id);
    }
    Image& stencil_image = slot_images[stencil_id];
    TouchImage(stencil_image);
    stencil_image.AssociateDepth(depth_id, slot_images[depth_id].image_uid);
}

void TextureCache::RefreshImage(Image& image) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    if ((image.flags & ImageFlagBits::Dirty) == ImageFlagBits::MaybeCpuDirty) {
        // Only a Maybe-only interval can skip materialization. Definite CPU or GPU
        // writes still need the actual buffer source, even if CPU backing is unchanged.
        const u64 hash = HashImageMemory(image.info.guest_address, image.info.guest_size);
        if (image.cpu_hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
    }

    image.gpu_hash = 0;

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    for (u32 m = 0; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    scheduler.EndRendering();

    const bool was_fully_tracked =
        image.track_addr == image.info.guest_address &&
        image.track_addr_end == image.info.guest_address + image.info.guest_size;
    const auto [in_buffer, in_offset] =
        buffer_cache.ObtainBufferForImage(image.info.guest_address, image.info.guest_size);
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    // A copy reading past its source buffer faults the GPU (a driver crash or a lost device). A
    // stale descriptor or a failed detile can describe far more data than the buffer holds
    // (512x512 with hundreds of layers): skip the copies that do not fit. (From the
    // theorder1886-port.)
    const u32 block = image.info.props.is_block ? 4u : 1u;
    const u64 texel_bytes = std::max(image.info.num_bits / 8u, 1u);
    const auto past_buffer = [&](const vk::BufferImageCopy& copy) {
        const u64 row = Common::DivCeil(
            copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width, block);
        const u64 rows = Common::DivCeil(
            copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height, block);
        const u64 slices = u64(copy.imageSubresource.layerCount) * copy.imageExtent.depth;
        if (slices == 0) {
            return false;
        }
        const u64 end =
            copy.bufferOffset + ((slices - 1) * rows * row +
                                 (Common::DivCeil(copy.imageExtent.height, block) - 1) * row +
                                 Common::DivCeil(copy.imageExtent.width, block)) *
                                    texel_bytes;
        if (end <= buffer->SizeBytes()) {
            return false;
        }
        static std::atomic<u32> warned{0};
        if (warned.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_ERROR(Render,
                      "Skipping upload of {:#x} {}x{}x{} layers {} mip {}: reads {} bytes "
                      "of a {} byte buffer",
                      image.info.guest_address, image.info.size.width, image.info.size.height,
                      image.info.size.depth, copy.imageSubresource.layerCount,
                      copy.imageSubresource.mipLevel, end, buffer->SizeBytes());
        }
        return true;
    };
    image_copies.erase(std::remove_if(image_copies.begin(), image_copies.end(), past_buffer),
                       image_copies.end());
    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    runtime.UploadImage(&image, buffer, image_copies);
    if (was_fully_tracked) {
        // A guest write that faulted while the data above was being read has untracked the
        // image and set its dirty flag, which the upload then cleared. Nothing would fault
        // again and the image would keep half-written data (textures still being streamed
        // in), so keep it dirty. (From the SotC/inFAMOUS PC ports.)
        std::scoped_lock lk{image.mutex};
        if (True(image.flags & ImageFlagBits::Registered) &&
            (image.track_addr != image.info.guest_address ||
             image.track_addr_end != image.info.guest_address + image.info.guest_size)) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth, const bool samples_mipmaps) {
    // Compare and plain uses of one S# need separate samplers, and so do uses with and without
    // the forced anisotropy.
    const u64 hash =
        HashCombine(HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), is_depth), samples_mipmaps);
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second =
            slot_samplers.Insert(instance, sharp, border_color_base, is_depth, samples_mipmaps);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::RegisterImage(ImageId image_id, std::source_location caller) {
    ++image_set_generation;
    Image& image = slot_images[image_id];
    {
        // Diagnostic: two live images of one surface with different sizes is how NHL 24's
        // dynamic resolution produced stale lights, lines and the indirect dispatch hang.
        static std::unordered_set<u64> reported;
        const auto& new_info = image.info;
        ForEachImageWithAddress(new_info.guest_address, [&](ImageId other_id, Image& other) {
            const auto& o = other.info;
            if (other_id == image_id || o.guest_address != new_info.guest_address ||
                o.pixel_format != new_info.pixel_format || o.tile_mode != new_info.tile_mode ||
                o.size == new_info.size || !reported.insert(new_info.guest_address).second) {
                return;
            }
            LOG_WARNING(Render_Vulkan,
                        "Second size of one surface at {:#x}: new {}x{} (levels {}, layers {}, "
                        "samples {}) from {}:{}, existing {}x{} (levels {}, layers {}, samples {})",
                        new_info.guest_address, new_info.size.width, new_info.size.height,
                        new_info.resources.levels, new_info.resources.layers,
                        new_info.num_samples, caller.function_name(), caller.line(),
                        o.size.width, o.size.height, o.resources.levels, o.resources.layers,
                        o.num_samples);
        });
    }
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    image.memory_usage_counter = &total_used_memory;
    total_used_memory += Common::AlignUp(image.SizeBytes(), 1024);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    ++image_set_generation;
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        LOG_WARNING(Render_Vulkan, "Trying to unregister an already unregistered image at {:#x}",
                    image.info.guest_address);
        return;
    }
    image.flags &= ~ImageFlagBits::Registered;
    image.memory_usage_counter = nullptr;
    if (on_unregister) {
        on_unregister(image_id);
    }
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.SizeBytes(), 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered)) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        page_manager.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            page_manager.UpdatePageWatchers(image_begin, image.track_addr - image_begin,
                                            PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            page_manager.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                            PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
    MarkDirtyIfEdgesModified(image);
    image.head_hash = 0;
    image.tail_hash = 0;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        page_manager.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = page_manager.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    image.head_hash = HashBackingMemory(image_begin, size);
    page_manager.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = page_manager.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.tail_hash = HashBackingMemory(addr, size);
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    page_manager.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::MarkDirtyIfEdgesModified(Image& image) {
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.head_hash != 0) {
        const auto head_end = page_manager.GetNextPageAddr(image_begin);
        if (HashBackingMemory(image_begin, head_end - image_begin) != image.head_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
    if (image.tail_hash != 0) {
        const auto tail_begin = page_manager.GetPageAddr(image_end);
        if (HashBackingMemory(tail_begin, image_end - tail_begin) != image.tail_hash) {
            image.flags |= ImageFlagBits::CpuDirty;
        }
    }
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;
    boost::container::small_vector<ImageId, 8> download_queue;
    boost::container::small_vector<ImageId, 8> maybe_download;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        // An edge write means the guest reused the memory, so the image is freed without download.
        MarkDirtyIfEdgesModified(image);
        const bool download = image.HasGpuValidData();
        if (download && (!pressured || !image.CanBeDownloaded())) {
            return false;
        }
        --num_deletions;
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            UntrackImage(image_id);
            UnregisterImage(image_id);
            if (image.gpu_hash != 0) {
                buffer_cache.ReadMemory(image.info.guest_address, image.info.guest_size, false,
                                        true, true);
                maybe_download.push_back(image_id);
            } else {
                download_queue.push_back(image_id);
            }
        } else {
            FreeImage(image_id);
        }
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }

    if (!maybe_download.empty()) {
        // wait for memory reads to finish
        scheduler.Finish();
        scheduler.PopPendingOperations();

        for (const auto& image_id : maybe_download) {
            const auto& image = slot_images[image_id];
            const u64 hash = HashBackingMemory(image.info.guest_address, image.info.guest_size);
            if (image.gpu_hash == hash) {
                download_queue.push_back(image_id);
            } else {
                DeleteImage(image_id);
            }
        }
    }

    for (const auto& image_id : download_queue) {
        buffer_cache.ReadEdgeImagePages(slot_images[image_id]);
    }
    for (const auto& image_id : download_queue) {
        DownloadImageMemory(image_id, DownloadMemoryFlags::DiscardBufferCache);
    }

    if (!download_queue.empty()) {
        // We need to make downloads synchronous. It is possible that the contents
        // of the image are requested before they are downloaded in which case
        // outdated buffer cache contents are used instead.
        scheduler.Finish();
        scheduler.PopPendingOperations();
    }

    for (const auto& image_id : download_queue) {
        DeleteImage(image_id);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::RunGarbageCollector() {
    GarbageCollectImages();
    GarbageCollectSamplers();
    ++gc_tick;
}

void TextureCache::TouchImage(Image& image) {
    image_lru_cache.Touch(image, gc_tick);
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Remove any registered meta areas.
    const auto& meta_info = image.info.meta_info;
    if (meta_info.cmask_addr) {
        UnregisterMeta(meta_info.cmask_addr, image.image_uid);
    }
    if (meta_info.fmask_addr) {
        UnregisterMeta(meta_info.fmask_addr, image.image_uid);
    }
    if (meta_info.htile_addr) {
        UnregisterMeta(meta_info.htile_addr, image.image_uid);
    }

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore
