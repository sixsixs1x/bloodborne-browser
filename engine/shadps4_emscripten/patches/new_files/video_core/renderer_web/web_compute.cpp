// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <vector>
#include "common/logging/log.h"
#include "core/cinnabar/pages.h"
#include "core/wasm_high_memory.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/renderer_web/web_compute.h"

namespace Web {

namespace WGSL = Shader::Backend::WGSL;

namespace {

// As PipelineCache::BuildRuntimeInfo does for HwStage::Compute.
void BuildRuntimeInfo(Shader::RuntimeInfo& info, const AmdGpu::ComputeProgram& cs) {
    info.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
    info.props.num_user_data = cs.settings.num_user_regs;
    info.props.num_allocated_vgprs = cs.settings.num_vgprs * 4;
    info.props.fp_denorm_mode32 = cs.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = cs.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = cs.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = cs.settings.fp_round_mode64;
    info.props.dx10_clamp = cs.settings.dx10_clamp;
    info.hw.cs.workgroup_size = {cs.num_thread_x.full, cs.num_thread_y.full, cs.num_thread_z.full};
    info.hw.cs.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(1), cs.IsTgidEnabled(2)};
    info.hw.cs.shared_memory_size = cs.SharedMemSize();
}

// Upstream's IsComputeMetaClear: a shader that writes render target metadata (CMASK/HTILE)
// without computing tiled addresses (no xor) is clearing it, and the dispatch is replaced by
// noting the clear.
bool IsMetaClear(MetaClears& meta, const Shader::Info& info) {
    for (const auto& desc : info.buffers) {
        if (!desc.IsSpecial() && !desc.is_written && meta.IsMeta(desc.GetSharp(info).base_address)) {
            return false;
        }
    }
    if (info.has_bitwise_xor) {
        return false;
    }
    for (const auto& desc : info.buffers) {
        if (!desc.IsSpecial() && desc.is_written && meta.Clear(desc.GetSharp(info).base_address)) {
            return true;
        }
    }
    return false;
}

bool TwoBuffers(const AmdGpu::ComputeProgram& cs, const std::array<u32, 3>& groups, const Shader::Info& info) {
    return cs.num_thread_x.full == 64 && groups[1] == 1 && groups[2] == 1 && info.images.empty() &&
           (info.buffers.size() == 2 ||
            (info.buffers.size() == 3 && info.buffers[2].buffer_type == Shader::BufferType::Flatbuf)) &&
           !info.buffers[0].IsSpecial() && !info.buffers[1].IsSpecial();
}

bool Element(const AmdGpu::Buffer& buffer, const std::array<float, 4>& color, std::array<float, 4>& in_memory,
             u64& bytes) {
    if (color == std::array<float, 4>{} && !std::signbit(color[0] + color[1] + color[2] + color[3]) &&
        (buffer.GetNumberFmt() == AmdGpu::NumberFormat::Float || buffer.GetNumberFmt() == AmdGpu::NumberFormat::Unorm)) {
        in_memory = color;
        bytes = 0;
        return true;
    }
    const std::array<u32, 4> order{buffer.dst_sel_x, buffer.dst_sel_y, buffer.dst_sel_z, buffer.dst_sel_w};
    const u32 parts = AmdGpu::NumComponents(buffer.GetDataFmt());
    in_memory = {0.0f, 0.0f, 0.0f, 1.0f};
    u32 seen = 0;
    for (u32 i = 0; i < 4; i++) {
        const u32 part = order[i] - u32(AmdGpu::CompSwizzle::Red);
        if (part < parts) {
            in_memory[part] = color[i];
            seen |= 1u << part;
        }
    }
    if (seen != (1u << parts) - 1) {
        return false;
    }
    bytes = 0;
    if (buffer.GetDataFmt() == AmdGpu::DataFormat::Format8_8_8_8 && buffer.GetNumberFmt() == AmdGpu::NumberFormat::Unorm) {
        for (u32 i = 0; i < 4; i++) {
            const u32 v = static_cast<u32>(std::floor(std::clamp(in_memory[i], 0.0f, 1.0f) * 255.0f + 0.5f));
            in_memory[i] = v / 255.0f;
            bytes |= u64{v} << (i * 8);
        }
        return true;
    }
    if ((buffer.GetDataFmt() == AmdGpu::DataFormat::Format16_16_16_16 || buffer.GetDataFmt() == AmdGpu::DataFormat::Format16_16) &&
        buffer.GetNumberFmt() == AmdGpu::NumberFormat::Float) {
        for (u32 i = 0; i < parts; i++) {
            const float a = std::fabs(in_memory[i]);
            const int e = a == 0.0f ? 0 : std::ilogb(a);
            const float m = std::ldexp(a, 10 - e);
            if (!(a <= 65504.0f) || (a != 0.0f && (e < -14 || m != std::floor(m)))) {
                return false;
            }
            const u32 half = a == 0.0f ? 0 : static_cast<u32>(e + 15) << 10 | (static_cast<u32>(m) - 1024);
            bytes |= u64{half | (std::signbit(in_memory[i]) ? 0x8000u : 0u)} << (i * 16);
        }
        return true;
    }
    return false;
}

bool IsImageClear(Context& ctx, const AmdGpu::ComputeProgram& cs, const std::array<u32, 3>& groups,
                  const Shader::Info& info) {
    if (!TwoBuffers(cs, groups, info)) {
        return false;
    }
    const auto& from = info.buffers[0];
    const auto& to = info.buffers[1];
    if (from.is_formatted || !to.is_formatted || from.is_written || !to.is_written) {
        return false;
    }
    const auto color_at = from.GetSharp(info), image = to.GetSharp(info);
    const u32 step = AmdGpu::NumBitsPerBlock(image.GetDataFmt()) / 8;
    if (color_at.GetSize() != 16 || groups[0] * 128ULL * step != image.GetSize() ||
        Core::HighMemory::InRange(color_at.base_address) || Core::HighMemory::InRange(image.base_address)) {
        return false;
    }
    std::array<float, 4> color, in_memory;
    std::memcpy(color.data(), reinterpret_cast<const void*>(u64(color_at.base_address)), sizeof(color));
    if (!Results::Pending().empty() && (Results::OnTheirWay(color_at.base_address, 16) || ctx.surfaces.OnTheirWay(image.base_address, image.GetSize()))) {
        ctx.Settle(Gpu::Why::Copy);
    }
    const char* how = "run";
    if (u64 bytes; Element(image, color, in_memory, bytes)) {
        if (ctx.surfaces.Clear(ctx.batch, image.base_address, image.GetSize(), image.GetDataFmt(), image.GetNumberFmt(), in_memory)) {
            how = "cleared";
        } else if (ctx.surfaces.At(image.base_address, image.GetSize()) == Surfaces::Holds::Memory) {
            struct Wiped {
                u64 size, bytes;
                u32 step, now;
            };
            static std::map<VAddr, Wiped> wiped;
            const VAddr at = image.base_address;
            const u64 size = image.GetSize();
            Wiped& last = wiped[at];
            how = "still filled";
            if (last.size != size || last.bytes != bytes || last.step != step || !Core::Pages::Tracks(at, size) || !Core::Pages::Same(at, size, last.now)) {
                for (u64 i = 0; i < size; i += step) {
                    std::memcpy(reinterpret_cast<u8*>(at) + i, &bytes, step);
                }
                ctx.uploads.Forget(at, size);
                ctx.surfaces.Invalidate(at, size);
                if (Core::Pages::Tracks(at, size)) {
                    Core::Pages::Changed(at, size);
                    last = {size, bytes, step, Core::Pages::now};
                }
                how = "filled in memory";
            }
        }
    }
    Gpu::LogOnce(false, fmt::format("WebGPU: shader {:#x} fills {:#x}, {} bytes, {} {}, with {} {} {} {}: {}", info.pgm_hash,
                                    u64(image.base_address), image.GetSize(), AmdGpu::NameOf(image.GetDataFmt()),
                                    AmdGpu::NameOf(image.GetNumberFmt()), color[0], color[1], color[2], color[3], how));
    return how[0] != 'r';
}

bool IsImageCopy(Context& ctx, const AmdGpu::ComputeProgram& cs, const std::array<u32, 3>& groups,
                 const Shader::Info& info) {
    if (!TwoBuffers(cs, groups, info) || !info.buffers[0].is_formatted || !info.buffers[1].is_formatted ||
        info.buffers[0].is_written == info.buffers[1].is_written) {
        return false;
    }
    const auto a = info.buffers[0].GetSharp(info), b = info.buffers[1].GetSharp(info);
    const auto &src = info.buffers[0].is_written ? b : a, &dst = info.buffers[0].is_written ? a : b;
    const u64 size = src.GetSize(), from = src.base_address, to = dst.base_address;
    if (dst.GetSize() != size || groups[0] * 256ULL != size || src.GetDataFmt() != dst.GetDataFmt() ||
        src.GetNumberFmt() != dst.GetNumberFmt() || src.DstSelect() != dst.DstSelect() || (from < to + size && to < from + size) ||
        Core::HighMemory::InRange(from) || Core::HighMemory::InRange(to)) {
        return false;
    }
    if (!Results::Pending().empty() && (ctx.surfaces.OnTheirWay(from, size) || ctx.surfaces.OnTheirWay(to, size))) {
        ctx.Settle(Gpu::Why::Copy);
    }
    const bool copied = ctx.surfaces.Copy(ctx.batch, to, from, size);
    if (copied) {
        ctx.uploads.Forget(to, size);
    }
    Gpu::LogOnce(false, fmt::format("WebGPU: shader {:#x} copies {:#x} to {:#x}, {} bytes: {}", info.pgm_hash, from, to, size,
                                    copied ? "copied directly" : "run"));
    return copied;
}

struct ScatterCopy {
    const u32* entries{};
    u32 count{};
    const u8* from{};
    u64 from_size{};
    u8* to{};
    u64 to_size{};
};

bool FindScatterCopy(const AmdGpu::ComputeProgram& cs, const std::array<u32, 3>& groups, const Shader::Info& info,
                     ScatterCopy& copy) {
    if (cs.num_thread_x.full != 64 || cs.num_thread_y.full != 1 || cs.num_thread_z.full != 1 || groups[1] != 1 ||
        groups[2] != 1 || !info.images.empty() || info.buffers.size() != 4 ||
        info.buffers[3].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }
    std::array<AmdGpu::Buffer, 3> b;
    for (u32 i = 0; i < 3; i++) {
        if (info.buffers[i].IsSpecial() || !info.buffers[i].is_formatted || info.buffers[i].is_written != (i == 2)) {
            return false;
        }
        b[i] = info.buffers[i].GetSharp(info);
        const u64 end = b[i].base_address + (i == 2 ? 0 : u64{b[i].GetSize()});
        if (b[i].base_address == 0 || (b[i].base_address & 3) != 0 || end > __builtin_wasm_memory_size(0) * 65536ULL) {
            return false;
        }
    }
    if (b[0].GetStride() != 12 || b[1].GetStride() != 4 || b[2].GetStride() != 4 ||
        b[1].GetDataFmt() != AmdGpu::DataFormat::Format32 || b[2].GetDataFmt() != AmdGpu::DataFormat::Format32 ||
        b[0].GetSize() < groups[0] * 12ULL) {
        return false;
    }
    copy = {reinterpret_cast<const u32*>(u64(b[0].base_address)), groups[0],
            reinterpret_cast<const u8*>(u64(b[1].base_address)),  b[1].GetSize(),
            reinterpret_cast<u8*>(u64(b[2].base_address)),        b[2].GetSize()};
    return true;
}

bool ForEachPiece(const ScatterCopy& copy, auto&& each) {
    const u64 memory = __builtin_wasm_memory_size(0) * 65536ULL - reinterpret_cast<u64>(copy.to);
    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 i = 0; i < copy.count; i++) {
            const u64 to = copy.entries[i * 3], from = copy.entries[i * 3 + 1], n = u64{copy.entries[i * 3 + 2]} + 1;
            if (pass == 1) {
                each(to, from, n);
            } else if (n > 64 || (from + n) * 4 > copy.from_size || (to + n) * 4 > std::min(copy.to_size, memory)) {
                return false;
            }
        }
    }
    return true;
}

struct Trust {
    u32 same{};
    bool different{};
    static constexpr u32 Enough = 8;

    using Writes = std::vector<std::pair<u32, u32>>;
    static std::optional<Writes> Direct(const ScatterCopy& copy) {
        Writes direct;
        const bool expected = ForEachPiece(copy, [&](u64 to, u64 from, u64 n) {
            for (u64 i = 0; i < n; i++) {
                u32 value;
                std::memcpy(&value, copy.from + (from + i) * 4, 4);
                direct.emplace_back(static_cast<u32>(to + i), value);
            }
        });
        return expected ? std::optional{std::move(direct)} : std::nullopt;
    }
    void Compare(std::optional<Writes>& expected, const std::vector<u32>& list, u64 hash) {
        Writes card, direct = expected.value_or(Writes{});
        for (u64 i = 0; i < list[0]; i++) {
            card.emplace_back(list[1 + 2 * i], list[2 + 2 * i]);
        }
        std::ranges::sort(card);
        std::ranges::sort(direct);
        if (expected.has_value() && card == direct) {
            if (++same == Enough) {
                LOG_INFO(Render, "WebGPU: shader {:#x} only copies pieces of memory: done directly from now on", hash);
            }
        } else {
            different = true;
            LOG_WARNING(Render, "WebGPU: shader {:#x} looks like it copies pieces of memory, but does not", hash);
        }
    }
    bool Yes() const {
        return !different && same >= Enough;
    }
};

constexpr u64 LogAbove = 16_MB;

u64 LogEntries(const Shader::Info& info, const std::vector<u32>& stores, u64 threads, bool any_size) {
    u64 entries = 0;
    bool large = any_size;
    for (size_t i = 0; i < stores.size(); i++) {
        entries = std::max(entries, threads * stores[i]);
        large |= stores[i] != 0 && info.buffers[i].GetSharp(info).GetSize() > LogAbove;
    }
    return large ? entries : 0;
}

void ApplyLog(Context& ctx, const WriteLog& log, const std::vector<u32>& list) {
    std::vector<u32> written;
    written.reserve(list[0]);
    for (u64 i = 0; i < list[0]; i++) {
        const u64 index = list[1 + 2 * i];
        const VAddr at = log.address + index * sizeof(u32);
        if ((index + 1) * sizeof(u32) > log.size || at + sizeof(u32) > __builtin_wasm_memory_size(0) * 65536ULL) {
            continue;
        }
        std::memcpy(reinterpret_cast<void*>(at), &list[2 + 2 * i], sizeof(u32));
        written.push_back(static_cast<u32>(index));
    }
    std::ranges::sort(written);
    for (size_t i = 0; i < written.size();) {
        size_t end = i + 1;
        while (end < written.size() && written[end] <= written[end - 1] + 1) {
            end++;
        }
        const u64 size = (u64{written[end - 1]} - written[i] + 1) * sizeof(u32);
        ctx.uploads.Forget(log.address + u64{written[i]} * sizeof(u32), size);
        ctx.surfaces.Invalidate(log.address + u64{written[i]} * sizeof(u32), size);
        i = end;
    }
}

} // namespace

ComputePipelines::ComputePipelines(Context& context) : ctx{context} {}
ComputePipelines::~ComputePipelines() = default;

bool ComputePipelines::Dispatch(const AmdGpu::ComputeProgram& cs, std::array<u32, 3> groups,
                                std::span<u32> gds, u64 log_entries, bool keep_results) {
    if (!Gpu::Available() || groups[0] == 0 || groups[1] == 0 || groups[2] == 0) {
        return false;
    }
    ctx.SubmitIfFull();
    static RuntimeInfoStorage runtime_storage;
    auto& runtime_info = runtime_storage.Get();
    BuildRuntimeInfo(runtime_info, cs);
    const auto params = AmdGpu::GetParams(cs);
    const auto shader = ctx.shaders.Get(Shader::HwStage::Compute, Shader::SwStage::Compute,
                                        params, runtime_info);
    if (shader.perm == nullptr) {
        return false;
    }
    if (IsMetaClear(ctx.meta, *shader.info) || IsImageClear(ctx, cs, groups, *shader.info) ||
        IsImageCopy(ctx, cs, groups, *shader.info)) {
        return true;
    }
    ScatterCopy copy;
    const bool scatter = FindScatterCopy(cs, groups, *shader.info, copy);
    if (scatter && !Results::Pending().empty()) {
        bool there = !Results::OnTheirWay(reinterpret_cast<VAddr>(copy.entries), copy.count * 12ULL) &&
                     !Results::OnTheirWay(reinterpret_cast<VAddr>(copy.from), copy.from_size);
        u64 low = ~0ull, high = 0;
        there = there && ForEachPiece(copy, [&](u64 to, u64, u64 n) {
                    low = std::min(low, to * 4);
                    high = std::max(high, (to + n) * 4);
                });
        if (there && Results::OnTheirWay(reinterpret_cast<VAddr>(copy.to) + low, high - low)) {
            ForEachPiece(copy, [&](u64 to, u64, u64 n) { there = there && !Results::OnTheirWay(reinterpret_cast<VAddr>(copy.to) + to * 4, n * 4); });
        }
        if (!there) {
            ctx.Settle(Gpu::Why::Pieces);
        }
    }
    static std::map<u64, Trust> trusted;
    Trust* const trust = scatter ? &trusted[shader.info->pgm_hash] : nullptr;
    if (scatter && trust->Yes() && ForEachPiece(copy, [&](u64 to, u64 from, u64 n) {
            std::memcpy(copy.to + to * 4, copy.from + from * 4, n * 4);
            Core::Pages::Mark(reinterpret_cast<VAddr>(copy.to) + to * 4, n * 4);
        })) {
        ctx.uploads.NewWork();
        Core::Pages::epoch++;
        return true;
    }
    StageBindings bindings;
    const u64 threads = u64{groups[0]} * groups[1] * groups[2] * cs.num_thread_x.full * cs.num_thread_y.full *
                        cs.num_thread_z.full;
    bindings.log_entries = std::max(log_entries, LogEntries(*shader.info, shader.perm->out.log_stores, threads, scatter && !trust->different));
    const auto& out = bindings.log_entries ? shader.perm->logged : shader.perm->out;
    bindings.keep_results = keep_results && bindings.log_entries == 0;
    const bool bound = BindStage(ctx.batch, ctx.uploads, ctx.buffers, ctx.surfaces, *shader.info, out, gds, bindings);
    if (Results::wanted) {
        Gpu::LogOnce(false, fmt::format("WebGPU: a job with shader {:#x} reads {} bytes at {:#x} in memory before they are there", shader.info->pgm_hash,
                                        Results::asked.size, Results::asked.address));
        ctx.Settle(Gpu::Why::Job);
        return Dispatch(cs, groups, gds, log_entries, keep_results);
    }
    if (!bound) {
        return false;
    }
    if (std::ranges::sort(bindings.results); std::ranges::adjacent_find(bindings.results, [](const auto& a, const auto& b) {
            return a.first + a.second > b.first; }) != bindings.results.end()) {
        return Dispatch(cs, groups, gds, log_entries, false);
    }
    Add(out, bindings, fmt::format(R"("count":[{},{},{}])", groups[0], groups[1], groups[2]));
    for (const auto& [address, size] : bindings.results) {
        ctx.buffers.Written(ctx.batch, address, size);
    }
    if (bindings.writebacks.empty() && bindings.logs.empty()) {
        return true;
    }

    // Results land in linear memory directly, or in a copy scattered into the translated high
    // region (core/wasm_high_memory.h) afterwards.
    std::vector<std::pair<const Writeback*, std::vector<u8>>> high;
    for (const auto& wb : bindings.writebacks) {
        u64 ptr = wb.address;
        if (Core::HighMemory::InRange(wb.address)) {
            auto& copy = high.emplace_back(&wb, std::vector<u8>(wb.size)).second;
            ptr = reinterpret_cast<u64>(copy.data());
        }
        ctx.batch.Add({{"op", "readBuffer"}, {"offset", wb.offset}, {"size", wb.size},
                       {"ptr", ptr}});
    }
    std::vector<std::vector<u32>> lists;
    lists.reserve(bindings.logs.size());
    for (const auto& log : bindings.logs) {
        auto& list = lists.emplace_back(1 + 2 * log.entries);
        ctx.batch.Add({{"op", "readBuffer"}, {"offset", log.offset}, {"size", list.size() * sizeof(u32)},
                       {"ptr", reinterpret_cast<u64>(list.data())}});
    }
    auto direct = scatter && !trust->different ? Trust::Direct(copy) : std::nullopt;
    const bool ok = ctx.Submit(true, bindings.logs.empty() ? Gpu::Why::Job : Gpu::Why::List);
    for (const auto& wb : bindings.writebacks) {
        Core::Pages::Wrote(wb.address, wb.size);
    }
    u64 needed = 0;
    for (const auto& list : lists) {
        needed = std::max<u64>(needed, list[0]);
    }
    if (ok && needed > bindings.log_entries) {
        if (bindings.writebacks.empty() && shader.info->images.empty()) {
            return Dispatch(cs, groups, gds, needed, keep_results);
        }
        Gpu::LogOnce(true, fmt::format("WebGPU: shader {:#x} writes {} dwords, more than the {} there is room for",
                                       shader.info->pgm_hash, needed, bindings.log_entries));
        return false;
    }
    if (ok && scatter && !trust->different && lists.size() == 1) {
        trust->Compare(direct, lists[0], shader.info->pgm_hash);
    }
    for (size_t i = 0; ok && i < lists.size(); i++) {
        ApplyLog(ctx, bindings.logs[i], lists[i]);
    }
    for (const auto& [wb, copy] : high) {
        using Core::HighMemory::kPageSize;
        for (u64 done = 0; ok && done < wb->size;) {
            const VAddr va = wb->address + done;
            const u64 n = std::min(wb->size - done, kPageSize - (va & (kPageSize - 1)));
            if (u8* page = Core::HighMemory::Translate(va)) {
                std::memcpy(page, copy.data() + done, n);
            }
            done += n;
        }
    }
    return ok;
}

void ComputePipelines::Add(const WGSL::Output& out, const StageBindings& bindings, std::string_view count) {
    const auto [pipeline, first] = pipelines.try_emplace(&out);
    if (first) {
        auto& objects = GetPageObjects();
        pipeline->second = objects.Pipeline(ctx.batch, {{"kind", "compute"}, {"module", objects.Module(out.code)}, {"layouts", {LayoutOf(out)}}});
    }
    ctx.batch.AddText(fmt::format(R"({{"op":"dispatch","pipeline":{},"groups":[[{}]],"at":[{}],{}}})", pipeline->second, bindings.entries.Text(), bindings.starts, count));
}

bool ComputePipelines::DispatchIndirect(const AmdGpu::ComputeProgram& cs, VAddr arguments, std::span<u32> gds) {
    ctx.SubmitIfFull();
    static RuntimeInfoStorage runtime_storage;
    auto& runtime_info = runtime_storage.Get();
    BuildRuntimeInfo(runtime_info, cs);
    const auto shader = ctx.shaders.Get(Shader::HwStage::Compute, Shader::SwStage::Compute, AmdGpu::GetParams(cs), runtime_info);
    if (!Gpu::Available() || shader.perm == nullptr || LogEntries(*shader.info, shader.perm->out.log_stores, 1, false) != 0) {
        return false;
    }
    StageBindings bindings;
    bindings.keep_results = true;
    if (!BindStage(ctx.batch, ctx.uploads, ctx.buffers, ctx.surfaces, *shader.info, shader.perm->out, gds, bindings) || Results::wanted ||
        !bindings.writebacks.empty()) {
        return false;
    }
    std::ranges::sort(bindings.results);
    for (size_t i = 1; i < bindings.results.size(); i++) {
        if (bindings.results[i - 1].first + bindings.results[i - 1].second > bindings.results[i].first) {
            return false;
        }
    }
    const auto place = ctx.buffers.Get(ctx.batch, arguments, 3 * sizeof(u32));
    if (!place) {
        return false;
    }
    Add(shader.perm->out, bindings, fmt::format(R"("indirect":[{},{}])", place->buffer, place->offset));
    for (const auto& [address, size] : bindings.results) {
        ctx.buffers.Written(ctx.batch, address, size);
    }
    return true;
}

} // namespace Web
