// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The browser's WebGPU device, as seen from the emulator's threads. The device itself lives on
// the page's main thread (emscripten/webgpu.js creates it before the runtime starts): work is
// recorded here as a Batch - a list of commands (JSON) plus an upload area of data copied out of
// guest memory - and handed to the page, which runs batches strictly in the order they were
// submitted. Submitting never blocks unless the caller asks to wait for results (readbacks), and
// waiting must happen on a pthread - the GPU command processor or any other emulator thread,
// never the browser main thread.
//
// The commands and what they reference (shader, pipeline and texture ids, all assigned on this
// side) are described in emscripten/webgpu.js.

#pragma once

#include <memory>
#include <string>
#include <vector>
#include <iterator>
#include <fmt/compile.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/types.h"

namespace Web::Gpu {

using Json = nlohmann::json;

template <typename Format, typename... T>
void Put(std::string& to, const Format& format, const T&... values) {
    static thread_local fmt::memory_buffer text;
    text.clear();
    fmt::format_to(fmt::appender(text), format, values...);
    to.append(text.data(), text.size());
}

// Optional device features the renderer adapts to (all false without a device).
struct Features {
    bool bc;                 // texture-compression-bc
    bool float32_filterable; // r32float & co. can be sampled with filtering
    bool depth_clip_control; // unclippedDepth
    bool depth32_stencil8;   // depth32float-stencil8
    bool dual_source;        // dual-source-blending
    bool rg11b10_renderable; // rg11b10ufloat-renderable
    u32 max_texture_size;    // maxTextureDimension2D
    u64 max_binding_size;    // maxStorageBufferBindingSize
};

// Logs `message` (as an error or a warning) the first time it comes up: binding problems and
// unsupported state recur on every draw.
void LogOnce(bool error, const std::string& message);

// True when there is a device (a browser with WebGPU, and the page didn't turn it off).
bool Available();

void Build(const Json& command);
const Features& GetFeatures();

// Upload offsets are aligned for binding storage and uniform buffers at them.
constexpr u64 UploadAlignment = 256;

u64 Finished();
enum class Why { Fence, Draw, Job, Copy, Pieces, Memory, Arguments, List, Pixels, Picture, Count };
void WaitUntilFinished(u64 batch);
void WaitUntilFinished(u64 batch, Why why);

class Batch {
public:
    Batch();
    ~Batch();
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;

    // Copies `size` bytes into the upload area; returns where they are (UploadAlignment-aligned).
    u64 Upload(const void* data, u64 size);
    u64 Allocate(u64 size, u8** out);
    u64 Aside(u64 size, u8** out);
    const u8* Uploaded(u64 offset) const {
        return block + HeaderSize + offset;
    }
    u64 UploadSize() const {
        return used;
    }

    u64 Held() const {
        return used + aside;
    }

    bool Full() const {
        return Held() > MaxUpload || count > MaxCommands;
    }

    void Add(const Json& command) {
        AddText(command.dump(-1, ' ', false, Json::error_handler_t::replace));
    }
    void AddText(std::string_view command) {
        text += count++ == 0 ? '[' : ',';
        text += command;
    }
    size_t NumCommands() const {
        return count;
    }

    u64 Number() const {
        return number;
    }
    bool Empty() const {
        return count == 0;
    }

    // Hands the batch to the page and starts a new one. With `wait`, blocks until the page has
    // run it and copied every readback into linear memory; false if the page reported an error.
    bool Submit(bool wait, Why why = Why::Job);

private:
    static constexpr u64 HeaderSize = 64, MaxUpload = 8ULL << 20;
    static constexpr size_t MaxCommands = 192;
    u64 Take(u64 size);
    void Reserve(u64 bytes);
    static void* Memory(void* old, u64 wanted, u64 needed, u64* got);

    std::string text;
    size_t count = 0;
    u8* block = nullptr;
    u64 room = 0, used = 0, usual = 0;
    struct Side {
        Side* before;
        u64 size, used;
    };
    Side* sides = nullptr;
    u64 aside = 0;
    friend void FreeSides(void* first);
    u64 number = NextNumber();
    static u64 NextNumber();
};

} // namespace Web::Gpu
