#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <emscripten.h>
#include <emscripten/threading.h>
#include "core/cinnabar/web_sound.h"

namespace Libraries::AudioOut {
namespace {
struct Ring {
    static constexpr u32 Size = 16384, Filled = 2048;
    std::atomic<u32> written, read, empty, clock;
    float frames[Size][2];
};
static_assert(offsetof(Ring, frames) == 16);

class WebPort final : public PortBackend {
public:
    explicit WebPort(const PortOut& port) : format{port.format_info}, count{port.buffer_frames} {
        gain.fill(1.0f);
        MAIN_THREAD_ASYNC_EM_ASM({ if (Module["cinnabarSound"]) Module["cinnabarSound"](Number($0)); }, ring);
    }

    void Output(void* data) override {
        if (data == nullptr) {
            return;
        }

        constexpr float Middle = 0.7071f;
        const u32 channels = format.num_channels;
        const auto* as_float = static_cast<const float*>(data);
        const auto* as_s16 = static_cast<const s16*>(data);
        u32 at = ring->written.load(std::memory_order_relaxed);
        for (u32 i = 0; i < count; i++, at++) {
            std::array<float, 8> v{};
            for (u32 c = 0; c < channels; c++) {
                const u32 n = i * channels + c;
                v[c] = gain[c] * (format.is_float ? as_float[n] : as_s16[n] * (1.0f / 32768.0f));
            }
            auto& out = ring->frames[at % Ring::Size];
            out[0] = v[0] + Middle * (v[2] + v[4] + v[6]);
            out[1] = (channels == 1 ? v[0] : v[1]) + Middle * (v[2] + v[5] + v[7]);
        }
        ring->written.store(at, std::memory_order_release);
    }

    bool WaitForRoom() override {
        while (true) {
            const u32 clock = ring->clock.load(std::memory_order_acquire);
            const s32 ahead = static_cast<s32>(ring->written.load(std::memory_order_relaxed) - ring->read.load(std::memory_order_relaxed));
            const s32 frames = static_cast<s32>(count), full = static_cast<s32>(Ring::Filled), played = static_cast<s32>(clock - seen);
            seen = clock;
            due = std::min(due + played + (ahead < full - 2 * frames ? played / 2 : 0), (ahead < full / 2 ? 3 : 2) * frames);
            if (due >= frames && ahead + frames <= full) {
                due -= frames;
                return true;
            }

            if (emscripten_futex_wait(&ring->clock, clock, 100.0) == -ETIMEDOUT) {
                return false;
            }
        }
    }

    void SetVolume(const std::array<int, 8>& volumes) override {
        for (u32 c = 0; c < 8; c++) {
            gain[c] = static_cast<float>(volumes[c]) / ORBIS_AUDIO_OUT_VOLUME_0DB;
        }
    }

private:
    const AudioFormatInfo format;
    const u32 count;
    std::array<float, 8> gain;
    u32 seen = 0;
    s32 due = 0;
    Ring* const ring = new Ring{};
};
}

std::unique_ptr<PortBackend> WebSoundOut::Open(PortOut& port) {
    return std::make_unique<WebPort>(port);
}
}
