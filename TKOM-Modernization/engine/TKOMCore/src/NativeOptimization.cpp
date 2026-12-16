#include "EnforceVmAddBatch.h"
#define TKOMCORE_BUILD
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "TKOMCore.h"
#include "BulletMaintenance.h"
#include "BulletNativeBoundary.h"
#include "RendererInstancePacking.h"
#include "OpaqueBatchGather.h"

#include <windows.h>
#include <intrin.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace {

constexpr uint32_t kDbvtRva = 0x32F1CC;
constexpr std::array<uint8_t, 3> kOriginal = {0xC1, 0xFA, 0x05};
constexpr std::array<uint8_t, 3> kThrottled = {0xC1, 0xFA, 0x07};
std::mutex g_patch_mutex;

bool ModulePatchAddress(uint8_t*& address) {
    address = nullptr;
    HMODULE engine = GetModuleHandleW(L"Enforce3_ltcg.dll");
    if (!engine) return false;

    std::array<wchar_t, 32768> module_path{};
    const DWORD length = GetModuleFileNameW(engine, module_path.data(), static_cast<DWORD>(module_path.size()));
    if (!length || length >= module_path.size()) return false;
    std::wstring path(module_path.data(), length);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    const std::wstring directory = path.substr(0, slash);
    std::array<wchar_t, 32768> executable_path{};
    const DWORD executable_length = GetModuleFileNameW(nullptr, executable_path.data(), static_cast<DWORD>(executable_path.size()));
    if (!executable_length || executable_length >= executable_path.size()) return false;
    const std::wstring executable(executable_path.data(), executable_length);
    const size_t executable_slash = executable.find_last_of(L"\\/");
    if (executable_slash == std::wstring::npos || _wcsicmp(directory.c_str(), executable.substr(0, executable_slash).c_str()) != 0)
        return false;
    if (_wcsicmp(executable.c_str() + executable_slash + 1, L"TKOM.exe") != 0) return false;

    TKOM_GameProfile* profile = nullptr;
    const TKOM_Result profile_result = TKOM_OpenGameProfile(directory.c_str(), TKOM_GAME_PRODUCTION_1, &profile);
    if (profile_result != TKOM_OK || !profile) return false;
    TKOM_GameProfileInfo info{};
    info.struct_size = sizeof(info);
    const bool valid_profile = TKOM_GetGameProfileInfo(profile, &info) == TKOM_OK &&
        info.variant == TKOM_GAME_PRODUCTION_1;
    TKOM_CloseGameProfile(profile);
    if (!valid_profile) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(engine);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(reinterpret_cast<const uint8_t*>(engine) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        nt->OptionalHeader.SizeOfImage < kDbvtRva + kOriginal.size()) return false;
    address = reinterpret_cast<uint8_t*>(engine) + kDbvtRva;
    return true;
}

TKOM_Result ReadDbvtState(uint8_t*& address, uint32_t* enabled) {
    if (!enabled) return TKOM_ERROR_INVALID_ARGUMENT;
    if (!ModulePatchAddress(address)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    std::array<uint8_t, 3> bytes{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), address, bytes.data(), bytes.size(), &read) || read != bytes.size())
        return TKOM_ERROR_INTERNAL;
    if (bytes == kOriginal) { *enabled = 0; return TKOM_OK; }
    if (bytes == kThrottled) { *enabled = 1; return TKOM_OK; }
    return TKOM_ERROR_INCOMPATIBLE_HOST;
}

bool TrySetDbvtState(uint8_t* address, bool enabled) {
    const auto& expected = enabled ? kOriginal : kThrottled;
    const auto& desired = enabled ? kThrottled : kOriginal;
    std::array<uint8_t, 3> current{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), address, current.data(), current.size(), &read) ||
        read != current.size() || current != expected) return false;

    // The opcodes and instruction length stay fixed; only the immediate byte is exchanged atomically.
    volatile char* immediate = reinterpret_cast<volatile char*>(address + 2);
    const char expected_byte = static_cast<char>(expected[2]);
    const char desired_byte = static_cast<char>(desired[2]);
    DWORD old_protection = 0;
    if (!VirtualProtect(const_cast<char*>(immediate), 1, PAGE_EXECUTE_READWRITE, &old_protection)) return false;

    const char observed = _InterlockedCompareExchange8(immediate, desired_byte, expected_byte);
    bool applied = observed == expected_byte;
    if (applied && !FlushInstructionCache(GetCurrentProcess(), address, kOriginal.size())) {
        _InterlockedCompareExchange8(immediate, expected_byte, desired_byte);
        FlushInstructionCache(GetCurrentProcess(), address, kOriginal.size());
        applied = false;
    }
    if (applied) {
        std::array<uint8_t, 3> written{};
        SIZE_T read_back = 0;
        applied = ReadProcessMemory(GetCurrentProcess(), address, written.data(), written.size(), &read_back) &&
            read_back == written.size() && written == desired;
        if (!applied) {
            _InterlockedCompareExchange8(immediate, expected_byte, desired_byte);
            FlushInstructionCache(GetCurrentProcess(), address, kOriginal.size());
        }
    }

    DWORD ignored = 0;
    const bool protection_restored = VirtualProtect(const_cast<char*>(immediate), 1, old_protection, &ignored) != FALSE;
    if (!protection_restored && applied) {
        _InterlockedCompareExchange8(immediate, expected_byte, desired_byte);
        FlushInstructionCache(GetCurrentProcess(), address, kOriginal.size());
        applied = false;
    }
    return applied;
}

} // namespace

extern "C" TKOM_Result __cdecl TKOM_SetDbvtMaintenanceRate(uint32_t enabled) {
    if (enabled > 1) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    uint8_t* address = nullptr;
    uint32_t current = 0;
    TKOM_Result result = ReadDbvtState(address, &current);
    if (result != TKOM_OK) return result;
#if defined(_M_IX86)
    if (enabled) {
        uint32_t active = 0, calls = 0, delegated = 0;
        result = tkom::bullet::ReadBroadphaseMaintenance(address - kDbvtRva, active, calls, delegated);
        if (result != TKOM_OK) return result;
        if (active) return TKOM_ERROR_BUSY;
    }
#endif
    if (current == enabled) return TKOM_OK;

    for (unsigned attempt = 0; attempt < 20; ++attempt) {
        try {
            if (TrySetDbvtState(address, enabled != 0)) return TKOM_OK;
        } catch (...) {
            return TKOM_ERROR_OUT_OF_MEMORY;
        }
        result = ReadDbvtState(address, &current);
        if (result != TKOM_OK) return result;
        if (current == enabled) return TKOM_OK;
        Sleep(20);
    }
    return TKOM_ERROR_BUSY;
}

extern "C" TKOM_Result __cdecl TKOM_GetDbvtMaintenanceRate(uint32_t* enabled) {
    if (!enabled) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    uint8_t* address = nullptr;
    return ReadDbvtState(address, enabled);
}

extern "C" TKOM_Result __cdecl TKOM_SetVmAddBatch(uint32_t enabled) {
    if (enabled > 1) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    uint8_t* dbvt = nullptr;
    if (!ModulePatchAddress(dbvt)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    auto* module = dbvt - kDbvtRva;
    if (enabled) {
        HMODULE resident = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<const wchar_t*>(&TKOM_SetVmAddBatch), &resident))
            return TKOM_ERROR_INTERNAL;
    }
    return tkom::vm::SetAddBatch(module, enabled != 0, false) ? TKOM_OK : TKOM_ERROR_BUSY;
}

extern "C" TKOM_Result __cdecl TKOM_GetVmAddBatch(uint32_t* enabled) {
    if (!enabled) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_patch_mutex);
    uint8_t* dbvt = nullptr;
    if (!ModulePatchAddress(dbvt)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    // Determine ownership using the implementation's checked dispatch state.
    return tkom::vm::GetAddBatchState(dbvt - kDbvtRva, *enabled) ? TKOM_OK : TKOM_ERROR_BUSY;
}

extern "C" TKOM_Result __cdecl TKOM_SetEntityMatrixFastPath(uint32_t enabled) {
    if (enabled > 1) return TKOM_ERROR_INVALID_ARGUMENT;
    // Retired inline hooks. r_Update invokes physics callbacks between the
    // matrix write and UpdateBBox, so matrix equality cannot skip the latter.
    uint8_t* dbvt = nullptr;
    if (!ModulePatchAddress(dbvt)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    return enabled ? TKOM_ERROR_NOT_SUPPORTED : TKOM_OK;
}

extern "C" TKOM_Result __cdecl TKOM_GetEntityMatrixFastPath(uint32_t* enabled,
    uint32_t* calls, uint32_t* skipped, uint32_t* forwarded) {
    if (!enabled || !calls || !skipped || !forwarded) return TKOM_ERROR_INVALID_ARGUMENT;
    *enabled = *calls = *skipped = *forwarded = 0;
    return TKOM_SetEntityMatrixFastPath(0);
}

extern "C" TKOM_Result __cdecl TKOM_GetEntityTransformChainStats(
    uint32_t* r_update_calls, uint32_t* bbox_calls, uint32_t* bbox_skipped) {
    if (!r_update_calls || !bbox_calls || !bbox_skipped) return TKOM_ERROR_INVALID_ARGUMENT;
    *r_update_calls = *bbox_calls = *bbox_skipped = 0;
    return TKOM_SetEntityMatrixFastPath(0);
}

void TKOM_ReadSortRouting(uint32_t& foreign_barriers, uint32_t& resumes, uint32_t& latch);
void TKOM_ReadSortPolicy(uint32_t& kept_native, uint32_t& largest, uint32_t& lanes);
void TKOM_ReadSortHandoff(uint32_t& observed, uint32_t& delivered, uint32_t& in_flight);
void TKOM_ReadSortTiming(uint32_t& dispatch_us, uint32_t& callback_us, uint32_t& wait_us);
void TKOM_ReadSortEconomics(uint32_t& wins, uint32_t& losses, uint32_t& unprofitable);
bool TKOM_ReadSortReasons(uint32_t group, uint32_t& a, uint32_t& b, uint32_t& c);

extern "C" uint32_t __stdcall TKOM_RemoteControl(void* remote_request) {
    if (!remote_request) return TKOM_ERROR_INVALID_ARGUMENT;
    TKOM_RemoteRequest request{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), remote_request, &request, sizeof(request), &read) || read != sizeof(request))
        return TKOM_ERROR_INVALID_ARGUMENT;
    if (request.magic != TKOM_REMOTE_REQUEST_MAGIC) return TKOM_ERROR_INVALID_ARGUMENT;

    TKOM_Result result = TKOM_ERROR_INVALID_ARGUMENT;
    if (request.command == TKOM_REMOTE_QUERY_DBVT) {
        result = TKOM_GetDbvtMaintenanceRate(&request.value);
    } else if (request.command == TKOM_REMOTE_SET_DBVT && request.value <= 1) {
        result = TKOM_SetDbvtMaintenanceRate(request.value);
    }
    if (request.command == TKOM_REMOTE_QUERY_BULLET_MAINTENANCE ||
        (request.command == TKOM_REMOTE_SET_BULLET_MAINTENANCE && request.value <= 1)) {
        std::lock_guard<std::mutex> lock(g_patch_mutex);
        uint8_t* dbvt = nullptr;
        result = TKOM_ERROR_INCOMPATIBLE_HOST;
        if (ModulePatchAddress(dbvt)) {
            auto* module = dbvt - kDbvtRva;
            if (request.command == TKOM_REMOTE_SET_BULLET_MAINTENANCE) {
                HMODULE resident = nullptr;
                const bool can_set = !request.value || GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<const wchar_t*>(&TKOM_RemoteControl), &resident);
                result = can_set ? tkom::bullet::SetBroadphaseMaintenance(module, request.value != 0,
                    tkom::RunWithIdleSortPool) : TKOM_ERROR_INTERNAL;
            } else {
                result = tkom::bullet::ReadBroadphaseMaintenance(module, request.value, request.detail, request.extra);
            }
        }
    }
    if (request.command == TKOM_REMOTE_QUERY_INSTANCE_PACKING ||
        (request.command == TKOM_REMOTE_SET_INSTANCE_PACKING && request.value <= 1)) {
        std::lock_guard<std::mutex> lock(g_patch_mutex);
        uint8_t* dbvt = nullptr;
        result = TKOM_ERROR_INCOMPATIBLE_HOST;
        if (ModulePatchAddress(dbvt)) {
            auto* module = dbvt - kDbvtRva;
            if (request.command == TKOM_REMOTE_SET_INSTANCE_PACKING) {
                HMODULE resident = nullptr;
                const bool can_set = !request.value || GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<const wchar_t*>(&TKOM_RemoteControl), &resident);
                result = can_set ? tkom::render::SetInstancePacking(module, request.value != 0) :
                    TKOM_ERROR_INTERNAL;
            } else {
                result = tkom::render::ReadInstancePacking(module, request.value, request.detail, &request.extra);
            }
        }
    }
    if (request.command == TKOM_REMOTE_QUERY_OPAQUE_GATHER ||
        (request.command == TKOM_REMOTE_SET_OPAQUE_GATHER && request.value <= 1)) {
        std::lock_guard<std::mutex> lock(g_patch_mutex);
        uint8_t* dbvt = nullptr;
        result = TKOM_ERROR_INCOMPATIBLE_HOST;
        if (ModulePatchAddress(dbvt)) {
            auto* module = dbvt - kDbvtRva;
            if (request.command == TKOM_REMOTE_SET_OPAQUE_GATHER) {
                HMODULE resident = nullptr;
                const bool can_set = !request.value || GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<const wchar_t*>(&TKOM_RemoteControl), &resident);
                result = can_set ? tkom::render::SetOpaqueBatchGather(module, request.value != 0) :
                    TKOM_ERROR_INTERNAL;
            } else {
                result = tkom::render::ReadOpaqueBatchGather(module, request.value, request.detail, request.extra);
            }
        }
    }
    if (request.command == TKOM_REMOTE_OPAQUE_GATHER_STATS) {
        result = tkom::render::ReadOpaqueGatherStats(request.value, request.value, request.detail, request.extra);
    }
    if (request.command == TKOM_REMOTE_BULLET_REASONS) {
        tkom::bullet::ReadBroadphaseReasons(request.value, request.value, request.detail, request.extra);
        result = TKOM_OK;
    }
    if (request.command == TKOM_REMOTE_SET_BULLET_TRANSFORM && request.value <= 1) {
        HMODULE resident = nullptr;
        const bool can_set = !request.value || GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<const wchar_t*>(&TKOM_RemoteControl), &resident);
        result = can_set ? tkom::bullet::SetTransformPatch(request.value != 0) : TKOM_ERROR_INTERNAL;
        if (result == TKOM_OK) {
            uint32_t enabled = 0, executed = 0, active = 0;
            tkom::bullet::ReadTransformPatch(enabled, executed, active);
            request.value = enabled;
            request.detail = executed;
            request.extra = active;
        }
    } else if (request.command == TKOM_REMOTE_QUERY_BULLET_TRANSFORM) {
        uint32_t enabled = 0, executed = 0, active = 0;
        result = tkom::bullet::ReadTransformPatch(enabled, executed, active);
        request.value = enabled;
        request.detail = executed;
        request.extra = active;
    }
    if (request.command == TKOM_REMOTE_SET_BULLET_SOLVER_BOUNDARY && request.value <= 1) {
        HMODULE resident = nullptr;
        const bool can_set = !request.value || GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<const wchar_t*>(&TKOM_RemoteControl), &resident);
        result = can_set ? tkom::bullet::SetSolverBoundary(request.value != 0) : TKOM_ERROR_INTERNAL;
        uint32_t enabled = 0, calls = 0, snapshots = 0, constraints = 0, islands = 0, rejected = 0;
        tkom::bullet::ReadSolverBoundary(enabled, calls, snapshots, constraints, islands, rejected);
        request.value = enabled;
        request.detail = calls;
        request.extra = snapshots;
    } else if (request.command == TKOM_REMOTE_QUERY_BULLET_SOLVER_BOUNDARY) {
        uint32_t enabled = 0, calls = 0, snapshots = 0, constraints = 0, islands = 0, rejected = 0;
        result = tkom::bullet::ReadSolverBoundary(enabled, calls, snapshots, constraints, islands, rejected);
        request.value = enabled;
        request.detail = calls;
        request.extra = snapshots;
    } else if (request.command == TKOM_REMOTE_BULLET_SOLVER_STATS) {
        uint32_t enabled = 0, calls = 0, snapshots = 0, constraints = 0, islands = 0, rejected = 0;
        tkom::bullet::ReadSolverBoundary(enabled, calls, snapshots, constraints, islands, rejected);
        if (request.value == 0) {
            request.value = calls;
            request.detail = snapshots;
            request.extra = rejected;
        } else {
            request.value = constraints;
            request.detail = islands;
            request.extra = enabled;
        }
        result = TKOM_OK;
    }
    if (request.command == TKOM_REMOTE_QUERY_VM_ADD_BATCH) {
        result = TKOM_GetVmAddBatch(&request.value);
    } else if (request.command == TKOM_REMOTE_SET_VM_ADD_BATCH) {
        result = TKOM_SetVmAddBatch(request.value);
    } else if (request.command == TKOM_REMOTE_VM_ADD_BATCH_COUNT) {
        uint32_t enabled = 0;
        result = TKOM_GetVmAddBatch(&enabled);
        if (result == TKOM_OK) request.value = tkom::vm::AddBatchExtraInstructions();
    } else if (request.command == TKOM_REMOTE_SET_ENTITY_MATRIX_CACHE && request.value <= 1) {
        result = TKOM_SetEntityMatrixFastPath(request.value);
        if (result == TKOM_OK) {
            uint32_t enabled = 0, calls = 0, skipped = 0, forwarded = 0;
            if (TKOM_GetEntityMatrixFastPath(&enabled, &calls, &skipped, &forwarded) == TKOM_OK) {
                request.value = enabled;
                request.detail = skipped;
                request.extra = forwarded;
            }
        }
    } else if (request.command == TKOM_REMOTE_QUERY_ENTITY_MATRIX_CACHE) {
        uint32_t enabled = 0, calls = 0, skipped = 0, forwarded = 0;
        result = TKOM_GetEntityMatrixFastPath(&enabled, &calls, &skipped, &forwarded);
        request.value = enabled;
        request.detail = skipped;
        request.extra = forwarded;
    } else if (request.command == TKOM_REMOTE_ENTITY_MATRIX_CACHE_STATS) {
        uint32_t enabled = 0, calls = 0, skipped = 0, forwarded = 0;
        result = TKOM_GetEntityMatrixFastPath(&enabled, &calls, &skipped, &forwarded);
        request.value = calls;
        request.detail = skipped;
        request.extra = forwarded;
    } else if (request.command == TKOM_REMOTE_ENTITY_TRANSFORM_CHAIN_STATS) {
        uint32_t r_update_calls = 0, bbox_calls = 0, bbox_skipped = 0;
        result = TKOM_GetEntityTransformChainStats(&r_update_calls, &bbox_calls, &bbox_skipped);
        request.value = r_update_calls;
        request.detail = bbox_calls;
        request.extra = bbox_skipped;
    } else if (request.command == TKOM_REMOTE_QUERY_PIPELINE_SORT) {
        uint32_t workers = 0, submitted = 0, completed = 0, fallbacks = 0;
        result = TKOM_GetNativePipelineSortState(&request.value, &workers,
            &submitted, &completed, &fallbacks);
        request.detail = workers;
        request.extra = fallbacks;
    } else if (request.command == TKOM_REMOTE_SET_PIPELINE_SORT) {
        result = TKOM_SetNativePipelineSortParallelism(request.value);
        {
            const TKOM_Result set_result = result;
            uint32_t state = 0, workers = 0, submitted = 0, completed = 0, fallbacks = 0;
            const TKOM_Result query_result = TKOM_GetNativePipelineSortState(
                &state, &workers, &submitted, &completed, &fallbacks);
            if (query_result == TKOM_OK) {
                request.value = state;
                request.detail = workers;
                request.extra = fallbacks;
            }
            if (set_result == TKOM_OK) result = query_result;
        }
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_STATS) {
        uint32_t state = 0, workers = 0;
        result = TKOM_GetNativePipelineSortState(&state, &workers,
            &request.value, &request.detail, &request.extra);
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_ROUTING) {
        TKOM_ReadSortRouting(request.value, request.detail, request.extra);
        result = TKOM_OK;
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_POLICY) {
        TKOM_ReadSortPolicy(request.value, request.detail, request.extra);
        result = TKOM_OK;
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_HANDOFF) {
        TKOM_ReadSortHandoff(request.value, request.detail, request.extra);
        result = TKOM_OK;
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_TIMING) {
        TKOM_ReadSortTiming(request.value, request.detail, request.extra);
        result = TKOM_OK;
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_ECONOMICS) {
        TKOM_ReadSortEconomics(request.value, request.detail, request.extra);
        result = TKOM_OK;
    } else if (request.command == TKOM_REMOTE_PIPELINE_SORT_REASONS) {
        const auto group = request.value;
        if (TKOM_ReadSortReasons(group, request.value, request.detail, request.extra)) result = TKOM_OK;
    }
    request.result = static_cast<uint32_t>(result);
    SIZE_T written = 0;
    if (!WriteProcessMemory(GetCurrentProcess(), remote_request, &request, sizeof(request), &written) || written != sizeof(request))
        return TKOM_ERROR_INTERNAL;
    return request.result;
}
