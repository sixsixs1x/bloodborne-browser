// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// WebGPU draw path, end to end: hand-assembled GCN vertex and pixel shaders, with the Liverpool
// registers set the way a game's command buffer leaves them, drawn through Vulkan::Rasterizer
// (the class Liverpool calls) into a linear RGBA8 render target in guest memory. The target is
// read back the way the presenter reads a display buffer, and checked pixel by pixel.
//
// The vertex shader fetches its attributes through a fetch shader called with s_swappc, as
// compiled PS4 vertex shaders do, so the inline fetch translation, the SRT walk to the vertex
// buffer table and the WGSL vertex linking are all on the path.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>
#include <emscripten.h>
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_web/web_rasterizer.h"
#include "video_core/renderer_web/web_shaders.h"
#include "common/alignment.h"
#include "core/cinnabar/pages.h"
#include "video_core/texture_cache/tile.h"
#include "gcn_test.h"

using namespace GcnTest;
extern "C" double* cinnabar_waits();

namespace {

constexpr u32 W = 64;
constexpr u32 H = 64;

u32 Exp(u32 target, bool done, bool vm) {
    return 0xF8000000u | (vm ? 1u << 12 : 0) | (done ? 1u << 11 : 0) | (target << 4) | 0xFu;
}
constexpr u32 ExpSrc(u32 v) { // v, v+1, v+2, v+3
    return v | (v + 1) << 8 | (v + 2) << 16 | (v + 3) << 24;
}
constexpr u32 Interp(u32 op, u32 vdst, u32 attr, u32 chan, u32 vsrc) {
    return 0xC8000000u | vdst << 18 | op << 16 | attr << 10 | chan << 8 | vsrc;
}
constexpr u32 ExpPos0 = 12;
constexpr u32 ExpParam0 = 32;
constexpr u32 ExpMrt0 = 0;

// Fetch shader: two attributes (V#s 0 and 1 of the table at s[2:3]) into v[4:7] and v[8:11].
const u32* FetchShader() {
    static const u32* code = [] {
        auto* f = static_cast<u32*>(std::aligned_alloc(256, 256));
        const u32 body[] = {
            0xC0840300, // s_load_dwordx4 s[8:11], s[2:3], 0x0
            0xC0860304, // s_load_dwordx4 s[12:15], s[2:3], 0x4
            SWaitLgkm,
            0xE00C2000, 0x80020400, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
            0xE00C2000, 0x80030800, // buffer_load_format_xyzw v[8:11], v0, s[12:15], 0 idxen
            SWaitVm,
            0xBE802000, // s_setpc_b64 s[0:1]
        };
        std::memcpy(f, body, sizeof(body));
        return f;
    }();
    return code;
}

// Vertex shader: calls the fetch shader, exports v[4:7] as the position and v[8:11] as param0.
const u32* VertexShader() {
    static const u32* code = Assemble(
        {
            0xBE802100, // s_swappc_b64 s[0:1], s[0:1]
            Exp(ExpParam0, false, false), ExpSrc(8),
            Exp(ExpPos0, true, false), ExpSrc(4),
            SEndpgm,
        },
        0x7e57000000000010ULL);
    return code;
}

// Pixel shader: param0, interpolated, is the color.
const u32* ColorPixelShader() {
    static const u32* code = Assemble(
        {
            Interp(0, 2, 0, 0, 0), Interp(1, 2, 0, 0, 1), // v2 = param0.x
            Interp(0, 3, 0, 1, 0), Interp(1, 3, 0, 1, 1), // v3 = param0.y
            Interp(0, 4, 0, 2, 0), Interp(1, 4, 0, 2, 1), // v4 = param0.z
            Interp(0, 5, 0, 3, 0), Interp(1, 5, 0, 3, 1), // v5 = param0.w
            Exp(ExpMrt0, true, true), ExpSrc(2),
            SEndpgm,
        },
        0x7e57000000000011ULL);
    return code;
}

// Pixel shader: samples the T# in s[0:7] with the S# in s[8:11] at param0.xy.
const u32* TexturePixelShader() {
    static const u32* code = Assemble(
        {
            Interp(0, 2, 0, 0, 0), Interp(1, 2, 0, 0, 1), // v2 = u
            Interp(0, 3, 0, 1, 0), Interp(1, 3, 0, 1, 1), // v3 = v
            0xF0800F00, 0x00400402, // image_sample v[4:7], v[2:3], s[0:7], s[8:11] dmask:0xf
            SWaitVm,
            Exp(ExpMrt0, true, true), ExpSrc(4),
            SEndpgm,
        },
        0x7e57000000000012ULL);
    return code;
}

struct Vertex {
    float pos[4];
    float attr[4];
};

// Guest memory a draw reads, kept alive for the test's duration.
struct Scene {
    std::vector<Vertex> vertices;
    alignas(16) u32 table[8]; // the vertex buffer V#s
};

u8* NewTarget() {
    auto* rt = static_cast<u8*>(std::aligned_alloc(256, W * H * 4)); // a multiple of 256
    std::memset(rt, 0, W * H * 4);
    return rt;
}

// The registers every test starts from: one linear RGBA8 target, a D3D-style viewport over it,
// no depth, no blending, triangle lists.
void BaseState(AmdGpu::Liverpool& lp, u8* target) {
    auto& r = lp.regs;
    r = {};
    auto& cb = r.color_buffers[0];
    cb.base_address = static_cast<u32>(reinterpret_cast<u64>(target) >> 8);
    cb.pitch.tile_max = W / 8 - 1;
    cb.slice.tile_max = W * H / 64 - 1;
    cb.info.format = static_cast<u32>(AmdGpu::DataFormat::Format8_8_8_8);
    cb.info.number_type = static_cast<u32>(AmdGpu::NumberFormat::Unorm);
    cb.attrib.tile_mode_index = AmdGpu::TileMode::DisplayLinearAligned;
    r.color_target_mask.raw = 0xF;
    r.color_shader_mask.raw = 0xF;
    r.color_control.mode = AmdGpu::ColorControl::OperationMode::Normal;
    r.color_export_format.raw = static_cast<u32>(AmdGpu::ShaderExportFormat::ABGR_32);

    r.viewport_control.xscale_enable = 1;
    r.viewport_control.xoffset_enable = 1;
    r.viewport_control.yscale_enable = 1;
    r.viewport_control.yoffset_enable = 1;
    r.viewport_control.zscale_enable = 1;
    r.viewport_control.zoffset_enable = 1;
    r.viewports[0] = {W / 2.0f, W / 2.0f, -(H / 2.0f), H / 2.0f, 1.0f, 0.0f};
    r.clipper_control.clip_space = AmdGpu::ClipSpace::ZeroToW;
    for (auto* s : {&r.window_scissor, &r.generic_scissor}) {
        s->top_left_x = 0;
        s->top_left_y = 0;
        s->bottom_right_x = W;
        s->bottom_right_y = H;
        s->window_offset_disable = 1;
    }
    r.screen_scissor.top_left_x = 0;
    r.screen_scissor.top_left_y = 0;
    r.screen_scissor.bottom_right_x = W;
    r.screen_scissor.bottom_right_y = H;
    r.primitive_type = AmdGpu::PrimitiveType::TriangleList;
    r.num_instances.num_instances = 1;
    r.stage_enable.raw = AmdGpu::ShaderStageEnable::VgtStages::Vs;
    r.max_index_size = 0xFFFFFFFF;
}

void SetShaders(AmdGpu::Liverpool& lp, Scene& scene, const u32* ps, u32 ps_user_regs) {
    auto& r = lp.regs;
    const auto& v = scene.vertices;
    const auto pos = BufferSharp(v.data()->pos, static_cast<u32>(v.size()), sizeof(Vertex), 14);
    const auto attr = BufferSharp(v.data()->attr, static_cast<u32>(v.size()), sizeof(Vertex), 14);
    std::memcpy(scene.table, pos.data(), 16);
    std::memcpy(scene.table + 4, attr.data(), 16);
    Core::Pages::Mark(reinterpret_cast<u64>(v.data()), v.size() * sizeof(Vertex));
    Core::Pages::Mark(reinterpret_cast<u64>(scene.table), sizeof(scene.table));
    r.vs_program.address = reinterpret_cast<u64>(VertexShader()) >> 8;
    r.vs_program.settings.num_vgprs = 2; // 12 VGPRs
    r.vs_program.settings.num_user_regs = 4;
    const u64 fetch = reinterpret_cast<u64>(FetchShader());
    const u64 table = reinterpret_cast<u64>(scene.table);
    r.vs_program.user_data[0] = static_cast<u32>(fetch);
    r.vs_program.user_data[1] = static_cast<u32>(fetch >> 32);
    r.vs_program.user_data[2] = static_cast<u32>(table);
    r.vs_program.user_data[3] = static_cast<u32>(table >> 32);
    r.vs_output_config.export_count_min_one = 0;
    r.ps_program.address = reinterpret_cast<u64>(ps) >> 8;
    r.ps_program.settings.num_vgprs = 1; // 8 VGPRs
    r.ps_program.settings.num_user_regs = ps_user_regs;
    r.ps_input_ena.persp_center_ena = 1;
    r.ps_input_addr.persp_center_ena = 1;
    r.num_interp = 1;
    r.ps_inputs[0].input_offset = 0;
}

std::vector<u8> ReadBack(Vulkan::Rasterizer& rast, u8* target) {
    rast.OnSubmit();
    std::vector<u8> pixels;
    if (!rast.ReadScanout(reinterpret_cast<VAddr>(target), W, H, 4, pixels)) {
        pixels.clear();
    }
    return pixels;
}

bool Near(const u8* px, std::array<int, 4> want, int tolerance = 1) {
    for (int c = 0; c < 4; c++) {
        if (std::abs(int(px[c]) - want[c]) > tolerance) {
            return false;
        }
    }
    return true;
}

// Counts pixels where `expected(x, y)` doesn't match, printing the first few.
template <typename F>
u32 CountWrong(const std::vector<u8>& pixels, F&& expected, int tolerance = 1) {
    if (pixels.size() != W * H * 4) {
        std::printf("  no pixels read back\n");
        return W * H;
    }
    u32 wrong = 0;
    for (u32 y = 0; y < H; y++) {
        for (u32 x = 0; x < W; x++) {
            const u8* px = &pixels[(y * W + x) * 4];
            const auto want = expected(x, y);
            if (!Near(px, want, tolerance) && wrong++ < 4) {
                std::printf("  (%u,%u) = %d %d %d %d, expected %d %d %d %d\n", x, y, px[0], px[1],
                            px[2], px[3], want[0], want[1], want[2], want[3]);
            }
        }
    }
    return wrong;
}

// A triangle over the whole target, one color: the vertex fetch, the viewport transform and the
// export path.
void TestFlatTriangle(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* target = NewTarget();
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {0.25f, 0.5f, 0.75f, 1}},
                      {{3, -1, 0, 1}, {0.25f, 0.5f, 0.75f, 1}},
                      {{-1, 3, 0, 1}, {0.25f, 0.5f, 0.75f, 1}}};
    BaseState(lp, target);
    SetShaders(lp, scene, ColorPixelShader(), 0);
    lp.regs.num_indices = 3;
    rast.Draw(false);
    const auto pixels = ReadBack(rast, target);
    Check("draw: flat triangle reaches every pixel with its color",
          CountWrong(pixels, [](u32, u32) { return std::array{64, 128, 191, 255}; }) == 0);
}

// A quad list (WebGPU has none: rewritten as triangles), with red going 0 -> 1 left to right,
// first auto-indexed, then through a 16-bit index buffer.
void TestQuadGradient(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {0, 0, 0, 1}},
                      {{1, -1, 0, 1}, {1, 0, 0, 1}},
                      {{1, 1, 0, 1}, {1, 0, 0, 1}},
                      {{-1, 1, 0, 1}, {0, 0, 0, 1}}};
    const auto expected = [](u32 x, u32) {
        return std::array{int(std::lround((x + 0.5) / W * 255.0)), 0, 0, 255};
    };
    for (const bool indexed : {false, true}) {
        u8* target = NewTarget();
        BaseState(lp, target);
        SetShaders(lp, scene, ColorPixelShader(), 0);
        lp.regs.primitive_type = AmdGpu::PrimitiveType::QuadList;
        lp.regs.num_indices = 4;
        static const u16 indices[4] = {0, 1, 2, 3};
        if (indexed) {
            const u64 address = reinterpret_cast<u64>(indices);
            lp.regs.index_base_address.base_addr_lo = static_cast<u32>(address);
            lp.regs.index_base_address.base_addr_hi = static_cast<u32>(address >> 32);
            lp.regs.index_buffer_type.index_type = AmdGpu::IndexType::Index16;
        }
        rast.Draw(indexed);
        const auto pixels = ReadBack(rast, target);
        Check(indexed ? "draw: indexed quad list, interpolated across the target"
                      : "draw: quad list, interpolated across the target",
              CountWrong(pixels, expected, 2) == 0);
    }
}

// A rectangle list in window coordinates (clipping and the viewport transform off, as games
// draw fullscreen passes), over a target fast-cleared through its CMASK: the 4th corner comes
// from the vertex shader, and the rest of the target has the clear color.
void TestRectOverFastClear(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* target = NewTarget();
    static Scene scene;
    scene.vertices = {{{16, 16, 0, 1}, {1, 0, 0, 1}},
                      {{48, 16, 0, 1}, {1, 0, 0, 1}},
                      {{16, 48, 0, 1}, {1, 0, 0, 1}}};
    BaseState(lp, target);
    SetShaders(lp, scene, ColorPixelShader(), 0);
    auto& r = lp.regs;
    r.primitive_type = AmdGpu::PrimitiveType::RectList;
    r.viewport_control = {};
    r.num_indices = 3;
    alignas(256) static u32 cmask[64]{}; // CB_COLOR0_CMASK holds address >> 8
    auto& cb = r.color_buffers[0];
    cb.info.fast_clear = 1;
    cb.cmask_base_address = static_cast<u32>(reinterpret_cast<u64>(cmask) >> 8);
    cb.clear_word0 = 0xFF204000; // r=0x00 g=0x40 b=0x20 a=0xFF
    // The game clears the CMASK (a DMA fill) before drawing into the target.
    rast.FillBuffer(reinterpret_cast<VAddr>(cmask), sizeof(cmask), 0, false);
    rast.Draw(false);
    const auto pixels = ReadBack(rast, target);
    Check("draw: rectangle list in window space over a fast-cleared target",
          CountWrong(pixels, [](u32 x, u32 y) {
              const bool inside = x >= 16 && x < 48 && y >= 16 && y < 48;
              return inside ? std::array{255, 0, 0, 255} : std::array{0, 0x40, 0x20, 255};
          }) == 0);
}

// Alpha blending onto what the target already holds.
void TestBlend(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* target = NewTarget();
    for (u32 i = 0; i < W * H; i++) {
        target[i * 4 + 2] = 255; // blue, written by the CPU before the GPU draws
        target[i * 4 + 3] = 255;
    }
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {1, 0, 0, 0.5f}},
                      {{3, -1, 0, 1}, {1, 0, 0, 0.5f}},
                      {{-1, 3, 0, 1}, {1, 0, 0, 0.5f}}};
    BaseState(lp, target);
    SetShaders(lp, scene, ColorPixelShader(), 0);
    using F = AmdGpu::BlendControl::BlendFactor;
    auto& bc = lp.regs.blend_control[0];
    bc.enable = 1;
    bc.color_src_factor = F::SrcAlpha;
    bc.color_dst_factor = F::OneMinusSrcAlpha;
    bc.color_func = AmdGpu::BlendControl::BlendFunc::Add;
    lp.regs.num_indices = 3;
    rast.Draw(false);
    const auto pixels = ReadBack(rast, target);
    Check("draw: alpha blending over the target's previous contents",
          CountWrong(pixels, [](u32, u32) { return std::array{128, 0, 128, 191}; }) == 0);
}

// A pixel shader sampling a 2x2 texture from guest memory (T#/S# in user data), point
// filtered, over a quad: each quadrant of the target gets one texel.
void TestTexture(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* target = NewTarget();
    // The guest layout of a linear 2x2 RGBA8 texture: rows padded the way GCN pads them.
    const auto [pitch, rows, size] = VideoCore::ImageSizeLinearAligned(2, 2, 32, 1);
    auto* texels = static_cast<u32*>(std::aligned_alloc(256, std::max<size_t>(size, 256)));
    std::memset(texels, 0, size);
    texels[0] = 0xFF0000FF;         // (0,0) red
    texels[1] = 0xFF00FF00;         // (1,0) green
    texels[pitch] = 0xFFFF0000;     // (0,1) blue
    texels[pitch + 1] = 0xFFFFFFFF; // (1,1) white
    Core::Pages::Mark(reinterpret_cast<u64>(texels), size);
    AmdGpu::Image t{};
    t.base_address = reinterpret_cast<u64>(texels) >> 8;
    t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
    t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
    t.width = 1;
    t.height = 1;
    t.pitch = 1;
    t.dst_sel_x = 4;
    t.dst_sel_y = 5;
    t.dst_sel_z = 6;
    t.dst_sel_w = 7;
    t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
    t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
    AmdGpu::Sampler s{};
    s.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.clamp_z.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.max_lod.Assign(0xFFF);

    static Scene scene;
    // uv (0,0) at the target's top left: clip y = +1 is window row 0 with this viewport.
    scene.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}},
                      {{1, -1, 0, 1}, {1, 1, 0, 1}},
                      {{1, 1, 0, 1}, {1, 0, 0, 1}},
                      {{-1, 1, 0, 1}, {0, 0, 0, 1}}};
    BaseState(lp, target);
    SetShaders(lp, scene, TexturePixelShader(), 12);
    std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
    std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
    lp.regs.primitive_type = AmdGpu::PrimitiveType::QuadList;
    lp.regs.num_indices = 4;
    rast.Draw(false);
    const auto pixels = ReadBack(rast, target);
    Check("draw: texture sampled from guest memory", CountWrong(pixels, [](u32 x, u32 y) {
              const bool right = x >= W / 2;
              const bool bottom = y >= H / 2;
              if (!bottom) {
                  return right ? std::array{0, 255, 0, 255} : std::array{255, 0, 0, 255};
              }
              return right ? std::array{255, 255, 255, 255} : std::array{0, 0, 255, 255};
          }) == 0);
}

void TestLargeTexture(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast, bool blocks) {
    u8* target = NewTarget();
    const u32 side = blocks ? 4096 : 2048, elements = blocks ? side / 4 : side, bytes = blocks ? 16 : 4;
    const size_t size = size_t{elements} * elements * bytes;
    auto* const texels = static_cast<u8*>(std::aligned_alloc(256, size));
    for (u32 y = 0; y < elements; y++) {
        for (u32 x = 0; x < elements; x++) {
            u8* const at = texels + (size_t{y} * elements + x) * bytes;
            if (blocks) {
                const u16 color = (x / 32) << 11 | (y / 16) << 5;
                const u16 parts[8]{0xFFFF, 0, 0, 0, color, color, 0, 0};
                std::memcpy(at, parts, 16);
            } else {
                const u8 parts[4]{static_cast<u8>(x / 8), static_cast<u8>(y / 8), static_cast<u8>(y), 255};
                std::memcpy(at, parts, 4);
            }
        }
    }
    Core::Pages::Mark(reinterpret_cast<u64>(texels), size);
    AmdGpu::Image t{};
    t.base_address = reinterpret_cast<u64>(texels) >> 8;
    t.data_format = static_cast<u64>(blocks ? AmdGpu::DataFormat::FormatBc3 : AmdGpu::DataFormat::Format8_8_8_8);
    t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
    t.width = t.height = t.pitch = side - 1;
    t.dst_sel_x = 4;
    t.dst_sel_y = 5;
    t.dst_sel_z = 6;
    t.dst_sel_w = 7;
    t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
    t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
    AmdGpu::Sampler s{};
    s.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.clamp_z.Assign(AmdGpu::ClampMode::ClampLastTexel);
    s.max_lod.Assign(0xFFF);
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}},
                      {{1, -1, 0, 1}, {1, 1, 0, 1}},
                      {{1, 1, 0, 1}, {1, 0, 0, 1}},
                      {{-1, 1, 0, 1}, {0, 0, 0, 1}}};
    BaseState(lp, target);
    SetShaders(lp, scene, TexturePixelShader(), 12);
    std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
    std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
    lp.regs.primitive_type = AmdGpu::PrimitiveType::QuadList;
    lp.regs.num_indices = 4;
    std::vector<void*> taken;
    taken.reserve(1000);
    while (void* block = std::malloc(3_MB)) {
        taken.push_back(block);
    }
    for (size_t i = 0; i < taken.size(); i++) {
        if (i % 4 != 0) {
            std::free(std::exchange(taken[i], nullptr));
        }
    }
    void* volatile large = std::malloc(size);
    std::free(large);
    rast.Draw(false);
    const auto pixels = ReadBack(rast, target);
    for (void* block : taken) {
        std::free(block);
    }
    const u32 wrong = CountWrong(pixels, [&](u32 x, u32 y) {
        const u32 u = (x * 2 + 1) * side / W / 2, v = (y * 2 + 1) * side / H / 2;
        return blocks ? std::array{static_cast<int>(std::lround(u / 4 / 32 * 255 / 31.0)), static_cast<int>(std::lround(v / 4 / 16 * 255 / 63.0)), 0, 255}
                      : std::array{static_cast<int>(u / 8), static_cast<int>(v / 8), static_cast<int>(v & 255), 255};
    });
    std::printf("%zu blocks of 3 MB, three of four given back; 16 MB in one piece: %s; %u pixels wrong\n", taken.size(), large ? "yes" : "no", wrong);
    Check(blocks ? "draw: a compressed image of 16 MB with the heap in pieces" : "draw: an image of 16 MB with the heap in pieces", wrong == 0 && large == nullptr);
}

void TestSameShadersOtherwise(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    const auto [pitch, rows, size] = VideoCore::ImageSizeLinearAligned(2, 2, 32, 1);
    auto* texels = static_cast<u32*>(std::aligned_alloc(256, std::max<size_t>(size, 256)));
    std::memset(texels, 0, size);
    const u32 colors[] = {0xFF0000FF, 0xFF00FF00, 0xFF804000, 0xFFFFFFFF};
    texels[0] = colors[0];
    texels[1] = colors[1];
    texels[pitch] = colors[2];
    texels[pitch + 1] = colors[3];
    Core::Pages::Mark(reinterpret_cast<u64>(texels), size);
    static const u32* const other_fetch = [] {
        auto* f = static_cast<u32*>(std::aligned_alloc(256, 256));
        std::memcpy(f, FetchShader(), 256);
        f[4] = 0x80030400;
        f[6] = 0x80020800;
        return f;
    }();
    static Scene scenes[16];
    bool right = true;
    for (u32 i = 0; i < 16; i++) {
        const bool bgr = i & 1, turned = i & 2, other = i & 4;
        u8* target = NewTarget();
        Scene& scene = scenes[i];
        scene.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{1, -1, 0, 1}, {1, 1, 0, 1}}, {{1, 1, 0, 1}, {1, 0, 0, 1}}, {{-1, 1, 0, 1}, {0, 0, 0, 1}}};
        BaseState(lp, target);
        SetShaders(lp, scene, TexturePixelShader(), 12);
        if (turned) {
            u32& word = scene.table[4 + 3];
            word = (word & ~0x3Fu) | 5 | 4 << 3;
        }
        if (other) {
            std::swap_ranges(scene.table, scene.table + 4, scene.table + 4);
            const u64 fetch = reinterpret_cast<u64>(other_fetch);
            lp.regs.vs_program.user_data[0] = static_cast<u32>(fetch);
            lp.regs.vs_program.user_data[1] = static_cast<u32>(fetch >> 32);
        }
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(texels) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.width = t.height = t.pitch = 1;
        t.dst_sel_x = bgr ? 6 : 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = bgr ? 4 : 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        AmdGpu::Sampler s{};
        s.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
        s.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.primitive_type = AmdGpu::PrimitiveType::QuadList;
        lp.regs.num_indices = 4;
        rast.Draw(false);
        right &= CountWrong(ReadBack(rast, target), [&](u32 x, u32 y) {
                     const u32 across = x >= W / 2, down = y >= H / 2, c = colors[turned ? across * 2 + down : down * 2 + across];
                     const int r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255;
                     return bgr ? std::array{b, g, r, 255} : std::array{r, g, b, 255};
                 }) == 0;
    }
    Check("draw: the same shaders, given other layouts and going back to them", right);
}

void TestOrders(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    const auto [pitch, rows, size] = VideoCore::ImageSizeLinearAligned(1, 1, 32, 1);
    auto* texel = static_cast<u32*>(std::aligned_alloc(256, std::max<size_t>(size, 256)));
    std::memset(texel, 0, std::max<size_t>(size, 256));
    texel[0] = 0xC0A06020;
    Core::Pages::Mark(reinterpret_cast<u64>(texel), size);
    const std::array channels{0, 255, 0, 0, 0x20, 0x60, 0xA0, 0xC0};
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {0, 0, 0, 1}}, {{3, -1, 0, 1}, {0, 0, 0, 1}}, {{-1, 3, 0, 1}, {0, 0, 0, 1}}};
    const auto built = [] { return MAIN_THREAD_EM_ASM_INT({ return Module["shadps4Gpu"].shaders.size + Module["shadps4Gpu"].pipelines.size; }); };
    int first = 0;
    bool right = true;
    for (const std::array<u8, 4> order : {std::array<u8, 4>{4, 5, 6, 7}, {6, 5, 4, 7}, {4, 5, 6, 1}, {4, 0, 0, 1}, {0, 0, 0, 4}, {7, 6, 5, 4}, {1, 7, 7, 5}, {4, 4, 4, 1}}) {
        u8* const target = NewTarget();
        BaseState(lp, target);
        SetShaders(lp, scene, TexturePixelShader(), 12);
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(texel) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.dst_sel_x = order[0];
        t.dst_sel_y = order[1];
        t.dst_sel_z = order[2];
        t.dst_sel_w = order[3];
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        AmdGpu::Sampler s{};
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.num_indices = 3;
        rast.Draw(false);
        const std::array want{channels[order[0]], channels[order[1]], channels[order[2]], channels[order[3]]};
        const auto pixels = ReadBack(rast, target);
        right &= CountWrong(pixels, [&](u32, u32) { return want; }) == 0;
        if (first == 0) {
            first = built();
        }
    }
    Check("draw: the channels of an image in any order", right);
    Check("draw: no other shader for another order", built() == first);
}

void TestManyInOnePass(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    constexpr size_t Bytes = 64 * 1024;
    auto* depth = static_cast<u8*>(std::aligned_alloc(64 * 1024, 2 * Bytes));
    std::memset(depth, 0, 2 * Bytes);
    Core::Pages::Mark(reinterpret_cast<u64>(depth), 2 * Bytes);
    u8* const target = NewTarget();
    const auto color = [](u32 i, u32 set) { return std::array{int(i * 37 + set * 90 + 20) & 255, int(i * 91 + set * 50 + 60) & 255, int(i * 13 + set * 120) & 255, 255}; };
    const auto constant = [](u32 i) { return std::array{(i + 1) / 32.0f, 1.0f - i / 32.0f, 0.5f, 1.0f}; };

    static Scene scenes[2][16], over;
    alignas(16) static u16 indices16[2][16][4];
    alignas(16) static u32 indices32[2][16][4];
    const auto [pitch, rows, size] = VideoCore::ImageSizeLinearAligned(2, 2, 32, 1);
    static u32* images[2][16];
    const float at[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
    for (u32 set = 0; set < 2; set++) {
        for (u32 i = 0; i < 16; i++) {
            const auto c = color(i, set);
            for (u32 v = 0; v < 6; v++) {
                Vertex vertex{{at[v % 3][0], at[v % 3][1], 0, 1}, {0.5f, 0.5f, 0.5f, 1}};
                if (v >= 3) {
                    vertex = {{at[v % 3][0], at[v % 3][1], 0, 1}, {c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, 1}};
                }
                scenes[set][i].vertices.push_back(vertex);
            }
            for (u32 k = 0; k < 3; k++) {
                indices16[set][i][k] = static_cast<u16>(3 + k);
                indices32[set][i][k] = 3 + k;
            }
            auto* texels = images[set][i] = static_cast<u32*>(std::aligned_alloc(256, std::max<size_t>(size, 256)));
            std::memset(texels, 0, size);
            texels[0] = texels[1] = texels[pitch] = texels[pitch + 1] = u32(c[0]) | u32(c[1]) << 8 | u32(c[2]) << 16 | 0xFF000000;
            Core::Pages::Mark(reinterpret_cast<u64>(texels), size);
        }
    }
    Core::Pages::Mark(reinterpret_cast<u64>(indices16), sizeof(indices16));
    Core::Pages::Mark(reinterpret_cast<u64>(indices32), sizeof(indices32));
    over.vertices = {{{-1, -1, 0, 1}, {1, 1, 1, 1}}, {{3, -1, 0, 1}, {1, 1, 1, 1}}, {{-1, 3, 0, 1}, {1, 1, 1, 1}}};

    const auto begin = [&](u32 stencil, bool write) {
        BaseState(lp, target);
        auto& r = lp.regs;
        auto& db = r.depth_buffer;
        db.z_info.format = AmdGpu::DepthBuffer::ZFormat::Z32Float;
        db.stencil_info.format = AmdGpu::DepthBuffer::StencilFormat::Stencil8;
        db.z_read_base = db.z_write_base = static_cast<u32>(reinterpret_cast<u64>(depth) >> 8);
        db.stencil_read_base = db.stencil_write_base = static_cast<u32>(reinterpret_cast<u64>(depth + Bytes) >> 8);
        db.depth_size.pitch_tile_max = W / 8 - 1;
        db.depth_size.height_tile_max = H / 8 - 1;
        db.depth_slice.tile_max = W * H / 64 - 1;
        r.depth_control.stencil_enable = 1;
        r.depth_control.stencil_ref_func = write ? AmdGpu::CompareFunc::Always : AmdGpu::CompareFunc::Equal;
        r.stencil_control.stencil_zpass_front = write ? AmdGpu::StencilFunc::ReplaceTest : AmdGpu::StencilFunc::Keep;
        r.stencil_ref_front.stencil_test_val = static_cast<u8>(stencil);
        r.stencil_ref_front.stencil_mask = r.stencil_ref_front.stencil_write_mask = 0xFF;
    };
    const auto draw = [&](u32 set, u32 i) {
        begin(i + 1, true);
        auto& r = lp.regs;
        r.generic_scissor.top_left_x = i % 4 * 16;
        r.generic_scissor.top_left_y = i / 4 * 16;
        r.generic_scissor.bottom_right_x = i % 4 * 16 + 16;
        r.generic_scissor.bottom_right_y = i / 4 * 16 + 16;
        SetShaders(lp, scenes[set][i], i % 4 == 3 ? TexturePixelShader() : ColorPixelShader(), i % 4 == 3 ? 12 : 0);
        if (i % 4 == 3) {
            AmdGpu::Image t{};
            t.base_address = reinterpret_cast<u64>(images[set][i]) >> 8;
            t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
            t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
            t.width = t.height = t.pitch = 1;
            t.dst_sel_x = 4;
            t.dst_sel_y = 5;
            t.dst_sel_z = 6;
            t.dst_sel_w = 7;
            t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
            t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
            AmdGpu::Sampler s{};
            s.max_lod.Assign(0xFFF);
            std::memcpy(&r.ps_program.user_data[0], &t, sizeof(t));
            std::memcpy(&r.ps_program.user_data[8], &s, sizeof(s));
        }
        if (i & 4) {
            auto& bc = r.blend_control[0];
            bc.enable = 1;
            bc.color_src_factor = AmdGpu::BlendControl::BlendFactor::ConstantColor;
            bc.color_dst_factor = AmdGpu::BlendControl::BlendFactor::Zero;
            bc.color_func = AmdGpu::BlendControl::BlendFunc::Add;
        }
        const auto k = constant(i);
        std::memcpy(&r.blend_constants, k.data(), sizeof(k));
        const u64 address = i & 1 ? reinterpret_cast<u64>(indices32[set][i]) : reinterpret_cast<u64>(indices16[set][i]);
        r.index_base_address.base_addr_lo = static_cast<u32>(address);
        r.index_base_address.base_addr_hi = static_cast<u32>(address >> 32);
        r.index_buffer_type.index_type = i & 1 ? AmdGpu::IndexType::Index32 : AmdGpu::IndexType::Index16;
        r.num_indices = 3;
        rast.Draw(true);
    };
    bool right = true;
    for (u32 round = 0; round < 4; round++) {
        const u32 set = round % 2;
        for (u32 i = 0; i < 16; i++) {
            draw(set, i * 7 % 16);
        }
        for (const u32 stencil : {6u, 11u}) {
            begin(stencil, false);
            SetShaders(lp, over, ColorPixelShader(), 0);
            lp.regs.num_indices = 3;
            rast.Draw(false);
        }
        right &= CountWrong(ReadBack(rast, target), [&](u32 x, u32 y) {
                     const u32 i = y / 16 * 4 + x / 16;
                     auto c = color(i, set);
                     if (i + 1 == 6 || i + 1 == 11) {
                         return std::array{255, 255, 255, 255};
                     }
                     const auto k = constant(i);
                     for (u32 n = 0; n < 3 && (i & 4); n++) {
                         c[n] = static_cast<int>(std::lround(c[n] * k[n]));
                     }
                     return c;
                 }) == 0;
    }
    Check("draw: many in one pass, each with settings of its own", right);
}

void TestImageThatChanges(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* const image = NewTarget();
    const auto write = [&](u32 color) {
        std::fill_n(reinterpret_cast<u32*>(image), W * H, color);
        Core::Pages::Wrote(reinterpret_cast<u64>(image), W * H * 4);
    };
    static std::array<Scene, 8> scenes;
    u32 used = 0;
    const auto draw = [&](std::array<float, 4> color, u32 width) {
        Scene& scene = scenes[used++];
        const auto [r, g, b, a] = color;
        scene.vertices = {{{-1, -1, 0, 1}, {r, g, b, a}}, {{3, -1, 0, 1}, {r, g, b, a}}, {{-1, 3, 0, 1}, {r, g, b, a}}};
        BaseState(lp, image);
        lp.regs.screen_scissor.bottom_right_x = width;
        SetShaders(lp, scene, ColorPixelShader(), 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
    };
    static Scene reader;
    reader.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
    const auto read = [&] {
        u8* const target = NewTarget();
        BaseState(lp, target);
        SetShaders(lp, reader, TexturePixelShader(), 12);
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(image) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.width = W - 1;
        t.height = H - 1;
        t.pitch = W - 1;
        t.dst_sel_x = 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        AmdGpu::Sampler s{};
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.num_indices = 3;
        rast.Draw(false);
        return target;
    };

    std::vector<std::pair<u8*, std::array<std::array<int, 4>, 2>>> seen;
    const std::array red{255, 0, 0, 255}, green{0, 255, 0, 255}, blue{0, 0, 255, 255}, white{255, 255, 255, 255}, yellow{255, 255, 0, 255};
    write(0xFF0000FF);
    seen.push_back({read(), {red, red}});
    draw({0, 1, 0, 1}, W);
    seen.push_back({read(), {green, green}});
    seen.push_back({read(), {green, green}});
    write(0xFFFF0000);
    seen.push_back({read(), {blue, blue}});
    draw({0, 1, 0, 1}, W);
    seen.push_back({read(), {green, green}});
    write(0xFF00FFFF);
    draw({1, 1, 1, 1}, W / 2);
    seen.push_back({read(), {white, yellow}});
    draw({1, 0, 0, 1}, W);
    seen.push_back({read(), {red, red}});
    bool right = true;
    for (const auto& [target, want] : seen) {
        right &= CountWrong(ReadBack(rast, target), [&](u32 x, u32) { return want[x >= W / 2]; }) == 0;
    }
    Check("draw: an image is read as it is each time, whoever wrote it last", right);
}

void TestDepthReadAsColor(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    constexpr size_t Bytes = 64 * 1024;
    auto* depth = static_cast<u8*>(std::aligned_alloc(64 * 1024, Bytes));
    std::memset(depth, 0, Bytes);
    Core::Pages::Mark(reinterpret_cast<u64>(depth), Bytes);
    const auto attach = [&](bool write) {
        auto& r = lp.regs;
        r.depth_buffer.z_info.format = AmdGpu::DepthBuffer::ZFormat::Z32Float;
        r.depth_buffer.z_read_base = r.depth_buffer.z_write_base = static_cast<u32>(reinterpret_cast<u64>(depth) >> 8);
        r.depth_buffer.depth_size.pitch_tile_max = W / 8 - 1;
        r.depth_buffer.depth_size.height_tile_max = H / 8 - 1;
        r.depth_buffer.depth_slice.tile_max = W * H / 64 - 1;
        r.depth_control.depth_enable = 1;
        r.depth_control.depth_write_enable = write;
        r.depth_control.depth_func = AmdGpu::CompareFunc::Always;
    };
    static Scene scenes[2], reader;
    const auto draw_depth = [&](Scene& scene, float z) {
        scene.vertices = {{{-1, -1, z, 1}, {1, 1, 1, 1}}, {{3, -1, z, 1}, {1, 1, 1, 1}}, {{-1, 3, z, 1}, {1, 1, 1, 1}}};
        BaseState(lp, NewTarget());
        attach(true);
        SetShaders(lp, scene, ColorPixelShader(), 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
    };
    reader.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
    const auto read = [&](bool tested) {
        u8* target = NewTarget();
        BaseState(lp, target);
        if (tested) {
            attach(false);
        }
        SetShaders(lp, reader, TexturePixelShader(), 12);
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(depth) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format32);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Float);
        t.width = W - 1;
        t.height = H - 1;
        t.pitch = W - 1;
        t.dst_sel_x = t.dst_sel_y = t.dst_sel_z = 4;
        t.dst_sel_w = 1;
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        AmdGpu::Sampler s{};
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.num_indices = 3;
        rast.Draw(false);
        return target;
    };
    draw_depth(scenes[0], 0.25f);
    u8* const first = read(false);
    u8* const again = read(true);
    draw_depth(scenes[1], 0.75f);
    u8* const later = read(true);
    const auto all = [&](u8* target, int value) {
        return CountWrong(ReadBack(rast, target), [&](u32, u32) { return std::array{value, value, value, 255}; }) == 0;
    };
    Check("draw: depth read as a color", all(first, 64) && all(again, 64));
    Check("draw: depth read as a color again after it changed", all(later, 191));
}

void TestLayers(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    constexpr u32 Layers = 3;
    constexpr size_t Bytes = W * H * 4 * Layers;
    auto* image = static_cast<u8*>(std::aligned_alloc(64 * 1024, Common::AlignUp(Bytes, 64 * 1024)));
    std::memset(image, 0, Bytes);
    Core::Pages::Mark(reinterpret_cast<u64>(image), Bytes);
    static Scene scenes[Layers], reader;
    constexpr std::array<std::array<float, 4>, Layers> Colors{{{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}}};
    for (u32 i = 0; i < Layers; i++) {
        const auto& c = Colors[i];
        scenes[i].vertices = {{{-1, -1, 0, 1}, {c[0], c[1], c[2], c[3]}}, {{3, -1, 0, 1}, {c[0], c[1], c[2], c[3]}}, {{-1, 3, 0, 1}, {c[0], c[1], c[2], c[3]}}};
        BaseState(lp, image);
        lp.regs.color_buffers[0].view.slice_start = i;
        lp.regs.color_buffers[0].view.slice_max = i;
        SetShaders(lp, scenes[i], ColorPixelShader(), 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
    }
    reader.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
    std::array<u8*, Layers> targets;
    for (u32 i = 0; i < Layers; i++) {
        BaseState(lp, targets[i] = NewTarget());
        SetShaders(lp, reader, TexturePixelShader(), 12);
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(image) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.width = W - 1;
        t.height = H - 1;
        t.depth = Layers - 1;
        t.pitch = W - 1;
        t.base_array = i;
        t.last_array = i;
        t.dst_sel_x = 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2DArray);
        AmdGpu::Sampler s{};
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.num_indices = 3;
        rast.Draw(false);
    }
    bool right = true;
    for (u32 i = 0; i < Layers; i++) {
        const auto& c = Colors[i];
        right &= CountWrong(ReadBack(rast, targets[i]), [&](u32, u32) { return std::array{int(255 * c[0]), int(255 * c[1]), int(255 * c[2]), 255}; }) == 0;
    }
    Check("draw: each layer of an image has what was drawn into it", right);
}

// A compute shader writing an image (image_store to a T#), submitted as PM4 through the command
// processor: the image stays on the GPU, and the presenter's readback of that memory sees what
// the shader wrote. Workgroup y writes row y.
void TestComputeImageWrite(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    u8* target = NewTarget();
    const u32* code = Assemble(
        {
            0x7E040D00, // v_cvt_f32_u32 v2, v0            ; x
            0x100404FF, 0x3C800000, // v_mul_f32 v2, 1/64, v2
            0x7E060C08, // v_cvt_f32_u32 v3, s8            ; y (the workgroup id)
            0x100606FF, 0x3C800000, // v_mul_f32 v3, 1/64, v3
            0x7E0802F0, // v_mov_b32 v4, 0.5
            0x7E0A02F2, // v_mov_b32 v5, 1.0
            0x7E020208, // v_mov_b32 v1, s8
            0xF0200F00, 0x00000200, // image_store v[2:5], v[0:1], s[0:7] dmask:0xf
            SEndpgm,
        },
        0x7e57000000000013ULL);
    AmdGpu::Image t{};
    t.base_address = reinterpret_cast<u64>(target) >> 8;
    t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
    t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
    t.width = W - 1;
    t.height = H - 1;
    t.pitch = W - 1;
    t.dst_sel_x = 4;
    t.dst_sel_y = 5;
    t.dst_sel_z = 6;
    t.dst_sel_w = 7;
    t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
    t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
    AmdGpu::ComputeProgram cs{};
    cs.address = reinterpret_cast<u64>(code) >> 8;
    cs.settings.num_vgprs = 1;
    cs.settings.num_user_regs = 8;
    cs.settings.tgid_enable = 1;
    cs.num_thread_x.full = W;
    cs.num_thread_y.full = 1;
    cs.num_thread_z.full = 1;
    std::memcpy(&cs.user_data[0], &t, sizeof(t));
    // As a game's command buffer has it: the COMPUTE_* registers, then DISPATCH_DIRECT, through
    // the command processor.
    using AmdGpu::PM4ItOpcode;
    using AmdGpu::PM4Type3Header;
    constexpr u32 words = sizeof(cs) / sizeof(u32);
    static std::vector<u32> dcb;
    dcb.clear();
    dcb.push_back(PM4Type3Header{PM4ItOpcode::SetShReg, words}.raw);
    dcb.push_back(0x200); // COMPUTE_DISPATCH_INITIATOR, the start of ComputeProgram
    const auto* regs = reinterpret_cast<const u32*>(&cs);
    dcb.insert(dcb.end(), regs, regs + words);
    dcb.push_back(PM4Type3Header{PM4ItOpcode::DispatchDirect, 3}.raw);
    dcb.insert(dcb.end(), {H, 1, 1, 1}); // groups, initiator: compute shader enable
    lp.SubmitGfx(dcb, {});
    lp.SubmitDone();
    lp.WaitGpuIdle();
    // Read back on the command processor's thread, after the submit - where the presenter's
    // flips run too (the renderer's batch belongs to that thread).
    std::vector<u8> pixels;
    lp.SendCommand<true>([&] { pixels = ReadBack(rast, target); });
    Check("dispatch: image written by a compute shader, read back from the GPU",
          CountWrong(pixels, [](u32 x, u32 y) {
              return std::array{int(std::lround(x / 64.0 * 255)), int(std::lround(y / 64.0 * 255)),
                                128, 255};
          }) == 0);
}

void TestLevelsAndOffsets(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    constexpr u32 Levels = 3;
    auto* image = static_cast<u8*>(std::aligned_alloc(64 * 1024, 64 * 1024));
    std::memset(image, 0, 64 * 1024);
    Core::Pages::Mark(reinterpret_cast<u64>(image), 64 * 1024);
    static const u32* store = Assemble(
        {
            0x7E020209, // v_mov_b32 v1, s9                  ; the row
            0x36040081, // v_and_b32 v2, 1, v0                ; odd columns
            0x34040486, // v_lshlrev_b32 v2, 6, v2           ; 64 there
            0x7E060208, // v_mov_b32 v3, s8                  ; the level's value
            0x7E080280, // v_mov_b32 v4, 0
            0x7E0A02FF, 0x000000FF, // v_mov_b32 v5, 255
            0xF0200F00, 0x00000200, // image_store v[2:5], v[0:1], s[0:7] dmask:0xf
            SEndpgm,
        },
        0x7e57000000000032ULL);
    const auto sharp = [&](AmdGpu::NumberFormat format, u32 first, u32 last) {
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(image) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(format);
        t.width = W - 1;
        t.height = H - 1;
        t.pitch = W - 1;
        t.base_level = first;
        t.last_level = last;
        t.dst_sel_x = 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        return t;
    };
    using AmdGpu::PM4ItOpcode;
    using AmdGpu::PM4Type3Header;
    static std::vector<u32> dcb;
    dcb.clear();
    for (u32 level = 0; level < Levels; level++) {
        AmdGpu::ComputeProgram cs{};
        cs.address = reinterpret_cast<u64>(store) >> 8;
        cs.settings.num_vgprs = 1;
        cs.settings.num_user_regs = 9;
        cs.settings.tgid_enable = 1;
        cs.num_thread_x.full = W;
        cs.num_thread_y.full = 1;
        cs.num_thread_z.full = 1;
        const auto t = sharp(AmdGpu::NumberFormat::Uint, level, level);
        std::memcpy(&cs.user_data[0], &t, sizeof(t));
        cs.user_data[8] = 50 * (level + 1);
        constexpr u32 words = sizeof(cs) / sizeof(u32);
        dcb.push_back(PM4Type3Header{PM4ItOpcode::SetShReg, words}.raw);
        dcb.push_back(0x200);
        const auto* regs = reinterpret_cast<const u32*>(&cs);
        dcb.insert(dcb.end(), regs, regs + words);
        dcb.push_back(PM4Type3Header{PM4ItOpcode::DispatchDirect, 3}.raw);
        dcb.insert(dcb.end(), {H >> level, 1, 1, 1});
    }
    lp.SubmitGfx(dcb, {});
    lp.SubmitDone();
    lp.WaitGpuIdle();
    const auto shader = [](bool fixed, u64 hash) {
        std::vector<u32> code{Interp(0, 2, 0, 0, 0), Interp(1, 2, 0, 0, 1), Interp(0, 3, 0, 1, 0), Interp(1, 3, 0, 1, 1)};
        if (fixed) {
            code.insert(code.end(), {0x7E0202FF, 0x00000001}); // v_mov_b32 v1, 1: one texel to the right
        } else {
            code.push_back(0x7E02020C); // v_mov_b32 v1, s12
        }
        code.insert(code.end(), {0xF0C00F00, 0x00400401, // image_sample_o v[4:7], v[1:3], s[0:7], s[8:11] dmask:0xf
                                 SWaitVm, Exp(ExpMrt0, true, true), ExpSrc(4), SEndpgm});
        return Assemble(code, hash);
    };
    static const u32* const shaders[]{shader(true, 0x7e57000000000033ULL), shader(false, 0x7e57000000000034ULL)};
    static Scene scene;
    bool levels = true, offsets = true;
    lp.SendCommand<true>([&] {
        scene.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
        for (u32 level = 0; level < Levels; level++) {
            for (const u32* const ps : shaders) {
                u8* const target = NewTarget();
                BaseState(lp, target);
                SetShaders(lp, scene, ps, 13);
                const auto t = sharp(AmdGpu::NumberFormat::Unorm, 0, Levels - 1);
                AmdGpu::Sampler s{};
                s.clamp_x.Assign(AmdGpu::ClampMode::ClampLastTexel);
                s.clamp_y.Assign(AmdGpu::ClampMode::ClampLastTexel);
                s.mip_filter.Assign(AmdGpu::MipFilter::Point);
                s.min_lod.Assign(level << 8);
                s.max_lod.Assign(level << 8);
                std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
                std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
                lp.regs.ps_program.user_data[12] = 1;
                lp.regs.num_indices = 3;
                rast.Draw(false);
                const auto pixels = ReadBack(rast, target);
                levels &= CountWrong(pixels, [&](u32 x, u32 y) { return std::array{int(pixels[(y * W + x) * 4]), int(50 * (level + 1)), 0, 255}; }) == 0;
                offsets &= level != 0 || CountWrong(pixels, [&](u32 x, u32) { return std::array{x + 1 < W ? (x & 1 ? 0 : 64) : 64, 50, 0, 255}; }) == 0;
            }
        }
    });
    Check("levels: each keeps what was written, and is read as colors", levels);
    Check("offsets: the texel beside, fixed and from a register", offsets);
}

void Fill(AmdGpu::Liverpool& lp, const std::array<float, 4>& color, const std::array<u32, 4>& to) {
    static const u32* fill = Assemble(
        {
            0x8F098708, // s_lshl_b32 s9, s8, 7              ; 128 texels for each workgroup
            0x34020081, // v_lshlrev_b32 v1, 1, v0           ; two for each lane
            0x4A020209, // v_add_i32 v1, vcc, s9, v1
            0xE0300000, 0x80000201, // buffer_load_dword v2, s[0:3], 0        ; the color, not as a format
            0xE0300004, 0x80000301, // buffer_load_dword v3, s[0:3], 0 offset:4
            0xE0300008, 0x80000401, // buffer_load_dword v4, s[0:3], 0 offset:8
            0xE030000C, 0x80000501, // buffer_load_dword v5, s[0:3], 0 offset:12
            SWaitVm,
            0xE01C2000, 0x80010201, // buffer_store_format_xyzw v[2:5], v1, s[4:7], 0 idxen
            0x4A020281, // v_add_i32 v1, vcc, 1, v1
            0xE01C2000, 0x80010201,
            SEndpgm,
        },
        0x7e57000000000030ULL);
    const auto from = BufferSharp(color.data(), 1, 16, 14 );
    AmdGpu::ComputeProgram cs{};
    cs.address = reinterpret_cast<u64>(fill) >> 8;
    cs.settings.num_vgprs = 2;
    cs.settings.num_user_regs = 8;
    cs.settings.tgid_enable = 1;
    cs.num_thread_x.full = 64;
    cs.num_thread_y.full = 1;
    cs.num_thread_z.full = 1;
    std::memcpy(&cs.user_data[0], from.data(), 16);
    std::memcpy(&cs.user_data[4], to.data(), 16);
    using AmdGpu::PM4ItOpcode;
    using AmdGpu::PM4Type3Header;
    constexpr u32 words = sizeof(cs) / sizeof(u32);
    static std::vector<u32> dcb;
    dcb = {PM4Type3Header{PM4ItOpcode::SetShReg, words}.raw, 0x200};
    const auto* regs = reinterpret_cast<const u32*>(&cs);
    dcb.insert(dcb.end(), regs, regs + words);
    dcb.push_back(PM4Type3Header{PM4ItOpcode::DispatchDirect, 3}.raw);
    dcb.insert(dcb.end(), {W * H / 128, 1, 1, 1});
    lp.SubmitGfx(dcb, {});
    lp.SubmitDone();
    lp.WaitGpuIdle();
}

void TestFillOneLayer(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast, bool reused) {
    const u32 Layers = reused ? 1 : 3, Slice = W * H * 4, filled = reused ? 0 : 1;
    auto* image = static_cast<u8*>(std::aligned_alloc(64 * 1024, 64 * 1024));
    std::memset(image, 0, 64 * 1024);
    Core::Pages::Mark(reinterpret_cast<u64>(image), 64 * 1024);
    static Scene scene, reader;
    lp.SendCommand<true>([&] {
        scene.vertices = {{{-1, -1, 0, 1}, {1, 0, 0, 1}}, {{3, -1, 0, 1}, {1, 0, 0, 1}}, {{-1, 3, 0, 1}, {1, 0, 0, 1}}};
        for (u32 i = 0; i < Layers; i++) {
            BaseState(lp, image);
            auto& cb = lp.regs.color_buffers[0];
            cb.info.format = static_cast<u32>(AmdGpu::DataFormat::Format16_16);
            cb.info.number_type = static_cast<u32>(AmdGpu::NumberFormat::Float);
            cb.view.slice_start = i;
            cb.view.slice_max = i;
            lp.regs.color_target_mask.raw = 0x3;
            SetShaders(lp, scene, ColorPixelShader(), 0);
            lp.regs.num_indices = 3;
            rast.Draw(false);
        }
    });
    if (reused) {
        for (u32 i = 0; i < Slice; i++) {
            image[i] = static_cast<u8>(i * 37 % 61);
        }
        Core::Pages::Mark(reinterpret_cast<u64>(image), Slice);
    }
    static const std::array<float, 4> color{0.5f, 0.25f, 0.0f, 0.0f};
    Fill(lp, color, BufferSharp(image + filled * Slice, W * H, 4, 5 ));
    bool right = true;
    lp.SendCommand<true>([&] {
        reader.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
        for (u32 i = 0; i < Layers; i++) {
            u8* const target = NewTarget();
            BaseState(lp, target);
            SetShaders(lp, reader, TexturePixelShader(), 12);
            AmdGpu::Image t{};
            t.base_address = reinterpret_cast<u64>(image) >> 8;
            t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format16_16);
            t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Float);
            t.width = W - 1;
            t.height = H - 1;
            t.depth = Layers - 1;
            t.pitch = W - 1;
            t.base_array = i;
            t.last_array = i;
            t.dst_sel_x = 4;
            t.dst_sel_y = 5;
            t.dst_sel_w = 1;
            t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
            t.type = static_cast<u64>(AmdGpu::ImageType::Color2DArray);
            AmdGpu::Sampler s{};
            s.max_lod.Assign(0xFFF);
            std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
            std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
            lp.regs.num_indices = 3;
            rast.Draw(false);
            const auto want = i == filled ? std::array{128, 64, 0, 255} : std::array{255, 0, 0, 255};
            right &= CountWrong(ReadBack(rast, target), [&](u32, u32) { return want; }) == 0;
        }
    });
    Check(reused ? "dispatch: a drawn image filled, whose memory was something else since" : "dispatch: one layer of a drawn image filled, and only that one", right);
}

void TestFillThenAnotherTarget(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast, u32 width) {
    auto* image = static_cast<u8*>(std::aligned_alloc(64 * 1024, 64 * 1024));
    std::memset(image, 0, 64 * 1024);
    Core::Pages::Mark(reinterpret_cast<u64>(image), 64 * 1024);
    static Scene before, after, reader;
    lp.SendCommand<true>([&] {
        before.vertices = {{{-1, -1, 0, 1}, {1, 0, 0, 1}}, {{3, -1, 0, 1}, {1, 0, 0, 1}}, {{-1, 3, 0, 1}, {1, 0, 0, 1}}};
        BaseState(lp, image);
        lp.regs.color_buffers[0].pitch.tile_max = width / 8 - 1;
        lp.regs.screen_scissor.bottom_right_x = width;
        lp.regs.screen_scissor.bottom_right_y = W * H / width;
        SetShaders(lp, before, ColorPixelShader(), 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
    });
    for (u32 i = 0; i < W * H * 4; i++) {
        image[i] = static_cast<u8>(i * 37 % 61);
    }
    Core::Pages::Mark(reinterpret_cast<u64>(image), W * H * 4);
    static const std::array<float, 4> color{0.5f, 0.25f, 0.0f, 1.0f};
    AmdGpu::Buffer texels{};
    const auto floats = BufferSharp(image, W * H, 4, static_cast<u32>(AmdGpu::DataFormat::Format8_8_8_8));
    std::memcpy(&texels, floats.data(), sizeof(texels));
    texels.num_format = static_cast<u32>(AmdGpu::NumberFormat::Unorm);
    std::array<u32, 4> to;
    std::memcpy(to.data(), &texels, sizeof(to));
    Fill(lp, color, to);
    u32 wrong = 0;
    lp.SendCommand<true>([&] {
        after.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {0, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, 1, 0, 1}}};
        BaseState(lp, image);
        lp.regs.color_buffers[0].info.number_type = static_cast<u32>(AmdGpu::NumberFormat::SnormNz);
        lp.regs.window_scissor.bottom_right_x = W / 2;
        SetShaders(lp, after, ColorPixelShader(), 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
        reader.vertices = {{{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {2, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, -1, 0, 1}}};
        u8* const target = NewTarget();
        BaseState(lp, target);
        SetShaders(lp, reader, TexturePixelShader(), 12);
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(image) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.width = W - 1;
        t.height = H - 1;
        t.pitch = W - 1;
        t.dst_sel_x = 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        AmdGpu::Sampler s{};
        s.max_lod.Assign(0xFFF);
        std::memcpy(&lp.regs.ps_program.user_data[0], &t, sizeof(t));
        std::memcpy(&lp.regs.ps_program.user_data[8], &s, sizeof(s));
        lp.regs.num_indices = 3;
        rast.Draw(false);
        wrong = CountWrong(ReadBack(rast, target), [](u32 x, u32) { return x < W / 2 ? std::array{0, 255, 0, 255} : std::array{128, 64, 0, 255}; });
    });
    Check(width == W ? "dispatch: memory filled, then drawn into as sRGB for the first time" : "dispatch: memory filled, then drawn into in another shape", wrong == 0);
}

void TestJobCopyJob(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    static const u32* add = Assemble(
        {
            0x34040082, // v_lshlrev_b32 v2, 2, v0
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen
            0xE0301000, 0x80010402, // buffer_load_dword v4, v2, s[4:7], 0 offen
            SWaitVm,
            0x4A060903, // v_add_i32 v3, vcc, v3, v4
            0xE0701000, 0x80020302, // buffer_store_dword v3, v2, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000031ULL);
    constexpr u32 N = 64;
    constexpr size_t Bytes = 64 * 1024;
    u32* const memory = static_cast<u32*>(std::aligned_alloc(Bytes, Bytes));
    std::memset(memory, 0, Bytes);
    u32 *const a = memory, *const sum = memory + 2 * 1024, *const copy = memory + 5 * 1024 + 16, *const last = memory + 9 * 1024, *const after = memory + 12 * 1024;
    for (u32 i = 0; i < N; i++) {
        a[i] = 10 * i;
        copy[i] = 7;
    }
    copy[N] = 7;
    Core::Pages::Mark(reinterpret_cast<u64>(memory), Bytes);
    using AmdGpu::PM4ItOpcode;
    using AmdGpu::PM4Type3Header;
    static std::vector<u32> dcb;
    dcb.clear();
    const auto job = [&](const u32* x, const u32* y, const u32* to) {
        AmdGpu::ComputeProgram cs{};
        cs.address = reinterpret_cast<u64>(add) >> 8;
        cs.settings.num_vgprs = 2;
        cs.settings.num_user_regs = 12;
        cs.settings.tgid_enable = 1;
        cs.num_thread_x.full = N;
        cs.num_thread_y.full = 1;
        cs.num_thread_z.full = 1;
        const std::array sharps{BufferSharp(x, N), BufferSharp(y, N), BufferSharp(to, N)};
        std::memcpy(&cs.user_data[0], sharps.data(), sizeof(sharps));
        constexpr u32 words = sizeof(cs) / sizeof(u32);
        dcb.push_back(PM4Type3Header{PM4ItOpcode::SetShReg, words}.raw);
        dcb.push_back(0x200);
        const auto* regs = reinterpret_cast<const u32*>(&cs);
        dcb.insert(dcb.end(), regs, regs + words);
        dcb.push_back(PM4Type3Header{PM4ItOpcode::DispatchDirect, 3}.raw);
        dcb.insert(dcb.end(), {1, 1, 1, 1});
    };
    job(a, a, sum);
    std::array<u32, sizeof(AmdGpu::PM4DmaData) / 4> packet{PM4Type3Header{PM4ItOpcode::DmaData, 5}.raw};
    auto& dma = *reinterpret_cast<AmdGpu::PM4DmaData*>(packet.data());
    dma.src_sel = AmdGpu::DmaDataSrc::Memory;
    dma.dst_sel = AmdGpu::DmaDataDst::Memory;
    dma.src_addr_lo = static_cast<u32>(reinterpret_cast<u64>(sum));
    dma.src_addr_hi = static_cast<u32>(reinterpret_cast<u64>(sum) >> 32);
    dma.dst_addr_lo = static_cast<u32>(reinterpret_cast<u64>(copy));
    dma.dst_addr_hi = static_cast<u32>(reinterpret_cast<u64>(copy) >> 32);
    dma.command.num_bytes = N * 4;
    dcb.insert(dcb.end(), packet.begin(), packet.end());
    job(copy, a, last);
    dma.src_sel = AmdGpu::DmaDataSrc::Data;
    dma.data = 5;
    dma.src_addr_hi = 0;
    dma.dst_addr_lo = static_cast<u32>(reinterpret_cast<u64>(sum + 8));
    dma.dst_addr_hi = static_cast<u32>(reinterpret_cast<u64>(sum) >> 32);
    dma.command.num_bytes = 16;
    dcb.insert(dcb.end(), packet.begin(), packet.end());
    job(sum, a, after);
    lp.SubmitGfx(dcb, {});
    lp.SubmitDone();
    lp.WaitGpuIdle();
    lp.SendCommand<true>([&] { rast.OnFence(); });
    bool right = copy[N] == 7;
    for (u32 i = 0; i < N; i++) {
        const u32 filled = i >= 8 && i < 12 ? 5 : 20 * i;
        right &= sum[i] == filled && copy[i] == 20 * i && last[i] == 30 * i && after[i] == filled + 10 * i;
    }
    Check("dma: a job's result, copied, filled and used by the next jobs", right);
}

void TestPixelsBesideIt(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    static const u32* shader = Assemble(
        {
            Interp(0, 2, 0, 0, 0), Interp(1, 2, 0, 0, 1), // v2 = param0.x
            0xD8D48000, 0x03000002, // ds_swizzle_b32 v3, v2       ; of the first pixel of the four
            0xD8D48055, 0x04000002, // ds_swizzle_b32 v4, v2       ; of the one to its right
            SWaitLgkm,
            0x08080704,             // v_sub_f32 v4, v4, v3
            0x100408FF, 0x42000000, // v_mul_f32 v2, 32.0, v4
            0x7E060280,             // v_mov_b32 v3, 0
            0x7E080280,             // v_mov_b32 v4, 0
            0x7E0A02F2,             // v_mov_b32 v5, 1.0
            Exp(ExpMrt0, true, true), ExpSrc(2),
            SEndpgm,
        },
        0x7e57000000000041ULL);
    u8* target = NewTarget();
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {0, 0, 0, 1}}, {{3, -1, 0, 1}, {2, 0, 0, 1}}, {{-1, 3, 0, 1}, {0, 0, 0, 1}}};
    lp.SendCommand<true>([&] {
        BaseState(lp, target);
        SetShaders(lp, scene, shader, 0);
        lp.regs.num_indices = 3;
        rast.Draw(false);
        Check("quads: a pixel sees the one beside it", CountWrong(ReadBack(rast, target), [](u32, u32) { return std::array{128, 0, 0, 255}; }) == 0);
    });
}

void TestDrawSizedByAJob(AmdGpu::Liverpool& lp, Vulkan::Rasterizer& rast) {
    static const u32* add = Assemble(
        {
            0x34040082, // v_lshlrev_b32 v2, 2, v0
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen
            0xE0301000, 0x80010402, // buffer_load_dword v4, v2, s[4:7], 0 offen
            SWaitVm,
            0x4A060903, // v_add_i32 v3, vcc, v3, v4
            0xE0701000, 0x80020302, // buffer_store_dword v3, v2, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000040ULL);
    constexpr u32 N = 64;
    constexpr size_t Bytes = 64 * 1024;
    u32* const memory = static_cast<u32*>(std::aligned_alloc(Bytes, Bytes));
    u32 *const a = memory, *const b = memory + 2 * 1024, *const arguments = memory + 8 * 1024;
    static Scene scene;
    scene.vertices = {{{-1, -1, 0, 1}, {1, 0, 0, 1}}, {{3, -1, 0, 1}, {1, 0, 0, 1}}, {{-1, 3, 0, 1}, {1, 0, 0, 1}},
                      {{-1, -1, 0, 1}, {0, 1, 0, 1}}, {{3, -1, 0, 1}, {0, 1, 0, 1}}, {{-1, 3, 0, 1}, {0, 1, 0, 1}}};
    bool right = true;
    const double before = cinnabar_waits()[2 + static_cast<size_t>(Web::Gpu::Why::Arguments)];
    for (const u32 vertices : {3u, 0u, 6u}) {
        std::memset(memory, 0, Bytes);
        a[0] = vertices;
        a[1] = 1;
        b[2] = 2;
        arguments[0] = 5;
        Core::Pages::Mark(reinterpret_cast<u64>(memory), Bytes);
        u8* target = NewTarget();
        BaseState(lp, target);
        SetShaders(lp, scene, ColorPixelShader(), 0);
        AmdGpu::ComputeProgram cs{};
        cs.address = reinterpret_cast<u64>(add) >> 8;
        cs.settings.num_vgprs = 2;
        cs.settings.num_user_regs = 12;
        cs.settings.tgid_enable = 1;
        cs.num_thread_x.full = N;
        cs.num_thread_y.full = 1;
        cs.num_thread_z.full = 1;
        const std::array sharps{BufferSharp(a, N), BufferSharp(b, N), BufferSharp(arguments, N)};
        std::memcpy(&cs.user_data[0], sharps.data(), sizeof(sharps));
        using AmdGpu::PM4ItOpcode;
        using AmdGpu::PM4Type3Header;
        constexpr u32 words = sizeof(cs) / sizeof(u32);
        static std::vector<u32> dcb;
        dcb.assign({PM4Type3Header{PM4ItOpcode::SetShReg, words}.raw, 0x200});
        const auto* regs = reinterpret_cast<const u32*>(&cs);
        dcb.insert(dcb.end(), regs, regs + words);
        dcb.insert(dcb.end(), {PM4Type3Header{PM4ItOpcode::DispatchDirect, 3}.raw, 1, 1, 1, 1});
        const u64 base = reinterpret_cast<u64>(arguments);
        dcb.insert(dcb.end(), {PM4Type3Header{PM4ItOpcode::SetBase, 2}.raw, 1, static_cast<u32>(base), static_cast<u32>(base >> 32)});
        dcb.insert(dcb.end(), {PM4Type3Header{PM4ItOpcode::DrawIndirect, 3}.raw, 0, 0, 0, 2});
        lp.SubmitGfx(dcb, {});
        lp.SubmitDone();
        lp.WaitGpuIdle();
        std::vector<u8> pixels;
        lp.SendCommand<true>([&] { pixels = ReadBack(rast, target); });
        if (arguments[0] != vertices || arguments[1] != 1) {
            std::printf("  the job wrote %u %u, expected %u 1\n", arguments[0], arguments[1], vertices);
            right = false;
        }
        const auto want = vertices == 3 ? std::array{255, 0, 0, 255} : vertices == 6 ? std::array{0, 255, 0, 255} : std::array{0, 0, 0, 0};
        right &= CountWrong(pixels, [&](u32, u32) { return want; }) == 0;
    }
    Check("indirect: a draw has as many vertices as a job says", right);
    Check("indirect: nothing waited for the number", cinnabar_waits()[2 + static_cast<size_t>(Web::Gpu::Why::Arguments)] == before);
}

} // namespace

void RunDrawTests() {
    AmdGpu::Liverpool lp;
    Vulkan::Rasterizer rast{&lp};
    TestFlatTriangle(lp, rast);
    TestQuadGradient(lp, rast);
    TestRectOverFastClear(lp, rast);
    TestBlend(lp, rast);
    TestTexture(lp, rast);
    TestSameShadersOtherwise(lp, rast);
    TestOrders(lp, rast);
    TestImageThatChanges(lp, rast);
    TestManyInOnePass(lp, rast);
    TestDepthReadAsColor(lp, rast);
    TestLayers(lp, rast);
    TestComputeImageWrite(lp, rast);
    TestFillOneLayer(lp, rast, false);
    TestFillOneLayer(lp, rast, true);
    TestFillThenAnotherTarget(lp, rast, W);
    TestFillThenAnotherTarget(lp, rast, W * 2);
    TestLevelsAndOffsets(lp, rast);
    TestJobCopyJob(lp, rast);
    TestDrawSizedByAJob(lp, rast);
    TestPixelsBesideIt(lp, rast);
    TestLargeTexture(lp, rast, false);
    TestLargeTexture(lp, rast, true);
    const size_t usual = std::exchange(Web::PageObjects::max_groups, 2);
    TestFlatTriangle(lp, rast);
    TestTexture(lp, rast);
    TestTexture(lp, rast);
    Web::PageObjects::max_groups = usual;
    const auto& stats = rast.Stats();
    Check("draw: every draw ran on WebGPU", stats.draws_run == stats.draws && stats.draws == 73 + 74 + 6);
}
