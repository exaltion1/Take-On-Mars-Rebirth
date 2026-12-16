#pragma once

// Recovered x86 retail layouts for subsystem analysis.
// These types describe observed bytes only. They are not engine replacement
// interfaces and must not be used to dereference live game objects without a
// separate build/profile and lifetime check.

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace enforce_retail_x86 {

inline constexpr std::size_t kScriptThreadAllocationSize = 0x1C30;
inline constexpr std::size_t kScriptThreadFrameOffset = 0x1030;
inline constexpr std::size_t kScriptThreadFrameCount = 128;
inline constexpr std::size_t kScriptThreadFrameStride = 0x18;

// Six 32-bit words. PushStack writes the first five at frame offsets 0, 4,
// 8, 0xC and 0x10; the final word is not written by the observed path.
struct ScriptVmFrame {
    std::uint32_t instruction_or_code_word;
    std::uint32_t function;
    std::uint32_t instance;
    std::uint32_t zeroed_on_push;
    std::uint32_t copied_from_thread_0x2C;
    std::uint32_t opaque_0x14;
};

// Prefix fields are named only where CreateThread/PushStack accesses them.
// The intervening bytes are intentionally opaque.
struct ScriptThread {
    std::uint32_t opaque_00;
    std::uint32_t opaque_04;
    std::uint32_t opaque_08;
    std::uint32_t opaque_0C;
    std::uint32_t previous_context_thread; // linked through ScriptContext+0x184
    std::uint32_t opaque_14;
    std::uint32_t opaque_18;
    std::uint32_t opaque_1C;
    std::uint32_t status;                  // initialized from CreateThread(bool)
    std::uint32_t owning_context;
    std::uint32_t stack_depth;              // incremented by PushStack
    std::uint32_t opaque_2C;                // copied into each pushed frame
    std::array<std::byte, kScriptThreadFrameOffset - 0x30> opaque_30_to_102F;
    std::array<ScriptVmFrame, kScriptThreadFrameCount> frames;
};

inline constexpr std::array<std::uint32_t, 28> kRetailOpcodeHandlerRvas = {
    0x0010C335, 0x0010C71C, 0x0010BE6F, 0x0010BAF0,
    0x0010BB99, 0x0010BFBD, 0x0010BC8B, 0x0010C87F,
    0x0010C737, 0x0010C74F, 0x0010C73D, 0x0010C749,
    0x0010C712, 0x0010C731, 0x0010C755, 0x0010C7C4,
    0x0010BB84, 0x0010C409, 0x0010C465, 0x0010C4B5,
    0x0010C538, 0x0010C538, 0x0010C5D6, 0x0010C6B5,
    0x0010C505, 0x0010C505, 0x0010C589, 0x0010C662,
};

inline constexpr std::size_t kSpatialNodeSize = 0x30;

// Shared by the insertion and removal/refit routines: offset 0 stores the
// root, offset 4 stores a single reusable internal node (or null).
struct SpatialTreeHeader {
    std::uint32_t root;
    std::uint32_t recycled_internal_node;
};

// Retail routines at RVA 0x34B740 and 0x34B8C0 read two four-float bounds
// vectors, then parent/branch links at +0x20/+0x24/+0x28. The insertion path
// allocates and initializes 0x30 bytes. The last word has not yet been named.
struct SpatialNode {
    float minimum[4];
    float maximum[4];
    std::uint32_t parent;
    std::uint32_t child_or_branch_0;
    std::uint32_t child_or_branch_1;
    std::uint32_t opaque_2C;
};

static_assert(sizeof(ScriptVmFrame) == kScriptThreadFrameStride);
static_assert(offsetof(ScriptThread, status) == 0x20);
static_assert(offsetof(ScriptThread, owning_context) == 0x24);
static_assert(offsetof(ScriptThread, stack_depth) == 0x28);
static_assert(offsetof(ScriptThread, opaque_2C) == 0x2C);
static_assert(offsetof(ScriptThread, frames) == kScriptThreadFrameOffset);
static_assert(sizeof(ScriptThread) == kScriptThreadAllocationSize);
static_assert(sizeof(SpatialNode) == kSpatialNodeSize);
static_assert(sizeof(SpatialTreeHeader) == 0x08);
static_assert(offsetof(SpatialTreeHeader, root) == 0x00);
static_assert(offsetof(SpatialTreeHeader, recycled_internal_node) == 0x04);
static_assert(offsetof(SpatialNode, parent) == 0x20);
static_assert(offsetof(SpatialNode, child_or_branch_0) == 0x24);
static_assert(offsetof(SpatialNode, child_or_branch_1) == 0x28);
static_assert(std::is_standard_layout_v<ScriptThread>);
static_assert(std::is_standard_layout_v<SpatialNode>);

} // namespace enforce_retail_x86
