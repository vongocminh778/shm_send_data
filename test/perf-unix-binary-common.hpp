#pragma once
#include <cstdint>
#include <cstddef>

#pragma pack(push, 1)
struct DetObjectBin {
    uint32_t id;
    float    score;
    int32_t  x;
    int32_t  y;
    int32_t  w;
    int32_t  h;
};

struct DetMsgHeader {
    uint64_t seq;
    uint64_t send_ts_us;
    uint32_t count;   // number of DetObjectBin following header
};
#pragma pack(pop)

// Helper to compute total message size for N objects
inline size_t det_msg_size(uint32_t count) {
    return sizeof(DetMsgHeader) + count * sizeof(DetObjectBin);
}

