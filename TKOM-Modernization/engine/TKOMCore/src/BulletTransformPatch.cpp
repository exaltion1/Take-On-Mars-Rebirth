#define TKOMCORE_BUILD
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "BulletMaintenance.h"
#include "CodePatchTransaction.h"
#include "SuspendedThreads.h"
#include "TKOMCore.h"

#if defined(_M_IX86)
#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <xmmintrin.h>
#endif

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace tkom::bullet {

#if defined(_M_IX86)
namespace {

constexpr size_t kPatchLength = 6;
constexpr uint32_t kRetailRva = 0x90EE0;
constexpr uint32_t kDevelopmentRva = 0x99820;
constexpr uint32_t kRetailOffsetRva = 0x90F80;
constexpr uint32_t kDevelopmentOffsetRva = 0x998C0;
constexpr uint32_t kRetailInverseRva = 0x91120;
constexpr uint32_t kDevelopmentInverseRva = 0x98D80;
constexpr std::array<uint8_t, kPatchLength> kForwardOriginal = {0x55, 0x8B, 0xEC, 0x8B, 0x4D, 0x0C};
constexpr std::array<uint8_t, kPatchLength> kInverseOriginal = {0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};
constexpr float kWorldUnitsPerMeter = 32.0f;

std::mutex g_patch_mutex;
std::atomic<uint32_t> g_executed{0};
std::atomic<uint32_t> g_active{0};
std::atomic<uint32_t> g_inverse_executed{0};
std::atomic<uint32_t> g_inverse_active{0};
std::atomic<uint32_t> g_offset_executed{0};
std::atomic<uint32_t> g_offset_active{0};
tkom::patch::Transaction<kPatchLength> g_transaction{};
tkom::patch::Transaction<kPatchLength> g_inverse_transaction{};
tkom::patch::Transaction<kPatchLength> g_offset_transaction{};
uint8_t* g_target = nullptr;
uint8_t* g_inverse_target = nullptr;
uint8_t* g_offset_target = nullptr;
using OffsetOriginal = void (__cdecl*)(void*, const float*, const float*);
OffsetOriginal g_offset_original = nullptr;
uint8_t* g_offset_trampoline = nullptr;
uint32_t g_rva = 0;
uint32_t g_inverse_rva = 0;

using tkom::patch::SuspendedThreads;

bool PatchRead(void*, void* address, uint8_t* bytes, size_t size) {
    if (!address || !bytes) return false;
    __try {
        std::memcpy(bytes, address, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchWrite(void*, void* address, const uint8_t* bytes, size_t size) {
    if (!address || !bytes) return false;
    __try {
        std::memcpy(address, bytes, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PatchProtect(void*, void* address, size_t size, uint32_t desired, uint32_t* previous) {
    DWORD old_protection = 0;
    const BOOL changed = VirtualProtect(address, size, desired, &old_protection);
    if (previous) *previous = old_protection;
    return changed != FALSE;
}

bool PatchQueryProtection(void*, void* address, uint32_t* protection) {
    if (!protection) return false;
    MEMORY_BASIC_INFORMATION region{};
    if (VirtualQuery(address, &region, sizeof(region)) != sizeof(region)) return false;
    *protection = region.Protect;
    return true;
}

bool PatchFlush(void*, void* address, size_t size) {
    return FlushInstructionCache(GetCurrentProcess(), address, size) != FALSE;
}

tkom::patch::Operations PatchOperations() {
    return {nullptr, PatchRead, PatchWrite, PatchProtect, PatchQueryProtection,
        PatchFlush, PAGE_EXECUTE_READWRITE};
}

bool SameDirectory(const std::wstring& left, const std::wstring& right) {
    const size_t left_slash = left.find_last_of(L"\\/");
    const size_t right_slash = right.find_last_of(L"\\/");
    return left_slash != std::wstring::npos && right_slash != std::wstring::npos &&
        _wcsicmp(left.substr(0, left_slash).c_str(), right.substr(0, right_slash).c_str()) == 0;
}

bool ResolveTarget(uint8_t*& target, HMODULE& engine, uint32_t& rva,
    uint32_t retail_rva, uint32_t development_rva,
    const std::array<uint8_t, kPatchLength>& expected) {
    target = nullptr;
    engine = GetModuleHandleW(L"Enforce3_ltcg.dll");
    rva = retail_rva;
    TKOM_GameVariant variant = TKOM_GAME_PRODUCTION_1;
    if (!engine) {
        engine = GetModuleHandleW(L"Enforce3.dll");
        rva = development_rva;
        variant = TKOM_GAME_DEVELOPMENT_1;
    }
    if (!engine) return false;

    std::array<wchar_t, 32768> engine_path{};
    std::array<wchar_t, 32768> exe_path{};
    const DWORD engine_length = GetModuleFileNameW(engine, engine_path.data(),
        static_cast<DWORD>(engine_path.size()));
    const DWORD exe_length = GetModuleFileNameW(nullptr, exe_path.data(),
        static_cast<DWORD>(exe_path.size()));
    if (!engine_length || !exe_length || engine_length >= engine_path.size() ||
        exe_length >= exe_path.size() || !SameDirectory(engine_path.data(), exe_path.data()))
        return false;

    const std::wstring exe_name = std::wstring(exe_path.data(), exe_length).substr(
        std::wstring(exe_path.data(), exe_length).find_last_of(L"\\/") + 1);
    if ((variant == TKOM_GAME_PRODUCTION_1 && _wcsicmp(exe_name.c_str(), L"TKOM.exe") != 0) ||
        (variant == TKOM_GAME_DEVELOPMENT_1 && _wcsicmp(exe_name.c_str(), L"TKOM_dev.exe") != 0))
        return false;

    const std::wstring engine_string(engine_path.data(), engine_length);
    const size_t slash = engine_string.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    TKOM_GameProfile* profile = nullptr;
    if (TKOM_OpenGameProfile(engine_string.substr(0, slash).c_str(), variant, &profile) != TKOM_OK || !profile)
        return false;
    TKOM_GameProfileInfo info{};
    info.struct_size = sizeof(info);
    const bool valid = TKOM_GetGameProfileInfo(profile, &info) == TKOM_OK &&
        static_cast<uint32_t>(info.variant) == static_cast<uint32_t>(variant);
    TKOM_CloseGameProfile(profile);
    if (!valid) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(engine);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        reinterpret_cast<const uint8_t*>(engine) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        nt->OptionalHeader.SizeOfImage < rva + kPatchLength)
        return false;
    target = reinterpret_cast<uint8_t*>(engine) + rva;
    std::array<uint8_t, kPatchLength> current{};
    if (!PatchRead(nullptr, target, current.data(), current.size()) || current != expected) return false;
    return true;
}

void MakeJump(std::array<uint8_t, kPatchLength>& bytes, const void* from, const void* to) {
    bytes.fill(0x90);
    bytes[0] = 0xE9;
    const intptr_t displacement = reinterpret_cast<const uint8_t*>(to) -
        (reinterpret_cast<const uint8_t*>(from) + 5);
    const int32_t relative = static_cast<int32_t>(displacement);
    std::memcpy(bytes.data() + 1, &relative, sizeof(relative));
}

bool IsFiniteBits(float value) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

bool PrepareOffsetTrampoline(uint8_t* target) {
    if (g_offset_trampoline) return true;
    auto* trampoline = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPatchLength + 5,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline) return false;
    std::memcpy(trampoline, kForwardOriginal.data(), kPatchLength);
    trampoline[kPatchLength] = 0xE9;
    const intptr_t displacement = (reinterpret_cast<uintptr_t>(target) + kPatchLength) -
        (reinterpret_cast<uintptr_t>(trampoline) + kPatchLength + 5);
    const int32_t relative = static_cast<int32_t>(displacement);
    std::memcpy(trampoline + kPatchLength + 1, &relative, sizeof(relative));
    if (!FlushInstructionCache(GetCurrentProcess(), trampoline, kPatchLength + 5)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_offset_trampoline = trampoline;
    g_offset_original = reinterpret_cast<OffsetOriginal>(trampoline);
    return true;
}

/* This is the exact ABI of the retail/development static helper:
   [esp+4] is the hidden Matrix43 return buffer and [esp+8] is btTransform. */
extern "C" __declspec(noinline) void __cdecl NativeTransformToMatrix43(void* output,
    const float* input) noexcept {
    g_active.fetch_add(1, std::memory_order_acquire);
    const __m128 scale = _mm_set_ss(kWorldUnitsPerMeter);
    __m128 x = _mm_load_ss(input + 12);
    __m128 y = _mm_load_ss(input + 13);
    __m128 z = _mm_load_ss(input + 14);
    x = _mm_mul_ss(x, scale);
    y = _mm_mul_ss(y, scale);
    z = _mm_mul_ss(z, scale);
    auto* out = static_cast<float*>(output);
    out[0] = input[0]; out[1] = input[4]; out[2] = input[8];
    out[3] = input[1]; out[4] = input[5]; out[5] = input[9];
    out[6] = input[2]; out[7] = input[6]; out[8] = input[10];
    out[9] = _mm_cvtss_f32(x); out[10] = _mm_cvtss_f32(y); out[11] = _mm_cvtss_f32(z);
    g_executed.fetch_add(1, std::memory_order_relaxed);
    g_active.fetch_sub(1, std::memory_order_release);
}

extern "C" __declspec(noinline) void __cdecl NativeMatrix43ToTransform(void* output,
    const float* input) noexcept {
    g_inverse_active.fetch_add(1, std::memory_order_acquire);
    const __m128 scale = _mm_set_ss(1.0f / kWorldUnitsPerMeter);
    const __m128 row0 = _mm_set_ps(0.0f, input[6], input[3], input[0]);
    const __m128 row1 = _mm_set_ps(0.0f, input[7], input[4], input[1]);
    const __m128 row2 = _mm_set_ps(0.0f, input[8], input[5], input[2]);
    __m128 origin = _mm_set_ps(0.0f, input[11], input[10], input[9]);
    origin = _mm_mul_ps(origin, scale);
    auto* out = static_cast<float*>(output);
    _mm_storeu_ps(out, row0);
    _mm_storeu_ps(out + 4, row1);
    _mm_storeu_ps(out + 8, row2);
    _mm_storeu_ps(out + 12, origin);
    g_inverse_executed.fetch_add(1, std::memory_order_relaxed);
    g_inverse_active.fetch_sub(1, std::memory_order_release);
}

extern "C" __declspec(noinline) void __cdecl NativeTransformOffsetToMatrix43(void* output,
    const float* transform, const float* offset) noexcept {
    g_offset_active.fetch_add(1, std::memory_order_acquire);
    const unsigned checked[] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14};
    for (const unsigned index : checked) {
        if (!IsFiniteBits(transform[index])) {
            if (g_offset_original) g_offset_original(output, transform, offset);
            g_offset_active.fetch_sub(1, std::memory_order_release);
            return;
        }
    }
    if (!IsFiniteBits(offset[0]) || !IsFiniteBits(offset[1]) || !IsFiniteBits(offset[2])) {
        if (g_offset_original) g_offset_original(output, transform, offset);
        g_offset_active.fetch_sub(1, std::memory_order_release);
        return;
    }
    const __m128 scale = _mm_set_ss(kWorldUnitsPerMeter);
    __m128 tx = _mm_load_ss(transform + 12);
    __m128 ty = _mm_load_ss(transform + 13);
    __m128 tz = _mm_load_ss(transform + 14);
    tx = _mm_mul_ss(tx, scale);
    ty = _mm_mul_ss(ty, scale);
    tz = _mm_mul_ss(tz, scale);
    const __m128 vx = _mm_load_ss(offset), vy = _mm_load_ss(offset + 1), vz = _mm_load_ss(offset + 2);
    auto dot_row = [&](const float* row) {
        __m128 dot = _mm_mul_ss(_mm_load_ss(row), vx);
        dot = _mm_add_ss(dot, _mm_mul_ss(_mm_load_ss(row + 1), vy));
        dot = _mm_add_ss(dot, _mm_mul_ss(_mm_load_ss(row + 2), vz));
        return dot;
    };
    tx = _mm_sub_ss(tx, dot_row(transform));
    ty = _mm_sub_ss(ty, dot_row(transform + 4));
    tz = _mm_sub_ss(tz, dot_row(transform + 8));
    auto* out = static_cast<float*>(output);
    out[0] = transform[0]; out[1] = transform[4]; out[2] = transform[8];
    out[3] = transform[1]; out[4] = transform[5]; out[5] = transform[9];
    out[6] = transform[2]; out[7] = transform[6]; out[8] = transform[10];
    out[9] = _mm_cvtss_f32(tx); out[10] = _mm_cvtss_f32(ty); out[11] = _mm_cvtss_f32(tz);
    g_offset_executed.fetch_add(1, std::memory_order_relaxed);
    g_offset_active.fetch_sub(1, std::memory_order_release);
}

template<size_t N>
bool InstallOne(tkom::patch::Transaction<N>& transaction, uint8_t* target,
    const std::array<uint8_t, N>& original, const std::array<uint8_t, N>& replacement) {
    SuspendedThreads suspended;
    if (!suspended.SuspendAllExceptCurrent(reinterpret_cast<uintptr_t>(target),
            reinterpret_cast<uintptr_t>(target) + N)) return false;
    const auto result = tkom::patch::Apply(transaction, target, original, replacement, PatchOperations());
    if (result == tkom::patch::ApplyResult::Installed) return true;
    if (transaction.initialized) tkom::patch::Restore(transaction, PatchOperations());
    return false;
}

template<size_t N>
bool RestoreOne(tkom::patch::Transaction<N>& transaction) {
    if (!transaction.initialized) return true;
    SuspendedThreads suspended;
    if (!suspended.SuspendAllExceptCurrent(reinterpret_cast<uintptr_t>(transaction.target),
            reinterpret_cast<uintptr_t>(transaction.target) + N)) return false;
    return tkom::patch::Restore(transaction, PatchOperations());
}

} // namespace
#endif

TKOM_Result SetTransformPatch(bool enabled) {
#if !defined(_M_IX86)
    (void)enabled;
    return TKOM_ERROR_NOT_SUPPORTED;
#else
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    if (enabled) {
        if (g_transaction.initialized && g_inverse_transaction.initialized &&
            g_offset_transaction.initialized) return TKOM_OK;
        uint8_t* target = nullptr;
        uint8_t* inverse_target = nullptr;
        uint8_t* offset_target = nullptr;
        HMODULE engine = nullptr;
        uint32_t rva = 0;
        uint32_t inverse_rva = 0;
        uint32_t offset_rva = 0;
        if (!ResolveTarget(target, engine, rva, kRetailRva, kDevelopmentRva, kForwardOriginal) ||
            !ResolveTarget(inverse_target, engine, inverse_rva, kRetailInverseRva,
                kDevelopmentInverseRva, kInverseOriginal) ||
            !ResolveTarget(offset_target, engine, offset_rva, kRetailOffsetRva,
                kDevelopmentOffsetRva, kForwardOriginal))
            return TKOM_ERROR_INCOMPATIBLE_HOST;
        std::array<uint8_t, kPatchLength> replacement{};
        std::array<uint8_t, kPatchLength> inverse_replacement{};
        std::array<uint8_t, kPatchLength> offset_replacement{};
        MakeJump(replacement, target, reinterpret_cast<const void*>(&NativeTransformToMatrix43));
        MakeJump(inverse_replacement, inverse_target,
            reinterpret_cast<const void*>(&NativeMatrix43ToTransform));
        MakeJump(offset_replacement, offset_target,
            reinterpret_cast<const void*>(&NativeTransformOffsetToMatrix43));
        if (!InstallOne(g_transaction, target, kForwardOriginal, replacement))
            return TKOM_ERROR_BUSY;
        if (!InstallOne(g_inverse_transaction, inverse_target, kInverseOriginal, inverse_replacement)) {
            RestoreOne(g_transaction);
            return TKOM_ERROR_BUSY;
        }
        if (!PrepareOffsetTrampoline(offset_target) ||
            !InstallOne(g_offset_transaction, offset_target, kForwardOriginal, offset_replacement)) {
            RestoreOne(g_inverse_transaction);
            RestoreOne(g_transaction);
            if (g_offset_trampoline) {
                VirtualFree(g_offset_trampoline, 0, MEM_RELEASE);
                g_offset_trampoline = nullptr;
                g_offset_original = nullptr;
            }
            return TKOM_ERROR_BUSY;
        }
        g_target = target;
        g_inverse_target = inverse_target;
        g_offset_target = offset_target;
        g_rva = rva;
        g_inverse_rva = inverse_rva;
        return TKOM_OK;
    }

    if (!g_transaction.initialized && !g_inverse_transaction.initialized &&
        !g_offset_transaction.initialized) return TKOM_OK;
    if (g_active.load(std::memory_order_acquire) != 0 ||
        g_inverse_active.load(std::memory_order_acquire) != 0 ||
        g_offset_active.load(std::memory_order_acquire) != 0) return TKOM_ERROR_BUSY;
    if (!RestoreOne(g_offset_transaction) || !RestoreOne(g_inverse_transaction) ||
        !RestoreOne(g_transaction)) return TKOM_ERROR_BUSY;
    if (g_offset_trampoline) {
        VirtualFree(g_offset_trampoline, 0, MEM_RELEASE);
        g_offset_trampoline = nullptr;
        g_offset_original = nullptr;
    }
    g_target = nullptr;
    g_inverse_target = nullptr;
    g_offset_target = nullptr;
    g_rva = 0;
    g_inverse_rva = 0;
    return TKOM_OK;
#endif
}

TKOM_Result ReadTransformPatch(uint32_t& enabled, uint32_t& executed, uint32_t& active) noexcept {
#if !defined(_M_IX86)
    enabled = executed = active = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
#else
    enabled = g_transaction.initialized && g_inverse_transaction.initialized ? 1u : 0u;
    executed = g_executed.load(std::memory_order_relaxed) +
        g_inverse_executed.load(std::memory_order_relaxed) +
        g_offset_executed.load(std::memory_order_relaxed);
    active = g_active.load(std::memory_order_acquire) +
        g_inverse_active.load(std::memory_order_acquire) +
        g_offset_active.load(std::memory_order_acquire);
    return TKOM_OK;
#endif
}

} // namespace tkom::bullet
