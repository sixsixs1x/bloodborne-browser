// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A shader stage's resources, bound for one dispatch or draw: what vk_rasterizer's
// BindBuffers/BindTextures do, producing webgpu.js bind group entries. Guest buffers are copied
// into the batch's upload area (once per batch for the same range), textures come from Surfaces,
// samplers are described for the page to create.

#pragma once

#include <map>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>
#include "common/types.h"
#include "shader_recompiler/backend/wgsl/emit_wgsl.h"
#include "shader_recompiler/info.h"
#include "core/cinnabar/guest_buffers.h"
#include "video_core/renderer_web/web_gpu.h"
#include "video_core/renderer_web/web_surfaces.h"

namespace Web {

// Guest memory a dispatch or draw writes, copied back after the batch runs.
struct Writeback {
    u64 offset; // in the batch's upload area
    u64 size;
    VAddr address;
};

struct WriteLog {
    u64 offset; // in the batch's upload area
    u64 entries;
    VAddr address;
    u64 size;
};

class Entries {
public:
    enum class Kind : u32 { Starts, Uploaded, Kept, Range, Image, Sampler, Comparison };
    struct Range {
        u64 kept, to, offset, size;
    };
    void Add(u32 binding, Kind kind, const auto& value) {
        static_assert(std::has_unique_object_representations_v<std::decay_t<decltype(value)>>);
        const std::array<u32, 2> head{binding, static_cast<u32>(kind)};
        bytes.append(reinterpret_cast<const char*>(head.data()), sizeof(head));
        bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
    }
    const std::string& Bytes() const {
        return bytes;
    }

    std::string Text() const;
    void Clear() {
        bytes.clear();
    }

private:
    std::string bytes;
};

struct StageBindings {
    Entries entries;
    s64 starts = -1;
    bool once{};
    std::vector<Writeback> writebacks;
    bool keep_results{};
    std::vector<std::pair<VAddr, u64>> results;
    u64 log_entries{};
    std::vector<WriteLog> logs;
    void Reset() {
        entries.Clear();
        starts = -1;
        once = keep_results = false;
        writebacks.clear();
        results.clear();
        log_entries = 0;
        logs.clear();
    }
};

// Upload-area copies of guest buffers, shared by every binding of the same range in a batch.
class Uploads {
public:
    // Where [address, address + size) is in the batch's upload area; nullopt if it isn't guest
    // memory.
    std::optional<u64> Guest(Gpu::Batch& batch, VAddr address, u64 size);
    std::optional<u64> Shared(Gpu::Batch& batch, VAddr address, u64 size);
    u64 Host(Gpu::Batch& batch, const void* data, u64 size);
    // Guest memory changed (DMA, a dispatch's results): later bindings copy it again.
    void Forget(VAddr address, u64 size);
    void NewWork() {
        ranges.clear();
    }
    // A new batch: nothing is uploaded yet.
    void Reset() {
        ranges.clear();
        pieces.clear();
    }

private:
    std::map<std::pair<VAddr, u64>, u64> ranges;
    struct Piece {
        VAddr end;
        u64 offset;
        u32 made;
    };
    std::map<VAddr, Piece> pieces;
    u64 longest = 0;
};

Gpu::Json LayoutOf(const Shader::Backend::WGSL::Output& out);

// Binds every resource `out` declares, read from `info`. False if one can't be bound (logged).
// `clip_planes` (vertex shaders: the user clip planes, 6 x vec4) backs the ClipPlanes buffer.
bool BindStage(Gpu::Batch& batch, Uploads& uploads, GuestBuffers& buffers, Surfaces& surfaces, const Shader::Info& info,
               const Shader::Backend::WGSL::Output& out, std::span<u32> gds,
               StageBindings& bindings, std::span<const float> clip_planes = {});

} // namespace Web
