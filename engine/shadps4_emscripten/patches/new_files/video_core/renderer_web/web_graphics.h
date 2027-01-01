// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest draws on WebGPU: vk_rasterizer's Draw and vk_pipeline_cache's graphics half for the
// WebGPU renderer. A draw's vertex and pixel shaders go through the recompiler and the WGSL
// backend (vertex fetch inline, the vertex entry point linked to the pixel shader's inputs), its
// render targets come from Surfaces, and the fixed-function state (topology, culling, depth and
// stencil, blending, write masks) becomes a WebGPU render pipeline description. What WebGPU
// lacks is emulated: the guest's viewport transform runs in the vertex shader (WebGPU viewports
// must lie inside the target), rectangle lists are expanded there, and fans, quads, polygons and
// line loops are rewritten as lists of indices.
//
// Draws are recorded into the context's batch; nothing waits for the GPU unless a pixel shader
// writes guest memory.

#pragma once

#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include "common/types.h"
#include "video_core/renderer_web/web_context.h"

namespace AmdGpu {
union Regs;
struct Liverpool;
} // namespace AmdGpu

namespace Web {

struct DrawParams {
    bool indexed;
    u32 index_offset;   // first index (DRAW_INDEX_OFFSET)
    // Indirect draws, with their arguments already read from guest memory.
    std::optional<u32> count;
    std::optional<u32> instances;
    VAddr arguments = 0;
};

class GraphicsPipelines {
public:
    explicit GraphicsPipelines(Context& context);
    static bool CanSizeOnCard(AmdGpu::PrimitiveType type);
    ~GraphicsPipelines();

    // False if the draw was dropped (the reason is logged once per kind).
    bool Draw(AmdGpu::Liverpool& liverpool, const DrawParams& params);
    // The CB_COLOR_CONTROL modes that aren't draws: fast-clear elimination and MSAA resolve.
    void EliminateFastClear(AmdGpu::Liverpool& liverpool);
    void Resolve(AmdGpu::Liverpool& liverpool);

private:
    Context& ctx;
    struct Last {
        struct Color {
            u32 texture{}, info{}, mask{}, blend{};
            bool operator==(const Color&) const = default;
        };
        struct Depth {
            u32 texture{}, control{}, stencil{}, masks{}, flags{};
            std::array<u32, 3> bias{};
            bool operator==(const Depth&) const = default;
        };
        struct Primitive {
            const char *topology{}, *strip_index{};
            u32 clockwise{}, cull{}, unclipped{};
            bool operator==(const Primitive&) const = default;
        };
        struct Pass {
            u32 count{};
            std::array<std::array<u32, 2>, 8> colors{};
            std::array<u32, 5> depth{};
            bool operator==(const Pass&) const = default;
        };
        Last() {
            target.fill("null");
        }
        std::array<Color, 8> colors;
        std::array<std::string, 8> target;
        u32 count = ~0u;
        Depth depth_from;
        Primitive primitive_from;
        std::optional<Pass> pass_from;
        std::optional<std::array<u32, 4>> blend_from;
        std::string targets, depth = "null", primitive, pass, blend;
        u32 targets_number{}, depth_number{}, primitive_number{};
    } last;
    u32 Number(const std::string& text);
    std::unordered_map<std::string, u32> numbers;
    struct Key {
        const void *vertex, *pixel;
        u32 rect_list, targets, depth, primitive;
        bool operator==(const Key&) const = default;
    };
    struct HashKey {
        size_t operator()(const Key& key) const;
    };
    std::unordered_map<Key, u32, HashKey> pipelines;
};

} // namespace Web
