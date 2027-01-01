// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <set>
#include <deque>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <xxhash.h>
#include "common/alignment.h"
#include "common/logging/log.h"
#include "core/wasm_high_memory.h"
#include "core/cinnabar/guest_buffers.h"
#include "core/cinnabar/pages.h"
#include "video_core/renderer_web/web_surfaces.h"

namespace Web {
namespace Pages = Core::Pages;

namespace {

using AmdGpu::DataFormat;
using AmdGpu::NumberFormat;
using Conversion = HostFormat::Conversion;

constexpr u64 LinearMemoryEnd = 16_GB;

// Guest memory for [address, address + size): linear memory directly, or gathered from the
// translated high region (core/wasm_high_memory.h) into `scratch`.
const u8* GuestBytes(VAddr address, u64 size, std::vector<u8>& scratch) {
    if (!Core::HighMemory::InRange(address)) {
        return address + size <= LinearMemoryEnd ? reinterpret_cast<const u8*>(address) : nullptr;
    }
    using Core::HighMemory::kPageSize;
    scratch.assign(size, 0);
    for (u64 offset = 0; offset < size;) {
        const VAddr va = address + offset;
        const u64 n = std::min(size - offset, kPageSize - (va & (kPageSize - 1)));
        if (const u8* page = Core::HighMemory::Translate(va)) {
            std::memcpy(&scratch[offset], page, n);
        }
        offset += n;
    }
    return scratch.data();
}

HostFormat Make(const char* format, u32 guest_bytes, char sample_type,
                Conversion conversion = Conversion::None, u32 host_bytes = 0, u32 components = 0) {
    return HostFormat{format,     guest_bytes, host_bytes ? host_bytes : guest_bytes,
                      components, conversion,  false,
                      sample_type};
}

u16 FloatToHalf(float f) {
    const u32 x = std::bit_cast<u32>(f);
    const u32 sign = (x >> 16) & 0x8000;
    const s32 exp = static_cast<s32>((x >> 23) & 0xFF) - 127 + 15;
    u32 mant = x & 0x7FFFFF;
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<u16>(sign);
        }
        mant |= 0x800000;
        return static_cast<u16>(sign | (mant >> (14 - exp)));
    }
    if (exp >= 31) {
        return static_cast<u16>(sign | 0x7C00);
    }
    return static_cast<u16>(sign | (exp << 10) | (mant >> 13));
}

// Rewrites `count` guest elements at `src` into host elements at `dst`.
void Convert(const HostFormat& host, const u8* src, u8* dst, u64 count) {
    const auto expand = [](u32 v, u32 bits) {
        return static_cast<u8>((v * 255u + ((1u << bits) - 1) / 2) / ((1u << bits) - 1));
    };
    switch (host.conversion) {
    case Conversion::None:
        std::memcpy(dst, src, count * host.guest_bytes);
        return;
    case Conversion::Unsupported:
        for (u64 i = 0; i < count; i++) {
            const u32 magenta = 0xFFFF00FFu;
            std::memcpy(dst + i * 4, &magenta, 4);
        }
        return;
    case Conversion::R5G6B5:
    case Conversion::A1R5G5B5:
    case Conversion::B4G4R4A4:
        for (u64 i = 0; i < count; i++) {
            u16 v;
            std::memcpy(&v, src + i * 2, 2);
            u8* o = dst + i * 4;
            if (host.conversion == Conversion::R5G6B5) {
                o[0] = expand(v >> 11, 5), o[1] = expand((v >> 5) & 63, 6), o[2] = expand(v & 31, 5);
                o[3] = 255;
            } else if (host.conversion == Conversion::A1R5G5B5) {
                o[0] = expand((v >> 10) & 31, 5), o[1] = expand((v >> 5) & 31, 5);
                o[2] = expand(v & 31, 5), o[3] = (v >> 15) ? 255 : 0;
            } else {
                o[0] = expand((v >> 4) & 15, 4), o[1] = expand((v >> 8) & 15, 4);
                o[2] = expand(v >> 12, 4), o[3] = expand(v & 15, 4);
            }
        }
        return;
    case Conversion::Norm16ToHalf:
    case Conversion::Snorm8ToHalf: {
        const bool is16 = host.conversion == Conversion::Norm16ToHalf;
        const bool is_signed = host.signed_source;
        const u32 comps = host.components;
        const u32 host_comps = host.host_bytes / 2;
        for (u64 i = 0; i < count; i++) {
            for (u32 c = 0; c < host_comps; c++) {
                float f = c == 3 ? 1.0f : 0.0f;
                if (c < comps) {
                    if (is16) {
                        u16 v;
                        std::memcpy(&v, src + (i * comps + c) * 2, 2);
                        f = is_signed ? std::max(static_cast<s16>(v) / 32767.0f, -1.0f)
                                      : v / 65535.0f;
                    } else {
                        const s8 v = static_cast<s8>(src[i * comps + c]);
                        f = std::max(v / 127.0f, -1.0f);
                    }
                }
                const u16 h = FloatToHalf(f);
                std::memcpy(dst + (i * host_comps + c) * 2, &h, 2);
            }
        }
        return;
    }
    case Conversion::Rgb32ToRgba32: {
        const u32 one = host.sample_type == 'f' ? std::bit_cast<u32>(1.0f) : 1u;
        for (u64 i = 0; i < count; i++) {
            std::memcpy(dst + i * 16, src + i * 12, 12);
            std::memcpy(dst + i * 16 + 12, &one, 4);
        }
        return;
    }
    case Conversion::Srgb8ToRgba8:
        for (u64 i = 0; i < count; i++) {
            u8* o = dst + i * 4;
            o[0] = src[i * host.components];
            o[1] = host.components > 1 ? src[i * host.components + 1] : 0;
            o[2] = 0;
            o[3] = 255;
        }
        return;
    }
}

const char* DimensionIn(const std::string& wgsl_type) {
    if (wgsl_type.find("cube_array") != std::string::npos) {
        return "cube-array";
    }
    if (wgsl_type.find("cube") != std::string::npos) {
        return "cube";
    }
    if (wgsl_type.find("2d_array") != std::string::npos) {
        return "2d-array";
    }
    if (wgsl_type.find("3d") != std::string::npos) {
        return "3d";
    }
    return "2d";
}

char SampleTypeIn(const std::string& wgsl_type) {
    if (wgsl_type.starts_with("texture_depth")) {
        return 'd';
    }
    if (wgsl_type.find("<u32") != std::string::npos) {
        return 'u';
    }
    if (wgsl_type.find("<i32") != std::string::npos) {
        return 's';
    }
    return 'f';
}

struct Declared {
    std::string type;
    const char* dimension;
    char sample_type;
    bool multisampled;
};
const Declared& Declares(const std::string& wgsl_type) {
    static std::deque<Declared> known;
    for (const auto& d : known) {
        if (d.type == wgsl_type) {
            return d;
        }
    }
    return known.emplace_back(wgsl_type, DimensionIn(wgsl_type), SampleTypeIn(wgsl_type), wgsl_type.find("multisampled") != std::string::npos);
}
const char* ViewDimension(const std::string& wgsl_type) {
    return Declares(wgsl_type).dimension;
}
char DeclaredSampleType(const std::string& wgsl_type) {
    return Declares(wgsl_type).sample_type;
}

std::array<char, 4> OrderOf(const AmdGpu::Image& sharp, const std::string& wgsl_type) {
    std::array<char, 4> order;
    std::ranges::transform(sharp.DstSelect().array, order.begin(), [](AmdGpu::CompSwizzle c) {
        switch (c) {
        case AmdGpu::CompSwizzle::Zero:
            return '0';
        case AmdGpu::CompSwizzle::One:
            return '1';
        case AmdGpu::CompSwizzle::Red:
            return 'r';
        case AmdGpu::CompSwizzle::Green:
            return 'g';
        case AmdGpu::CompSwizzle::Blue:
            return 'b';
        default:
            return 'a';
        }
    });
    return DeclaredSampleType(wgsl_type) == 'd' || order == std::array{'r', 'g', 'b', 'a'} ? std::array<char, 4>{} : order;
}

ImageBinding Dummy(const std::string& wgsl_type, std::array<char, 4> order) {
    const auto& d = Declares(wgsl_type);
    ImageBinding blank;
    blank.blank = d.sample_type;
    blank.multisampled = d.multisampled;
    blank.dimension = d.dimension;
    blank.order = order;
    return blank;
}

} // namespace

const char* Lasting(const std::string& text) {
    static std::set<std::string> known;
    return known.insert(text).first->c_str();
}

void ImageBinding::Put(std::string& to) const {
    if (blank != 0) {
        Gpu::Put(to, FMT_COMPILE(R"("dummy":"{}","dimension":"{}","multisampled":{},"order":"{}")"), blank, dimension, multisampled != 0, OrderText());
        return;
    }
    Gpu::Put(to, FMT_COMPILE(R"({}"tex":{}{})"), storage ? R"("storage":true,)" : "", tex, depth_as_color ? R"(,"depthAsColor":true)" : "");
    if (as_format != nullptr) {
        Gpu::Put(to, FMT_COMPILE(R"(,"reinterpret":{{"format":"{}","bytes":{},"texels":{}}})"), as_format, as_bytes, as_texels);
    }
    if (copy_width != 0) {
        Gpu::Put(to, FMT_COMPILE(R"(,"copy":[{},{}])"), copy_width, copy_height);
    }
    Gpu::Put(to, FMT_COMPILE(R"(,"view":{{"dimension":"{}")"), dimension);
    if (part) {
        Gpu::Put(to, FMT_COMPILE(R"(,"baseMipLevel":{},"mipLevelCount":{},"baseArrayLayer":{},"arrayLayerCount":{})"), level, levels, layer, layers);
    }
    if (format != nullptr) {
        Gpu::Put(to, FMT_COMPILE(R"(,"format":"{}")"), format);
    }
    if (order[0] != 0) {
        Gpu::Put(to, FMT_COMPILE(R"(,"swizzle":"{}")"), OrderText());
    }
    to += depth_only ? R"(,"aspect":"depth-only"})" : "}";
}

std::string_view ImageBinding::OrderText() const {
    return order[0] != 0 ? std::string_view(order.data(), order.size()) : "rgba";
}

HostFormat ToHostFormat(DataFormat dfmt, NumberFormat nfmt, bool rt) {
    const bool sint = nfmt == NumberFormat::Sint;
    const bool uint = nfmt == NumberFormat::Uint;
    const bool snorm = nfmt == NumberFormat::Snorm;
    const char st = sint ? 's' : uint ? 'u' : 'f';
    const auto norm16 = [&](const char* f16, u32 comps) {
        HostFormat h = Make(f16, comps * 2, 'f', Conversion::Norm16ToHalf, comps * 2, comps);
        h.signed_source = snorm;
        return h;
    };
    HostFormat h;
    switch (dfmt) {
    case DataFormat::Format8:
        if (nfmt == NumberFormat::Srgb) {
            h = Make("rgba8unorm-srgb", 1, 'f', Conversion::Srgb8ToRgba8, 4, 1);
        } else if (snorm && rt) {
            h = Make("r16float", 1, 'f', Conversion::Snorm8ToHalf, 2, 1);
        } else {
            h = Make(sint ? "r8sint" : uint ? "r8uint" : snorm ? "r8snorm" : "r8unorm", 1, st);
        }
        break;
    case DataFormat::Format8_8:
        if (nfmt == NumberFormat::Srgb) {
            h = Make("rgba8unorm-srgb", 2, 'f', Conversion::Srgb8ToRgba8, 4, 2);
        } else if (snorm && rt) {
            h = Make("rg16float", 2, 'f', Conversion::Snorm8ToHalf, 4, 2);
        } else {
            h = Make(sint ? "rg8sint" : uint ? "rg8uint" : snorm ? "rg8snorm" : "rg8unorm", 2, st);
        }
        break;
    case DataFormat::Format8_8_8_8:
        if (snorm && rt) {
            h = Make("rgba16float", 4, 'f', Conversion::Snorm8ToHalf, 8, 4);
        } else {
            h = Make(sint                          ? "rgba8sint"
                     : uint                        ? "rgba8uint"
                     : snorm                       ? "rgba8snorm"
                     : nfmt == NumberFormat::Srgb ? "rgba8unorm-srgb"
                                                   : "rgba8unorm",
                     4, st);
        }
        break;
    case DataFormat::Format16:
        h = sint || uint ? Make(sint ? "r16sint" : "r16uint", 2, st)
            : nfmt == NumberFormat::Float ? Make("r16float", 2, 'f')
                                          : norm16("r16float", 1);
        break;
    case DataFormat::Format16_16:
        h = sint || uint ? Make(sint ? "rg16sint" : "rg16uint", 4, st)
            : nfmt == NumberFormat::Float ? Make("rg16float", 4, 'f')
                                          : norm16("rg16float", 2);
        break;
    case DataFormat::Format16_16_16_16:
        h = sint || uint ? Make(sint ? "rgba16sint" : "rgba16uint", 8, st)
            : nfmt == NumberFormat::Float ? Make("rgba16float", 8, 'f')
                                          : norm16("rgba16float", 4);
        break;
    case DataFormat::Format32:
        h = Make(sint ? "r32sint" : uint ? "r32uint" : "r32float", 4, st);
        break;
    case DataFormat::Format32_32:
        h = Make(sint ? "rg32sint" : uint ? "rg32uint" : "rg32float", 8, st);
        break;
    case DataFormat::Format32_32_32:
        h = Make(sint ? "rgba32sint" : uint ? "rgba32uint" : "rgba32float", 12, st,
                 Conversion::Rgb32ToRgba32, 16);
        break;
    case DataFormat::Format32_32_32_32:
        h = Make(sint ? "rgba32sint" : uint ? "rgba32uint" : "rgba32float", 16, st);
        break;
    case DataFormat::Format10_11_11:
        if (rt && !Gpu::GetFeatures().rg11b10_renderable) {
            // Rendered as f16 instead; the guest's initial content can't be carried over.
            h = Make("rgba16float", 4, 'f', Conversion::Unsupported, 8);
        } else {
            h = Make("rg11b10ufloat", 4, 'f');
        }
        break;
    case DataFormat::Format2_10_10_10:
        h = Make(uint ? "rgb10a2uint" : "rgb10a2unorm", 4, uint ? 'u' : 'f');
        break;
    case DataFormat::Format5_9_9_9:
        h = Make("rgb9e5ufloat", 4, 'f');
        break;
    case DataFormat::Format5_6_5:
        h = Make("rgba8unorm", 2, 'f', Conversion::R5G6B5, 4);
        break;
    case DataFormat::Format1_5_5_5:
        h = Make("rgba8unorm", 2, 'f', Conversion::A1R5G5B5, 4);
        break;
    case DataFormat::Format4_4_4_4:
        h = Make("rgba8unorm", 2, 'f', Conversion::B4G4R4A4, 4);
        break;
    case DataFormat::FormatBc1:
    case DataFormat::FormatBc2:
    case DataFormat::FormatBc3:
    case DataFormat::FormatBc4:
    case DataFormat::FormatBc5:
    case DataFormat::FormatBc6:
    case DataFormat::FormatBc7: {
        const bool srgb = nfmt == NumberFormat::Srgb;
        const char* name = nullptr;
        u32 bytes = 16;
        switch (dfmt) {
        case DataFormat::FormatBc1:
            name = srgb ? "bc1-rgba-unorm-srgb" : "bc1-rgba-unorm";
            bytes = 8;
            break;
        case DataFormat::FormatBc2:
            name = srgb ? "bc2-rgba-unorm-srgb" : "bc2-rgba-unorm";
            break;
        case DataFormat::FormatBc3:
            name = srgb ? "bc3-rgba-unorm-srgb" : "bc3-rgba-unorm";
            break;
        case DataFormat::FormatBc4:
            name = snorm ? "bc4-r-snorm" : "bc4-r-unorm";
            bytes = 8;
            break;
        case DataFormat::FormatBc5:
            name = snorm ? "bc5-rg-snorm" : "bc5-rg-unorm";
            break;
        case DataFormat::FormatBc6:
            name = snorm ? "bc6h-rgb-float" : "bc6h-rgb-ufloat";
            break;
        default:
            name = srgb ? "bc7-rgba-unorm-srgb" : "bc7-rgba-unorm";
            break;
        }
        if (!Gpu::GetFeatures().bc) {
            h = Make("rgba8unorm", bytes, 'f', Conversion::Unsupported, 4);
        } else {
            h = Make(name, bytes, 'f');
            h.is_block = true;
        }
        break;
    }
    default:
        h = Make("rgba8unorm", std::max(1u, AmdGpu::NumBitsPerBlock(dfmt) / 8), 'f',
                 Conversion::Unsupported, 4);
        break;
    }
    return h;
}

Surfaces::Surfaces() = default;
Surfaces::~Surfaces() = default;

void Surfaces::CheckGuest(Surface& surface, bool force) {
    if (!force && surface.checked == Pages::epoch) {
        return;
    }
    surface.checked = Pages::epoch;
    const u64 size = surface.layout.guest_size;
    if (Pages::Tracks(surface.address, size)) {
        const u64 head = std::min<u64>(size, surface.head.size());
        const bool same = surface.synced != 0 && (Pages::Same(surface.address, size, surface.synced) ||
                                                  (Pages::OnlyBefore(surface.address, size, surface.synced) &&
                                                   std::memcmp(surface.head.data(), reinterpret_cast<const void*>(surface.address), head) == 0));
        if (same) {
            surface.synced = Pages::now;
        }
        if (same && !Auditing()) {
            surface.stale |= !surface.uploaded;
            return;
        }
        if (Results::Missing(surface.address, size)) {
            surface.checked = ~0ull;
            return;
        }
        if (same && XXH3_64bits(reinterpret_cast<const void*>(surface.address), size) != surface.guest_hash) {
            Missed("an image", surface.address, size, size);
        }
        surface.synced = Pages::now;
        std::memcpy(surface.head.data(), reinterpret_cast<const void*>(surface.address), head);
    }
    std::vector<u8> scratch;
    const u8* src = GuestBytes(surface.address, surface.layout.guest_size, scratch);
    if (src == nullptr) {
        return;
    }
    const u64 hash = XXH3_64bits(src, surface.layout.guest_size);
    if (!surface.uploaded || hash != surface.guest_hash) {
        surface.stale = true;
    }
    surface.guest_hash = hash;
}

Surface* Surfaces::Create(Gpu::Batch& batch, std::unique_ptr<Surface> s) {
    s->id = next_id++;
    static constexpr std::array renderable{"rgba8unorm", "rgba16float", "rg16float", "r32float", "rgba32float", "rg32float", "r16float", "rg8unorm", "r8unorm"};
    s->can_clear = s->render_target || (!s->is_3d && !s->is_depth && s->layout.levels == 1 &&
                                        (std::ranges::find(renderable, s->host.format) != renderable.end() ||
                                         (s->host.format == "rg11b10ufloat" && Gpu::GetFeatures().rg11b10_renderable)));
    Gpu::Json view_formats = Gpu::Json::array();
    if ((s->render_target || s->storage) && s->host.format.starts_with("rgba8unorm")) {
        view_formats = {"rgba8unorm", "rgba8unorm-srgb"};
    }
    // Block-compressed textures must be whole blocks in WebGPU, even when the guest's isn't.
    const u32 align = s->host.is_block ? 4 : 1;
    batch.Add({{"op", "texture"},
               {"id", s->id},
               {"format", s->host.format},
               {"size",
                {Common::AlignUp(s->width, align), Common::AlignUp(s->height, align),
                 s->depth_or_layers}},
               {"dimension", s->is_3d ? "3d" : "2d"},
               {"levels", s->layout.levels},
               {"renderTarget", s->can_clear},
               {"storage", s->storage},
               {"viewFormats", view_formats}});
    s->gpu_modified = false;
    s->listed = false;
    shapes[s->address]++;
    Surface* ptr = s.get();
    surfaces.emplace(s->address, std::move(s));
    return ptr;
}

void Surfaces::Forget(Surface& surface) {
    shapes[surface.address]++;
    if (surface.listed) {
        std::erase(drawn, &surface);
    }
}

bool Surfaces::OnlyOneDrawn(const Surface& surface) const {
    const auto [first, last] = surfaces.equal_range(surface.address);
    return std::all_of(first, last, [&](const auto& entry) { return entry.second.get() == &surface || !entry.second->gpu_modified; });
}

void Surfaces::Destroy(Gpu::Batch& batch, Surface& surface) {
    batch.Add({{"op", "destroyTexture"}, {"texture", surface.id}});
    Forget(surface);
    for (auto [it, end] = surfaces.equal_range(surface.address); it != end; ++it) {
        if (it->second.get() == &surface) {
            surfaces.erase(it);
            return;
        }
    }
}

constexpr u64 UploadPiece = 4_MB;
void Surfaces::Upload(Gpu::Batch& batch, Surface& s) {
    const auto& layout = s.layout;
    if (Results::Missing(s.address, layout.guest_size)) {
        return;
    }
    s.uploaded = true;
    s.stale = false;
    s.wiped = 0;
    if (s.render_target && s.host.conversion == Conversion::Unsupported) {
        return; // starts out blank
    }
    std::vector<u8> scratch;
    static std::vector<u8> piece;
    const u8* guest = GuestBytes(s.address, layout.guest_size, scratch);
    if (guest == nullptr) {
        LOG_ERROR(Render, "WebGPU: surface at {:#x} is outside guest memory", s.address);
        return;
    }
    if (static const bool trace = std::getenv("SHADPS4_WEBGPU_TRACE") != nullptr; trace) {
        u32 first = 0;
        std::memcpy(&first, guest, std::min<size_t>(4, layout.guest_size));
        LOG_INFO(Render, "WebGPU upload: texture {} at {:#x} {}x{}x{} {} levels {} first {:#010x}",
                 s.id, s.address, s.width, s.height, s.depth_or_layers, s.host.format,
                 layout.levels, first);
    }
    const u32 align = s.host.is_block ? 4 : 1;
    for (u32 level = 0; level < layout.levels; level++) {
        const auto& mip = layout.mips[level];
        const u32 pitch = layout.MipPitchElements(level);
        const u32 rows = layout.MipHeightElements(level);
        const u32 width = std::max(1u, s.width >> level);
        const u32 height = std::max(1u, s.height >> level);
        const u32 slices = s.is_3d ? std::max(1u, s.depth_or_layers >> level) : s.depth_or_layers;
        const u64 guest_slice = u64(pitch) * rows * s.host.guest_bytes;
        if (mip.offset + guest_slice * slices > layout.guest_size) {
            break;
        }

        const bool whole = guest_slice * slices <= UploadPiece;
        const u64 row_bytes = u64(pitch) * s.host.guest_bytes;
        const u32 step = whole ? rows : std::max<u32>(static_cast<u32>(UploadPiece / row_bytes) & ~7u, 8), depth = whole ? slices : 1;
        const u32 texel_rows = Common::AlignUp(height, align);
        for (u32 slice = 0; slice < slices; slice += depth) {
            for (u32 row = 0; row < rows && row * align < texel_rows; row += step) {
                const u32 count = std::min(step, rows - row);
                u8* dst;
                const u64 texels = u64(pitch) * count;
                const u64 at = batch.Aside(texels * depth * s.host.host_bytes, &dst);
                for (u32 i = 0; i < depth; i++, dst += texels * s.host.host_bytes) {
                    if (s.host.conversion == Conversion::None) {
                        DetileRows(layout, level, slice + i, row, count, guest, dst);
                        continue;
                    }
                    piece.resize(std::max<size_t>(piece.size(), texels * s.host.guest_bytes));
                    DetileRows(layout, level, slice + i, row, count, guest, piece.data());
                    Convert(s.host, piece.data(), dst, texels);
                }
                batch.Add({{"op", "write"},
                           {"texture", s.id},
                           {"level", level},
                           {"ptr", at},
                           {"bytesPerRow", pitch * s.host.host_bytes},
                           {"rowsPerImage", count},
                           {"origin", {0, row * align, slice}},
                           {"size", {Common::AlignUp(width, align), std::min(count * align, texel_rows - row * align), depth}}});
            }
        }
    }
}

static bool CanWipe(const Surface& s, AmdGpu::DataFormat dfmt, AmdGpu::NumberFormat nfmt) {
    const auto raw = [](NumberFormat n) { return n == NumberFormat::Srgb ? NumberFormat::Unorm : n; };
    return s.can_clear && !s.is_depth && s.host.sample_type == 'f' && s.host.conversion == Conversion::None && s.dfmt == dfmt && raw(s.nfmt) == raw(nfmt);
}

Surface* Surfaces::ColorTarget(Gpu::Batch& batch, const AmdGpu::ColorBuffer& cb,
                               AmdGpu::CbDbExtent hint) {
    const VAddr address = cb.Address();
    static_assert(std::is_trivially_copyable_v<AmdGpu::ColorBuffer>);
    KnownTarget& known = known_targets[(address >> 8) * 0x9E3779B97F4A7C15ULL >> 56];
    if (known.Good() && known.hint.raw == hint.raw && std::memcmp(&known.cb, &cb, sizeof(cb)) == 0 && known.surface->gpu_modified) {
        Surface& s = *known.surface;
        CheckGuest(s);
        if (!s.stale) {
            MarkWritten(s);
            s.used_frame = frame;
            return &s;
        }
    }
    const auto dfmt = cb.GetDataFmt();
    const auto nfmt = cb.GetNumberFmt();
    const HostFormat host = ToHostFormat(dfmt, nfmt, true);
    if (host.conversion == Conversion::Unsupported || host.is_block) {
        return nullptr;
    }
    const u32 width = hint.Valid() ? hint.width : cb.Pitch();
    const u32 height = hint.Valid() ? hint.height : cb.Height();
    const u32 layers = cb.NumSlices();
    std::optional<Surface> wiped;
    if (Surface* last = Newest(address); last != nullptr && last->wiped == last->written) {
        CheckGuest(*last);
        if (!last->stale) {
            wiped = *last;
        }
    }
    Surface* found = nullptr;
    Surface* fewer = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end;) {
        Surface& s = *it->second;
        ++it;
        if (!s.render_target || s.is_depth) {
            continue;
        }

        if (s.host.format == host.format && s.width == width && s.height == height) {
            (s.depth_or_layers >= layers ? found : fewer) = &s;
        } else {
            // The memory holds a different render target now.
            Destroy(batch, s);
        }
    }
    if (found == nullptr) {
        auto s = std::make_unique<Surface>();
        s->address = address;
        s->host = host;
        s->dfmt = dfmt;
        s->nfmt = nfmt;
        s->width = width;
        s->height = height;
        s->depth_or_layers = layers;
        s->render_target = true;
        auto& layout = s->layout;
        layout.tile_mode = cb.GetTileMode();
        layout.array_mode = AmdGpu::GetArrayMode(layout.tile_mode);
        layout.num_bits = AmdGpu::NumBitsPerBlock(dfmt);
        layout.num_samples = cb.NumSamples();
        layout.pitch = cb.Pitch();
        layout.height = cb.Height();
        layout.layers = layers;
        if (!layout.Compute()) {
            return nullptr;
        }
        found = Create(batch, std::move(s));
        LOG_INFO(Render, "WebGPU: render target {:#x} {}x{} {} ({})", address, width, height,
                 found->host.format, AmdGpu::NameOf(layout.tile_mode));
    }
    CheckGuest(*found);
    if (fewer != nullptr) {
        CheckGuest(*fewer);
    }
    if (wiped && wiped->written > found->written && wiped->layout.guest_size == found->layout.guest_size && CanWipe(*found, wiped->dfmt, wiped->nfmt)) {
        Wipe(batch, *found, 0, found->depth_or_layers, wiped->wiped_to);
        Gpu::LogOnce(false, fmt::format("WebGPU: render target {:#x} {} takes the wipe of a {}x{} {}", address, found->host.format, wiped->width,
                                        wiped->height, wiped->host.format));
        found->uploaded = true;
        found->stale = false;
    } else if (found->stale) {
        // New, or written by the CPU since the GPU last drew into it.
        Upload(batch, *found);
        if (fewer != nullptr && fewer->gpu_modified && !fewer->stale) {
            batch.Add({{"op", "copyTexture"}, {"src", fewer->id}, {"dst", found->id}, {"size", {width, height, fewer->depth_or_layers}}});
        }
    } else if (Surface* newest = Newest(address); newest != nullptr && newest != found && newest->storage && newest->written > found->written &&
                                                  newest->width == width && newest->height == height && newest->depth_or_layers == 1 &&
                                                  layers == 1 && newest->host.guest_bytes == host.guest_bytes) {
        batch.Add({{"op", "copyTexture"}, {"src", newest->id}, {"dst", found->id}, {"size", {width, height}}});
    }
    if (fewer != nullptr && !Results::wanted) {
        Destroy(batch, *fewer);
        fewer = nullptr;
    }
    MarkWritten(*found);
    found->used_frame = frame;
    if (fewer == nullptr && OnlyOneDrawn(*found)) {
        const u32& shape = shapes[address];
        known.shape = &shape;
        known.then = shape;
        known.surface = found;
        known.hint = hint;
        std::memcpy(&known.cb, &cb, sizeof(cb));
    }
    return found;
}

Surface* Surfaces::DepthTarget(Gpu::Batch& batch, const AmdGpu::DepthBuffer& db,
                               AmdGpu::CbDbExtent hint) {
    const VAddr address = db.DepthValid() ? db.DepthAddress() : db.StencilAddress();
    const bool has_stencil = db.StencilValid();
    const bool has_depth = db.DepthValid();
    const char* format = has_stencil
                             ? (Gpu::GetFeatures().depth32_stencil8 ? "depth32float-stencil8"
                                                                    : "depth24plus-stencil8")
                             : "depth32float";
    if (!has_depth && has_stencil) {
        format = "stencil8";
    }
    const u32 width = hint.Valid() ? hint.width : db.Pitch();
    const u32 height = hint.Valid() ? hint.height : db.Height();
    for (auto [it, end] = surfaces.equal_range(address); it != end;) {
        Surface& s = *it->second;
        ++it;
        if (!s.is_depth) {
            continue;
        }
        if (s.host.format == format && s.width == width && s.height == height) {
            s.stale = false;
            MarkWritten(s);
            s.used_frame = frame;
            return &s;
        }
        Destroy(batch, s);
    }
    auto s = std::make_unique<Surface>();
    s->address = address;
    s->host = Make(format, db.NumBits() / 8, 'd');
    s->dfmt = db.z_info.format == AmdGpu::DepthBuffer::ZFormat::Z16 ? DataFormat::Format16
                                                                    : DataFormat::Format32;
    s->nfmt = NumberFormat::Float;
    s->width = width;
    s->height = height;
    s->depth_or_layers = 1;
    s->is_depth = true;
    s->has_stencil = has_stencil;
    s->render_target = true;
    s->uploaded = true;
    auto& layout = s->layout;
    layout.tile_mode = db.GetTileMode();
    layout.array_mode = AmdGpu::GetArrayMode(layout.tile_mode);
    layout.num_bits = std::max(8u, db.NumBits());
    layout.num_samples = db.NumSamples();
    layout.pitch = db.Pitch();
    layout.height = db.Height();
    layout.Compute();
    Surface* created = Create(batch, std::move(s));
    CheckGuest(*created);
    created->stale = false;
    MarkWritten(*created);
    created->used_frame = frame;
    batch.Add({{"op", "clearTexture"}, {"texture", created->id}, {"depth", 0.0}, {"stencil", 0}});
    LOG_INFO(Render, "WebGPU: depth target {:#x} {}x{} {}", address, width, height, format);
    return created;
}

ImageBinding Surfaces::Texture(Gpu::Batch& batch, const AmdGpu::Image& sharp, bool is_array, const std::string& wgsl_type) {
    const auto raw = std::bit_cast<std::array<u64, 4>>(sharp);
    KnownTexture& known = known_textures[(raw[0] ^ std::rotl(raw[1], 21) ^ std::rotl(raw[2], 42) ^ raw[3]) * 0x9E3779B97F4A7C15ULL >> 52];
    if (known.Good() && known.sharp == raw && known.is_array == is_array && static_cast<const Declared*>(known.type)->type == wgsl_type &&
        known.surface->gpu_modified == known.gpu_modified) {
        Surface& s = *known.surface;
        CheckGuest(s);
        if (!s.stale || !s.gpu_modified) {
            if (s.stale) {
                Upload(batch, s);
            }
            s.used_frame = frame;
            return known.binding;
        }
    }
    const auto remember = [&](Surface& s, const ImageBinding& binding) {
        const u32& shape = shapes[s.address];
        known.shape = &shape;
        known.then = shape;
        known.surface = &s;
        known.sharp = raw;
        known.type = &Declares(wgsl_type);
        known.is_array = is_array;
        known.gpu_modified = s.gpu_modified;
        known.binding = binding;
        return binding;
    };
    const auto order = OrderOf(sharp, wgsl_type);
    if (!sharp || !sharp.Valid()) {
        return Dummy(wgsl_type, order);
    }
    ImageBinding to;
    to.order = order;
    const VAddr address = sharp.Address();
    const auto dfmt = sharp.GetDataFmt();
    const auto nfmt = sharp.GetNumberFmt();
    const auto type = sharp.GetType();
    const char declared = DeclaredSampleType(wgsl_type);
    const u32 width = sharp.width + 1;
    const u32 height = sharp.height + 1;
    const bool is_3d = type == AmdGpu::ImageType::Color3D;
    const u32 layers = is_3d ? sharp.depth + 1 : sharp.NumLayers();
    ViewOf view = View(sharp, is_array, wgsl_type);
    const u32 base_level = view.level;

    // Something the GPU wrote there (the newest, if several) takes precedence over guest memory.
    Surface* newest = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
        Surface& s = *it->second;
        if (!s.gpu_modified) {
            continue;
        }
        CheckGuest(s);
        if (s.stale) {
            // The CPU wrote over it since; guest memory is current again (and the surface gets
            // it the next time the GPU writes it).
            s.gpu_modified = false;
            continue;
        }
        if (newest == nullptr || s.written > newest->written) {
            newest = &s;
        }
    }
    if (newest != nullptr) {
        Surface& s = *newest;
        s.used_frame = frame;
        to.tex = s.id;
        if (s.is_depth) {
            if (declared != 'd') {
                to.depth_as_color = 1;
            }
            view.depth_only = true;
        } else if ((declared == 'f') != (s.host.sample_type == 'f') ||
                   (declared != 'f' && declared != s.host.sample_type)) {
            const HostFormat as = ToHostFormat(dfmt, nfmt, false);
            const bool whole = s.depth_or_layers == 1 && s.layout.levels == 1;
            if (as.conversion == Conversion::None && as.host_bytes == s.host.host_bytes && !s.is_3d && (whole || !as.is_block) && declared == as.sample_type) {
                to.as_format = Lasting(as.format);
                to.as_bytes = as.host_bytes;
                to.as_texels = as.is_block ? 4 : 1;
                if (as.is_block) {
                    to.dimension = ViewDimension(wgsl_type);
                    return to;
                }
                view.level = std::min(view.level, s.layout.levels - 1);
                view.levels = std::min(view.levels, s.layout.levels - view.level);
                view.layers = std::min(view.layers, s.depth_or_layers);
                view.layer = std::min(view.layer, s.depth_or_layers - view.layers);
                view.Put(to);
                return to;
            }
            Gpu::LogOnce(false, fmt::format("WebGPU: texture {:#x} reads a {} surface of {} levels as "
                                            "another kind of value, {}; bound as a blank texture",
                                            address, s.host.format, s.layout.levels, as.format));
            return Dummy(wgsl_type, order);
        }
        if (s.host.format.starts_with("rgba8unorm")) {
            view.format = nfmt == NumberFormat::Srgb ? "rgba8unorm-srgb" : "rgba8unorm";
        }
        if (s.layout.levels <= base_level) {
            view.level = 0;
        }
        view.levels = std::min(view.levels, s.layout.levels - view.level);
        view.layers = std::min(view.layers, s.depth_or_layers);
        view.layer = std::min(view.layer, s.depth_or_layers - view.layers);
        if (width != s.width || height != s.height) {
            // Normalized coordinates span the T#'s size: sample a copy of that region.
            to.copy_width = std::min(width, s.width);
            to.copy_height = std::min(height, s.height);
        }
        view.Put(to);
        return OnlyOneDrawn(s) ? remember(s, to) : to;
    }

    const HostFormat host = ToHostFormat(dfmt, nfmt, false);
    if (declared == 'd' || (declared == 'f') != (host.sample_type == 'f') ||
        (declared != 'f' && declared != host.sample_type)) {
        // Depth comparisons on a texture that wasn't rendered (WebGPU can't upload into depth
        // formats), or a T# whose type doesn't match how the shader reads it.
        return Dummy(wgsl_type, order);
    }
    Surface* found = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
        Surface& s = *it->second;
        if (!s.render_target && !s.storage && s.dfmt == dfmt && s.host.format == host.format &&
            s.width == width && s.height == height && s.depth_or_layers == layers &&
            s.is_3d == is_3d && s.layout.levels == sharp.NumLevels() &&
            s.layout.tile_mode == sharp.GetTileMode() && s.layout.pitch == sharp.Pitch()) {
            found = &s;
            break;
        }
    }
    if (found == nullptr) {
        auto s = std::make_unique<Surface>();
        s->address = address;
        s->host = host;
        s->dfmt = dfmt;
        s->nfmt = nfmt;
        s->width = width;
        s->height = height;
        s->depth_or_layers = layers;
        s->is_3d = is_3d;
        auto& layout = s->layout;
        layout.tile_mode = sharp.GetTileMode();
        layout.array_mode = AmdGpu::GetArrayMode(layout.tile_mode);
        layout.num_bits = AmdGpu::NumBitsPerBlock(dfmt);
        layout.num_samples = sharp.NumSamples();
        layout.pitch = sharp.Pitch();
        layout.height = height;
        layout.depth = is_3d ? layers : 1;
        layout.layers = is_3d ? 1 : layers;
        layout.levels = sharp.NumLevels();
        layout.is_block = AmdGpu::IsBlockCoded(dfmt);
        layout.is_pow2 = sharp.pow2pad;
        const u32 max_size = Gpu::GetFeatures().max_texture_size;
        if (!layout.Compute() || width > max_size || height > max_size) {
            Gpu::LogOnce(false, fmt::format("WebGPU: texture {:#x} ({}x{} {} {}) has a layout "
                                            "this renderer can't read; bound as a blank texture",
                                            address, width, height, AmdGpu::NameOf(dfmt),
                                            AmdGpu::NameOf(layout.tile_mode)));
            return Dummy(wgsl_type, order);
        }
        found = Create(batch, std::move(s));
    }
    CheckGuest(*found);
    if (found->stale) {
        Upload(batch, *found);
    }
    found->used_frame = frame;
    view.levels = std::min(view.levels, found->layout.levels - base_level);
    to.tex = found->id;
    view.Put(to);
    return remember(*found, to);
}

void Surfaces::ViewOf::Put(ImageBinding& to) const {
    to.part = 1;
    to.dimension = dimension;
    to.level = level;
    to.levels = levels;
    to.layer = layer;
    to.layers = layers;
    to.format = format;
    to.depth_only = depth_only;
}

Surfaces::ViewOf Surfaces::View(const AmdGpu::Image& sharp, bool is_array, const std::string& wgsl_type) {
    const bool is_3d = sharp.GetType() == AmdGpu::ImageType::Color3D;
    const u32 layers = is_3d ? sharp.depth + 1 : sharp.NumLayers();
    ViewOf view{.dimension = ViewDimension(wgsl_type),
                .level = std::min<u32>(sharp.base_level, sharp.NumLevels() - 1),
                .levels = std::max(1u, sharp.NumViewLevels(is_array))};
    const std::string_view dimension = view.dimension;
    if (dimension == "2d" || dimension == "3d") {
        view.layer = is_3d ? 0 : std::min<u32>(sharp.base_array, layers - 1);
        view.layers = 1;
    } else if (dimension == "cube") {
        view.layer = 0;
        view.layers = 6;
    } else {
        view.layer = std::min<u32>(sharp.base_array, layers - 1);
        view.layers = sharp.NumViewLayers(is_array);
        if (dimension == "cube-array") {
            view.layers = std::max(6u, view.layers - view.layers % 6);
        } else if (sharp.GetType() == AmdGpu::ImageType::Cube) {
            view.layers = layers - view.layer; // a cube written as its faces
        }
    }
    return view;
}

std::optional<ImageBinding> Surfaces::StorageImage(Gpu::Batch& batch, const AmdGpu::Image& sharp, bool is_array,
                                                   const std::string& wgsl_type, const std::string& format) {
    ImageBinding to;
    to.storage = 1;
    const VAddr address = sharp.Address();
    const auto dfmt = sharp.GetDataFmt();
    const auto nfmt = sharp.GetNumberFmt();
    const u32 width = sharp.width + 1;
    const u32 height = sharp.height + 1;
    const bool is_3d = sharp.GetType() == AmdGpu::ImageType::Color3D;
    const u32 layers = is_3d ? sharp.depth + 1 : sharp.NumLayers();
    Surface* found = nullptr;
    Surface* newest = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
        Surface& s = *it->second;
        if ((!s.storage && !s.render_target) || s.is_depth || s.host.format != format || s.width != width || s.height != height ||
            s.depth_or_layers != layers || s.is_3d != is_3d) {
            continue;
        }
        if (newest == nullptr || s.written > newest->written) {
            newest = &s;
        }
        if (s.storage && s.layout.levels >= sharp.NumLevels() && (found == nullptr || s.written > found->written)) {
            found = &s;
        }
    }
    if (newest != nullptr && newest != found) {
        CheckGuest(*newest);
        if (newest->stale) {
            newest = found;
        }
    }
    if (found == nullptr) {
        auto s = std::make_unique<Surface>();
        s->address = address;
        const char st = nfmt == NumberFormat::Uint ? 'u' : nfmt == NumberFormat::Sint ? 's' : 'f';
        s->host = Make(format.c_str(), AmdGpu::NumBitsPerBlock(dfmt) / 8, st);
        s->dfmt = dfmt;
        s->nfmt = nfmt;
        s->width = width;
        s->height = height;
        s->depth_or_layers = layers;
        s->is_3d = is_3d;
        s->storage = true;
        auto& layout = s->layout;
        layout.tile_mode = sharp.GetTileMode();
        layout.array_mode = AmdGpu::GetArrayMode(layout.tile_mode);
        layout.num_bits = AmdGpu::NumBitsPerBlock(dfmt);
        layout.num_samples = 1;
        layout.pitch = sharp.Pitch();
        layout.height = height;
        layout.depth = is_3d ? layers : 1;
        layout.layers = is_3d ? 1 : layers;
        layout.levels = std::max(sharp.NumLevels(), newest != nullptr ? newest->layout.levels : 1);
        layout.is_pow2 = sharp.pow2pad;
        if (!layout.Compute()) {
            Gpu::LogOnce(false, fmt::format("WebGPU: written image {:#x} ({}x{} {}) has a "
                                            "layout this renderer can't read",
                                            address, width, height, format));
            return std::nullopt;
        }
        found = Create(batch, std::move(s));
        LOG_INFO(Render, "WebGPU: written image {:#x} {}x{} {} ({}), {} levels", address, width, height,
                 format, AmdGpu::NameOf(found->layout.tile_mode), found->layout.levels);
    }
    const bool carry = newest != nullptr && newest != found;
    if (carry && newest->layout.levels >= found->layout.levels) {
        found->guest_hash = newest->guest_hash;
        found->synced = newest->synced;
        found->stale = false;
        found->uploaded = true;
    }
    CheckGuest(*found);
    if (found->stale) {
        Upload(batch, *found);
    }
    if (carry && !Results::wanted) {
        for (u32 level = 0; level < std::min(newest->layout.levels, found->layout.levels); level++) {
            batch.Add({{"op", "copyTexture"}, {"src", newest->id}, {"dst", found->id}, {"level", level},
                       {"size", {std::max(1u, width >> level), std::max(1u, height >> level), is_3d ? std::max(1u, layers >> level) : layers}}});
        }
        if (newest->storage) {
            Destroy(batch, *newest);
        }
    }
    if (Results::wanted) {
        return to;
    }
    MarkWritten(*found);
    found->used_frame = frame;
    ViewOf view = View(sharp, is_array, wgsl_type);
    view.levels = 1; // storage views are one level
    view.level = std::min(view.level, found->layout.levels - 1);
    to.tex = found->id;
    view.Put(to);
    return to;
}

Surface* Surfaces::Newest(VAddr address) {
    Surface* newest = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
        Surface& s = *it->second;
        if (!s.gpu_modified || (newest != nullptr && s.written < newest->written)) {
            continue;
        }
        newest = &s;
    }
    return newest;
}

bool Surfaces::OnTheirWay(VAddr address, u64 size) const {
    return Results::OnTheirWay(address, size) || std::ranges::any_of(drawn, [&](const Surface* s) {
        const VAddr base = s->address;
        return s->gpu_modified && base < address + size && address < base + s->layout.guest_size && Results::OnTheirWay(base, s->layout.guest_size);
    });
}

Surfaces::Holds Surfaces::At(VAddr address, u64 size) {
    bool some = false;
    for (Surface* s : drawn) {
        if (const VAddr base = s->address; s->gpu_modified && base < address + size && address < base + s->layout.guest_size) {
            CheckGuest(*s);
            some |= !s->stale;
        }
    }
    if (!some) {
        return Holds::Memory;
    }
    const auto [s, first, count] = Layers(address, size);
    return s != nullptr && !s->stale ? Holds::Surface : Holds::Other;
}

Surfaces::Part Surfaces::Layers(VAddr address, u64 size) {
    Part part{};
    for (Surface* s : drawn) {
        const VAddr base = s->address;
        if (!s->gpu_modified || s->is_3d || s->layout.levels != 1 || base > address || address + size > base + s->layout.guest_size) {
            continue;
        }
        const u64 one = s->layout.guest_size / s->depth_or_layers;
        if (size % one == 0 && (address - base) % one == 0 && (part.surface == nullptr || s->written > part.surface->written)) {
            part = {s, static_cast<u32>((address - base) / one), static_cast<u32>(size / one)};
        }
    }
    return part;
}

bool Surfaces::Clear(Gpu::Batch& batch, VAddr address, u64 size, AmdGpu::DataFormat dfmt, AmdGpu::NumberFormat nfmt,
                     const std::array<float, 4>& color) {
    auto [s, first, count] = Layers(address, size);
    if (s != nullptr) {
        CheckGuest(*s);
    }
    if (s == nullptr || s->stale || !CanWipe(*s, dfmt, nfmt)) {
        s = nullptr;
        for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
            Surface& other = *it->second;
            if (CanWipe(other, dfmt, nfmt) && !other.is_3d && other.layout.levels == 1 && other.layout.guest_size == size && (s == nullptr || other.written > s->written)) {
                s = &other;
            }
        }
        if (s == nullptr) {
            return false;
        }
        first = 0;
        count = s->depth_or_layers;
        CheckGuest(*s);
        s->stale = false;
        s->uploaded = true;
        s->checked = Pages::epoch;
    }
    s->used_frame = frame;
    MarkWritten(*s);
    if (count == s->depth_or_layers) {
        s->wiped = s->written;
        s->wiped_to = color;
    }
    Wipe(batch, *s, first, count, color);
    return true;
}

void Surfaces::Wipe(Gpu::Batch& batch, const Surface& s, u32 first, u32 count, const std::array<float, 4>& color) {
    Gpu::Json clear{{"op", "clearTexture"},
                    {"texture", s.id},
                    {"color", {color[0], color[1], color[2], color[3]}}};
    if (s.host.format.starts_with("rgba8unorm")) {
        clear["format"] = "rgba8unorm";
    }
    for (u32 layer = first; layer < first + count; layer++) {
        clear["layer"] = layer;
        batch.Add(clear);
    }
}

bool Surfaces::Copy(Gpu::Batch& batch, VAddr dst, VAddr src, u64 size) {
    std::vector<const Surface*> images;
    for (Surface* s : drawn) {
        const VAddr base = s->address;
        if (!s->gpu_modified || base >= src + size || src >= base + s->layout.guest_size) {
            continue;
        }
        CheckGuest(*s);
        if (s->stale) {
            continue;
        }
        if (base < src || base + s->layout.guest_size > src + size || s->depth_or_layers != 1 || s->is_3d ||
            s->layout.levels != 1) {
            return false;
        }
        images.push_back(s);
    }
    std::ranges::sort(images, {}, &Surface::written);
    std::vector<std::pair<VAddr, VAddr>> between{{src, src + size}};
    for (const Surface* image : images) {
        const VAddr from = image->address, to = from + image->layout.guest_size;
        for (const auto& [a, b] : std::exchange(between, {})) {
            if (a < std::min(b, from)) {
                between.emplace_back(a, std::min(b, from));
            }
            if (std::max(a, to) < b) {
                between.emplace_back(std::max(a, to), b);
            }
        }
    }
    for (const auto& [a, b] : between) {
        std::memcpy(reinterpret_cast<void*>(dst + (a - src)), reinterpret_cast<const void*>(a), b - a);
        Invalidate(dst + (a - src), b - a);
    }
    for (const Surface* image : images) {
        CopyImage(batch, *image, dst + (image->address - src));
    }
    return true;
}

void Surfaces::CopyImage(Gpu::Batch& batch, const Surface& from, VAddr dst) {
    Surface* to = nullptr;
    for (auto [it, end] = surfaces.equal_range(dst); it != end; ++it) {
        Surface& s = *it->second;
        if (s.host.format == from.host.format && s.width == from.width && s.height == from.height &&
            s.layout.guest_size == from.layout.guest_size && s.layout.levels == 1 && s.depth_or_layers == 1 &&
            (to == nullptr || s.written > to->written)) {
            to = &s;
        }
    }
    if (to == nullptr) {
        auto s = std::make_unique<Surface>(from);
        s->address = dst;
        s->gpu_modified = false;
        s->checked = ~0ull;
        s->synced = 0;
        to = Create(batch, std::move(s));
        LOG_INFO(Render, "WebGPU: copy of an image {:#x} -> {:#x} {}x{} {}", from.address, dst, to->width, to->height,
                 to->host.format);
    }
    batch.Add({{"op", "copyTexture"},
               {"src", from.id},
               {"dst", to->id},
               {"size", {from.width, from.height}}});
    CheckGuest(*to);
    to->stale = false;
    to->uploaded = true;
    to->used_frame = frame;
    MarkWritten(*to);
}

void Surfaces::NextFrame(Gpu::Batch& batch) {
    constexpr u64 EvictAfterFrames = 600;
    if (++frame % 64 != 0) {
        return;
    }
    for (auto it = surfaces.begin(); it != surfaces.end();) {
        Surface& s = *it->second;
        if (!s.gpu_modified && frame - s.used_frame > EvictAfterFrames) {
            batch.Add({{"op", "destroyTexture"}, {"texture", s.id}});
            Forget(s);
            it = surfaces.erase(it);
        } else {
            ++it;
        }
    }
}

void Surfaces::Invalidate(VAddr address, u64 size) {
    Pages::Wrote(address, size);
}

Surface* Surfaces::FindScanout(VAddr address, u32 width, u32 height) {
    // What the GPU wrote there last: a render target, or an image a shader wrote.
    Surface* newest = nullptr;
    for (auto [it, end] = surfaces.equal_range(address); it != end; ++it) {
        Surface& s = *it->second;
        if (s.is_depth || !s.gpu_modified || s.width < width || s.height < height ||
            (newest != nullptr && s.written < newest->written)) {
            continue;
        }
        newest = &s;
    }
    if (newest == nullptr) {
        return nullptr;
    }
    CheckGuest(*newest, true);
    if (newest->stale) {
        newest->gpu_modified = false;
        return nullptr;
    }
    return newest;
}

} // namespace Web
