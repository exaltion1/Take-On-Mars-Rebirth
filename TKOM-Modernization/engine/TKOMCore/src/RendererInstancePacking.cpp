#define TKOMCORE_BUILD
#include "RendererInstancePacking.h"

#if defined(_M_IX86)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "SuspendedThreads.h"
#include <cmath>
#include <array>
#include <emmintrin.h>
#include <cstring>
#endif

namespace tkom::render {
#if defined(_M_IX86)
namespace {

constexpr size_t kFunctionSize = 0x1EA;
constexpr size_t kCopyStart = 0x86;
constexpr size_t kCopyEnd = 0xE4;
constexpr uint32_t kPreferredBase = 0x10000000;
struct Material {
    uint32_t rva;
    uint32_t slot;
    uint64_t hash;
    uint8_t* copy = nullptr;
};
Material materials[]{
    {0x121560, 0x39E3C4, 0x689021BD6572C2D7ull}, // MatVertexLitPerpixDX9
    {0x11E4B0, 0x39E194, 0xD964E3E727EC3E27ull}, // MatTreeDX9 writes alpha at +60, not +48
};

// Published entry points can remain in the instruction stream after a
// slot restore. Keep the executable copy and its observation byte alive.
void* owner = nullptr;
volatile uint8_t executed_copy = 0;

uint64_t Hash(const uint8_t* bytes, size_t count) {
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < count; ++i) value = (value ^ bytes[i]) * 1099511628211ull;
    return value;
}

bool MatchesOriginal(const uint8_t* base, const Material& material) {
    std::array<uint8_t, kFunctionSize> code{};
    std::memcpy(code.data(), base + material.rva, code.size());
    const uint32_t relocation = reinterpret_cast<uint32_t>(base) - kPreferredBase;
    constexpr size_t relocated[]{0x25, 0x30, 0x44, 0x62, 0x72, 0x11D, 0x125,
        0x13C, 0x148, 0x163, 0x199, 0x1A1, 0x1BB, 0x1D0};
    for (const auto offset : relocated) {
        uint32_t address = 0;
        std::memcpy(&address, code.data() + offset, sizeof(address));
        address -= relocation;
        std::memcpy(code.data() + offset, &address, sizeof(address));
    }
    return Hash(code.data(), code.size()) == material.hash;
}

void JumpTo(uint8_t*& destination, const uint8_t* target) {
    *destination++ = 0xE9;
    const uint32_t displacement = reinterpret_cast<uint32_t>(target) -
        reinterpret_cast<uint32_t>(destination + sizeof(uint32_t));
    std::memcpy(destination, &displacement, sizeof(displacement));
    destination += sizeof(displacement);
}

uint8_t* MakeFastCopy(const uint8_t* original) {
    auto* entry = static_cast<uint8_t*>(VirtualAlloc(nullptr, kFunctionSize,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!entry) return nullptr;
    std::memcpy(entry, original, kFunctionSize);
    // The verified routine uses only internal relative branches and indirect
    // D3D calls. Its relocated absolute data operands are copied as loaded.
    const uint8_t prefix[]{
        0x8D, 0x42, 0xC8,             // lea eax, [edx-0x38]
        0x2B, 0xC1,                   // sub eax, ecx
        0x74, 0x08,                   // je vector copy for equal addresses
        0x83, 0xC0, 0x3F,             // add eax, 63
        0x83, 0xF8, 0x7E,             // cmp eax, 126
        0x76, 0x00,                   // jbe original copy for partial overlap
        0x0F, 0x10, 0x19,             // movups xmm3, [ecx]
        0x0F, 0x11, 0x5A, 0xC8,       // movups [edx-0x38], xmm3
        0x0F, 0x10, 0x59, 0x10,
        0x0F, 0x11, 0x5A, 0xD8,
        0x0F, 0x10, 0x59, 0x20,
        0x0F, 0x11, 0x5A, 0xE8,
        0x0F, 0x10, 0x59, 0x30,
        0x0F, 0x11, 0x5A, 0xF8,
        0x8B, 0x41, 0x3C,             // preserve last scalar value in eax
        0xC6, 0x05                    // mov byte ptr [executed_copy], 1
    };
    constexpr size_t kOverlapBranch = 14;
    const uint8_t compare_pass[]{0x80, 0x7D, 0x0F, 0x00};
    static_assert(sizeof(prefix) + 2 * sizeof(compare_pass) + 4 + 1 + 10 <= kCopyEnd - kCopyStart);

    auto* start = entry + kCopyStart;
    std::memcpy(start, prefix, sizeof(prefix));
    auto* cursor = start + sizeof(prefix);
    const uint32_t marker = reinterpret_cast<uint32_t>(&executed_copy);
    std::memcpy(cursor, &marker, sizeof(marker));
    cursor += sizeof(marker);
    *cursor++ = 1;
    std::memcpy(cursor, compare_pass, sizeof(compare_pass));
    cursor += sizeof(compare_pass);
    JumpTo(cursor, entry + kCopyEnd);
    start[kOverlapBranch] = static_cast<uint8_t>(cursor - (start + kOverlapBranch + 1));
    std::memcpy(cursor, compare_pass, sizeof(compare_pass));
    cursor += sizeof(compare_pass);
    JumpTo(cursor, original + kCopyStart);
    std::memset(cursor, 0xCC, entry + kCopyEnd - cursor);

    DWORD old_protection = 0;
    if (!VirtualProtect(entry, kFunctionSize, PAGE_EXECUTE_READ, &old_protection) ||
        !FlushInstructionCache(GetCurrentProcess(), entry, kFunctionSize)) {
        VirtualFree(entry, 0, MEM_RELEASE);
        return nullptr;
    }
    return entry;
}


constexpr uint32_t kBoundsSlot = 0x39F748;
constexpr uint32_t kBounds = 0x178720;
using BoundsFn = void* (__thiscall*)(void*, void*, const float*, unsigned);
BoundsFn original_bounds = nullptr;

// MeshObjectInstance only. The animated vtable and Entity::UpdateBBox keep
// their native callbacks. No instance pointer or mesh allocation is retained.
struct BoundsEntry {
    float matrix[12];
    float local[6];
    float world[6];
    unsigned before;
    unsigned after;
    unsigned misses;
};
thread_local BoundsEntry bounds_cache[256]{};

__forceinline bool SameBoxInputs(const BoundsEntry& entry, const float* matrix, const float* local) {
    // Compare the entire key including signed zeros and NaN payloads. The
    // final two loads overlap by eight bytes, staying inside the local AABB.
    const auto difference = [](const float* a, const float* b) {
        return _mm_xor_ps(_mm_loadu_ps(a), _mm_loadu_ps(b));
    };
    auto bits = _mm_or_ps(difference(entry.matrix, matrix), difference(entry.matrix + 4, matrix + 4));
    bits = _mm_or_ps(bits, difference(entry.matrix + 8, matrix + 8));
    bits = _mm_or_ps(bits, _mm_or_ps(difference(entry.local, local), difference(entry.local + 2, local + 2)));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_castps_si128(bits), _mm_setzero_si128())) == 0xffff;
}

__forceinline __m128 LoadRow(const float* p) {
    // Duplicate Z in the spare lane, never touch a fourth float.
    return _mm_setr_ps(p[0], p[1], p[2], p[2]);
}

// Retail uses COMISS (b > a). MINPS(a,b) and MAXPS(b,a) select the same
// operands even for equal signed zeros and unordered pairs. Keep the operand
// order of MULSS/ADDSS for NaNs. Lane 3 duplicates Z, including exceptions.
// All inputs are read before any store, as in the original 0x538B0 routine.
__forceinline void ProjectBox(const float* matrix, const float* local, void* output) {
    __asm {
        mov eax, matrix
        mov edx, local
        movups xmm0, [eax+32]
        shufps xmm0, xmm0, 0F9h
        movaps xmm1, xmm0
        movups xmm2, [eax+0]
        shufps xmm2, xmm2, 0A4h
        movss xmm3, [edx+0]
        movss xmm4, [edx+12]
        shufps xmm3, xmm3, 0
        shufps xmm4, xmm4, 0
        mulps xmm3, xmm2
        mulps xmm4, xmm2
        movaps xmm5, xmm3
        minps xmm3, xmm4
        maxps xmm4, xmm5
        addps xmm3, xmm0
        addps xmm4, xmm1
        movaps xmm0, xmm3
        movaps xmm1, xmm4
        movups xmm2, [eax+12]
        shufps xmm2, xmm2, 0A4h
        movss xmm3, [edx+4]
        movss xmm4, [edx+16]
        shufps xmm3, xmm3, 0
        shufps xmm4, xmm4, 0
        mulps xmm3, xmm2
        mulps xmm4, xmm2
        movaps xmm5, xmm3
        minps xmm3, xmm4
        maxps xmm4, xmm5
        addps xmm3, xmm0
        addps xmm4, xmm1
        movaps xmm0, xmm3
        movaps xmm1, xmm4
        movups xmm2, [eax+24]
        shufps xmm2, xmm2, 0A4h
        movss xmm3, [edx+8]
        movss xmm4, [edx+20]
        shufps xmm3, xmm3, 0
        shufps xmm4, xmm4, 0
        mulps xmm3, xmm2
        mulps xmm4, xmm2
        movaps xmm5, xmm3
        minps xmm3, xmm4
        maxps xmm4, xmm5
        addps xmm3, xmm0
        addps xmm4, xmm1
        movaps xmm0, xmm3
        movaps xmm1, xmm4
        mov ecx, output
        movups [ecx], xmm0
        movlps [ecx+12], xmm1
        shufps xmm1, xmm1, 0AAh
        movss [ecx+20], xmm1
    }
}

void* __fastcall WorldBounds(void* instance, void*, void* out, const float* matrix, unsigned flags) {
    if (flags & 0x80) return original_bounds(instance, out, matrix, flags);
    const unsigned control = _mm_getcsr();
    if ((control & 0x1f80) != 0x1f80) return original_bounds(instance, out, matrix, flags);
    const uint8_t* mesh;
    std::memcpy(&mesh, static_cast<const uint8_t*>(instance) + 4, sizeof(mesh));
    const auto* local = reinterpret_cast<const float*>(mesh + 0x38);
    const auto key = reinterpret_cast<uintptr_t>(instance) >> 3;
    auto& entry = bounds_cache[(key ^ (key >> 8)) & 255];
    // A streaming or moving instance must not pay for filling the cache
    // on every visit. Retry admission periodically, with a full by-value key.
    if (entry.misses > 1) {
        if (--entry.misses == 1) entry.misses = 0;
        ProjectBox(matrix, local, out);
        return out;
    }
    if (entry.before == control && SameBoxInputs(entry, matrix, local)) {
        entry.misses = 0;
        if (entry.after != control) _mm_setcsr(entry.after);
        std::memcpy(out, entry.world, sizeof(entry.world));
        return out;
    }
    entry.misses = entry.misses ? 32 : 1;
    std::memcpy(entry.matrix, matrix, sizeof(entry.matrix));
    std::memcpy(entry.local, local, sizeof(entry.local));
    ProjectBox(matrix, local, entry.world);
    entry.before = control;
    entry.after = _mm_getcsr();
    std::memcpy(out, entry.world, sizeof(entry.world));
    return out;
}

// The sole retail World::IsVisible call in the entity walk. The caller has
// already checked the frame stamp and passes a private mask on its stack.
constexpr size_t kVisibility = 0xEC170;
constexpr size_t kCallWord = 0xE9D20;
constexpr uint64_t kOriginalCall = 0x8900002449E85256ull;
using Visibility = unsigned (__thiscall*)(void*, const uint8_t*, const uint8_t*,
    unsigned, unsigned, unsigned*);
Visibility original_visibility = nullptr;

template<class T>
__forceinline T Field(const uint8_t* data, size_t offset) {
    T value;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

struct BoxProjection {
    float cx, cy, cz, rx, ry, rz;
};

// Keep the retail plane order and early exit. Evaluating planes past the
// first rejection could change both the outgoing mask and MXCSR flags.
template<bool reduce>
__forceinline bool Outside(const BoxProjection& b, const float* plane, unsigned count, unsigned& mask) {
    for (unsigned i = 0, bit = 1; i < count; ++i, bit += bit, plane += 4) {
        if (reduce && !(mask & bit)) continue;
        const float distance = ((plane[1] * b.cy + plane[0] * b.cx) + plane[2] * b.cz) - plane[3];
        const float radius = (std::fabs(plane[1] * b.ry) + std::fabs(plane[0] * b.rx)) +
            std::fabs(plane[2] * b.rz);
        if (distance + radius < 0.f) return true;
        if (reduce && distance - radius > 0.f) mask ^= bit;
    }
    return false;
}

unsigned __fastcall Visible(void* world, void*, const uint8_t* pipeline, const uint8_t* entity,
    unsigned type, unsigned parent_mask, unsigned* result) {
    const unsigned count = Field<unsigned>(pipeline, 0x44);
    const auto* visual = Field<const uint8_t*>(entity, 0x28);
    const bool dual = Field<unsigned>(pipeline, 0x1cc) && visual && (Field<unsigned>(visual, 8) & 0x80000);
    const auto extra = dual ? Field<unsigned>(pipeline, 0xcc) : 0u;
    if (!count || count > 8 || extra > 8 || (_mm_getcsr() & 0x1f80) != 0x1f80)
        return original_visibility(world, pipeline, entity, type, parent_mask, result);
    const auto* box = reinterpret_cast<const float*>(entity + 0x2c);
    const auto high = LoadRow(box + 3);
    const auto center = _mm_mul_ps(_mm_add_ps(LoadRow(box), high), _mm_set1_ps(0.5f));
    const auto half = _mm_sub_ps(high, center);
    BoxProjection b;
    static_assert(sizeof(BoxProjection) == 24);
    std::memcpy(&b, &center, 12);
    std::memcpy(reinterpret_cast<uint8_t*>(&b) + 12, &half, 12);
    unsigned mask = (1u << count) - 1;
    const auto* primary = reinterpret_cast<const float*>(pipeline + 0x4c);
    if (!dual) {
        *result = mask;
        return Outside<false>(b, primary, count, mask) ? 2 : 3;
    }
    const bool skip = (Field<unsigned>(entity, 0x18) & 0x400) && !(parent_mask & 63);
    if (skip) mask = 0;
    else if (Outside<true>(b, reinterpret_cast<const float*>(pipeline + 0xd4), extra, mask)) {
        *result = mask;
        return 2;
    }
    auto planes = Field<unsigned>(pipeline, 0x154);
    const bool outside = Outside<true>(b, primary, count, planes);
    *result = mask | planes;
    return outside ? 4 : 3;
}

bool MatchesVisibility(const uint8_t* base) {
    std::array<uint8_t, 0x449> code{};
    std::memcpy(code.data(), base + kVisibility, code.size());
    for (size_t offset : {0x56, 0x5e, 0x1b1, 0x214, 0x352, 0x39c}) {
        uint32_t address = Field<uint32_t>(code.data(), offset);
        address -= reinterpret_cast<uint32_t>(base) - kPreferredBase;
        std::memcpy(code.data() + offset, &address, 4);
    }
    return Hash(code.data(), code.size()) == 0xE61BBEBCE023CF62ull &&
        Field<uint32_t>(base, 0x3d7770) == 0x3f000000 &&
        Field<uint64_t>(base, 0x3d8bb0) == 0x7fffffffffffffffull;
}

uint64_t FastCall(uint8_t* base) {
    const auto rel = reinterpret_cast<uintptr_t>(&Visible) - reinterpret_cast<uintptr_t>(base + kCallWord + 7);
    return (kOriginalCall & 0xff00000000ffffffull) | (uint64_t(rel) << 24);
}

// Only change the displacement of the CALL. Never splice a live function
// prologue. A thread already inside IsVisible can return to the same address.
bool RedirectWord(uint8_t* base, bool enable, size_t offset, uint64_t original, uint64_t replacement) {
    static_assert(kCallWord % 8 == 0);
    auto* word = reinterpret_cast<volatile LONG64*>(base + offset);
    const auto address = reinterpret_cast<uintptr_t>(word);
    const LONG64 before = enable ? original : replacement;
    const LONG64 after = enable ? replacement : original;
    tkom::patch::SuspendedThreads paused;
    if (!paused.SuspendAllExceptCurrent(address, address + 8)) return false;
    DWORD old = 0, ignored = 0;
    if (!VirtualProtect(base + offset, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    const bool changed = InterlockedCompareExchange64(word, after, before) == before;
    const bool flushed = changed && FlushInstructionCache(GetCurrentProcess(), base + offset, 8);
    if (flushed && VirtualProtect(base + offset, 8, old, &ignored)) return true;
    if (changed) {
        InterlockedCompareExchange64(word, before, after);
        FlushInstructionCache(GetCurrentProcess(), base + offset, 8);
    }
    VirtualProtect(base + offset, 8, old, &ignored);
    return false;
}

// A pass is local to the current native group builder. The builder resets
// its renderer on entry and records a non-null context after non-instanced
// draws. No previous-frame material pointer is dereferenced.
struct PassRun {
    const void* builder;
    const void* pipeline;
    const void* material;
    const void* renderer;
    unsigned pass, flags, variant, modelFlags;
    uint8_t light;
};
thread_local PassRun previous{};
using Begin = void (__thiscall*)(void*, const void*, unsigned, const uint8_t*,
    const uint8_t*, const void*, const void*);
Begin beginOriginal = nullptr, bindOnly = nullptr;
const void* groupReturn = nullptr;

void __fastcall BeginGroup(void* self, const void* const* builder, const void* pipeline,
    unsigned pass, const uint8_t* model, const uint8_t* material, const void* mesh, const void* extra) {
    const unsigned flags = Field<unsigned>(material, 0x1c);
    const PassRun now{builder, pipeline, material, self, pass, flags,
        Field<unsigned>(material, 0x38), Field<unsigned>(model, 0x40), model[0x46]};
    const bool simple = (pass == 1 || pass == 2) && !extra &&
        (flags & 0x280000) == 0x200000 && !Field<unsigned>(material, 0x30);
    const bool reuse = simple && builder[3] == self && !builder[1] && !builder[2] &&
        previous.builder == builder && previous.pipeline == pipeline &&
        previous.material == material && previous.renderer == self &&
        previous.pass == pass && previous.flags == flags && previous.variant == now.variant &&
        previous.modelFlags == now.modelFlags && previous.light == now.light;
    previous = {};
    (reuse ? bindOnly : beginOriginal)(self, pipeline, pass, model, material, mesh, extra);
    if (simple) previous = now;
}

__declspec(naked) void BeginEntry() {
    __asm {
        mov edx, [esp]
        cmp edx, [groupReturn]
        jne other
        mov edx, [ebp-0Ch]
        jmp BeginGroup
    other:
        jmp dword ptr [beginOriginal]
    }
}

bool PrepareGroup(uint8_t* base) {
    const auto* original = base + 0x121460;
    std::array<uint8_t, 246> code{};
    std::memcpy(code.data(), original, code.size());
    for (unsigned offset : {35,108,132,151,178}) {
        auto value = Field<uint32_t>(code.data(), offset) - (reinterpret_cast<uint32_t>(base) - kPreferredBase);
        std::memcpy(code.data()+offset, &value, 4);
    }
    if (Hash(code.data(), code.size()) != 0x5D511F3871EE6107ull ||
        Field<void*>(base, 0x39e3b4) != base+0x1202a0 ||
        Field<unsigned>(base, 0x1b715a) != 0x4c50ff52) return false;
    if (bindOnly) return true;
    auto* entry = static_cast<uint8_t*>(VirtualAlloc(nullptr, code.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!entry) return false;
    std::memcpy(entry, original, code.size());
    for (unsigned pos : {0x7d,0x91}) {
        auto rel = Field<uint32_t>(original, pos+1) + reinterpret_cast<uint32_t>(original) -
            reinterpret_cast<uint32_t>(entry);
        std::memcpy(entry+pos+1, &rel, 4);
    }
    // Keep the entire stream, index, light and instance setup. The only
    // omitted call is the material BeginPass, which pops four arguments.
    entry[0xea] = 0x83; entry[0xeb] = 0xc4; entry[0xec] = 0x10;
    DWORD old = 0;
    if (!VirtualProtect(entry, code.size(), PAGE_EXECUTE_READ, &old) ||
        !FlushInstructionCache(GetCurrentProcess(), entry, code.size())) {
        VirtualFree(entry, 0, MEM_RELEASE);
        return false;
    }
    beginOriginal = reinterpret_cast<Begin>(base + 0x121460);
    groupReturn = base + 0x1b715e;
    bindOnly = reinterpret_cast<Begin>(entry);
    return true;
}

constexpr unsigned kCompare=0x1b6040;
constexpr uint64_t kCompareBytes=0x940f40413b40478bull;
const void* resumeCompare=nullptr;
volatile LONG joined=0;
struct ShadowRecord { const uint8_t* mesh; const uint8_t* model; unsigned key; };
static_assert(sizeof(ShadowRecord)==12);
// The list is owned by the submitting thread after WaitFor. Only relax the
// flag comparison for A,B,C,C: the final native C run overwrites both slots.
bool __fastcall MergeShadow(const ShadowRecord* b, const uint8_t* frame) {
    const auto list=Field<const uint8_t*>(frame,12);
    const auto index=Field<unsigned>(frame-12,0);
    const auto size=Field<unsigned>(list,12);
    if (!index || index>size || size-index<2 || Field<unsigned>(frame-24,0)<2 ||
        b!=Field<const ShadowRecord*>(list,4)+index-1 ||
        b[1].mesh!=b->mesh || b[2].mesh!=b->mesh) return false;
    const auto* mat=Field<const uint8_t*>(b->mesh,0x30);
    if ((Field<unsigned>(mat,0x1c)&0x280000)!=0x200000 || Field<unsigned>(mat,0x30) ||
        Field<const void*>(Field<const uint8_t*>(mat,12),0)!=static_cast<uint8_t*>(owner)+0x39e374)
        return false;
    const auto flags=Field<unsigned>(b[1].model,0x40);
    if (b[-1].model[0x46]!=b->model[0x46] || flags==Field<unsigned>(b->model,0x40) ||
        flags==Field<unsigned>(b[-1].model,0x40) || flags!=Field<unsigned>(b[2].model,0x40)) return false;
    InterlockedIncrement(&joined);
    return true;
}
__declspec(naked) void CompareShadow() {
    __asm {
        mov eax,[edi+40h]
        cmp eax,[ecx+40h]
        je resumeNative
        cmp edx,1
        jne unequal
        cmp dword ptr [ebp+8],2
        jne unequal
        push edx
        push ecx
        mov ecx,[ebp-1Ch]
        mov edx,ebp
        call MergeShadow
        pop ecx
        pop edx
        cmp al,1
        mov eax,[edi+40h]
        jmp resumeNative
    unequal:
        cmp eax,[ecx+40h]
    resumeNative:
        jmp dword ptr [resumeCompare]
    }
}
uint64_t CompareJump(uint8_t* base) {
    const uint32_t rel=reinterpret_cast<uint32_t>(&CompareShadow)-reinterpret_cast<uint32_t>(base+kCompare+5);
    return 0x940f9000000000e9ull | (uint64_t(rel)<<8);
}
bool RedirectVisibility(uint8_t* base,bool enable) {
    if (!RedirectWord(base,enable,kCallWord,kOriginalCall,FastCall(base))) return false;
    if (RedirectWord(base,enable,kCompare,kCompareBytes,CompareJump(base))) return true;
    RedirectWord(base,!enable,kCallWord,kOriginalCall,FastCall(base));
    return false;
}

struct Change {
    void** slot;
    void* original;
    void* fast;
};

auto Slots(uint8_t* base) {
    std::array<Change, std::size(materials) + 2> changes{};
    size_t i = 0;
    for (auto& m : materials)
        changes[i++] = {reinterpret_cast<void**>(base + m.slot), base + m.rva, m.copy};
    changes[i++] = {reinterpret_cast<void**>(base + 0x39e3c0), base + 0x121460,
        reinterpret_cast<void*>(&BeginEntry)};
    changes[i] = {reinterpret_cast<void**>(base + kBoundsSlot), base + kBounds,
        reinterpret_cast<void*>(&WorldBounds)};
    return changes;
}
} // namespace
#endif

TKOM_Result ReadInstancePacking(void* verified_module, uint32_t& enabled, uint32_t& executed, uint32_t* merges) {
    if (merges) *merges=0;
#if defined(_M_IX86)
    if (!verified_module || (owner && owner != verified_module)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    auto slots = Slots(static_cast<uint8_t*>(verified_module));
    const auto read = [](const Change& c) { return *static_cast<void* volatile*>(c.slot); };
    enabled = slots.front().fast && read(slots.front()) == slots.front().fast;
    auto* base = static_cast<uint8_t*>(verified_module);
    if (Field<uint64_t>(base,kCompare)!=(enabled ? CompareJump(base) : kCompareBytes))
        return TKOM_ERROR_BUSY;
    if (Field<uint64_t>(base, kCallWord) != (enabled ? FastCall(base) : kOriginalCall))
        return TKOM_ERROR_BUSY;
    for (const auto& c : slots)
        if (read(c) != (enabled ? c.fast : c.original)) return TKOM_ERROR_BUSY;
    executed = executed_copy != 0;
    if (merges) *merges=joined;
    return TKOM_OK;
#else
    (void)verified_module; (void)enabled; (void)executed;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

TKOM_Result SetInstancePacking(void* verified_module, bool enabled) {
#if defined(_M_IX86)
    uint32_t active = 0, executed = 0;
    const auto state = ReadInstancePacking(verified_module, active, executed);
    if (state != TKOM_OK || enabled == (active != 0)) return state;
    auto* base = static_cast<uint8_t*>(verified_module);
    if (enabled) {
        // Both bounds routines contain only relative branches and no fixups.
        if (!MatchesVisibility(base) || Hash(base + kBounds, 0x84) != 0x5A2539D86A737F9Bull ||
            Hash(base + 0x538B0, 0x210) != 0x3362ADFE85C8C89Dull)
            return TKOM_ERROR_INCOMPATIBLE_HOST;
        for (auto& m : materials) if (!MatchesOriginal(base, m)) return TKOM_ERROR_INCOMPATIBLE_HOST;
        if (!PrepareGroup(base)) return TKOM_ERROR_INCOMPATIBLE_HOST;
        owner = verified_module;
        resumeCompare=base+kCompare+6;
        if (!original_visibility) original_visibility = reinterpret_cast<Visibility>(base + kVisibility);
        if (!original_bounds) original_bounds = reinterpret_cast<BoundsFn>(base + kBounds);
        for (auto& m : materials) {
            if (!m.copy) m.copy = MakeFastCopy(base + m.rva);
            if (!m.copy) return TKOM_ERROR_OUT_OF_MEMORY;
        }
    }

    auto slots = Slots(base);
    // All slots reside on two adjacent read-only vtable pages. Acquire both
    // before publishing anything. Restore each page's own protection.
    auto* first = slots.front().slot;
    auto* last = slots.back().slot;
    DWORD p1 = 0, p2 = 0, ignored = 0;
    if (!VirtualProtect(first, sizeof(void*), PAGE_READWRITE, &p1)) return TKOM_ERROR_BUSY;
    if (!VirtualProtect(last, sizeof(void*), PAGE_READWRITE, &p2)) {
        VirtualProtect(first, sizeof(void*), p1, &ignored);
        return TKOM_ERROR_BUSY;
    }
    size_t changed = 0;
    for (const auto& c : slots) {
        void* before = enabled ? c.original : c.fast;
        void* after = enabled ? c.fast : c.original;
        if (InterlockedCompareExchangePointer(c.slot, after, before) != before) break;
        ++changed;
    }
    const bool success = changed == slots.size() && RedirectVisibility(base, enabled);
    if (!success) {
        while (changed) {
            const auto& c = slots[--changed];
            InterlockedCompareExchangePointer(c.slot, enabled ? c.original : c.fast, enabled ? c.fast : c.original);
        }
    }
    const bool b = VirtualProtect(last, sizeof(void*), p2, &ignored) != FALSE;
    const bool a = VirtualProtect(first, sizeof(void*), p1, &ignored) != FALSE;
    if (!a || !b) return TKOM_ERROR_INTERNAL;
    return success ? TKOM_OK : TKOM_ERROR_BUSY;
#else
    (void)verified_module; (void)enabled;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

} // namespace tkom::render
