#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace tkom_worker {
constexpr uint32_t kMagic = 0x574B4F54; // "TOKW" in little endian
constexpr uint32_t kVersion = 1;
constexpr uint32_t kSlots = 16;
constexpr uint32_t kPayloadBytes = 4076;
constexpr uint32_t kMappingStateStarting = 0;
constexpr uint32_t kMappingStateReady = 1;
constexpr uint32_t kMappingStateStopping = 2;
constexpr uint32_t kMappingStateFailed = 3;

enum Operation : uint32_t { OpPing = 1, OpAddI64Array = 2, OpShutdown = 0xFFFF0001u };
enum Status : int32_t { StatusOk = 0, StatusInvalidRequest = 1, StatusBadChecksum = 2, StatusUnsupported = 3 };

struct alignas(64) MappingHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t mapping_bytes;
    volatile LONG state;
    volatile LONG error_code;
    uint32_t generation;
    uint8_t reserved[40];
};
struct alignas(64) RingHeader {
    volatile LONG write_index;
    volatile LONG read_index;
    uint32_t capacity;
    uint32_t slot_bytes;
    uint8_t reserved[48];
};
struct alignas(64) Slot {
    uint32_t request_id;
    uint32_t operation;
    uint32_t payload_bytes;
    int32_t status;
    uint32_t checksum;
    uint8_t payload[kPayloadBytes];
};
struct SharedMapping {
    MappingHeader header;
    RingHeader requests;
    RingHeader responses;
    Slot request_slots[kSlots];
    Slot response_slots[kSlots];
};

static_assert(sizeof(MappingHeader) == 64, "wire header must remain fixed-size");
static_assert(sizeof(RingHeader) == 64, "wire ring header must remain fixed-size");
static_assert(sizeof(Slot) == 4096, "wire slot must remain fixed-size");
static_assert(offsetof(SharedMapping, request_slots) % 64 == 0, "ring slots must be cache-line aligned");
static_assert(sizeof(SharedMapping) == 64 + 64 + 64 + 2 * kSlots * 4096, "wire mapping size changed");

inline uint32_t Checksum(const uint8_t* data, uint32_t size) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < size; ++i) { hash ^= data[i]; hash *= 16777619u; }
    return hash;
}
inline uint32_t ReadIndex(volatile LONG* value) {
    return static_cast<uint32_t>(InterlockedCompareExchange(value, 0, 0));
}
inline bool Push(RingHeader& ring, Slot* slots, uint32_t id, uint32_t op,
    const void* payload, uint32_t bytes, int32_t status = StatusOk, bool corrupt_checksum = false) {
    if (bytes > kPayloadBytes || (bytes && !payload)) return false;
    const uint32_t write = ReadIndex(&ring.write_index);
    const uint32_t read = ReadIndex(&ring.read_index);
    if (write - read >= ring.capacity) return false;
    Slot& slot = slots[write % ring.capacity];
    slot.request_id = id; slot.operation = op; slot.payload_bytes = bytes; slot.status = status;
    if (bytes) std::memcpy(slot.payload, payload, bytes);
    slot.checksum = Checksum(slot.payload, bytes) ^ (corrupt_checksum ? 1u : 0u);
    MemoryBarrier();
    InterlockedExchange(&ring.write_index, static_cast<LONG>(write + 1));
    return true;
}
inline bool Pop(RingHeader& ring, Slot* slots, Slot& output) {
    const uint32_t read = ReadIndex(&ring.read_index);
    const uint32_t write = ReadIndex(&ring.write_index);
    if (read == write) return false;
    MemoryBarrier();
    std::memcpy(&output, &slots[read % ring.capacity], sizeof(Slot));
    InterlockedExchange(&ring.read_index, static_cast<LONG>(read + 1));
    return true;
}
inline bool ValidChecksum(const Slot& slot) {
    return slot.payload_bytes <= kPayloadBytes && Checksum(slot.payload, slot.payload_bytes) == slot.checksum;
}
inline void Initialize(SharedMapping& m) {
    std::memset(&m, 0, sizeof(m));
    m.header.magic = kMagic; m.header.version = kVersion;
    m.header.mapping_bytes = sizeof(SharedMapping); m.header.generation = GetTickCount();
    m.requests.capacity = kSlots; m.requests.slot_bytes = sizeof(Slot);
    m.responses.capacity = kSlots; m.responses.slot_bytes = sizeof(Slot);
    MemoryBarrier();
}
inline bool ValidHeader(const SharedMapping& m) {
    return m.header.magic == kMagic && m.header.version == kVersion &&
        m.header.mapping_bytes == sizeof(SharedMapping) &&
        m.requests.capacity == kSlots && m.responses.capacity == kSlots &&
        m.requests.slot_bytes == sizeof(Slot) && m.responses.slot_bytes == sizeof(Slot);
}
} // namespace tkom_worker
