#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <emscripten.h>
#include <emscripten/threading.h>
#include "common/logging/log.h"
#include "core/cinnabar/web_files.h"

namespace Core::WebFiles {
namespace {
constexpr u64 kFirst = 256 * 1024, kAhead = 1024 * 1024;
Ring ring;
std::mutex submitting;

double Number(const void* p) {
    return static_cast<double>(reinterpret_cast<u64>(p));
}
bool Finish(Request& request) {
    while (request.done.load(std::memory_order_acquire) == 0) {
        emscripten_futex_wait(&request.done, 0, std::numeric_limits<double>::infinity());
    }
    return request.done.load(std::memory_order_relaxed) == 1;
}
}

extern "C" EMSCRIPTEN_KEEPALIVE double cinnabar_files_ring() {
    static_assert(offsetof(Request, done) == 32 && offsetof(Ring, taken) == 4 && offsetof(Ring, slot) == 8);
    return Number(&ring);
}

Reader::~Reader() {
    Finish(now.request);
    Finish(next.request);
}

void Reader::Open(const std::string& path, u64 size_) {
    static const bool given = std::getenv("CINNABAR_FILES") != nullptr;
    constexpr std::string_view root = "/games/";
    if (given && path.starts_with(root)) {
        name = path.substr(root.size());
        size = size_;
    }
}

void Reader::Fetch(Request& request, u64 at, void* to, u64 count) {
    request.name = Number(name.c_str());
    request.at = static_cast<double>(at);
    request.to = Number(to);
    request.size = static_cast<double>(count);
    request.done.store(0, std::memory_order_release);
    std::scoped_lock lk{submitting};
    const s32 n = ring.submitted.load(std::memory_order_relaxed);
    while (n - ring.taken.load(std::memory_order_acquire) >= 64) {
        emscripten_thread_sleep(0.1);
    }
    ring.slot[static_cast<u32>(n) % 64].store(Number(&request), std::memory_order_relaxed);
    ring.submitted.store(n + 1, std::memory_order_release);
    emscripten_futex_wake(&ring.submitted, 1);
}

void Reader::Fill(Window& window, u64 at, u64 count) {
    Finish(window.request);
    window.at = at;
    window.bytes.resize(std::min(count, size - at));
    Fetch(window.request, at, window.bytes.data(), window.bytes.size());
}

s64 Reader::Read(void* dst, u64 count) {
    count = position < size ? std::min(count, size - position) : 0;
    u8* out = static_cast<u8*>(dst);
    const auto holds = [](const Window& w, u64 at) { return at >= w.at && at < w.at + w.bytes.size(); };
    for (u64 done = 0; done < count;) {
        const u64 at = position + done, left = count - done;
        if (!holds(now, at)) {
            if (holds(next, at)) {
                std::swap(now.bytes, next.bytes);
                std::swap(now.at, next.at);
                const bool good = Finish(next.request);
                next.bytes.clear();
                if (!good) {
                    now.bytes.clear();
                    return -1;
                }
            } else if (left >= kFirst) {
                Request whole;
                Fetch(whole, at, out + done, left);
                if (!Finish(whole)) {
                    LOG_ERROR(Kernel_Fs, "could not read {} bytes of {} at {}", left, name, at);
                    return -1;
                }
                break;
            } else {
                Fill(now, at, kFirst);
            }
        }
        if (!Finish(now.request)) {
            LOG_ERROR(Kernel_Fs, "could not read {} at {}", name, now.at);
            now.bytes.clear();
            return -1;
        }
        const u64 end = now.at + now.bytes.size(), n = std::min(left, end - at);
        std::memcpy(out + done, now.bytes.data() + (at - now.at), n);
        done += n;
        if (at + n > now.at + now.bytes.size() / 2 && end < size && !holds(next, end)) {
            Fill(next, end, kAhead);
        }
    }
    position += count;
    return static_cast<s64>(count);
}

}
