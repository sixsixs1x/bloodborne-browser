// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Textures and render targets on the page's GPU, by guest address - the part of upstream's
// texture cache the WebGPU renderer needs.
//
// A surface is a GPU texture holding an image that lives at some guest address. Textures (T#s)
// are uploaded from guest memory: detiled and, where WebGPU has no equivalent format, converted
// on the CPU. Render targets are created the same way and from then on are newer on the GPU than
// in guest memory, because nothing is written back: a draw that samples memory a draw rendered
// to gets the render target itself, and the presenter reads display buffers back from the GPU.
//
// Without page protection there's no telling when the CPU writes to guest memory, so content is
// compared instead: each surface remembers a hash of the guest memory it was last synced with,
// re-checked once per frame. A texture whose memory changed is uploaded again; a render target
// whose memory changed was written by the CPU (or a DMA) since the GPU last used it - the GPU
// never touches guest memory - and the CPU's version wins.

#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include "common/types.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_web/web_gpu.h"
#include "video_core/renderer_web/web_tiling.h"

namespace Web {

// How a guest format is stored on the page. `conversion` != None means texels are rewritten on
// the CPU on the way up.
struct HostFormat {
    enum class Conversion : u8 {
        None,
        Unsupported, // no usable host format: shown as magenta
        R5G6B5,      // -> rgba8unorm
        A1R5G5B5,
        B4G4R4A4,
        Norm16ToHalf, // unorm/snorm 16 -> f16, per component
        Snorm8ToHalf,
        Rgb32ToRgba32, // 96-bit texels -> 128
        Srgb8ToRgba8,  // r8/rg8 sRGB -> rgba8unorm-srgb
    };
    std::string format;   // WebGPU texture format
    u32 guest_bytes;      // per guest element (texel, or 4x4 block)
    u32 host_bytes;       // per host element
    u32 components;       // guest components (for the per-component conversions)
    Conversion conversion;
    bool is_block;
    char sample_type;     // 'f' float, 'u' uint, 's' sint, 'd' depth
    bool signed_source{}; // the norm conversions: snorm rather than unorm
};

HostFormat ToHostFormat(AmdGpu::DataFormat dfmt, AmdGpu::NumberFormat nfmt, bool render_target);

struct Surface {
    u32 id;          // the page's texture id
    VAddr address;
    SurfaceLayout layout;
    HostFormat host;
    AmdGpu::DataFormat dfmt;
    AmdGpu::NumberFormat nfmt;
    u32 width;
    u32 height;
    u32 depth_or_layers;
    bool is_3d{};
    bool is_depth{};
    bool has_stencil{};
    bool render_target{}; // created to render to (usage, view formats)
    bool storage{};       // created for shaders to write (a storage texture)
    bool can_clear{};
    bool gpu_modified{};  // the page's copy is newer than guest memory
    bool listed{};
    u64 written{};        // when the GPU last wrote it (Surfaces' counter), to pick the newest
    u64 wiped{};
    std::array<float, 4> wiped_to{};
    bool uploaded{};
    bool stale{};         // guest memory changed since the last sync (Surfaces::CheckGuest)
    u64 guest_hash{};     // of guest memory when last checked
    u64 checked{~0ull};
    u32 synced{};
    std::array<u8, 32> head{};
    u64 used_frame{};     // last frame it was bound (for evicting unused textures)
};

struct ImageBinding {
    u32 tex{};            // the page's texture id
    char blank{};
    u8 multisampled{};
    u8 storage{};
    u8 depth_as_color{};
    u8 depth_only{};
    u8 part{};
    std::array<char, 4> order{};
    std::array<u8, 2> unused{};
    u32 level{}, levels{}, layer{}, layers{};
    u32 copy_width{}, copy_height{};
    u32 as_bytes{}, as_texels{};
    const char* as_format{};
    const char* dimension{};
    const char* format{};
    void Put(std::string& to) const;
    std::string_view OrderText() const;
};
static_assert(std::has_unique_object_representations_v<ImageBinding>);
const char* Lasting(const std::string& text);

class Surfaces {
public:
    Surfaces();
    ~Surfaces();

    // The render target for color buffer `cb`, synced with guest memory if the CPU changed it.
    Surface* ColorTarget(Gpu::Batch& batch, const AmdGpu::ColorBuffer& cb,
                         AmdGpu::CbDbExtent hint);
    // The depth (and stencil) target. Its content starts cleared rather than uploaded: WebGPU
    // can't copy into depth formats, and games clear depth before using it.
    Surface* DepthTarget(Gpu::Batch& batch, const AmdGpu::DepthBuffer& db, AmdGpu::CbDbExtent hint);

    ImageBinding Texture(Gpu::Batch& batch, const AmdGpu::Image& sharp, bool is_array, const std::string& wgsl_type);
    // The binding for an image a shader writes (a storage texture of `format`, the backend's
    // StorageTexelFormat). From then on the GPU's copy is the current one, like a render target's.
    std::optional<ImageBinding> StorageImage(Gpu::Batch& batch, const AmdGpu::Image& sharp, bool is_array,
                                             const std::string& wgsl_type, const std::string& format);

    enum class Holds : u8 {
        Memory,
        Surface,
        Other,
    };
    Holds At(VAddr address, u64 size);
    bool Clear(Gpu::Batch& batch, VAddr address, u64 size, AmdGpu::DataFormat dfmt, AmdGpu::NumberFormat nfmt,
               const std::array<float, 4>& color);
    bool Copy(Gpu::Batch& batch, VAddr dst, VAddr src, u64 size);

    bool OnTheirWay(VAddr address, u64 size) const;
    // Guest memory the CPU side wrote (DMA fills and copies): surfaces over it are checked again
    // the next time they're used.
    void Invalidate(VAddr address, u64 size);

    // A frame was presented: content checks happen again from here, and textures nothing has
    // used for a while are dropped (they can be uploaded again from guest memory; render
    // targets and written images, whose current content exists only on the GPU, are kept).
    void NextFrame(Gpu::Batch& batch);

    // The render target a display buffer at `address` was last drawn into, if the GPU's version
    // is current; nullptr when guest memory should be shown instead.
    Surface* FindScanout(VAddr address, u32 width, u32 height);

private:
    Surface* Create(Gpu::Batch& batch, std::unique_ptr<Surface> surface);
    void Upload(Gpu::Batch& batch, Surface& surface);
    void CheckGuest(Surface& surface, bool force = false);
    void Destroy(Gpu::Batch& batch, Surface& surface);
    struct Part {
        Surface* surface;
        u32 first;
        u32 count;
    };
    Part Layers(VAddr address, u64 size);
    Surface* Newest(VAddr address);
    void CopyImage(Gpu::Batch& batch, const Surface& from, VAddr dst);
    void Wipe(Gpu::Batch& batch, const Surface& surface, u32 first, u32 count, const std::array<float, 4>& color);

    // The T#'s view of its image, for a WGSL texture of `wgsl_type`.
    struct ViewOf {
        const char* dimension;
        u32 level, levels, layer, layers;
        const char* format = nullptr;
        bool depth_only = false;
        void Put(ImageBinding& to) const;
    };
    ViewOf View(const AmdGpu::Image& sharp, bool is_array, const std::string& wgsl_type);
    void MarkWritten(Surface& surface) {
        if (!surface.gpu_modified) {
            shapes[surface.address]++;
            if (!std::exchange(surface.listed, true)) {
                drawn.push_back(&surface);
            }
        }
        surface.gpu_modified = true;
        surface.written = ++write_counter;
    }
    void Forget(Surface& surface);

    std::multimap<VAddr, std::unique_ptr<Surface>> surfaces;
    std::vector<Surface*> drawn;
    std::unordered_map<VAddr, u32> shapes;
    struct Known {
        const u32* shape{};
        u32 then{};
        Surface* surface{};
        bool Good() const {
            return shape != nullptr && *shape == then;
        }
    };

    struct KnownTexture : Known {
        std::array<u64, 4> sharp;
        const void* type;
        bool is_array;
        bool gpu_modified;
        ImageBinding binding;
    };
    std::vector<KnownTexture> known_textures = std::vector<KnownTexture>(4096);
    struct KnownTarget : Known {
        AmdGpu::ColorBuffer cb;
        AmdGpu::CbDbExtent hint;
    };
    std::vector<KnownTarget> known_targets = std::vector<KnownTarget>(256);
    bool OnlyOneDrawn(const Surface& surface) const;
    u32 next_id = 1;
    u64 write_counter = 0;
    u64 frame = 0;
};

} // namespace Web
