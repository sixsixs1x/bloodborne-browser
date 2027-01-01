// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// WebGPU compute path, end to end: hand-assembled GCN compute programs are set up the way a game
// leaves them in the COMPUTE_* registers (program address, user data holding buffer V#s,
// workgroup size, LDS size) and dispatched through Web::ComputePipelines - the code
// Rasterizer::DispatchDirect calls - in a browser with WebGPU (run_gpu_tests.mjs). That covers the
// recompiler, the WGSL backend, the bindings and the page's executor, and the results are checked
// in guest memory afterwards.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <span>
#include <thread>
#include <vector>
#include <emscripten.h>
#include "common/alignment.h"
#include "common/logging/log.h"
#include "core/cinnabar/pages.h"
#include "core/cinnabar/signals.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_web/web_compute.h"
#include "video_core/renderer_web/web_context.h"
#include "video_core/renderer_web/web_gpu.h"
#include "video_core/renderer_web/web_tiling.h"
#include "gcn_test.h"

namespace {

using namespace GcnTest;

AmdGpu::ComputeProgram Program(const u32* code, u32 user_regs, u32 threads, u32 lds_bytes) {
    AmdGpu::ComputeProgram cs{};
    cs.address = reinterpret_cast<u64>(code) >> 8;
    cs.settings.num_vgprs = 2;
    cs.settings.num_user_regs = user_regs;
    cs.settings.tgid_enable = 1;
    cs.settings.lds_dwords = (lds_bytes / 4 + 127) / 128;
    cs.num_thread_x.full = static_cast<u16>(threads);
    cs.num_thread_y.full = 1;
    cs.num_thread_z.full = 1;
    return cs;
}

// out[gid] = in[gid] + in[gid ^ 1] + 1, the neighbour's value passed through LDS across an
// s_barrier. Four workgroups of 64: the workgroup id (tgid_x, s8) feeds the global index.
void TestLdsExchange(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x8F098608, // s_lshl_b32 s9, s8, 6              ; workgroup base
            0x4A020009, // v_add_i32 v1, vcc, s9, v0         ; gid
            0x34040282, // v_lshlrev_b32 v2, 2, v1           ; byte offset
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen
            SWaitVm,
            0x34080082, // v_lshlrev_b32 v4, 2, v0           ; LDS address
            0xD8340000, 0x00000304, // ds_write_b32 v4, v3
            SWaitLgkm,
            SBarrier,
            0x3A0A0884, // v_xor_b32 v5, 4, v4               ; neighbour's LDS address
            0xD8D80000, 0x06000005, // ds_read_b32 v6, v5
            SWaitLgkm,
            0x4A0E0D03, // v_add_i32 v7, vcc, v3, v6
            0x4A0E0E81, // v_add_i32 v7, vcc, 1, v7
            0xE0701000, 0x80010702, // buffer_store_dword v7, v2, s[4:7], 0 offen
            SEndpgm,
        },
        0x7e57000000000001ULL);
    constexpr u32 N = 256;
    std::vector<u32> in(N), out(N, 0xDEADBEEF);
    for (u32 i = 0; i < N; i++) {
        in[i] = i * 7 + 3;
    }
    auto cs = Program(code, 8, 64, 64 * 4);
    const auto in_sharp = BufferSharp(in.data(), N);
    const auto out_sharp = BufferSharp(out.data(), N);
    std::memcpy(&cs.user_data[0], in_sharp.data(), 16);
    std::memcpy(&cs.user_data[4], out_sharp.data(), 16);

    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    const bool ran = pipelines.Dispatch(cs, {N / 64, 1, 1}, gds);
    ctx.Settle(Web::Gpu::Why::Fence);
    Check("lds-exchange: dispatch ran", ran);
    u32 wrong = 0;
    for (u32 i = 0; i < N; i++) {
        if (out[i] != in[i] + in[i ^ 1] + 1) {
            if (wrong++ < 4) {
                std::printf("  out[%u] = %u, expected %u\n", i, out[i], in[i] + in[i ^ 1] + 1);
            }
        }
    }
    Check("lds-exchange: results", ran && wrong == 0);

    // Same program, new buffers: the cached translation is reused with the new V#s.
    std::vector<u32> in2(N, 5), out2(N, 0);
    Core::Pages::Mark(reinterpret_cast<u64>(in2.data()), N * 4);
    Core::Pages::Mark(reinterpret_cast<u64>(out2.data()), N * 4);
    const auto in2_sharp = BufferSharp(in2.data(), N);
    const auto out2_sharp = BufferSharp(out2.data(), N);
    std::memcpy(&cs.user_data[0], in2_sharp.data(), 16);
    std::memcpy(&cs.user_data[4], out2_sharp.data(), 16);
    const bool ran2 = pipelines.Dispatch(cs, {N / 64, 1, 1}, gds);
    ctx.Settle(Web::Gpu::Why::Fence);
    Check("lds-exchange: second dispatch, rebound buffers",
          ran2 && std::all_of(out2.begin(), out2.end(), [](u32 v) { return v == 11; }));
}

// A loop with a per-lane trip count ((tid & 3) + 1, the exec mask shrinking as lanes finish)
// and an s_barrier in its body - the shape the WGSL backend has to turn into a loop with a
// workgroup-uniform exit. Every lane must count exactly its own trips.
void TestDivergentLoopWithBarrier(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x36020083, // v_and_b32 v1, 3, v0
            0x4A020281, // v_add_i32 v1, vcc, 1, v1          ; trips
            0x7E040280, // v_mov_b32 v2, 0                    ; counter
            0xBE8A047E, // s_mov_b64 s[10:11], exec
            // loop:
            0x4A040481, // v_add_i32 v2, vcc, 1, v2
            SBarrier,
            0x7D820302, // v_cmp_lt_u32 vcc, v2, v1
            0x87FE6A7E, // s_and_b64 exec, exec, vcc
            0xBF89FFFB, // s_cbranch_execnz loop
            0xBEFE040A, // s_mov_b64 exec, s[10:11]
            0x34060082, // v_lshlrev_b32 v3, 2, v0
            0xE0701000, 0x80000203, // buffer_store_dword v2, v3, s[0:3], 0 offen
            SEndpgm,
        },
        0x7e57000000000002ULL);
    constexpr u32 N = 64;
    std::vector<u32> out(N, 0xDEADBEEF);
    auto cs = Program(code, 4, N, 0);
    const auto sharp = BufferSharp(out.data(), N);
    std::memcpy(&cs.user_data[0], sharp.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    const bool ran = pipelines.Dispatch(cs, {1, 1, 1}, gds);
    ctx.Settle(Web::Gpu::Why::Fence);
    Check("divergent-loop-barrier: dispatch ran", ran);
    u32 wrong = 0;
    for (u32 i = 0; i < N; i++) {
        if (out[i] != (i & 3) + 1 && wrong++ < 4) {
            std::printf("  out[%u] = %u, expected %u\n", i, out[i], (i & 3) + 1);
        }
    }
    Check("divergent-loop-barrier: results", ran && wrong == 0);
}

void TestScatterOverHugeBuffer(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34040082, // v_lshlrev_b32 v2, 2, v0
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen   ; value
            0xE0301000, 0x80010402, // buffer_load_dword v4, v2, s[4:7], 0 offen   ; byte offset
            SWaitVm,
            0xE0701000, 0x80020304, // buffer_store_dword v3, v4, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000003ULL);
    constexpr u32 N = 64, Size = 4096, Untouched = 0xDEADBEEF;
    std::vector<u32> a(Size, Untouched), b(8 << 20, Untouched), values(N), offsets(N);
    std::vector<u32>&low = a.data() < b.data() ? a : b, &high = a.data() < b.data() ? b : a;
    const u64 apart = reinterpret_cast<u64>(high.data()) - reinterpret_cast<u64>(low.data());
    for (u32 i = 0; i < N; i++) {
        values[i] = 1000 + i;
        offsets[i] = static_cast<u32>((i & 1 ? apart : 0) + (i * 37 + 5) * 4);
    }
    auto cs = Program(code, 12, N, 0);
    const auto from = BufferSharp(values.data(), N), where = BufferSharp(offsets.data(), N);
    const auto to = BufferSharp(low.data(), 600'000'000);
    std::memcpy(&cs.user_data[0], from.data(), 16);
    std::memcpy(&cs.user_data[4], where.data(), 16);
    std::memcpy(&cs.user_data[8], to.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    Check("huge-scatter: dispatch ran", pipelines.Dispatch(cs, {1, 1, 1}, gds));
    std::vector<u32> low_expected(low.size(), Untouched), high_expected(high.size(), Untouched);
    for (u32 i = 0; i < N; i++) {
        (i & 1 ? high_expected : low_expected)[i * 37 + 5] = 1000 + i;
    }
    Check("huge-scatter: every value in its place, near and far, and nothing else changed",
          low == low_expected && high == high_expected);
}

void TestLoopedStoresIntoHugeBuffer(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34060082, // v_lshlrev_b32 v3, 2, v0
            0x7E040280, // v_mov_b32 v2, 0
            // loop:
            0xE0701000, 0x80000203, // buffer_store_dword v2, v3, s[0:3], 0 offen
            0x4A040481, // v_add_i32 v2, vcc, 1, v2
            0x4A0606FF, 0x00000100, // v_add_i32 v3, vcc, 256, v3
            0x7D880485, // v_cmp_gt_u32 vcc, 5, v2
            0xBF87FFF9, // s_cbranch_vccnz loop
            SEndpgm,
        },
        0x7e57000000000004ULL);
    constexpr u32 N = 64, Untouched = 0xDEADBEEF;
    std::vector<u32> out(N * 6, Untouched);
    auto cs = Program(code, 4, N, 0);
    const auto to = BufferSharp(out.data(), 600'000'000);
    std::memcpy(&cs.user_data[0], to.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    Check("huge-loop: dispatch ran", pipelines.Dispatch(cs, {1, 1, 1}, gds));
    bool right = true;
    for (u32 i = 0; i < out.size(); i++) {
        right &= out[i] == (i < N * 5 ? i / N : Untouched);
    }
    Check("huge-loop: all five stores of every lane, after the list was too short", right);
}

void TestKeptBuffers(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34040082, // v_lshlrev_b32 v2, 2, v0
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen
            0xE0301000, 0x80010402, // buffer_load_dword v4, v2, s[4:7], 0 offen
            SWaitVm,
            0x4A060903, // v_add_i32 v3, vcc, v3, v4
            0xE0701000, 0x80020302, // buffer_store_dword v3, v2, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000005ULL);
    constexpr u32 N = 64;
    constexpr u64 Stretch = 4 << 20;
    u8* const memory = static_cast<u8*>(std::aligned_alloc(Stretch, 4 * Stretch));
    u32* const a = reinterpret_cast<u32*>(memory + Stretch + 64);
    u32* const b = reinterpret_cast<u32*>(memory + 2 * Stretch - N / 2 * 4);
    std::vector<u32> out(N);
    for (u32 i = 0; i < N; i++) {
        a[i] = 1000 * i;
        b[i] = i + 7;
    }
    auto cs = Program(code, 12, N, 0);
    const auto sharp_a = BufferSharp(a, N), sharp_b = BufferSharp(b, N), sharp_out = BufferSharp(out.data(), N);
    std::memcpy(&cs.user_data[0], sharp_a.data(), 16);
    std::memcpy(&cs.user_data[4], sharp_b.data(), 16);
    std::memcpy(&cs.user_data[8], sharp_out.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    const auto right = [&](bool ran) {
        ctx.Settle(Web::Gpu::Why::Fence);
        for (u32 i = 0; i < N; i++) {
            ran &= out[i] == a[i] + b[i];
        }
        return ran;
    };
    Check("kept-buffers: two that move together in one dispatch", right(pipelines.Dispatch(cs, {1, 1, 1}, gds)));
    for (u32 i = 0; i < N; i++) {
        b[i] = 5 * i;
    }
    Core::Pages::Mark(reinterpret_cast<u64>(b), N * 4);
    Check("kept-buffers: a change on both sides of a page's end arrives", right(pipelines.Dispatch(cs, {1, 1, 1}, gds)));
}

void TestLargeKeptBuffer(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x7E040280, // v_mov_b32 v2, 0
            0xE0301000, 0x04000302, // buffer_load_dword v3, v2, s[0:3], s4 offen
            SWaitVm,
            0xE0701000, 0x80020302, // buffer_store_dword v3, v2, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000011ULL);
    constexpr u64 Bytes = 10_MB, Page = 4096;
    constexpr u32 Jobs = 600;
    u8* const memory = static_cast<u8*>(std::aligned_alloc(4_MB, 12_MB));
    u32* const large = reinterpret_cast<u32*>(memory + 3 * Page);
    for (u64 i = 0; i < Bytes / 4; i++) {
        large[i] = static_cast<u32>(i);
    }
    Core::Pages::Mark(reinterpret_cast<u64>(large), Bytes);
    std::vector<u32> out(Jobs * 64), expected(Jobs);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    const std::array<u64, 9> places{0, 253 * Page, 253 * Page - 4, 509 * Page + 8, 1021 * Page - 4, 1021 * Page, 700 * Page + 12, 2300 * Page, Bytes - 4};
    bool ran = true;
    for (u32 i = 0; i < Jobs; i++) {
        const u64 at = places[i % places.size()];
        const bool before = i % 4 != 3 && i % 5 == 0 && at % Page == 0 && at != 0;
        if (i % 4 != 3) {
            large[at / 4] = 1'000'000 + i;
            if (before) {
                *reinterpret_cast<volatile u8*>((reinterpret_cast<u64>(large) + at) / Page - 1) = 1;
            } else {
                Core::Pages::Mark(reinterpret_cast<u64>(large) + at, 4);
            }
            Core::Pages::epoch++;
        }
        expected[i] = large[at / 4];
        auto cs = Program(code, 12, 1, 0);
        const u64 from = before ? at : 0;
        const auto sharp = BufferSharp(large + from / 4, (Bytes - from) / 4 + (i % 3 == 0 ? 0 : i)), sharp_out = BufferSharp(&out[i * 64], 1);
        std::memcpy(&cs.user_data[0], sharp.data(), 16);
        cs.user_data[4] = static_cast<u32>(at - from);
        std::memcpy(&cs.user_data[8], sharp_out.data(), 16);
        ran &= pipelines.Dispatch(cs, {1, 1, 1}, gds);
        ctx.SubmitIfFull();
    }
    ctx.Settle(Web::Gpu::Why::Fence);
    u32 wrong = 0;
    for (u32 i = 0; i < Jobs; i++) {
        wrong += out[i * 64] != expected[i];
    }
    Check("kept-buffers: every job sees a large buffer as it was then", ran && wrong == 0);
    std::free(memory);
}

void TestResultsOnTheCard(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34040082, // v_lshlrev_b32 v2, 2, v0
            0xE0301000, 0x80000302, // buffer_load_dword v3, v2, s[0:3], 0 offen
            0xE0301000, 0x80010402, // buffer_load_dword v4, v2, s[4:7], 0 offen
            SWaitVm,
            0x4A060903, // v_add_i32 v3, vcc, v3, v4
            0xE0701000, 0x80020302, // buffer_store_dword v3, v2, s[8:11], 0 offen
            SEndpgm,
        },
        0x7e57000000000006ULL);
    constexpr u32 N = 64;
    constexpr size_t Bytes = 4 << 20;
    u32* const memory = static_cast<u32*>(std::aligned_alloc(Bytes, Bytes));
    std::memset(memory, 0, Bytes);
    Core::Pages::Mark(reinterpret_cast<u64>(memory), Bytes);
    u32 *const a = memory, *const b = memory + N, *const sum = memory + 2 * N, *const twice = memory + 4 * N, *const last = memory + 6 * N;
    for (u32 i = 0; i < N; i++) {
        a[i] = i;
        b[i] = 100;
    }
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    auto cs = Program(code, 12, N, 0);
    const auto add = [&](const u32* x, const u32* y, const u32* to, u32 length = 2 * N) {
        const auto sharp_x = BufferSharp(x, N), sharp_y = BufferSharp(y, N), sharp_to = BufferSharp(to, length);
        std::memcpy(&cs.user_data[0], sharp_x.data(), 16);
        std::memcpy(&cs.user_data[4], sharp_y.data(), 16);
        std::memcpy(&cs.user_data[8], sharp_to.data(), 16);
        return pipelines.Dispatch(cs, {1, 1, 1}, gds);
    };
    bool ran = add(a, b, sum);
    ran &= add(sum, sum, twice);
    const bool early = sum[1] == 0 && twice[1] == 0;
    for (u32 i = 0; i < N; i++) {
        b[i] = 1000;
        sum[N + i] = 7;
        twice[N + i] = 8;
    }
    Core::Pages::Mark(reinterpret_cast<u64>(b), N * 4);
    ran &= add(twice, b, last);
    ctx.Settle(Web::Gpu::Why::Fence);
    Check("results: nothing waited for them", ran && early);
    bool right = true, beside = true;
    for (u32 i = 0; i < N; i++) {
        right &= sum[i] == i + 100 && twice[i] == 2 * i + 200 && last[i] == 2 * i + 1200;
        beside &= sum[N + i] == 7 && twice[N + i] == 8 && last[N + i] == 0;
    }
    Check("results: each job saw the one before, and what the game wrote since", right);
    Check("results: what the game wrote beside them is still there", beside);

    u32 *const across = memory + 3 * 1024 - 32, *const before = across - N, *const later = memory + 8 * 1024;
    ran = add(a, a, across, 3 * 1024);
    ctx.Flush();
    for (u32 i = 0; i < N; i++) {
        before[i] = 3 * i;
    }
    Core::Pages::Mark(reinterpret_cast<u64>(before), N * 4);
    ran &= add(before, across, later);
    ctx.Settle(Web::Gpu::Why::Fence);
    right = true;
    for (u32 i = 0; i < N; i++) {
        right &= across[i] == 2 * i && later[i] == 5 * i;
    }
    Check("results: across the end of a page the game writes on", ran && right);

    ran = add(b, last, sum);
    ctx.Flush();
    Web::Signals signals;
    std::atomic<u32> told{0};
    bool there = false, second = false;
    signals.After(Web::Results::Pending().back().batch, [&] {
        there = sum[1] == 2202 && sum[N - 1] == 2 * (N - 1) + 2200;
        told = 1;
    });
    signals.After(0, [&] { second = told == 1; });
    const bool at_once = told == 0;
    signals.Wait();
    Check("signals: the game hears of a job when its results are there, without anyone waiting", ran && at_once && there && second);
}

void TestMoreBuffersThanAllowed(std::span<u32> gds) {
    constexpr u32 Buffers = 20, Rounds = 4, N = 64;
    std::vector<u32> body{0x34040082, 0x7E080280}; // v_lshlrev_b32 v2, 2, v0; v_mov_b32 v4, 0
    for (u32 i = 0; i < Buffers; i++) {
        body.insert(body.end(), {0xC0840100 | i * 4, SWaitLgkm, // s_load_dwordx4 s[8:11], s[0:1], i * 4
                                 0xE0301000, 0x80020302, SWaitVm, // buffer_load_dword v3, v2, s[8:11], 0 offen
                                 0x4A080904, 0x4A080704});
    }
    body.insert(body.end(), {0xE0701000, 0x80010402, SEndpgm}); // buffer_store_dword v4, v2, s[4:7], 0 offen
    const u32* code = Assemble(body, 0x7e57000000000014ULL);
    std::array<std::vector<u32>, Buffers> in;
    for (u32 i = 0; i < Buffers; i++) {
        in[i].resize(N * (1 + i * 7 % 5));
        std::iota(in[i].begin(), in[i].end(), 1000 * i);
        Core::Pages::Mark(reinterpret_cast<u64>(in[i].data()), in[i].size() * 4);
    }
    std::array<std::vector<u32>, Rounds> out, expected;
    alignas(16) static std::array<std::array<std::array<u32, 4>, Buffers>, Rounds> tables;
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    bool ran = true;
    for (u32 round = 0; round < Rounds; round++) {
        out[round].assign(N, 0);
        expected[round].assign(N, 0);
        const u32 result = round * 7 % Buffers;
        for (u32 i = 0; i < Buffers; i++) {
            if (round != 0 && i % 3 == round % 3) {
                in[i][5] += 77;
                Core::Pages::Mark(reinterpret_cast<u64>(&in[i][5]), 4);
            }
            const bool last = round != 0 && i == result;
            const auto sharp = last ? BufferSharp(out[round - 1].data(), N) : BufferSharp(in[i].data(), static_cast<u32>(in[i].size()));
            std::memcpy(&tables[round][i], sharp.data(), 16);
            for (u32 k = 0; k < N; k++) {
                expected[round][k] = expected[round][k] * 2 + (last ? expected[round - 1][k] : in[i][k]);
            }
        }
        Core::Pages::Mark(reinterpret_cast<u64>(&tables[round]), sizeof(tables[round]));
        Core::Pages::Mark(reinterpret_cast<u64>(out[round].data()), N * 4);
        Core::Pages::epoch++;
        auto cs = Program(code, 8, N, 0);
        const u64 table = reinterpret_cast<u64>(&tables[round]);
        std::memcpy(&cs.user_data[0], &table, 8);
        const auto sharp_out = BufferSharp(out[round].data(), N);
        std::memcpy(&cs.user_data[4], sharp_out.data(), 16);
        ran &= pipelines.Dispatch(cs, {1, 1, 1}, gds);
        ctx.SubmitIfFull();
    }
    ctx.Settle(Web::Gpu::Why::Fence);
    Check("bindings: a shader with more buffers than WebGPU allows reads all of them", ran && out == expected);
}

void TestJobsThatBringALot(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34020082, // v_lshlrev_b32 v1, 2, v0
            0xE0301000, 0x80000201, // buffer_load_dword v2, v1, s[0:3], 0 offen
            SWaitVm,
            0xE0701000, 0x80010201, // buffer_store_dword v2, v1, s[4:7], 0 offen
            SEndpgm,
        },
        0x7e57000000000019ULL);
    constexpr u32 Jobs = 12, Words = 8_MB / 4, Lanes = 64;
    std::vector<u32> in(size_t{Jobs} * Words), out(size_t{Jobs} * Lanes, 0xDEADBEEF);
    for (u32 i = 0; i < in.size(); i += 1021) {
        in[i] = i;
    }
    for (u32 job = 0; job < Jobs; job++) {
        std::iota(&in[size_t{job} * Words], &in[size_t{job} * Words] + Lanes, job * 1000);
    }
    Core::Pages::Mark(reinterpret_cast<u64>(in.data()), in.size() * 4);
    Core::Pages::Mark(reinterpret_cast<u64>(out.data()), out.size() * 4);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    bool ran = true;
    u64 largest = 0;
    for (u32 job = 0; job < Jobs; job++) {
        auto cs = Program(code, 8, Lanes, 0);
        const auto from = BufferSharp(&in[size_t{job} * Words], Words), to = BufferSharp(&out[size_t{job} * Lanes], Lanes);
        std::memcpy(&cs.user_data[0], from.data(), 16);
        std::memcpy(&cs.user_data[4], to.data(), 16);
        ran = pipelines.Dispatch(cs, {1, 1, 1}, gds) && ran;
        largest = std::max(largest, ctx.batch.Held());
    }
    ctx.Settle(Web::Gpu::Why::Fence);
    bool right = ran;
    for (u32 i = 0; i < out.size(); i++) {
        right = right && out[i] == i / Lanes * 1000 + i % Lanes;
    }
    std::printf("  12 jobs that bring 8 MB each: the largest batch had %u MB\n", static_cast<u32>(largest >> 20));
    Check("large jobs: a batch is sent before it holds much more than 16 MB", ran && largest > 0 && largest <= 32_MB);
    Check("large jobs: every one saw its own data", right);
}

void TestReadPastTheEnd(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0x34020082, // v_lshlrev_b32 v1, 2, v0
            0xE0301000, 0x80000201, // buffer_load_dword v2, v1, s[0:3], 0 offen
            SWaitVm,
            0xE0701000, 0x80010201, // buffer_store_dword v2, v1, s[4:7], 0 offen
            SEndpgm,
        },
        0x7e57000000000021ULL);
    constexpr u32 Lanes = 64, Size = 5, First = 1024 + 3;
    std::vector<u32> in(4096), out(Lanes, 0xDEADBEEF);
    std::iota(in.begin(), in.end(), 1000);
    Core::Pages::Mark(reinterpret_cast<u64>(in.data()), in.size() * 4);
    Core::Pages::Mark(reinterpret_cast<u64>(out.data()), out.size() * 4);
    auto cs = Program(code, 8, Lanes, 0);
    const auto from = BufferSharp(&in[First], Size), to = BufferSharp(out.data(), Lanes);
    std::memcpy(&cs.user_data[0], from.data(), 16);
    std::memcpy(&cs.user_data[4], to.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    bool right = pipelines.Dispatch(cs, {1, 1, 1}, gds);
    ctx.Settle(Web::Gpu::Why::Fence);
    for (u32 i = 0; i < Lanes; i++) {
        const u32 want = i < Size ? in[First + i] : 0;
        if (out[i] != want) {
            std::printf("  [%u] is %u, expected %u\n", i, out[i], want);
            right = false;
            break;
        }
    }
    Check("ends: past the end of a buffer there is 0, not what lies next to it", right);
}

void TestImagesInMemory(std::span<u32> gds) {
    constexpr u32 Side = 64, Bytes = Side * Side * 4;
    auto* const memory = static_cast<u8*>(std::aligned_alloc(64 * 1024, 256 * 1024));
    const auto fill = [](u8* at, u8 value, u32 size) {
        std::memset(at, value, size);
        Core::Pages::Mark(reinterpret_cast<u64>(at), size);
    };
    const auto image = [](const u8* at) {
        AmdGpu::Image t{};
        t.base_address = reinterpret_cast<u64>(at) >> 8;
        t.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
        t.num_format = static_cast<u64>(AmdGpu::NumberFormat::Unorm);
        t.width = t.height = t.pitch = Side - 1;
        t.dst_sel_x = 4;
        t.dst_sel_y = 5;
        t.dst_sel_z = 6;
        t.dst_sel_w = 7;
        t.tiling_index = static_cast<u64>(AmdGpu::TileMode::DisplayLinearAligned);
        t.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
        return t;
    };
    Web::Context ctx;
    u8 *const src = memory, *const dst = memory + 64 * 1024;
    fill(src, 0x11, Bytes);
    fill(src + Bytes, 0x22, Bytes);
    fill(dst, 0x33, 2 * Bytes);
    ctx.surfaces.StorageImage(ctx.batch, image(src), false, "texture_storage_2d<rgba8unorm, write>", "rgba8unorm");
    const bool copied = ctx.surfaces.Copy(ctx.batch, reinterpret_cast<VAddr>(dst), reinterpret_cast<VAddr>(src), 2 * Bytes);
    Check("images: a copy brings the image on the card, and what lies behind it in memory",
          copied && ctx.surfaces.At(reinterpret_cast<VAddr>(dst), Bytes) == Web::Surfaces::Holds::Surface && dst[Bytes] == 0x22 && dst[2 * Bytes - 1] == 0x22);
    Check("images: the old content in memory stays out of it", dst[0] == 0x33 && dst[Bytes - 1] == 0x33);

    u8* const read = memory + 128 * 1024;
    fill(read - 4096, 0x44, 4096 + Bytes);
    const auto commands = [&] {
        const size_t before = ctx.batch.NumCommands();
        Core::Pages::epoch++;
        ctx.surfaces.Texture(ctx.batch, image(read), false, "texture_2d<f32>");
        return ctx.batch.NumCommands() - before;
    };
    const bool sent = commands() == 2 && commands() == 0;
    fill(read - 64, 0x55, 64);
    const bool beside = commands() == 0;
    read[3] = 0x66;
    Core::Pages::Mark(reinterpret_cast<u64>(read) - 4, 4);
    const bool across = commands() == 1 && commands() == 0;
    read[Bytes - 1] = 0x77;
    Core::Pages::Mark(reinterpret_cast<u64>(read) + Bytes - 1, 1);
    Check("images: sent again if they changed, also by a store that began before them, and not for what is beside them",
          sent && beside && across && commands() == 1);

    static const u32* wipe = Assemble(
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
        0x7e57000000000022ULL);
    u32* const wiped = reinterpret_cast<u32*>(memory + 192 * 1024);
    fill(memory + 192 * 1024, 0x88, Bytes);
    std::array<float, 4> color{0.5f, 0.25f, 0.0f, 0.0f};
    Web::ComputePipelines pipelines{ctx};
    bool right = true;
    const auto check = [&](u32 want) {
        Core::Pages::Mark(reinterpret_cast<u64>(color.data()), sizeof(color));
        auto cs = Program(wipe, 8, 64, 0);
        const auto from = BufferSharp(color.data(), 1, 16, 14 ), to = BufferSharp(wiped, Side * Side, 4, 5 );
        std::memcpy(&cs.user_data[0], from.data(), 16);
        std::memcpy(&cs.user_data[4], to.data(), 16);
        right = pipelines.Dispatch(cs, {Side * Side / 128, 1, 1}, gds) && right;
        right = right && std::all_of(wiped, wiped + Side * Side, [&](u32 v) { return v == want; });
    };
    check(0x34003800);
    check(0x34003800);
    wiped[777] = 5;
    Core::Pages::Mark(reinterpret_cast<u64>(&wiped[777]), 4);
    check(0x34003800);
    color[0] = 1.0f;
    check(0x34003C00);
    Check("images: wiped in memory, again after a change, and in another color", right);
}

void TestWriteOneLane(std::span<u32> gds) {
    const u32* code = Assemble(
        {
            0xBE8903FF, 1234,       // s_mov_b32 s9, 1234
            0x4A0400C0,             // v_add_i32 v2, vcc, 64, v0
            0x04050A09,             // v_writelane_b32 v2, s9, 5
            0x34020082,             // v_lshlrev_b32 v1, 2, v0
            0xE0701000, 0x80000201, // buffer_store_dword v2, v1, s[0:3], 0 offen
            SEndpgm,
        },
        0x7e57000000000023ULL);
    constexpr u32 N = 64;
    std::vector<u32> out(N, 0xDEADBEEF);
    auto cs = Program(code, 4, N, 0);
    const auto sharp = BufferSharp(out.data(), N);
    std::memcpy(&cs.user_data[0], sharp.data(), 16);
    Web::Context ctx;
    Web::ComputePipelines pipelines{ctx};
    bool right = pipelines.Dispatch(cs, {1, 1, 1}, gds);
    ctx.Settle(Web::Gpu::Why::Fence);
    for (u32 i = 0; i < N; i++) {
        if (const u32 want = i == 5 ? 1234 : 64 + i; out[i] != want) {
            std::printf("  lane %u has %u, expected %u\n", i, out[i], want);
            right = false;
            break;
        }
    }
    Check("lanes: a value written into one is in that one", right);
}

void TestDetile() {
    u32 checked = 0, wrong = 0, linear_wrong = 0, pieces = 0, pieces_wrong = 0;
    for (u32 mode = 0; mode <= u32(AmdGpu::TileMode::Thick3DXThick); mode++) {
        for (const u32 bits : {8, 16, 32, 64, 128}) {
            for (const auto& [width, height, layers, levels] : {std::array{200u, 72u, 3u, 1u}, std::array{128u, 128u, 1u, 6u}, std::array{68u, 260u, 1u, 1u}}) {
                Web::SurfaceLayout layout;
                layout.tile_mode = static_cast<AmdGpu::TileMode>(mode);
                layout.array_mode = AmdGpu::GetArrayMode(layout.tile_mode);
                layout.num_bits = bits;
                layout.pitch = Common::AlignUp(width, 8u);
                layout.height = height;
                layout.layers = layers;
                layout.levels = levels;
                if (!layout.Compute()) {
                    continue;
                }
                std::vector<u8> tiled(layout.guest_size), fast(layout.guest_size), simple(layout.guest_size);
                u32 random = 12345;
                for (u8& v : tiled) {
                    v = static_cast<u8>((random = random * 1664525 + 1013904223) >> 24);
                }
                Web::Detile(layout, tiled.data(), fast.data());
                for (u32 level = 0; level < levels; level++) {
                    const u32 rows = layout.MipHeightElements(level), row = layout.MipPitchElements(level) * bits / 8, step = level % 2 ? 8 : 24;
                    for (u32 slice = 0; slice < layers; slice++) {
                        for (u32 first = 0; first < rows; first += step) {
                            const u32 count = std::min(step, rows - first);
                            std::vector<u8> some(count * row + 16, 0xEE);
                            Web::DetileRows(layout, level, slice, first, count, tiled.data(), some.data());
                            const u8* const all = fast.data() + layout.mips[level].offset + (u64{slice} * rows + first) * row;
                            pieces_wrong += std::memcmp(some.data(), all, count * row) != 0 || std::count(some.end() - 16, some.end(), 0xEE) != 16;
                            pieces++;
                        }
                    }
                }
                if (!layout.IsTiled()) {
                    linear_wrong += fast != tiled;
                    continue;
                }
                Web::DetileOneByOne(layout, tiled.data(), simple.data());
                checked++;
                if (fast != simple && wrong++ < 5) {
                    std::printf("  tile mode %u, %u bits, %ux%u, %u layers, %u levels\n", mode, bits, width, height, layers, levels);
                }
            }
        }
    }
    std::printf("%u layouts\n", checked);
    Check("detile: a tile at a time is the same as one by one", checked > 200 && wrong == 0);
    Check("detile: some rows at a time are the same as all at once", pieces > 2000 && pieces_wrong == 0 && linear_wrong == 0);
}

void TestMemoryComesBack() {
    std::vector<void*> blocks;
    blocks.reserve(1000);
    std::atomic<bool> full{false};
    std::thread other([&] {
        full.wait(false);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::free(blocks.front());
        blocks.front() = nullptr;
    });
    while (void* block = std::malloc(32_MB)) {
        blocks.push_back(block);
    }
    const double start = emscripten_get_now();
    full = true;
    full.notify_all();
    u8* volatile late = new u8[32_MB];
    late[0] = late[32_MB - 1] = 1;
    const double took = emscripten_get_now() - start;
    other.join();
    delete[] late;
    for (void* block : blocks) {
        std::free(block);
    }
    std::printf("%zu blocks of 32 MB, then %.0f ms\n", blocks.size(), took);
    Check("memory: waits when there is none for a moment", !blocks.empty() && took > 250);
}

} // namespace

// draw_test.cpp
void RunDrawTests();

int main() {
    Common::Log::Setup("gpu_tests.log"); // the page's console gets the emulator's log too
    // The page hands environment variables in as Module.shadps4Env (emscripten/pre.js), the way
    // shadps4_web's ?env= does; main runs on a pthread here, as in the emulator.
    const char* env = std::getenv("SHADPS4_GPU_TEST_ENV");
    Check("environment from the page reaches getenv", env && std::strcmp(env, "page") == 0);
    TestDetile();
    if (!Web::Gpu::Available()) {
        std::printf("GPU TESTS: no WebGPU device\n");
        return 2;
    }
    static std::array<u32, 0x10000 / 4> gds{};
    TestLdsExchange(gds);
    TestDivergentLoopWithBarrier(gds);
    TestScatterOverHugeBuffer(gds);
    TestLoopedStoresIntoHugeBuffer(gds);
    TestKeptBuffers(gds);
    TestLargeKeptBuffer(gds);
    TestResultsOnTheCard(gds);
    TestJobsThatBringALot(gds);
    TestReadPastTheEnd(gds);
    TestImagesInMemory(gds);
    TestWriteOneLane(gds);
    TestMoreBuffersThanAllowed(gds);
    RunDrawTests();
    TestMemoryComesBack();
    std::printf("GPU TESTS: %s\n", GcnTest::failures == 0 ? "PASS" : "FAIL");
    return GcnTest::failures == 0 ? 0 : 1;
}
