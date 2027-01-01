#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include "common/thread.h"
#include "common/types.h"
#include "video_core/renderer_web/web_gpu.h"

namespace Web {

class Signals {
public:
    ~Signals() {
        if (thread.joinable()) {
            After(0, {});
            thread.join();
        }
    }

    void After(u64 batch, std::function<void()> tell, VAddr label = 0, u32 value = 0) {
        std::scoped_lock lk{mutex};
        queue.push_back({batch, std::move(tell), label, value});
        if (!thread.joinable()) {
            thread = std::thread{[this] { Run(); }};
        }
        changed.notify_all();
    }
    bool Empty() {
        std::scoped_lock lk{mutex};
        return queue.empty();
    }

    std::optional<u32> Coming(VAddr label) {
        std::scoped_lock lk{mutex};
        for (auto it = queue.rbegin(); it != queue.rend(); ++it) {
            if (it->label == label) {
                return it->value;
            }
        }
        return std::nullopt;
    }

    void Wait() {
        std::unique_lock lk{mutex};
        changed.wait(lk, [this] { return queue.empty(); });
    }

private:
    struct Signal {
        u64 batch;
        std::function<void()> tell;
        VAddr label;
        u32 value;
    };
    void Run() {
        Common::SetCurrentThreadName("Cinnabar:Signals");
        std::unique_lock lk{mutex};
        while (true) {
            changed.wait(lk, [this] { return !queue.empty(); });
            const Signal& next = queue.front();
            lk.unlock();
            if (!next.tell) {
                return;
            }
            Gpu::WaitUntilFinished(next.batch);
            next.tell();
            lk.lock();
            queue.pop_front();
            changed.notify_all();
        }
    }
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Signal> queue;
    std::thread thread;
};

}
