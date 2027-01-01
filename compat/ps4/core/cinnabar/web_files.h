#pragma once
#include <atomic>
#include <string>
#include <vector>
#include "common/types.h"

namespace Core::WebFiles {

struct Request {
    double name, at, to, size;
    std::atomic<s32> done{1};
};
struct Ring {
    std::atomic<s32> submitted{0}, taken{0};
    std::atomic<double> slot[64]{};
};

class Reader {
public:
    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader();
    void Open(const std::string& path, u64 size);
    bool Active() const {
        return !name.empty();
    }
    s64 Read(void* dst, u64 count);

    u64 position = 0;
    u64 size = 0;

private:
    struct Window {
        std::vector<u8> bytes;
        u64 at = 0;
        Request request;
    };
    void Fetch(Request& request, u64 at, void* to, u64 count);
    void Fill(Window& window, u64 at, u64 count);

    std::string name;
    Window now, next;
};
}
