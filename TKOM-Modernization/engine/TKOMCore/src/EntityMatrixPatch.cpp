#define TKOMCORE_BUILD
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include "EntityMatrixPatch.h"

#include <windows.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace tkom::entity {

#if defined(_M_IX86)
namespace {

constexpr uint32_t kPreferredBase = 0x10000000;
constexpr uint32_t kNormalizationEpsilonBits = 0x38D1B717;
constexpr uint32_t kNormalizedFlag = 0x04000000;
constexpr uint32_t kSpatialDirtyMask = 0x78000000;
constexpr uint32_t kTransformDirtyMask = 0x60000000;
constexpr uint32_t kRUpdateBBoxReturnRva = 0x94CF1;

constexpr std::array<uint8_t, 12> kMatrixPrologue{
    0x55, 0x8B, 0xEC, 0x51, 0xF3, 0x0F, 0x10, 0x05,
    0x88, 0x84, 0x3D, 0x10};
constexpr std::array<uint8_t, 14> kRUpdatePrologue{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC,
    0x44, 0x53, 0x56, 0x8B, 0x75, 0x08};
constexpr std::array<uint8_t, 13> kBBoxPrologue{
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xC0, 0x83, 0xEC,
    0x78, 0x53, 0x56, 0x8B, 0xF1};

struct PatchSite {
    uint32_t rva;
    const uint8_t* prologue;
    size_t length;
    uint8_t* target = nullptr;
    uint8_t* trampoline = nullptr;
};

PatchSite g_matrix{0x92C60, kMatrixPrologue.data(), kMatrixPrologue.size()};
PatchSite g_r_update{0x94A00, kRUpdatePrologue.data(), kRUpdatePrologue.size()};
PatchSite g_bbox{0x93C60, kBBoxPrologue.data(), kBBoxPrologue.size()};

std::mutex g_mutex;
std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_skipped{0};
std::atomic<uint64_t> g_forwarded{0};
std::atomic<uint64_t> g_r_update_calls{0};
std::atomic<uint64_t> g_bbox_calls{0};
std::atomic<uint64_t> g_bbox_skipped{0};
uint8_t* g_module = nullptr;
bool g_installed = false;
thread_local bool g_inside = false;
thread_local void* g_duplicate_entity = nullptr;
thread_local uint32_t g_transform_epoch = 0;
std::atomic<uint32_t> g_next_epoch{1};

bool SameDirectoryAndExecutable(HMODULE module) noexcept {
    std::array<wchar_t, 32768> module_path{};
    const DWORD module_length = GetModuleFileNameW(module, module_path.data(),
        static_cast<DWORD>(module_path.size()));
    if (!module_length || module_length >= module_path.size()) return false;
    std::array<wchar_t, 32768> executable_path{};
    const DWORD executable_length = GetModuleFileNameW(nullptr, executable_path.data(),
        static_cast<DWORD>(executable_path.size()));
    if (!executable_length || executable_length >= executable_path.size()) return false;
    const std::wstring module_string(module_path.data(), module_length);
    const std::wstring executable(executable_path.data(), executable_length);
    const size_t module_slash = module_string.find_last_of(L"\\/");
    const size_t executable_slash = executable.find_last_of(L"\\/");
    if (module_slash == std::wstring::npos || executable_slash == std::wstring::npos) return false;
    return _wcsicmp(module_string.substr(0, module_slash).c_str(),
        executable.substr(0, executable_slash).c_str()) == 0 &&
        _wcsicmp(executable.c_str() + executable_slash + 1, L"TKOM.exe") == 0;
}

bool ModuleImage(HMODULE module, uint32_t rva, size_t size, uint8_t** result) noexcept {
    if (!module || !result) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        nt->OptionalHeader.SizeOfImage < rva || nt->OptionalHeader.SizeOfImage - rva < size)
        return false;
    *result = reinterpret_cast<uint8_t*>(module) + rva;
    return true;
}

bool ResolveRetailModule(uint8_t** module) noexcept {
    if (!module) return false;
    HMODULE engine = GetModuleHandleW(L"Enforce3_ltcg.dll");
    if (!engine || !SameDirectoryAndExecutable(engine)) return false;
    std::array<wchar_t, 32768> module_path{};
    const DWORD module_length = GetModuleFileNameW(engine, module_path.data(),
        static_cast<DWORD>(module_path.size()));
    if (!module_length || module_length >= module_path.size()) return false;
    const std::wstring module_string(module_path.data(), module_length);
    const size_t slash = module_string.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    TKOM_GameProfile* profile = nullptr;
    const TKOM_Result profile_result = TKOM_OpenGameProfile(
        module_string.substr(0, slash).c_str(), TKOM_GAME_PRODUCTION_1, &profile);
    if (profile_result != TKOM_OK || !profile) return false;
    TKOM_GameProfileInfo info{};
    info.struct_size = sizeof(info);
    const bool profile_ok = TKOM_GetGameProfileInfo(profile, &info) == TKOM_OK &&
        info.variant == TKOM_GAME_PRODUCTION_1;
    TKOM_CloseGameProfile(profile);
    if (!profile_ok) return false;
    *module = reinterpret_cast<uint8_t*>(engine);
    return true;
}

bool ValidateSite(uint8_t* module, PatchSite& site) noexcept {
    uint8_t* address = nullptr;
    if (!ModuleImage(reinterpret_cast<HMODULE>(module), site.rva, site.length, &address)) return false;
    if (site.target == address) return true;
    std::array<uint8_t, 16> observed{};
    if (site.length > observed.size()) return false;
    std::memcpy(observed.data(), address, site.length);
    if (site.rva == g_matrix.rva) {
        if (std::memcmp(observed.data(), site.prologue, 8) != 0) return false;
        uint32_t absolute = 0;
        uint32_t expected = 0;
        std::memcpy(&absolute, observed.data() + 8, sizeof(absolute));
        std::memcpy(&expected, site.prologue + 8, sizeof(expected));
        const uint32_t relocation = reinterpret_cast<uint32_t>(module) - kPreferredBase;
        absolute -= relocation;
        if (absolute != expected) return false;
    } else if (std::memcmp(observed.data(), site.prologue, site.length) != 0) {
        return false;
    }
    site.target = address;
    return true;
}

std::array<uint8_t, 16> MakeJump(const PatchSite& site, const void* to) noexcept {
    std::array<uint8_t, 16> bytes{};
    bytes.fill(0x90);
    bytes[0] = 0xE9;
    const intptr_t displacement = static_cast<const uint8_t*>(to) -
        (site.target + 5);
    const int32_t relative = static_cast<int32_t>(displacement);
    std::memcpy(bytes.data() + 1, &relative, sizeof(relative));
    return bytes;
}

bool WriteCode(uint8_t* address, const uint8_t* bytes, size_t size) noexcept {
    DWORD old_protection = 0;
    if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &old_protection)) return false;
    std::memcpy(address, bytes, size);
    FlushInstructionCache(GetCurrentProcess(), address, size);
    DWORD ignored = 0;
    const bool restored = VirtualProtect(address, size, old_protection, &ignored) != FALSE;
    return restored && std::memcmp(address, bytes, size) == 0;
}

bool BuildTrampoline(PatchSite& site) noexcept {
    if (site.trampoline) return true;
    auto* trampoline = static_cast<uint8_t*>(VirtualAlloc(nullptr, site.length + 5,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline) return false;
    std::memcpy(trampoline, site.target, site.length);
    trampoline[site.length] = 0xE9;
    const intptr_t displacement = (site.target + site.length) -
        (trampoline + site.length + 5);
    const int32_t relative = static_cast<int32_t>(displacement);
    std::memcpy(trampoline + site.length + 1, &relative, sizeof(relative));
    FlushInstructionCache(GetCurrentProcess(), trampoline, site.length + 5);
    site.trampoline = trampoline;
    return true;
}

void FreeTrampolines() noexcept {
    for (PatchSite* site : {&g_matrix, &g_r_update, &g_bbox}) {
        if (site->trampoline) VirtualFree(site->trampoline, 0, MEM_RELEASE);
        site->trampoline = nullptr;
    }
}

bool EquivalentUnchanged(void* entity, const float* matrix) noexcept {
    __try {
        if (!entity || !matrix) return false;
        auto* bytes = static_cast<uint8_t*>(entity);
        const auto* stored = reinterpret_cast<const float*>(bytes + 0x44);
        constexpr float kLimit = 3276800.0f;
        if (std::memcmp(stored, matrix, 9u * sizeof(float)) != 0) return false;
        for (unsigned i = 9; i != 12; ++i) {
            float value = matrix[i];
            if (!std::isfinite(value)) return false;
            if (value < -kLimit) value = -kLimit;
            if (value > kLimit) value = kLimit;
            if (std::memcmp(stored + i, &value, sizeof(value)) != 0) return false;
        }
        float epsilon = 0.0f;
        std::memcpy(&epsilon, &kNormalizationEpsilonBits, sizeof(epsilon));
        bool normalized = true;
        for (unsigned row = 0; row != 3; ++row) {
            const float x = matrix[row * 3 + 0];
            const float y = matrix[row * 3 + 1];
            const float z = matrix[row * 3 + 2];
            const float error = std::fabs(1.0f - (x * x + y * y + z * z));
            if (!(error < epsilon * 0.5f)) {
                if (error <= epsilon * 2.0f) return false;
                normalized = false;
            }
        }
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(bytes + 0x18);
        return ((flags & kNormalizedFlag) != 0) == !normalized;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool PureTransformDirty(void* entity) noexcept {
    __try {
        const uint32_t dirty = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(entity) + 0x18);
        return (dirty & kSpatialDirtyMask) != 0 &&
            (dirty & kSpatialDirtyMask & ~kTransformDirtyMask) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

extern "C" bool __cdecl EntityMatrixDispatch(void* entity, const float* matrix) noexcept {
    g_duplicate_entity = nullptr;
    g_transform_epoch = g_next_epoch.fetch_add(1, std::memory_order_relaxed);
    if (!g_enabled.load(std::memory_order_acquire) || g_inside) return false;
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (!EquivalentUnchanged(entity, matrix)) {
        g_forwarded.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_duplicate_entity = entity;
    g_skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

extern "C" void __cdecl EntityRUpdateDispatch(void* /*entity*/) noexcept {
    g_duplicate_entity = nullptr;
    g_transform_epoch = g_next_epoch.fetch_add(1, std::memory_order_relaxed);
    g_r_update_calls.fetch_add(1, std::memory_order_relaxed);
}

extern "C" bool __cdecl EntityBBoxDispatch(void* entity, uintptr_t return_address) noexcept {
    g_bbox_calls.fetch_add(1, std::memory_order_relaxed);
    const bool candidate = g_enabled.load(std::memory_order_acquire) &&
        g_duplicate_entity == entity && g_transform_epoch != 0 &&
        g_module && return_address == reinterpret_cast<uintptr_t>(g_module) + kRUpdateBBoxReturnRva &&
        PureTransformDirty(entity);
    g_duplicate_entity = nullptr;
    if (!candidate) return false;
    g_bbox_skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

extern "C" void EntityMatrixHook();
extern "C" void EntityRUpdateHook();
extern "C" void EntityBBoxHook();

extern "C" __declspec(naked) void EntityMatrixHook() {
    __asm {
        push ecx
        push dword ptr [esp+8]
        push dword ptr [esp+4]
        call EntityMatrixDispatch
        add esp, 8
        pop ecx
        test al, al
        jnz skipped
        jmp dword ptr [g_matrix.trampoline]
    skipped:
        ret 4
    }
}

extern "C" __declspec(naked) void EntityRUpdateHook() {
    __asm {
        push ecx
        call EntityRUpdateDispatch
        pop ecx
        jmp dword ptr [g_r_update.trampoline]
    }
}

extern "C" __declspec(naked) void EntityBBoxHook() {
    __asm {
        push ecx
        push dword ptr [esp+4]
        push dword ptr [esp+4]
        call EntityBBoxDispatch
        add esp, 8
        pop ecx
        test al, al
        jnz skipped
        jmp dword ptr [g_bbox.trampoline]
    skipped:
        xor eax, eax
        ret
    }
}

} // namespace
#endif

TKOM_Result SetMatrixPatch(bool enabled) {
#if defined(_M_IX86)
    std::lock_guard<std::mutex> lock(g_mutex);
    uint8_t* module = nullptr;
    if (!ResolveRetailModule(&module) ||
        !ValidateSite(module, g_matrix) || !ValidateSite(module, g_r_update) ||
        !ValidateSite(module, g_bbox)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    if (!g_installed) {
        g_module = module;
        if (!BuildTrampoline(g_matrix) || !BuildTrampoline(g_r_update) || !BuildTrampoline(g_bbox)) {
            FreeTrampolines();
            g_module = nullptr;
            return TKOM_ERROR_OUT_OF_MEMORY;
        }
        const auto matrix_jump = MakeJump(g_matrix, reinterpret_cast<const void*>(&EntityMatrixHook));
        const auto r_update_jump = MakeJump(g_r_update, reinterpret_cast<const void*>(&EntityRUpdateHook));
        const auto bbox_jump = MakeJump(g_bbox, reinterpret_cast<const void*>(&EntityBBoxHook));
        PatchSite* installed[3] = {};
        size_t installed_count = 0;
        if (!WriteCode(g_matrix.target, matrix_jump.data(), g_matrix.length)) goto install_failed;
        installed[installed_count++] = &g_matrix;
        if (!WriteCode(g_r_update.target, r_update_jump.data(), g_r_update.length)) goto install_failed;
        installed[installed_count++] = &g_r_update;
        if (!WriteCode(g_bbox.target, bbox_jump.data(), g_bbox.length)) goto install_failed;
        installed[installed_count++] = &g_bbox;
        g_installed = true;
        g_enabled.store(enabled, std::memory_order_release);
        return TKOM_OK;
    install_failed:
        for (size_t i = 0; i < installed_count; ++i)
            WriteCode(installed[i]->target, installed[i]->prologue, installed[i]->length);
        FreeTrampolines();
        g_module = nullptr;
        return TKOM_ERROR_BUSY;
    }
    g_enabled.store(enabled, std::memory_order_release);
    return TKOM_OK;
#else
    (void)enabled;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

TKOM_Result ReadMatrixPatch(uint32_t& enabled, uint32_t& calls,
    uint32_t& skipped, uint32_t& forwarded) noexcept {
#if defined(_M_IX86)
    enabled = g_enabled.load(std::memory_order_acquire) ? 1u : 0u;
    calls = static_cast<uint32_t>(g_calls.load(std::memory_order_relaxed));
    skipped = static_cast<uint32_t>(g_skipped.load(std::memory_order_relaxed));
    forwarded = static_cast<uint32_t>(g_forwarded.load(std::memory_order_relaxed));
    return g_installed ? TKOM_OK : TKOM_ERROR_INCOMPATIBLE_HOST;
#else
    enabled = calls = skipped = forwarded = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

TKOM_Result ReadTransformChainStats(uint32_t& r_update_calls,
    uint32_t& bbox_calls, uint32_t& bbox_skipped) noexcept {
#if defined(_M_IX86)
    r_update_calls = static_cast<uint32_t>(g_r_update_calls.load(std::memory_order_relaxed));
    bbox_calls = static_cast<uint32_t>(g_bbox_calls.load(std::memory_order_relaxed));
    bbox_skipped = static_cast<uint32_t>(g_bbox_skipped.load(std::memory_order_relaxed));
    return g_installed ? TKOM_OK : TKOM_ERROR_INCOMPATIBLE_HOST;
#else
    r_update_calls = bbox_calls = bbox_skipped = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

} // namespace tkom::entity
