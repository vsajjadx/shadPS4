// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <optional>
#include "shader_recompiler/frontend/copy_shader.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

CopyShaderData ParseCopyShader(std::span<const u32> code) {
    constexpr u32 token_mov_vcchi = 0xBEEB03FF;
    ASSERT_MSG(!code.empty() && code[0] == token_mov_vcchi,
               "First instruction is not s_mov_b32 vcc_hi, #imm");
    Gcn::GcnCodeSlice code_slice{code.data(), code.data() + code.size()};
    Gcn::GcnDecodeContext decoder;

    std::array<std::optional<u32>, Gcn::VectorGPRMax - Gcn::VectorGPRMin + 1> offsets{};
    std::array<std::optional<u32>, 256> sources{};

    const auto read_scalar = [&](const Gcn::InstOperand& src) -> std::optional<u32> {
        switch (src.field) {
        case Gcn::OperandField::ConstZero:
            return 0;
        case Gcn::OperandField::SignedConstIntPos:
            return src.code - Gcn::OperandFieldRange::SignedConstIntPosMin + 1;
        case Gcn::OperandField::SignedConstIntNeg:
            return 0u - (src.code - Gcn::OperandFieldRange::SignedConstIntNegMin + 1);
        case Gcn::OperandField::LiteralConst:
            return src.code;
        case Gcn::OperandField::ScalarGPR:
        case Gcn::OperandField::M0:
            return sources[src.code];
        default:
            return std::nullopt;
        }
    };

    CopyShaderData data{};
    auto last_attr{IR::Attribute::Position0};
    while (!code_slice.atEnd()) {
        auto inst = decoder.decodeInstruction(code_slice);
        switch (inst.opcode) {
        case Gcn::Opcode::S_LSHL_B32: {
            const auto lhs = read_scalar(inst.src[0]);
            const auto rhs = read_scalar(inst.src[1]);
            auto& dst = sources[inst.dst[0].code];
            if (lhs && rhs) {
                dst = *lhs << (*rhs & 31u);
            } else {
                dst.reset();
            }
            break;
        }
        case Gcn::Opcode::S_MOVK_I32: {
            sources[inst.dst[0].code] = static_cast<u32>(inst.control.sopk.simm);
            break;
        }
        case Gcn::Opcode::S_MOV_B32: {
            sources[inst.dst[0].code] = read_scalar(inst.src[0]);
            break;
        }
        case Gcn::Opcode::S_ADDK_I32: {
            auto& dst = sources[inst.dst[0].code];
            if (dst) {
                *dst += static_cast<u32>(inst.control.sopk.simm);
            }
            break;
        }
        case Gcn::Opcode::S_BFM_B32: {
            const auto lhs = read_scalar(inst.src[0]);
            const auto rhs = read_scalar(inst.src[1]);
            auto& dst = sources[inst.dst[0].code];
            if (lhs && rhs) {
                dst = ((1u << (*lhs & 31u)) - 1u) << (*rhs & 31u);
            } else {
                dst.reset();
            }
            break;
        }
        case Gcn::Opcode::EXP: {
            const auto& exp = inst.control.exp;
            const IR::Attribute semantic = static_cast<IR::Attribute>(exp.target);
            for (int i = 0; i < inst.src_count; ++i) {
                if ((exp.en & (1 << i)) == 0) {
                    continue;
                }
                const auto ofs = offsets[inst.src[i].code];
                if (ofs) {
                    data.attr_map[*ofs] = {semantic, i};
                    if (semantic > last_attr) {
                        last_attr = semantic;
                    }
                }
            }
            break;
        }
        case Gcn::Opcode::BUFFER_LOAD_DWORD: {
            const auto soffset = read_scalar(inst.src[3]);
            ASSERT_MSG(soffset.has_value(), "Unknown scalar offset in geometry copy shader");
            const u32 offset = inst.control.mubuf.offset + *soffset;
            offsets[inst.src[1].code] = offset;
            data.read_offsets.insert(offset);
            data.num_comps++;
            break;
        }
        default:
            if (inst.encoding == Gcn::InstEncoding::MUBUF ||
                inst.encoding == Gcn::InstEncoding::MTBUF) {
                data.has_untracked_buffer_access = true;
            }
            break;
        }
    }

    if (!IsPosition(last_attr)) {
        data.num_attrs = static_cast<u32>(last_attr) - static_cast<u32>(IR::Attribute::Param0) + 1;
    }
    if (data.attr_map.size() > 1) {
        const auto it = data.attr_map.begin();
        const u32 comp_stride = std::next(it)->first - it->first;
        data.output_vertices = comp_stride / 64;
    }

    return data;
}

} // namespace Shader
