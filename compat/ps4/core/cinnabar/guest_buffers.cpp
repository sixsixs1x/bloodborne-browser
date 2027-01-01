#include <cstdlib>
#include <emscripten/threading.h>
#include <set>
#include <fmt/format.h>
#include <xxhash.h>
#include "common/alignment.h"
#include "common/logging/log.h"
#include "core/cinnabar/guest_buffers.h"
#include "core/cinnabar/pages.h"

namespace Web {
namespace Pages = Core::Pages;

constexpr u64 kStretch = 4_MB;
constexpr u64 kLongest = 1_GB;
constexpr u64 kSmall = 64_KB;
constexpr u64 kAhead = 16;

bool Auditing() {
    static const bool on = std::getenv("CINNABAR_AUDIT") != nullptr;
    return on;
}

void Missed(const char* what, VAddr address, u64 size, u64 of) {
    emscripten_thread_sleep(1);
    for (u64 p = (address >> Pages::kBits) - 1; p <= (address + of - 1) >> Pages::kBits; p++) {
        if (*reinterpret_cast<volatile u8*>(p) != 0) {
            return;
        }
    }
    static std::set<VAddr> places;
    static u64 count = 0;
    const u64 n = ++count;
    if ((places.size() < 400 && places.insert(address >> Pages::kBits).second) || (n & (n - 1)) == 0) {
        const u32 header = *reinterpret_cast<const u32*>(address);
        LOG_ERROR(Render, "AUDIT {}: {} at {:#x}, {} of {} bytes, changed without a mark; {}", n, what, address, size, of,
                  header >> 30 == 3 ? fmt::format("like a command, {:#x}", header >> 8 & 0xff) : "data");
        std::string words;
        for (u32 i = 0; i < std::min<u64>(size, 256) / 4; i++) {
            Gpu::Put(words, FMT_COMPILE(" {:x}"), reinterpret_cast<const u32*>(address)[i]);
        }
        LOG_ERROR(Render, "AUDIT {} has{}", n, words);
    }
}
GuestBuffers::Hashes GuestBuffers::Hash(const void* page) {
    Hashes all;
    for (u32 i = 0; i < all.size(); i++) {
        all[i] = static_cast<u32>(XXH3_64bits(static_cast<const u8*>(page) + i * 64, 64));
    }
    return all;
}

std::vector<Results::Range>& Results::Pending() {
    static std::vector<Range> pending;
    const u64 finished = Gpu::Finished();
    size_t done = 0;
    while (done < pending.size() && pending[done].batch <= finished) {
        done++;
    }
    pending.erase(pending.begin(), pending.begin() + done);
    return pending;
}
bool Results::OnTheirWay(VAddr address, u64 size) {
    return std::ranges::any_of(Pending(), [&](const Range& r) { return r.address < address + size && address < r.address + r.size; });
}

void GuestBuffers::Stretch::Bind(u64 first, u64 last, u64 batch) {
    for (u64 p = first; p <= last;) {
        if (p % 256 == 0 && p + 255 <= last) {
            whole[p >> 8] = batch;
            p += 256;
        } else {
            bound[p++] = batch;
        }
    }
}

u64 GuestBuffers::NextOld(Stretch& s, u64 base, u64 p, u64 last) {
    const auto old = [&](u64 page) { return s.sent[page] == 0 || Pages::Changed(base + page) > s.sent[page]; };
    while (p <= last) {
        const bool block = p % 256 == 0 && p + 255 <= last;
        if (block && s.oldest[p >> 8] != 0 && Pages::Unmarked(base + p) &&
            std::max(Pages::block[(base + p) >> 8], Pages::changed[base + p - 1]) <= s.oldest[p >> 8]) {
            p += 256;
            continue;
        }
        const u64 end = block ? p + 256 : std::min(last + 1, (p | 255) + 1);
        for (u64 at = p; at < end;) {
            if (at % 8 == 0 && at + 8 <= end && Pages::EightSame(base + at, &s.sent[at])) {
                at += 8;
            } else if (old(at)) {
                return at;
            } else {
                at++;
            }
        }
        if (block) {
            std::fill_n(s.sent.begin() + p, 256, Pages::now);
            s.oldest[p >> 8] = Pages::now;
        }
        p = end;
    }
    return p;
}

std::map<VAddr, GuestBuffers::Stretch>::iterator GuestBuffers::Cover(Gpu::Batch& batch, VAddr address, u64 size) {
    if (recent != stretches.end() && recent->first <= address && address + size <= recent->second.end) {
        return recent;
    }
    auto it = stretches.upper_bound(address);
    if (it != stretches.begin() && address + size <= std::prev(it)->second.end) {
        return recent = std::prev(it);
    }
    const VAddr memory_end = std::min<u64>(__builtin_wasm_memory_size(0) * 65536ULL, Pages::kCount << Pages::kBits);
    VAddr start = Common::AlignDown(address, kStretch), end = std::min<u64>(Common::AlignUp(address + size, kStretch), memory_end);
    auto first = stretches.upper_bound(start);
    if (first != stretches.begin() && std::prev(first)->second.end > start) {
        --first;
        start = first->first;
    }
    auto last = first;
    while (last != stretches.end() && last->first < end) {
        end = std::max(end, last->second.end);
        ++last;
    }
    if (end - start > kLongest) {
        return stretches.end();
    }
    const u64 pages = (end - start) >> Pages::kBits;
    const u64 blocks = (pages + 255) / 256;
    Stretch s{next++, end, std::vector<u32>(pages), std::vector<u32>(blocks), std::vector<u64>(pages), std::vector<u64>(blocks), std::vector<Hashes>(Auditing() ? pages : 0)};
    batch.Add({{"op", "buffer"}, {"id", s.buffer}, {"size", end - start}});
    for (auto old = first; old != last; ++old) {
        const u64 at = (old->first - start) >> Pages::kBits;
        std::ranges::copy(old->second.sent, s.sent.begin() + at);
        std::ranges::copy(old->second.hash, s.hash.begin() + at);
        batch.Add({{"op", "copyBuffer"}, {"src", old->second.buffer}, {"dst", s.buffer}, {"offset", old->first - start}, {"size", old->second.end - old->first}});
        batch.Add({{"op", "destroyBuffer"}, {"id", old->second.buffer}});
    }
    if (first != last) {
        std::ranges::fill(s.whole, batch.Number());
    }
    if (first != last) {
        std::ranges::fill(found, Found{});
        std::ranges::fill(found_large, Found{});
    }
    stretches.erase(first, last);
    return recent = stretches.emplace(start, std::move(s)).first;
}

void GuestBuffers::Send(Gpu::Batch& batch, VAddr start, Stretch& s, u64 first, u64 last) {
    bool bound = false;
    for (u64 p = first; p < last; p++) {
        bound |= s.Bound(p, batch.Number());
        s.sent[p] = Pages::now;
    }
    const VAddr begin = start + (first << Pages::kBits), end = start + (last << Pages::kBits);
    std::vector<std::pair<VAddr, VAddr>> parts{{begin, end}};
    for (const auto& r : Results::Pending()) {
        const VAddr from = r.address, to = r.address + r.size;
        for (const auto& [a, b] : std::exchange(parts, {})) {
            if (a < std::min(b, from)) {
                parts.emplace_back(a, std::min(b, from));
            }
            if (std::max(a, to) < b) {
                parts.emplace_back(std::max(a, to), b);
            }
        }
    }
    for (const auto& [a, b] : parts) {
        const u8* sent;
        if (bound) {
            const u64 from = batch.Upload(reinterpret_cast<const void*>(a), b - a);
            sent = batch.Uploaded(from);
            batch.AddText(fmt::format(R"({{"op":"send","buffer":{},"offset":{},"from":{},"size":{}}})", s.buffer, a - start, from, b - a));
        } else {
            u8* copy;
            const u64 at = batch.Aside(b - a, &copy);
            std::memcpy(copy, reinterpret_cast<const void*>(a), b - a);
            sent = copy;
            batch.AddText(fmt::format(R"({{"op":"sendFirst","buffer":{},"offset":{},"ptr":{},"size":{}}})", s.buffer, a - start, at, b - a));
        }
        if (Auditing()) {
            for (u64 p = first; p < last; p++) {
                s.hash[p] = parts.size() == 1 && a == begin && b == end ? Hash(sent + ((p - first) << Pages::kBits)) : Hashes{};
            }
        }
    }
}

void GuestBuffers::Audit(Gpu::Batch& batch, VAddr start, Stretch& s, u64 p, u64 size) {
    if (s.hash[p][0] == 0) {
        return;
    }
    const VAddr page = start + (p << Pages::kBits);
    const auto now = Hash(reinterpret_cast<const void*>(page));
    u32 from = 64, changed = 0;
    for (u32 i = 0; i < 64; i++) {
        if (now[i] != s.hash[p][i]) {
            from = std::min(from, i);
            changed++;
        }
    }
    if (changed != 0) {
        Missed("a buffer", page + from * 64, changed * 64, size);
        Send(batch, start, s, p, p + 1);
    }
}

void GuestBuffers::Written(Gpu::Batch& batch, VAddr address, u64 size) {
    const auto it = std::prev(stretches.upper_bound(address));
    Stretch& s = it->second;
    const u64 base = it->first >> Pages::kBits, first = address >> Pages::kBits, last = (address + size - 1) >> Pages::kBits;
    std::vector<bool> same(last - first + 2);
    for (u64 p = first; p <= last + 1 && p - base < s.sent.size(); p++) {
        same[p - first] = s.sent[p - base] != 0 && std::max(Pages::changed[p - 1], Pages::changed[p]) <= s.sent[p - base];
    }
    Pages::now++;
    Pages::epoch++;
    for (u64 p = first; p <= last + 1 && p - base < s.sent.size(); p++) {
        if (p <= last) {
            Pages::changed[p] = Pages::block[p >> 8] = Pages::now;
            if (Auditing()) {
                s.hash[p - base] = {};
            }
        }
        if (same[p - first]) {
            s.sent[p - base] = Pages::now;
        }
    }
    Results::Pending().push_back({address, size, batch.Number()});
}

std::optional<GuestBuffers::Place> GuestBuffers::Get(Gpu::Batch& batch, VAddr address, u64 size, bool written) {
    if (size == 0 || !Pages::Tracks(address, size) || address + size > __builtin_wasm_memory_size(0) * 65536ULL) {
        return std::nullopt;
    }
    const u64 key = (address >> 2) * 0x9E3779B97F4A7C15ULL ^ size * 0xC2B2AE3D27D4EB4FULL;
    Found* const pair = size > kSmall ? &found_large[key >> 51 << 1] : &found[key >> 50 << 1];
    const auto is_it = [&](const Found& f) { return f.address == address && f.size == size; };
    Found& known = is_it(pair[0]) || (!is_it(pair[1]) && pair[0].epoch <= pair[1].epoch) ? pair[0] : pair[1];
    if (is_it(known) && !written && !Auditing() && (known.epoch == Pages::epoch || Pages::Same(address, size, known.now))) {
        known.epoch = Pages::epoch;
        known.now = Pages::now;
        if (known.batch != batch.Number()) {
            known.batch = batch.Number();
            known.in->Bind(known.place.offset >> Pages::kBits, (known.place.offset + size - 1) >> Pages::kBits, batch.Number());
        }
        return known.place;
    }
    const auto it = Cover(batch, address, size);
    if (it == stretches.end()) {
        return std::nullopt;
    }
    const VAddr start = it->first;
    Stretch& s = it->second;
    const u64 base = start >> Pages::kBits, first = (address - start) >> Pages::kBits, last = (address + size - 1 - start) >> Pages::kBits;
    const auto old = [&](u64 p) { return s.sent[p] == 0 || Pages::Changed(base + p) > s.sent[p]; };
    if (size <= kSmall && !written) {
        for (u64 p = first; p <= last; p++) {
            if (s.Bound(p, batch.Number()) && old(p) && !Results::OnTheirWay(address, size)) {
                return std::nullopt;
            }
        }
    }
    for (u64 p = first; Auditing() && p <= last; p++) {
        if (!old(p)) {
            Audit(batch, start, s, p, size);
        }
    }
    for (u64 p = first; (p = NextOld(s, base, p, last)) <= last;) {
        const u64 limit = std::min<u64>(last + 1 + kAhead, s.sent.size());
        u64 end = p + 1;
        const bool bound = s.Bound(p, batch.Number());
        while (end < limit && s.Bound(end, batch.Number()) == bound && old(end)) {
            end++;
        }
        Send(batch, start, s, p, end);
        p = end;
    }
    s.Bind(first, last, batch.Number());
    known = {address, size, Pages::epoch, batch.Number(), {s.buffer, address - start}, Pages::now, &s};
    return known.place;
}
}
