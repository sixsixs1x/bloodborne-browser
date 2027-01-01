#pragma once
#include "common/types.h"
#include "core/interpreter/cpu.h"

namespace Core::Recomp {
using Fn = void (*)(Interpreter::CpuState*);

constexpr u64 kFrameBase = 0x00007E0000000000ULL;

void OnGameLoaded(VAddr base);
bool Active();
Fn At(u64 address);
void Enter(Interpreter::Cpu& cpu, Fn fn);
[[noreturn]] void ReturnToOuter(u64 address);
}
