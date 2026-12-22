#pragma once
#include <stdint.h>
namespace retention {
constexpr unsigned capacity = 13;
constexpr uint64_t MiB = 1048576;
struct Budget { uint64_t total, used; }; // MiB
struct Limit { unsigned slots; uint64_t charge; bool admit; };

// Admission weights only. NGX does not guarantee a per-handle allocation size.
inline uint64_t weight(uint32_t w, uint32_t h) {
    uint64_t pixels = uint64_t(w) * h;
    uint64_t n = pixels / 8192 + (pixels % 8192 != 0);
    return n < 96 ? 96 : n;
}
inline Limit limits(Budget b, uint64_t request, bool &pressure) {
    if (!b.total) {
        pressure = false;
        return {4, 384, true};
    }
    uint64_t room = b.total > b.used ? b.total - b.used : 0;
    uint64_t reserve = b.total < 4096 ? 512 : b.total / 8;
    pressure = room < reserve + (pressure ? 512 : 256);
    if (pressure) return {2, 192, room >= reserve + request};
    if (b.total < 8192) return {4, 384, room >= reserve + request};
    return {capacity, b.total < 18432 ? b.total / 12 : 1536, room >= reserve + request};
}

// Always leave room for the active and incoming extents, even if larger than the retention
// allowance. A blocked miss returns null for the host's existing fallback.
template<class F, class Drop>
F *select(F (&pool)[capacity], F *last, F *hit, uint64_t done,
          Limit limit, uint64_t request, Drop drop) {
    unsigned count = 0;
    uint64_t cost = 0;
    for (auto &f : pool) if (f.handle) {
        ++count;
        cost += weight(f.w, f.h);
    }
    bool add = !hit && limit.admit;
    while (count + add > limit.slots ||
           (count + add > 2 && cost + (add ? request : 0) > limit.charge)) {
        F *victim = nullptr;
        for (auto &f : pool)
            if (f.handle && &f != last && &f != hit && f.tag <= done &&
                (!victim || f.used < victim->used)) victim = &f;
        if (!victim) return hit;
        cost -= weight(victim->w, victim->h);
        --count;
        drop(victim);
    }
    if (add) for (auto &f : pool) if (!f.handle) return &f;
    return hit;
}
}
