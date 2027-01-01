#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>
#include "common/logging/log.h"
#include "core/cinnabar/recomp.h"
#include "core/interpreter/hle.h"

using namespace Core::Interpreter;

extern "C" {
struct RcApi {
    u32 version;
    u64 image_base;
    u64 (*step)(CpuState*);
    void (*call)(CpuState*, u64 target, u64 next);
    void (*tail)(CpuState*);
    void (*bail)(CpuState*, u64 entry_rsp);
    void (*trace)(u64, const u64*, const CpuState*);
    const u32* starts;
    u64 start_count;
    void (*thrown)(CpuState*, u64 next);
};
struct RcFunction {
    u64 offset, size, hash;
    Core::Recomp::Fn fn;
    Core::Recomp::Fn* direct;
};
#ifdef CINNABAR_GAME
const RcFunction* bb_recomp_init(const RcApi* api, size_t* count);
#endif
}

extern "C" void cinnabar_interpret(CpuState* s, u64 offset);

static_assert(offsetof(CpuState, gpr) == 0 && offsetof(CpuState, rip) == 128 && offsetof(CpuState, rflags) == 136);
static_assert(offsetof(CpuState, ymm) == 144 && sizeof(Vec) == 32 && offsetof(CpuState, mxcsr) == 656);
static_assert(offsetof(CpuState, fs_base) == 664 && offsetof(CpuState, gs_base) == 672 && offsetof(CpuState, tcb) == 680);

namespace Core::Recomp {
namespace {

struct Entry {
    u64 address;
    Fn fn;
};
std::unique_ptr<Entry[]> table;
u64 mask = 0;
int shift = 0;
std::atomic<bool> active{false};
u64 loaded_at = 0;

thread_local u32 depth = 0;
struct Outer {
    u32 depth;
};

std::atomic<u64> runs{0}, steps{0};

Cpu& CpuOf(CpuState* s) {
    return *reinterpret_cast<Cpu*>(reinterpret_cast<u8*>(s) - offsetof(Cpu, s));
}

void Interpret(Cpu& cpu, u64 slot) {
    struct Depth {
        u32 at = depth++;
        ~Depth() {
            depth = at;
        }
    } here;
    if (const u64 n = runs.fetch_add(1, std::memory_order_relaxed) + 1; (n & (n - 1)) == 0 && n >= 1024) {
        LOG_INFO(Core, "Cinnabar: {} runs of the interpreter, {} single instructions so far, now {:#x}", n,
                 steps.load(), cpu.s.rip);
    }
    const u64 stop = kFrameBase + u64{here.at} * 16, back = cpu.Load<u64>(slot);
    cpu.Store<u64>(slot, stop);
    try {
        cpu.RunUntil(stop, false);
    } catch (const Outer& outer) {
        if (outer.depth != here.at) {
            throw;
        }
    }
    cpu.s.rip = back;
}

u64 stubs = 0, stubs_size = 0;
bool IsStub(const u8* code) {
    return code[0] == 0xFF && code[1] == 0x25;
}
u64 StubTarget(Cpu& cpu, const u8* code) {
    s32 disp;
    std::memcpy(&disp, code + 2, 4);
    return cpu.Load<u64>(cpu.s.rip + 6 + static_cast<s64>(disp));
}

void Run(Cpu& cpu) {
    if (cpu.s.rip - stubs < stubs_size) {
        cpu.s.rip = StubTarget(cpu, reinterpret_cast<const u8*>(cpu.s.rip));
    }
    if (cpu.s.rip >= kThunkBase) {
        InvokeThunk(cpu, cpu.s.rip);
        return;
    }
    if (const Fn fn = At(cpu.s.rip)) {
        fn(&cpu.s);
        return;
    }

    const u8* code = cpu.Ptr(cpu.s.rip, 6);
    if (IsStub(code)) {
        const u64 target = StubTarget(cpu, code);
        if (target >= kThunkBase || At(target)) {
            cpu.s.rip = target;
            Run(cpu);
            return;
        }
    }
    Interpret(cpu, cpu.s.gpr[RSP]);
}

u64 RcStep(CpuState* s) {
    steps.fetch_add(1, std::memory_order_relaxed);
    CpuOf(s).StepOne();
    return s->rip;
}
void RcCall(CpuState* s, u64 target, u64 next) {
    Cpu& cpu = CpuOf(s);
    cpu.Push64(next);
    s->rip = target;
    Run(cpu);
}
void RcTail(CpuState* s) {
    Run(CpuOf(s));
}
void RcBail(CpuState* s, u64 entry_rsp) {
    Interpret(CpuOf(s), entry_rsp);
}

void RcThrown(CpuState*, u64 next) {
    LOG_CRITICAL(Core, "Cinnabar: the game throws a C++ exception at {:#x}. If it catches it, it goes on with wrong registers.", next);
}

thread_local Cpu* shadow = nullptr;
thread_local u64 previous = 0, first = 0;
std::atomic<int> differences{0};
void RcTrace(u64 offset, const u64* r, const CpuState* s) {
    if (differences > 0) {
        return;
    }
    if (!shadow) {
        shadow = new Cpu();
        first = offset;
    }
    if (offset == first) {
        shadow->s = *s;
    } else {
        for (int i = 0; i < 16; ++i) {
            if (shadow->s.gpr[i] != r[i] && differences++ == 0) {
                LOG_CRITICAL(Core, "Cinnabar: after {:#x} ({}) register {} is {:#x}, should be {:#x}", previous,
                             ZydisMnemonicGetString(static_cast<ZydisMnemonic>(
                                 shadow->Decode(loaded_at + previous)->raw_mnemonic)), i, r[i], shadow->s.gpr[i]);
            }
        }
        if (shadow->s.rip != loaded_at + offset && differences++ == 0) {
            LOG_CRITICAL(Core, "Cinnabar: after {:#x} ({}) it goes to {:#x}, should go to {:#x}, flags {:#x}", previous,
                         ZydisMnemonicGetString(static_cast<ZydisMnemonic>(
                             shadow->Decode(loaded_at + previous)->raw_mnemonic)),
                         offset, shadow->s.rip - loaded_at, shadow->s.rflags);
        }
    }
    std::memcpy(shadow->s.gpr.data(), r, sizeof(u64) * 16);
    shadow->s.rip = loaded_at + offset;
    previous = offset;
    const Insn* in = shadow->Decode(shadow->s.rip);
    shadow->next_rip = shadow->s.rip + in->length;
    u8 kept[5][64];
    u8* at[5]{};
    for (int i = 0; i < in->nops; ++i) {
        if (in->op[i].kind == OpKind::Mem && in->mnemonic != ZYDIS_MNEMONIC_LEA && in->mnemonic != ZYDIS_MNEMONIC_NOP) {
            at[i] = reinterpret_cast<u8*>(shadow->EffectiveAddress(in->op[i]));
        }
    }
    at[4] = reinterpret_cast<u8*>(r[RSP] - 32);
    for (int i = 0; i < 5; ++i) {
        if (at[i]) {
            std::memcpy(kept[i], at[i], 64);
        }
    }
    shadow->StepOne();
    for (int i = 0; i < 5; ++i) {
        if (at[i]) {
            std::memcpy(at[i], kept[i], 64);
        }
    }
}

bool SameCode(const RcFunction& f, VAddr base, bool& checked) {
    const u8* code = reinterpret_cast<const u8*>(base + f.offset);
    u64 h = 0xcbf29ce484222325ULL;
    checked = true;
    for (u64 i = 0; i < f.size; ++i) {
        if (code[i] == 0x64 || code[i] == 0x65) {
            checked = false;
            return true;
        }
        h = (h ^ code[i]) * 0x100000001b3ULL;
    }

    for (u64 i = f.size; h != f.hash && i < f.size + 14; ++i) {
        h = (h ^ code[i]) * 0x100000001b3ULL;
    }
    return h == f.hash;
}

}

bool Active() {
    return active.load(std::memory_order_acquire);
}

Fn At(u64 address) {
    if (!active.load(std::memory_order_acquire)) {
        return nullptr;
    }
    for (u64 i = (address * 0x9e3779b97f4a7c15ULL) >> shift;; i = (i + 1) & mask) {
        if (table[i].address == address) {
            return table[i].fn;
        }
        if (!table[i].address) {
            return nullptr;
        }
    }
}

void Enter(Cpu& cpu, Fn fn) {
    if (cpu.s.fs_base) {
        cpu.s.tcb = cpu.Load<u64>(cpu.s.fs_base);
    }
    const u64 back = cpu.Load<u64>(cpu.s.gpr[RSP]);
    fn(&cpu.s);
    cpu.s.rip = back;
}

void ReturnToOuter(u64 address) {
    throw Outer{static_cast<u32>((address - kFrameBase) / 16)};
}

void FindStubs(VAddr from, VAddr to) {
    for (u64 at = from; at + 16 <= to; at += 8) {
        u64 end = at;
        while (end + 16 <= to && IsStub(reinterpret_cast<const u8*>(end))) {
            end += 16;
        }
        if (end - at > stubs_size) {
            stubs = at;
            stubs_size = end - at;
        }
        at = std::max(at, end - (end > at ? 8 : 0));
    }
    LOG_INFO(Core, "Cinnabar: {} imports in a row at {:#x}", stubs_size / 16, stubs);
}

void OnGameLoaded([[maybe_unused]] VAddr base) {
#ifdef CINNABAR_GAME
    loaded_at = base;
    static RcApi api{4, base, RcStep, RcCall, RcTail, RcBail, RcTrace, nullptr, 0, RcThrown};
    size_t count = 0;
    const RcFunction* functions = bb_recomp_init(&api, &count);
    int bits = 10;
    while ((u64{1} << bits) < 2 * u64{count}) {
        ++bits;
    }
    table = std::make_unique<Entry[]>(u64{1} << bits);
    mask = (u64{1} << bits) - 1;
    shift = 64 - bits;
    static std::vector<u32> starts(functions[count - 1].offset / 16 + 1);
    size_t same = 0, different = 0, unchecked = 0;
    for (size_t k = 0; k < count; ++k) {
        bool checked;
        const bool ok = SameCode(functions[k], base, checked);
        ++(!checked ? unchecked : ok ? same : different);
        const u64 address = base + functions[k].offset;
        u64 i = (address * 0x9e3779b97f4a7c15ULL) >> shift;
        while (table[i].address) {
            i = (i + 1) & mask;
        }
        table[i] = {address, functions[k].fn};
        if (functions[k].offset % 16 == 0) {
            starts[functions[k].offset / 16] = static_cast<u32>(reinterpret_cast<uintptr_t>(functions[k].fn));
        }
    }
    LOG_INFO(Core, "Cinnabar: {} compiled functions; {} match the loaded game, {} differ, {} not checked", count,
             same, different, unchecked);
    if (different) {
        LOG_CRITICAL(Core, "Cinnabar: the compiled code is not from this game: not used");
        return;
    }
    FindStubs(base, base + functions[count - 1].offset + functions[count - 1].size + 0x10000);
    api.starts = starts.data();
    api.start_count = starts.size();
    active.store(true, std::memory_order_release);
#endif
}

}

extern "C" void cinnabar_interpret(CpuState* s, u64 offset) {
    s->rip = Core::Recomp::loaded_at + offset;
    Core::Recomp::Interpret(Core::Recomp::CpuOf(s), s->gpr[RSP]);
}
