#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "core/wasm_layout.h"
using namespace Core::WasmLayout;
using u64_t = unsigned long long;
constexpr u64_t Piece = 16 << 20;
struct Taken {
    u64_t pieces = 0, highest = 0, wrong = 0;
};
static unsigned char* all[512];
static u64_t count = 0;
static Taken TakeAll(u64_t from, u64_t to) {
    Taken t;
    while (auto* p = static_cast<unsigned char*>(std::malloc(Piece))) {
        const auto at = reinterpret_cast<u64_t>(p);
        t.wrong += at < from || at + Piece > to;
        if (t.wrong) break;
        std::memset(p, 1 + static_cast<int>(count), Piece);
        all[count++] = p;
        t.pieces++;
        if (at + Piece > t.highest) t.highest = at + Piece;
    }
    return t;
}
int main() {
    const Taken first = TakeAll(HostBase, HostEnd);
    bool good = !first.wrong && first.highest <= HostEnd && first.highest > HostEnd - (192ULL << 20);
    std::printf("%s: %llu MB taken, the last piece ends at %llu MB, the limit is %llu MB\n", good ? "ok" : "FAILED", first.pieces * 16, first.highest >> 20, u64_t{HostEnd >> 20});

    __builtin_wasm_memory_grow(0, HostExtraMax / 65536 - __builtin_wasm_memory_size(0));
    auto* const before = reinterpret_cast<unsigned char*>(HostEnd);
    auto* const after = reinterpret_cast<unsigned char*>(HostExtraMin - 65536);
    std::memset(before, 0xA5, 65536);
    std::memset(after, 0xA5, 65536);
    const Taken second = TakeAll(HostExtraMin, HostExtraMax);
    bool kept = true;
    for (u64_t i = 0; i < 65536; i++) kept &= before[i] == 0xA5 && after[i] == 0xA5;
    for (u64_t i = 0; i < count; i++) {
        for (u64_t k = 0; k < Piece; k += 4096) kept &= all[i][k] == static_cast<unsigned char>(1 + i);
    }

    const u64_t had = count;
    while (count) std::free(all[--count]);
    const Taken again = TakeAll(HostBase, HostExtraMax);
    const bool more = !second.wrong && second.pieces * Piece >= HostExtraMax - HostExtraMin - (192ULL << 20) && kept && again.pieces >= had;
    std::printf("%s: %llu MB more after the game's memory, up to %llu MB, the limit is %llu MB; the game's %s; %llu of %llu pieces taken again\n", more ? "ok" : "FAILED",
                second.pieces * 16, second.highest >> 20, u64_t{HostExtraMax >> 20}, kept ? "untouched" : "DAMAGED", again.pieces, had);
    return good && more ? 0 : 1;
}
