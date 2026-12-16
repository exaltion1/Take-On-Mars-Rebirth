#include "InstanceBatch.h"
#include <cstdio>

int main() {
    using namespace tkom::gfx;
    if (BatchCount(0) != 0 || BatchCount(1) != 1 || BatchCount(54) != 1 || BatchCount(55) != 2)
        return 1;
    if (ConstantVectors(54) != 216 || kConstantStart + ConstantVectors(54) > 256)
        return 2;
    if (IndexedFrequency(3) != (3u | kIndexedData))
        return 3;
    ModelContextView context{};
    context.bytes[0x40] = 0x6;
    float distance = 4.0f;
    std::memcpy(context.bytes + 0x54, &distance, sizeof(distance));
    uint8_t packed[kInstanceStride]{};
    PackInstance(context, true, 2.0f, 1.0f, packed);
    float stored = 0;
    std::memcpy(&stored, packed + 0x30, sizeof(stored));
    if (stored != 7.0f) return 4;
    PackInstance(context, false, 2.0f, 1.0f, packed);
    uint32_t marker = 0;
    std::memcpy(&marker, packed + 0x30, sizeof(marker));
    if (marker != 0xbf800000u) return 5;
    if (!InstancingEnabled(1u << 21) || InstancingEnabled(1u << 20)) return 6;
    if (!SameInstanceGroup(reinterpret_cast<void*>(1), 6, reinterpret_cast<void*>(1), 6)) return 7;
    if (SameInstanceGroup(reinterpret_cast<void*>(1), 6, reinterpret_cast<void*>(2), 6)) return 8;
    if (SameInstanceGroup(reinterpret_cast<void*>(1), 6, reinterpret_cast<void*>(1), 2)) return 9;
    std::puts("instance batch contract: 54-cap, 64-byte stride, c32 upload, distance override");
    return 0;
}
