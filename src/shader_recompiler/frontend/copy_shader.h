// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <set>
#include <span>

#include "common/types.h"
#include "shader_recompiler/ir/attribute.h"

namespace Shader {

struct CopyShaderData {
    std::map<u32, std::pair<Shader::IR::Attribute, u32>> attr_map;
    std::set<u32> read_offsets;
    bool has_untracked_buffer_access{false};
    u32 num_attrs{0};
    u32 output_vertices{0};
    u32 num_comps{0};

    bool IsUnreadOffset(u32 offset, u32 hardware_vertices) const {
        return !has_untracked_buffer_access && !attr_map.empty() &&
               output_vertices != 0 && output_vertices == hardware_vertices &&
               !read_offsets.empty() && !read_offsets.contains(offset);
    }
};

CopyShaderData ParseCopyShader(std::span<const u32> code);

} // namespace Shader
