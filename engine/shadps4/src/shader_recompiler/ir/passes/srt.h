// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstring>
#include <vector>
#include <boost/container/set.hpp>
#include <boost/container/small_vector.hpp>
#include "common/types.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

using PFN_SrtWalker = void PS4_SYSV_ABI (*)(const u32* /*user_data*/, u32* /*flat_dst*/);
PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size);

struct PersistentSrtInfo {
    // Special case when fetch shader uses step rates.
    struct SrtSharpReservation {
        u32 sgpr_base;
        u32 dword_offset;
        u32 num_dwords;
    };

    PFN_SrtWalker walker_func{};
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = 16; // NumUserDataRegs

    struct Step {
        enum class Kind : u8 { Follow, Copy, Back } kind;
        u32 from;
        u32 to;
    };
    std::vector<Step> steps;
    bool only_steps = true;
    bool Walk(const u32* user_data, u32* flat) const {
#ifdef __EMSCRIPTEN__
        const u64 memory = __builtin_wasm_memory_size(0) * 65536ULL;
        std::array<u64, 16> stack;
        u32 depth = 0;
        u64 at = reinterpret_cast<u64>(user_data);
        for (const Step& step : steps) {
            const u64 from = at + step.from;
            if (step.kind == Step::Kind::Back) {
                at = stack[--depth];
            } else if (from < 0x10000 || from + 8 > memory || !only_steps || depth == stack.size()) {
                return false;
            } else if (step.kind == Step::Kind::Copy) {
                std::memcpy(&flat[step.to], reinterpret_cast<const void*>(from), 4);
            } else {
                stack[depth++] = at;
                std::memcpy(&at, reinterpret_cast<const void*>(from), 8);
                at &= 0xFFFFFFFFFFFFULL;
            }
        }
        return true;
#else
        return false;
#endif
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader
