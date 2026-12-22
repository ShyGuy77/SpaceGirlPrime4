#pragma once
// QA1-PERF-B. Only the observed 1:1 internal scene ladders qualify. The early
// post-process hook does not always see the final display target.
typedef struct { uint32_t w, h; } PadSize;
static PadSize pad_extent(uint32_t w, uint32_t h) {
    static const PadSize steps[][13] = {
        {{957,539},{949,533},{939,528},{925,520},{915,515},{907,509},{896,504},
         {883,496},{872,491},{864,485},{853,480},{840,472},{829,467}},
        {{1436,808},{1424,800},{1408,792},{1388,780},{1372,772},{1360,764},{1344,756},
         {1324,744},{1308,736},{1296,728},{1280,720},{1260,708},{1244,700}},
        {{1915,1077},{1899,1067},{1877,1056},{1851,1040},{1829,1029},{1813,1019},{1792,1008},
         {1765,992},{1744,981},{1728,971},{1707,960},{1680,944},{1659,933}}
    };
    for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; ++i)
        for (unsigned j = 0; j < 13; ++j)
            if (steps[i][j].w == w && steps[i][j].h == h) return steps[i][0];
    return (PadSize){0};
}

// Use retention.h's reserve and hysteresis. Padding is optional even when
// NGX could still admit a feature under pressure. All units here are bytes.
static bool pad_room(uint64_t budget, uint64_t used, uint64_t extra, bool *pressure) {
    const uint64_t mib = 1048576;
    uint64_t reserve = budget < 4096 * mib ? 512 * mib : budget / 8;
    uint64_t room = budget > used ? budget - used : 0;
    *pressure = room < reserve + (*pressure ? 512 : 256) * mib || room < reserve || room - reserve < extra;
    return !*pressure;
}
