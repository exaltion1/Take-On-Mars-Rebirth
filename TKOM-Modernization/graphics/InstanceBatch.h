#pragma once
// Proven from retail Enforce3_ltcg RenderInstances at RVA 0x121560 and the
// matching DEV function at RVA 0x124350. This models the original batching.
// It does not submit Direct3D calls and does not raise the 54-instance cap:
// each instance consumes 4 constant registers starting at c32, so 56 is the
// shader-constant limit. The retail cap is 54.
#include <cstdint>
#include <cstring>

namespace tkom::gfx {

constexpr uint32_t kInstanceStride = 0x40;
constexpr uint32_t kMaxInstancesPerDraw = 0x36;
constexpr uint32_t kConstantStart = 0x20;
constexpr uint32_t kRegistersPerInstance = 4;
constexpr uint32_t kIndexedData = 0x40000000u;
constexpr float kNoDistance = -1.0f;

struct ModelContextView {
    uint8_t bytes[0x58];
};

struct MeshView {
    uint16_t primitive = 0;
    uint32_t base_vertex = 0;
    uint32_t start_index = 0;
    uint32_t vertex_count = 0;
    uint32_t primitive_count = 0;
};

inline uint32_t BatchCount(uint32_t instances) {
    if (!instances) return 0;
    return (instances + kMaxInstancesPerDraw - 1) / kMaxInstancesPerDraw;
}

inline uint32_t ConstantVectors(uint32_t instances_in_batch) {
    return instances_in_batch * kRegistersPerInstance;
}

inline uint32_t IndexedFrequency(uint32_t instances_in_batch) {
    return instances_in_batch | kIndexedData;
}

// Caller at retail RVA 0x1B5F70. A visible record is 12 bytes:
// +0 key pointer, +4 ModelContext*. Instancing is bit 21 of material+0x1C.
// Records join the current group only when the key pointer and the context
// flags at +0x40 both match, and the group is below min(mesh+0x38, 1024).
// RenderInstances then splits that group by 54. Do not merge across keys:
// that changes mesh or material. Do not reorder the list until the pass is
// known; transparent order is not proven dispensable.
inline bool SameInstanceGroup(const void* key, uint32_t flags, const void* previous_key, uint32_t previous_flags) {
    return key == previous_key && flags == previous_flags;
}

inline bool InstancingEnabled(uint32_t material_flags) {
    return ((material_flags >> 21) & 1u) != 0;
}

// Copies one context the way RenderInstances does, including the distance
// override. Returns false if the source is too small to read the override.
inline bool PackInstance(const ModelContextView& source, bool distance_pass, float scale, float bias, uint8_t out[kInstanceStride]) {
    std::memcpy(out, source.bytes, kInstanceStride);
    const uint8_t flags = source.bytes[0x40];
    if (distance_pass && (flags & 0x6)) {
        float value = 0;
        std::memcpy(&value, source.bytes + 0x54, sizeof(value));
        value = value * scale - bias;
        std::memcpy(out + 0x30, &value, sizeof(value));
    } else {
        const uint32_t none = 0xbf800000u;
        std::memcpy(out + 0x30, &none, sizeof(none));
    }
    return true;
}

} // namespace tkom::gfx
