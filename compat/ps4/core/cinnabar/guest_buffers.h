#pragma once
#include <array>
#include <map>
#include <optional>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_web/web_gpu.h"

namespace Web {

namespace Results {
struct Range {
    VAddr address;
    u64 size;
    u64 batch;
};

std::vector<Range>& Pending();
bool OnTheirWay(VAddr address, u64 size);
inline bool wanted = false;
inline Range asked{};
inline bool Missing(VAddr address, u64 size) {
    const bool some = OnTheirWay(address, size);
    wanted |= some;
    if (some) {
        asked = {address, size};
    }
    return some;
}
}

class GuestBuffers {
public:
    struct Place {
        u32 buffer;
        u64 offset;
    };

    std::optional<Place> Get(Gpu::Batch& batch, VAddr address, u64 size, bool written = false);
    void Written(Gpu::Batch& batch, VAddr address, u64 size);

private:
    using Hashes = std::array<u32, 64>;
    static Hashes Hash(const void* page);
    struct Stretch {
        u32 buffer;
        VAddr end;
        std::vector<u32> sent;
        std::vector<u32> oldest;
        std::vector<u64> bound;
        std::vector<u64> whole;
        bool Bound(u64 page, u64 batch) const {
            return bound[page] == batch || whole[page >> 8] == batch;
        }
        void Bind(u64 first, u64 last, u64 batch);
        std::vector<Hashes> hash;
    };
    std::map<VAddr, Stretch>::iterator Cover(Gpu::Batch& batch, VAddr address, u64 size);
    static u64 NextOld(Stretch& s, u64 base, u64 page, u64 last);
    void Send(Gpu::Batch& batch, VAddr start, Stretch& s, u64 first, u64 last);
    void Audit(Gpu::Batch& batch, VAddr start, Stretch& s, u64 page, u64 size);

    std::map<VAddr, Stretch> stretches;
    struct Found {
        VAddr address;
        u64 size, epoch, batch;
        Place place;
        u32 now;
        Stretch* in;
    };

    std::vector<Found> found = std::vector<Found>(32768);
    std::vector<Found> found_large = std::vector<Found>(16384);
    std::map<VAddr, Stretch>::iterator recent = stretches.end();
    u32 next = 1;
};

bool Auditing();
void Missed(const char* what, VAddr address, u64 size, u64 of);
}
