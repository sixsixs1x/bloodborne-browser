// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include "common/alignment.h"
#include "common/logging/log.h"
#include "core/cinnabar/pages.h"
#include "core/wasm_high_memory.h"
#include "video_core/renderer_web/web_resources.h"

namespace Web {

namespace {

namespace WGSL = Shader::Backend::WGSL;

// Larger guest buffers are bound truncated (WebGPU's own limit is lower on many adapters).
constexpr u64 MaxBindingSize = 256_MB;
// Linear memory ends here; guest addresses below it are host addresses.
constexpr u64 LinearMemoryEnd = 16_GB;

const char* AddressMode(AmdGpu::ClampMode mode) {
    switch (mode) {
    case AmdGpu::ClampMode::Wrap:
        return "repeat";
    case AmdGpu::ClampMode::Mirror:
        return "mirror-repeat";
    default:
        // WebGPU has no border colors or mirror-once.
        return "clamp-to-edge";
    }
}

const char* CompareFunction(u32 func) {
    static constexpr const char* names[] = {"never",   "less",      "equal",         "less-equal",
                                            "greater", "not-equal", "greater-equal", "always"};
    return names[func & 7];
}

Gpu::Json DescribeSampler(const AmdGpu::Sampler& s, bool comparison) {
    const auto filter = [](AmdGpu::Filter f) {
        return f == AmdGpu::Filter::Bilinear || f == AmdGpu::Filter::AnisoLinear ? "linear"
                                                                                  : "nearest";
    };
    const char* mag = filter(s.xy_mag_filter);
    const char* min = filter(s.xy_min_filter);
    const char* mip = s.mip_filter == AmdGpu::MipFilter::Linear ? "linear" : "nearest";
    float lod_min = std::min(s.MinLod(), 32.0f);
    float lod_max = std::max(lod_min, s.MaxLod());
    if (s.mip_filter == AmdGpu::MipFilter::None) {
        lod_max = lod_min; // base level only
    }
    Gpu::Json d{{"addressModeU", AddressMode(s.clamp_x)},
                {"addressModeV", AddressMode(s.clamp_y)},
                {"addressModeW", AddressMode(s.clamp_z)},
                {"magFilter", mag},
                {"minFilter", min},
                {"mipmapFilter", mip},
                {"lodMinClamp", lod_min},
                {"lodMaxClamp", lod_max}};
    const bool aniso = AmdGpu::IsAnisoFilter(s.xy_mag_filter) ||
                       AmdGpu::IsAnisoFilter(s.xy_min_filter);
    if (aniso && s.max_aniso.Value() != AmdGpu::AnisoRatio::One &&
        std::string_view(mag) == "linear" && std::string_view(min) == "linear" &&
        std::string_view(mip) == "linear") {
        d["maxAnisotropy"] = static_cast<u32>(s.MaxAniso());
    }
    if (comparison) {
        d["compare"] = CompareFunction(static_cast<u32>(s.depth_compare_func.Value()));
    }
    return d;
}

const std::string& SamplerDesc(const AmdGpu::Sampler& s, bool comparison) {
    static std::map<std::pair<std::array<u64, 2>, bool>, std::string> known;
    static_assert(sizeof(s) == sizeof(std::array<u64, 2>));
    const auto [it, first] = known.try_emplace({std::bit_cast<std::array<u64, 2>>(s), comparison});
    if (first) {
        it->second = DescribeSampler(s, comparison).dump();
    }
    return it->second;
}

} // namespace

std::string Entries::Text() const {
    std::string text;
    for (size_t at = 0; at < bytes.size();) {
        const auto take = [&](auto& value) {
            std::memcpy(&value, bytes.data() + at, sizeof(value));
            at += sizeof(value);
        };
        std::array<u32, 2> head;
        take(head);
        Gpu::Put(text, FMT_COMPILE(R"({}{{"b":{},)"), text.empty() ? "" : ",", head[0]);
        switch (const auto kind = static_cast<Kind>(head[1])) {
        case Kind::Starts:
        case Kind::Uploaded:
        case Kind::Kept: {
            u64 value;
            take(value);
            Gpu::Put(text, FMT_COMPILE(R"("{}":{}}})"), kind == Kind::Starts ? "dyn" : kind == Kind::Kept ? "kept" : "up", value);
            break;
        }
        case Kind::Range: {
            Range r;
            take(r);
            if (r.kept != 0) {
                Gpu::Put(text, FMT_COMPILE(R"("kept":{},)"), r.kept);
            }
            if (r.to != 0) {
                Gpu::Put(text, FMT_COMPILE(R"("to":{},)"), r.to);
            }
            Gpu::Put(text, FMT_COMPILE(R"("buf":[{},{}]}})"), r.offset, r.size);
            break;
        }
        case Kind::Image: {
            ImageBinding image;
            take(image);
            image.Put(text);
            text += '}';
            break;
        }
        case Kind::Sampler:
        case Kind::Comparison: {
            std::array<u64, 2> raw;
            take(raw);
            Gpu::Put(text, FMT_COMPILE(R"("samp":{}}})"), SamplerDesc(std::bit_cast<AmdGpu::Sampler>(raw), kind == Kind::Comparison));
            break;
        }
        }
    }
    return text;
}

Gpu::Json LayoutOf(const WGSL::Output& out) {
    using Kind = WGSL::Binding::Kind;
    Gpu::Json all = Gpu::Json::array();
    for (const auto& b : out.bindings) {
        if (b.is_shared) {
            continue;
        }
        Gpu::Json layout{{"b", b.binding}, {"type", b.wgsl_type}};
        if (b.kind == Kind::Buffer && b.is_starts) {
            layout["kind"] = "uniform";
        } else if (b.kind == Kind::Buffer) {
            layout["kind"] = "buffer";
            layout["writable"] = b.writable;
        } else if (b.kind == Kind::Sampler) {
            layout["kind"] = "sampler";
            layout["comparison"] = b.comparison;
        } else {
            layout["kind"] = b.kind == Kind::Texture ? "texture" : "storageTexture";
        }
        all.push_back(std::move(layout));
    }
    return all;
}

std::optional<u64> Uploads::Guest(Gpu::Batch& batch, VAddr address, u64 size) {
    const auto key = std::make_pair(address, size);
    if (const auto it = ranges.find(key); it != ranges.end()) {
        return it->second;
    }
    u64 offset;
    if (!Core::HighMemory::InRange(address)) {
        if (address + size > LinearMemoryEnd) {
            return std::nullopt;
        }
        if (Results::Missing(address, size)) {
            return 0;
        }
        offset = batch.Upload(reinterpret_cast<const void*>(address), size);
    } else {
        u8* dst;
        offset = batch.Allocate(size, &dst);
        using Core::HighMemory::kPageSize;
        for (u64 done = 0; done < size;) {
            const VAddr va = address + done;
            const u64 n = std::min(size - done, kPageSize - (va & (kPageSize - 1)));
            if (const u8* page = Core::HighMemory::Translate(va)) {
                std::memcpy(dst + done, page, n);
            } else {
                std::memset(dst + done, 0, n);
            }
            done += n;
        }
    }
    ranges.emplace(key, offset);
    longest = std::max<u64>(longest, size);
    return offset;
}

std::optional<u64> Uploads::Shared(Gpu::Batch& batch, VAddr address, u64 size) {
    const VAddr memory_end = __builtin_wasm_memory_size(0) * 65536ULL;
    if (Core::HighMemory::InRange(address) || address + size > memory_end) {
        return Guest(batch, address, size);
    }
    auto it = pieces.upper_bound(address);
    for (u32 back = 0; back < 3 && it != pieces.begin(); back++) {
        --it;
        if (address + size <= it->second.end) {
            const auto [end, offset, made] = it->second;
            if (!Core::Pages::Tracks(it->first, end - it->first) || Core::Pages::Changed(it->first, end - it->first) > made) {
                pieces.erase(it);
                break;
            }
            return offset + (address - it->first);
        }
    }
    const u64 page = size < 64_KB ? 4_KB : 64_KB;
    const VAddr start = Common::AlignDown(address, page);
    const VAddr end = std::min<u64>(Common::AlignUp(address + size, page), memory_end);
    if (Results::Missing(address, size)) {
        return 0;
    }
    const u32 made = Core::Pages::Tracks(start, end - start) ? (Core::Pages::Changed(start, end - start), Core::Pages::now) : 0;
    const u64 offset = batch.Upload(reinterpret_cast<const void*>(start), end - start);
    for (auto inside = pieces.lower_bound(start); inside != pieces.end() && inside->first < end;) {
        inside = inside->second.end <= end ? pieces.erase(inside) : std::next(inside);
    }
    pieces.insert_or_assign(start, Piece{end, offset, made});
    longest = std::max<u64>(longest, end - start);
    return offset + (address - start);
}

u64 Uploads::Host(Gpu::Batch& batch, const void* data, u64 size) {
    return batch.Upload(data, size);
}

void Uploads::Forget(VAddr address, u64 size) {
    const VAddr from = address - std::min<u64>(address, longest);
    for (auto it = ranges.lower_bound({from, 0}); it != ranges.end() && it->first.first < address + size;) {
        it = address < it->first.first + it->first.second ? ranges.erase(it) : std::next(it);
    }
    for (auto it = pieces.lower_bound(from); it != pieces.end() && it->first < address + size;) {
        it = address < it->second.end ? pieces.erase(it) : std::next(it);
    }
}

bool BindStage(Gpu::Batch& batch, Uploads& uploads, GuestBuffers& buffers, Surfaces& surfaces, const Shader::Info& info,
               const WGSL::Output& out, std::span<u32> gds, StageBindings& bindings,
               std::span<const float> clip_planes) {
    static const u32 null_buffer[4]{};
    const u64 max_size = std::min<u64>(MaxBindingSize, std::max<u64>(Gpu::GetFeatures().max_binding_size, 16));
    std::array<u32, 128> starts{};
    if (info.buffers.size() * 2 > starts.size()) {
        Gpu::LogOnce(true, fmt::format("WebGPU: shader {:#x} has {} buffers", info.pgm_hash, info.buffers.size()));
        return false;
    }
    for (const auto& b : out.bindings) {
        auto& entries = bindings.entries;
        switch (b.kind) {
        case WGSL::Binding::Kind::Buffer: {
            if (b.is_starts) {
                const u64 bytes = u64{b.resource} * 16;
                bindings.starts = static_cast<s64>(uploads.Host(batch, starts.data(), bytes));
                entries.Add(b.binding, Entries::Kind::Starts, bytes);
                break;
            }
            const auto& desc = info.buffers[b.resource];
            u64 offset = 0;
            u64 size = 0;
            std::optional<GuestBuffers::Place> kept;
            switch (desc.buffer_type) {
            case Shader::BufferType::Guest: {
                const auto sharp = desc.GetSharp(info);
                size = sharp.GetSize();
                if (sharp.base_address == 0 || size == 0) {
                    size = 0;
                    break;
                }
                if (sharp.base_address & 3) {
                    // The WGSL backend indexes buffers in dwords from the bound base.
                    Gpu::LogOnce(true, fmt::format("WebGPU: shader {:#x}: buffer at {:#x} isn't "
                                                 "dword aligned",
                                                 info.pgm_hash, u64(sharp.base_address)));
                    return false;
                }
                if (b.is_log) {
                    u8* list;
                    const u64 guest_size = size;
                    size = (1 + 2 * bindings.log_entries) * sizeof(u32);
                    offset = batch.Allocate(size, &list);
                    bindings.logs.push_back({offset, bindings.log_entries, sharp.base_address, guest_size});
                    break;
                }
                if (size > max_size) {
                    Gpu::LogOnce(false, fmt::format("WebGPU: buffer at {:#x} truncated from {} to {} "
                                                  "bytes",
                                                  u64(sharp.base_address), size, max_size));
                    size = max_size;
                }
                size = Common::AlignUp(size, 4);
                const bool result = b.writable && bindings.keep_results;
                if ((b.has_start && !b.in_uploads) || result) {
                    kept = buffers.Get(batch, sharp.base_address, size, result);
                }
                if (kept && result) {
                    offset = kept->offset;
                    bindings.results.emplace_back(sharp.base_address, size);
                    break;
                }
                const auto at = kept          ? std::optional{kept->offset}
                                : b.has_start ? uploads.Shared(batch, sharp.base_address, size)
                                            : uploads.Guest(batch, sharp.base_address, size);
                if (!at) {
                    Gpu::LogOnce(true, fmt::format("WebGPU: buffer at {:#x} is outside guest memory",
                                                 u64(sharp.base_address)));
                    return false;
                }
                offset = *at;
                if (b.writable) {
                    bindings.writebacks.push_back({offset, size, sharp.base_address});
                }
                break;
            }
            case Shader::BufferType::Flatbuf:
                size = std::max<u64>(4, info.flattened_ud_buf.size() * sizeof(u32));
                offset = uploads.Host(batch, info.flattened_ud_buf.data(),
                                      info.flattened_ud_buf.size() * sizeof(u32));
                break;
            case Shader::BufferType::ClipPlanes: {
                // Read only when the vertex stage lowers user clip planes (their distances
                // aren't a WebGPU output yet); otherwise any 6 x vec4 will do.
                static const float none[24]{};
                const auto planes = clip_planes.empty() ? std::span<const float>{none} : clip_planes;
                size = planes.size_bytes();
                offset = uploads.Host(batch, planes.data(), size);
                break;
            }
            case Shader::BufferType::GdsBuffer:
                size = gds.size_bytes();
                if (const VAddr address = reinterpret_cast<VAddr>(gds.data()); b.writable && bindings.keep_results) {
                    kept = buffers.Get(batch, address, size, true);
                    if (kept) {
                        offset = kept->offset;
                        bindings.results.emplace_back(address, size);
                        break;
                    }
                } else if (Results::Missing(address, size)) {
                    break;
                }
                offset = uploads.Host(batch, gds.data(), size);
                if (b.writable) {
                    bindings.writebacks.push_back({offset, size, reinterpret_cast<VAddr>(gds.data())});
                }
                break;
            default:
                Gpu::LogOnce(true, fmt::format("WebGPU: shader {:#x} uses buffer type {}",
                                             info.pgm_hash, u32(desc.buffer_type)));
                return false;
            }
            if (size == 0) {
                size = sizeof(null_buffer);
                offset = uploads.Host(batch, null_buffer, size);
            }
            if (b.has_start) {
                starts[b.resource * 2] = static_cast<u32>(offset / sizeof(u32));
                starts[b.resource * 2 + 1] = static_cast<u32>((size + 3) / sizeof(u32) - 1);
                if (!b.is_shared) {
                    entries.Add(b.binding, kept ? Entries::Kind::Kept : Entries::Kind::Uploaded, kept ? u64{kept->buffer} : u64{1});
                }
                break;
            }
            bindings.once |= !kept;
            entries.Add(b.binding, Entries::Kind::Range, Entries::Range{kept ? kept->buffer : 0, kept && b.writable ? bindings.results.back().first : 0, offset, size});
            break;
        }
        case WGSL::Binding::Kind::Texture: {
            const auto& desc = info.images[b.resource];
            entries.Add(b.binding, Entries::Kind::Image, surfaces.Texture(batch, desc.GetSharp(info), desc.is_array, b.wgsl_type));
            break;
        }
        case WGSL::Binding::Kind::StorageTexture: {
            const auto& desc = info.images[b.resource];
            // texture_storage_2d<FORMAT, access>
            const auto& type = b.wgsl_type;
            const size_t open = type.find('<');
            const std::string format = type.substr(open + 1, type.find(',') - open - 1);
            const auto image = surfaces.StorageImage(batch, desc.GetSharp(info), desc.is_array, type, format);
            if (!image) {
                return false;
            }
            entries.Add(b.binding, Entries::Kind::Image, *image);
            break;
        }
        case WGSL::Binding::Kind::Sampler: {
            const auto& desc = info.samplers[b.resource];
            entries.Add(b.binding, b.comparison ? Entries::Kind::Comparison : Entries::Kind::Sampler, std::bit_cast<std::array<u64, 2>>(desc.GetSharp(info)));
            break;
        }
        }
    }
    return true;
}

} // namespace Web
