// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Core::WasmLayout {

constexpr VAddr SystemManagedMin = 0x400000ULL;
constexpr VAddr SystemManagedMax = 0x13FFFFFFULL;
constexpr VAddr SystemReservedMin = 0x54000000ULL;
constexpr VAddr SystemReservedMax = 0x67FFFFFFULL;
constexpr VAddr UserMin = 0x68000000ULL;
constexpr VAddr UserMax = 0x3FFFFFFFFULL;
#ifdef CINNABAR_TEST_GAME_MEMORY
constexpr u64 GameMemory = CINNABAR_TEST_GAME_MEMORY;
#else
constexpr u64 GameMemory = (4608ULL + 448ULL) << 20;
#endif
constexpr VAddr HostExtraMin = UserMin + GameMemory;
constexpr VAddr HostExtraMax = HostExtraMin + (512ULL << 20);
constexpr VAddr HighMin = 0x1000000000ULL;
constexpr VAddr HighMax = 0xFFFFFFFFFFULL;

constexpr VAddr HostBase = 0x14000000ULL;
constexpr VAddr HostEnd = SystemReservedMin;

constexpr VAddr GameModuleLoadBase = 0x8000000ULL;
constexpr VAddr DefaultMappingBase = UserMin;

// Native shadPS4 hard-codes a few addresses inside the system reserved range (0x7FFFFC000+);
// these are the same offsets' counterparts inside the compressed range above.
constexpr VAddr SystemModuleLoadBase = SystemReservedMin;
constexpr VAddr KernelFlexibleBase = SystemReservedMin + 0x2000000ULL; // native 0x880000000
constexpr VAddr KernelTlsAllocBase = KernelFlexibleBase + 0x1000000ULL; // native 0x881000000
// libSceGnmDriver's fixed direct-memory mapping, natively 0xfe0000000 near the top of system
// reserved.
constexpr VAddr GnmDriverBase = SystemReservedMax + 1 - 0x1000000ULL;
constexpr VAddr UsrStack = SystemManagedMax + 1 - 0x4000ULL;

} // namespace Core::WasmLayout
