#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <wincrypt.h>
#include "..\engine\TKOMCore\include\TKOMCore.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Profile {
    const wchar_t* exe_name;
    const char* exe_hash;
    const wchar_t* engine_name;
    const char* engine_hash;
};

constexpr Profile kProfiles[] = {
    {L"TKOM.exe", "893FAF34FF6EB988ABCE65A68DD956FF07F3D4438F07BCBC4212716750073355",
     L"Enforce3_ltcg.dll", "7FE235873EBEDFE1C7EEA0FB82DED30AEE127F6E05C010B57899C10DB010731C"},
    {L"TKOM_dev.exe", "C89D7A8659E21A89549DC9D408794835A4972586FC84596D85458289CA9702AE",
     L"Enforce3.dll", "803CC812061EEBC9FEBF6A0C9A12A3333E1B4FE102CC472D99C8683537247A9F"},
};

constexpr char kExpectedCoreVersion[] = "TKOMCore/0.4.0-v7";

std::wstring BaseName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool HashFile(const std::wstring& path, std::string& result) {
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool ok = false;
    if (!CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) return false;
    if (!CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) goto cleanup;
    file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) goto cleanup;
    {
        std::array<BYTE, 65536> buffer{};
        DWORD bytes = 0;
        for (;;) {
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, nullptr)) goto cleanup;
            if (!bytes) break;
            if (!CryptHashData(hash, buffer.data(), bytes, 0)) goto cleanup;
        }
        BYTE digest[32]{};
        DWORD digest_size = sizeof(digest);
        if (!CryptGetHashParam(hash, HP_HASHVAL, digest, &digest_size, 0)) goto cleanup;
        static constexpr char hex[] = "0123456789ABCDEF";
        result.resize(64);
        for (size_t i = 0; i != sizeof(digest); ++i) {
            result[i * 2] = hex[digest[i] >> 4];
            result[i * 2 + 1] = hex[digest[i] & 15];
        }
        ok = true;
    }
cleanup:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    return ok;
}

bool ReadExpectedCoreHash(const std::wstring& runtime_path, std::string& result) {
    std::wstring manifest = runtime_path;
    const size_t slash = manifest.find_last_of(L"\\/");
    manifest = (slash == std::wstring::npos ? std::wstring() : manifest.substr(0, slash + 1)) +
        L"TKOMCore.sha256";
    std::ifstream input(manifest);
    if (!input) return false;
    input >> result;
    std::transform(result.begin(), result.end(), result.begin(),
        [](unsigned char value) { return static_cast<char>(std::toupper(value)); });
    return result.size() == 64;
}

bool VerifyRuntime(const std::wstring& runtime_path) {
    std::string actual;
    std::string expected;
    if (!HashFile(runtime_path, actual) || !ReadExpectedCoreHash(runtime_path, expected) ||
        actual != expected) {
        std::wcerr << L"Validation : manifeste SHA-256 TKOMCore absent ou incohérent.\n";
        return false;
    }
    HMODULE module = LoadLibraryW(runtime_path.c_str());
    if (!module) return false;
    using VersionFunction = const char* (__cdecl*)();
    const auto version = reinterpret_cast<VersionFunction>(GetProcAddress(module, "TKOM_GetVersion"));
    const char* value = version ? version() : nullptr;
    const bool compatible = value && std::string(value) == kExpectedCoreVersion;
    FreeLibrary(module);
    if (!compatible) {
        std::wcerr << L"Validation : version ABI TKOMCore incompatible.\n";
        return false;
    }
    return true;
}

bool ProcessPath(HANDLE process, std::wstring& path) {
    std::vector<wchar_t> buffer(32768);
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size)) return false;
    path.assign(buffer.data(), size);
    return true;
}

bool FindRemoteModule(DWORD pid, const std::wstring& name, MODULEENTRY32W& found) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool matched = false;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, name.c_str()) == 0) {
                found = entry;
                matched = true;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return matched;
}

bool GetValidatedProfile(HANDLE process, DWORD pid, const Profile*& profile, std::wstring& engine_path) {
    std::wstring exe_path;
    if (!ProcessPath(process, exe_path)) {
        std::wcerr << L"Validation: impossible de lire le chemin du processus (" << GetLastError() << L").\n";
        return false;
    }
    const std::wstring exe_name = BaseName(exe_path);
    std::string exe_hash;
    if (!HashFile(exe_path, exe_hash)) {
        std::wcerr << L"Validation: impossible de calculer le SHA-256 de " << exe_path << L".\n";
        return false;
    }

    for (const Profile& candidate : kProfiles) {
        if (_wcsicmp(exe_name.c_str(), candidate.exe_name) != 0) continue;
        if (exe_hash != candidate.exe_hash) {
            std::wcerr << L"Validation: SHA-256 executable incompatible pour " << exe_path << L".\n";
            return false;
        }
        MODULEENTRY32W engine{};
        if (!FindRemoteModule(pid, candidate.engine_name, engine)) {
            std::wcerr << L"Validation: module moteur charge absent: " << candidate.engine_name
                       << L" (PID " << pid << L").\n";
            return false;
        }
        std::string engine_hash;
        if (!HashFile(engine.szExePath, engine_hash)) {
            std::wcerr << L"Validation: impossible de lire le module charge " << engine.szExePath << L".\n";
            return false;
        }
        if (engine_hash != candidate.engine_hash) {
            std::wcerr << L"Validation: SHA-256 du module moteur incompatible: " << engine.szExePath << L".\n";
            return false;
        }
        profile = &candidate;
        engine_path = engine.szExePath;
        return true;
    }
    std::wcerr << L"Validation: aucun profil connu pour " << exe_name << L".\n";
    return false;
}

bool RemoteRoutine(HANDLE process, DWORD pid, FARPROC local_function, LPTHREAD_START_ROUTINE& remote_function) {
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(local_function), &owner)) return false;
    std::array<wchar_t, 32768> owner_path{};
    const DWORD length = GetModuleFileNameW(owner, owner_path.data(), static_cast<DWORD>(owner_path.size()));
    if (!length || length >= owner_path.size()) return false;
    MODULEENTRY32W remote_owner{};
    if (!FindRemoteModule(pid, BaseName(std::wstring(owner_path.data(), length)), remote_owner)) return false;
    const uintptr_t rva = reinterpret_cast<uintptr_t>(local_function) - reinterpret_cast<uintptr_t>(owner);
    remote_function = reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(remote_owner.modBaseAddr) + rva);
    (void)process;
    return true;
}

bool RunRemote(HANDLE process, LPTHREAD_START_ROUTINE routine, void* parameter, DWORD& exit_code) {
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, routine, parameter, 0, nullptr);
    if (!thread) return false;
    const DWORD wait = WaitForSingleObject(thread, 10000);
    const bool ok = wait == WAIT_OBJECT_0 && GetExitCodeThread(thread, &exit_code);
    CloseHandle(thread);
    return ok;
}

const wchar_t* SortStateName(uint32_t state) {
    switch (state) {
    case 0: return L"off";
    case 1: return L"arming";
    case 2: return L"active";
    case 3: return L"native-only";
    case 4: return L"recovery-required";
    default: return L"unknown";
    }
}

struct Session {
    DWORD pid = 0;
    HANDLE process = nullptr;
    std::wstring core_path;
    HMODULE owned_module = nullptr;
    bool owns_reference = false;
    bool owns_dbvt_patch = false;
    bool owns_vm_patch = false;
    bool owns_sort_adapter = false;
    bool owns_bullet = false;
    bool owns_bullet_solver_boundary = false;
    bool owns_bullet_transform = false;
    bool owns_instance_packing = false;
    bool owns_opaque_gather = false;

    ~Session() { if (process) CloseHandle(process); }

    bool Open(DWORD process_id, const wchar_t* runtime_path = nullptr) {
        pid = process_id;
        process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE |
            PROCESS_CREATE_THREAD | SYNCHRONIZE, FALSE, pid);
        if (!process) return false;
        const Profile* profile = nullptr;
        std::wstring engine_path;
        if (!GetValidatedProfile(process, pid, profile, engine_path)) {
            std::wcerr << L"Refus : exécutable ou moteur absent/incompatible pour PID " << pid << L".\n";
            return false;
        }
        std::wcout << L"Version validée : " << profile->exe_name << L" + " << profile->engine_name << L"\n";
        wchar_t self_path[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, self_path, static_cast<DWORD>(std::size(self_path)));
        if (!length || length >= std::size(self_path)) return false;
        core_path = std::wstring(self_path, length);
        const size_t slash = core_path.find_last_of(L"\\/");
        core_path.resize(slash == std::wstring::npos ? 0 : slash + 1);
        // The helper and runtime are one packaged ABI unit.  Do not fall back
        // to an historical build directory: an omitted explicit path must
        // resolve only to the sibling runtime shipped with this helper.
        core_path += L"TKOMCore.dll";
        if (runtime_path) core_path = runtime_path;
        std::vector<wchar_t> full(32768);
        const DWORD full_length = GetFullPathNameW(core_path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
        if (!full_length || full_length >= full.size()) return false;
        core_path.assign(full.data(), full_length);
        if (GetFileAttributesW(core_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::wcerr << L"Runtime x86 introuvable : " << core_path << L"\n";
            return false;
        }
        if (!VerifyRuntime(core_path)) return false;
        return true;
    }

    bool Status() {
        MODULEENTRY32W module{};
        const bool present = FindRemoteModule(pid, BaseName(core_path), module);
        std::wcout << (present ? L"TKOMCore.dll chargé" : L"TKOMCore.dll absent")
                   << (owns_reference ? L" (référence détenue par cette session)" : L"") << L"\n";
        return true;
    }

    bool RetainCoreReference() {
        MODULEENTRY32W existing{};
        if (!FindRemoteModule(pid, BaseName(core_path), existing)) {
            std::wcerr << L"TKOMCore.dll n'est pas chargé. Utilisez d'abord la commande load.\n";
            return false;
        }
        if (_wcsicmp(existing.szExePath, core_path.c_str()) != 0) {
            std::wcerr << L"TKOMCore.dll est chargé depuis un chemin inattendu; contrôle refusé.\n";
            return false;
        }
        if (owns_reference) return true;

        LPTHREAD_START_ROUTINE remote_load = nullptr;
        if (!RemoteRoutine(process, pid, reinterpret_cast<FARPROC>(LoadLibraryW), remote_load)) return false;
        const SIZE_T bytes = (core_path.size() + 1) * sizeof(wchar_t);
        void* remote_string = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remote_string) return false;
        SIZE_T written = 0;
        DWORD loaded = 0;
        const bool ok = WriteProcessMemory(process, remote_string, core_path.c_str(), bytes, &written) && written == bytes &&
            RunRemote(process, remote_load, remote_string, loaded) && loaded != 0;
        VirtualFreeEx(process, remote_string, 0, MEM_RELEASE);
        if (!ok || reinterpret_cast<BYTE*>(static_cast<uintptr_t>(loaded)) != existing.modBaseAddr) return false;
        owned_module = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(loaded));
        owns_reference = true;
        std::wcout << L"Référence TKOMCore dédiée au correctif acquise.\n";
        return true;
    }

    bool RemoteDbvtControl(uint32_t command, uint32_t value, uint32_t& result, uint32_t& state,
        uint32_t* detail = nullptr, uint32_t* extra = nullptr) {
        if (!RetainCoreReference()) return false;
        HMODULE local_core = LoadLibraryW(core_path.c_str());
        if (!local_core) return false;
        FARPROC local_control = GetProcAddress(local_core, "TKOM_RemoteControl");
        if (!local_control) {
            FreeLibrary(local_core);
            std::wcerr << L"Point de contrôle TKOMCore absent; reconstruisez et rechargez le runtime.\n";
            return false;
        }
        LPTHREAD_START_ROUTINE remote_control = nullptr;
        const bool mapped = RemoteRoutine(process, pid, local_control, remote_control);
        if (!mapped) {
            FreeLibrary(local_core);
            return false;
        }

        TKOM_RemoteRequest request{};
        request.magic = TKOM_REMOTE_REQUEST_MAGIC;
        request.command = command;
        request.value = value;
        void* remote_request = VirtualAllocEx(process, nullptr, sizeof(request), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remote_request) {
            FreeLibrary(local_core);
            return false;
        }
        SIZE_T written = 0;
        DWORD thread_result = 0;
        bool ok = WriteProcessMemory(process, remote_request, &request, sizeof(request), &written) && written == sizeof(request) &&
            RunRemote(process, remote_control, remote_request, thread_result);
        SIZE_T read = 0;
        if (ok) ok = ReadProcessMemory(process, remote_request, &request, sizeof(request), &read) && read == sizeof(request);
        VirtualFreeEx(process, remote_request, 0, MEM_RELEASE);
        FreeLibrary(local_core);
        if (!ok || thread_result != request.result) return false;
        result = request.result;
        state = request.value;
        if (detail) *detail = request.detail;
        if (extra) *extra = request.extra;
        return true;
    }

    bool SetDbvt(bool enabled) {
        uint32_t result = 0, state = 0;
        if (!RemoteDbvtControl(TKOM_REMOTE_SET_DBVT, enabled ? 1u : 0u, result, state)) return false;
        if (result != TKOM_OK) {
            std::wcerr << L"TKOMCore a refusé le correctif DBVT (code " << result << L").\n";
            return false;
        }
        owns_dbvt_patch = enabled;
        std::wcout << (enabled ? L"Correctif DBVT activé (rythme de maintenance expérimental).\n"
                              : L"Correctif DBVT désactivé; octets retail restaurés.\n");
        return true;
    }

    bool DbvtStatus() {
        uint32_t result = 0, state = 0;
        if (!RemoteDbvtControl(TKOM_REMOTE_QUERY_DBVT, 0, result, state)) return false;
        if (result != TKOM_OK) {
            std::wcerr << L"État DBVT inconnu ou version incompatible (code " << result << L").\n";
            return false;
        }
        if (state) owns_dbvt_patch = true;
        std::wcout << (state ? L"Correctif DBVT actif.\n" : L"Code DBVT retail original actif.\n");
        return true;
    }

    bool VmControl(uint32_t command, uint32_t value = 0) {
        uint32_t result = 0, state = 0;
        if (!RemoteDbvtControl(command, value, result, state) || result != TKOM_OK) {
            std::wcerr << L"VM command failed (result " << result << L").\n";
            return false;
        }
        if (command == TKOM_REMOTE_SET_VM_ADD_BATCH) owns_vm_patch = value != 0;
        std::wcout << L"VM command=" << command << L" value=" << state << L"\n";
        return true;
    }

    bool BulletControl(bool set, uint32_t value = 0) {
        uint32_t result = 0, state = 0, calls = 0, delegated = 0;
        if (set) {
            if (!RemoteDbvtControl(TKOM_REMOTE_SET_BULLET_MAINTENANCE, value, result, state) || result != TKOM_OK) {
                std::wcerr << L"Bullet maintenance change failed (result " << result << L").\n";
                return false;
            }
            owns_bullet = value != 0;
        }
        if (!RemoteDbvtControl(TKOM_REMOTE_QUERY_BULLET_MAINTENANCE, 0, result, state, &calls, &delegated) ||
            result != TKOM_OK) {
            std::wcerr << L"Bullet maintenance status unavailable (result " << result << L").\n";
            return false;
        }
        std::wcout << L"Bullet active=" << state << L" broadphase_calls=" << calls << L" delegated=" << delegated << L"\n";
        return true;
    }

    bool BulletReasons() {
        uint32_t result = 0, first = 0, second = 0, third = 0;
        for (uint32_t group = 0; group != 7; ++group) {
            if (!RemoteDbvtControl(TKOM_REMOTE_BULLET_REASONS, group, result, first, &second, &third) ||
                result != TKOM_OK) return false;
            if (group == 0)
                std::wcout << L"Bullet refus budget/dynamique/fixe=" << first << L"/" << second << L"/" << third << L"\n";
            else if (group == 1)
                std::wcout << L"Bullet refus arbre/verrou/soumission=" << first << L"/" << second << L"/" << third << L"\n";
            else if(group==2)
                std::wcout << L"Bullet solver_worker_batches=" << first << L" dynamic_inline=" << second << L" broadphase_delegated=" << third << L"\n";
            else if(group==3)
                std::wcout << L"Bullet scalar_groups=" << first << L" small_simd_groups=" << second << L" max_simd_rows=" << third << L"\n";
            else if(group==4)
                std::wcout << L"Bullet simd_groups_ge2048=" << first << L" unsplittable_plans=" << second << L" worker_batches=" << third << L"\n";
            else if(group==5)
                std::wcout << L"Bullet parallel_solves=" << first << L" callback_refusals=" << second << L" connected_or_unbalanced=" << third << L"\n";
            else
                std::wcout << L"Bullet pipelined_chains=" << first << L"\n";
        }
        return true;
    }

    bool BulletTransformControl(bool set, uint32_t value = 0) {
        uint32_t result = 0, state = 0, executed = 0, active = 0;
        if (set) {
            if (!RemoteDbvtControl(TKOM_REMOTE_SET_BULLET_TRANSFORM, value, result, state,
                    &executed, &active) ||
                result != TKOM_OK) {
                std::wcerr << L"Bullet transform optimization refused (result " << result << L").\n";
                return false;
            }
            owns_bullet_transform = value != 0;
        } else if (!RemoteDbvtControl(TKOM_REMOTE_QUERY_BULLET_TRANSFORM, 0, result, state,
                &executed, &active) || result != TKOM_OK) {
            std::wcerr << L"Bullet transform status unavailable (result " << result << L").\n";
            return false;
        }
        std::wcout << L"Bullet transform active=" << state << L" executed=" << executed
                   << L" active_calls=" << active << L"\n";
        return true;
    }

    bool BulletSolverBoundaryControl(bool set, uint32_t value = 0) {
        uint32_t result = 0, state = 0, calls = 0, snapshots = 0;
        const uint32_t command = set ? TKOM_REMOTE_SET_BULLET_SOLVER_BOUNDARY
                                     : TKOM_REMOTE_QUERY_BULLET_SOLVER_BOUNDARY;
        if (!RemoteDbvtControl(command, set ? value : 0, result, state, &calls, &snapshots) ||
            result != TKOM_OK) {
            std::wcerr << L"Bullet solver boundary refused (result " << result << L").\n";
            return false;
        }
        if (set) owns_bullet_solver_boundary = value != 0;
        std::wcout << L"Bullet solver boundary active=" << state
                   << L" advance_calls=" << calls
                   << L" snapshots=" << snapshots << L"\n";
        return true;
    }

    bool BulletSolverBoundaryStats() {
        uint32_t result = 0, calls = 0, snapshots = 0, rejected = 0;
        if (!RemoteDbvtControl(TKOM_REMOTE_BULLET_SOLVER_STATS, 0, result,
                calls, &snapshots, &rejected) || result != TKOM_OK) return false;
        uint32_t constraints = 0, islands = 0, enabled = 0;
        if (!RemoteDbvtControl(TKOM_REMOTE_BULLET_SOLVER_STATS, 1, result,
                constraints, &islands, &enabled) || result != TKOM_OK) return false;
        std::wcout << L"Bullet solver boundary calls=" << calls
                   << L" snapshots=" << snapshots
                   << L" rejected=" << rejected
                   << L" constraints=" << constraints
                   << L" islands=" << islands
                   << L" active=" << enabled << L"\n";
        return true;
    }

    bool InstancePackingControl(bool set, uint32_t value = 0) {
        uint32_t result = 0, state = 0, executed = 0;
        if (set) {
            if (!RemoteDbvtControl(TKOM_REMOTE_SET_INSTANCE_PACKING, value, result, state) || result != TKOM_OK) {
                std::wcerr << L"Instance packing change failed (result " << result << L").\n";
                return false;
            }
            owns_instance_packing = value != 0;
        }
        uint32_t merged=0;
        if (!RemoteDbvtControl(TKOM_REMOTE_QUERY_INSTANCE_PACKING, 0, result, state, &executed,&merged) || result != TKOM_OK)
            return false;
        std::wcout << L"Instance packing active=" << state << L" executed=" << executed << L" shadow_merges=" << merged << L"\n";
        return true;
    }

    bool OpaqueGatherControl(bool set, uint32_t value = 0) {
        uint32_t result = 0, state = 0, gathered = 0, fallbacks = 0;
        if (set) {
            if (!RemoteDbvtControl(TKOM_REMOTE_SET_OPAQUE_GATHER, value, result, state) || result != TKOM_OK) {
                std::wcerr << L"Opaque gather change failed (result " << result << L").\n";
                return false;
            }
            owns_opaque_gather = value != 0;
        }
        if (!RemoteDbvtControl(TKOM_REMOTE_QUERY_OPAQUE_GATHER, 0, result, state, &gathered, &fallbacks) ||
            result != TKOM_OK) {
            std::wcerr << L"Opaque gather status unavailable (result " << result << L").\n";
            return false;
        }
        std::wcout << L"Opaque gather active=" << state << L" gathered=" << gathered
                   << L" fallbacks=" << fallbacks << L"\n";
        if (!set) {
            uint32_t batches_before = 0, batches_after = 0, moved = 0;
            uint32_t draws = 0, cpu_us = 0, saved_us = 0;
            uint32_t stats_result = 0, ignored = 0;
            if (RemoteDbvtControl(TKOM_REMOTE_OPAQUE_GATHER_STATS, 0, stats_result, batches_before, &batches_after, &moved) &&
                stats_result == TKOM_OK) {
                std::wcout << L"batches original=" << batches_before << L" after=" << batches_after
                           << L" instances_moved=" << moved << L"\n";
            }
            if (RemoteDbvtControl(TKOM_REMOTE_OPAQUE_GATHER_STATS, 1, stats_result, draws, &cpu_us, &saved_us) &&
                stats_result == TKOM_OK) {
                std::wcout << L"draws_avoided=" << draws << L" gather_cpu_us=" << cpu_us
                           << L" submission_saved_us=" << saved_us
                           << L" (submission time not measured)\n";
            }
            (void)ignored;
        }
        return true;
    }

    bool SortControl(uint32_t command, uint32_t value = 0) {
        uint32_t result = 0, state = 0, workers = 0, fallbacks = 0;
        if (!RemoteDbvtControl(command, value, result, state, &workers, &fallbacks)) {
            std::wcerr << L"Pipeline-sort adapter command failed (result " << result << L").\n";
            return false;
        }
        if (result != TKOM_OK) {
            if (command == TKOM_REMOTE_SET_PIPELINE_SORT) owns_sort_adapter = state != 0;
            std::wcerr << L"Pipeline-sort adapter command failed (result " << result
                       << L"; state=" << state << L" " << SortStateName(state)
                       << L"; workers=" << workers << L"; native-fallbacks=" << fallbacks << L").\n";
            return false;
        }
        if (command == TKOM_REMOTE_SET_PIPELINE_SORT) owns_sort_adapter = value != 0;
        std::wcout << L"Pipeline-sort state=" << state << L" " << SortStateName(state)
                   << L" workers=" << workers
                   << L" native-fallbacks=" << fallbacks << L"\n";
        return true;
    }

    bool SortStats(uint32_t command) {
        uint32_t result = 0, value = 0, completed_or_workers = 0, fallbacks = 0;
        if (!RemoteDbvtControl(command, 0, result, value, &completed_or_workers, &fallbacks) ||
            result != TKOM_OK) {
            std::wcerr << L"Pipeline-sort query failed (result " << result << L").\n";
            return false;
        }
        if (command == TKOM_REMOTE_PIPELINE_SORT_STATS)
            std::wcout << L"Pipeline-sort scheduled=" << value << L" completed=" << completed_or_workers
                       << L" native-fallbacks=" << fallbacks << L"\n";
        else if (command == TKOM_REMOTE_PIPELINE_SORT_ROUTING)
            std::wcout << L"Pipeline-sort barriers=" << value << L" resumes=" << completed_or_workers
                       << L" latch=" << fallbacks << L"\n";
        else if (command == TKOM_REMOTE_PIPELINE_SORT_POLICY)
            std::wcout << L"Pipeline-sort kept-native=" << value << L" largest-items=" << completed_or_workers
                       << L" active-lanes=" << fallbacks << L"\n";
        else if (command == TKOM_REMOTE_PIPELINE_SORT_HANDOFF)
            std::wcout << L"Pipeline-sort observed=" << value << L" delivered=" << completed_or_workers
                       << L" in-flight=" << fallbacks << L"\n";
        else if (command == TKOM_REMOTE_PIPELINE_SORT_TIMING)
            std::wcout << L"Pipeline-sort dispatch-ewma-us=" << value << L" worker-ewma-us=" << completed_or_workers
                       << L" native-consumer-wait-total-us=" << fallbacks << L"\n";
        else if (command == TKOM_REMOTE_PIPELINE_SORT_ECONOMICS)
            std::wcout << L"Pipeline-sort estimated-wins=" << value << L" estimated-losses=" << completed_or_workers
                       << L" skipped-unprofitable=" << fallbacks << L"\n";
        else {
            std::wcout << L"Pipeline-sort state=" << value << L" " << SortStateName(value)
                       << L" workers=" << completed_or_workers
                       << L" native-fallbacks=" << fallbacks << L"\n";
            owns_sort_adapter = value != 0;
        }
        return true;
    }

    bool SortReasons() {
        static constexpr const wchar_t* labels[] = {
            L"empty", L"small", L"below-cost", L"unprofitable",
            L"lanes-full", L"native-barrier", L"range-overlap", L"proxy-pool-full",
            L"scheduler-refused", L"native-sample", L"invalid-range", L"other-manager"
        };
        static_assert(std::size(labels) == TKOM_SORT_DECISION_COUNT);
        std::array<uint32_t, TKOM_SORT_DECISION_COUNT> counters{};
        for (uint32_t group = 0; group < TKOM_SORT_DECISION_COUNT / 3; ++group) {
            const auto offset = group * 3;
            uint32_t result = 0;
            if (!RemoteDbvtControl(TKOM_REMOTE_PIPELINE_SORT_REASONS, group, result,
                    counters[offset], &counters[offset + 1], &counters[offset + 2]) || result != TKOM_OK) {
                std::wcerr << L"Compteurs de repli indisponibles pour ce runtime.\n";
                return false;
            }
        }
        std::wcout << L"Pipeline-sort reasons";
        for (size_t i = 0; i < counters.size(); ++i)
            std::wcout << L" " << labels[i] << L"=" << counters[i];
        std::wcout << L"\n";
        return true;
    }

    bool Load() {
        MODULEENTRY32W existing{};
        if (FindRemoteModule(pid, BaseName(core_path), existing)) {
            std::wcerr << L"TKOMCore.dll est déjà présent; aucune référence supplémentaire ajoutée.\n";
            return false;
        }
        LPTHREAD_START_ROUTINE remote_load = nullptr;
        if (!RemoteRoutine(process, pid, reinterpret_cast<FARPROC>(LoadLibraryW), remote_load)) return false;
        const SIZE_T bytes = (core_path.size() + 1) * sizeof(wchar_t);
        void* remote_string = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remote_string) return false;
        SIZE_T written = 0;
        DWORD loaded = 0;
        const bool ok = WriteProcessMemory(process, remote_string, core_path.c_str(), bytes, &written) && written == bytes &&
            RunRemote(process, remote_load, remote_string, loaded) && loaded != 0;
        VirtualFreeEx(process, remote_string, 0, MEM_RELEASE);
        if (!ok) return false;
        owned_module = reinterpret_cast<HMODULE>(static_cast<uintptr_t>(loaded));
        owns_reference = true;
        std::wcout << L"TKOMCore.dll chargé en x86. Aucun traitement moteur n'est détourné.\n";
        return true;
    }

    bool Unload() {
        if (owns_opaque_gather && !OpaqueGatherControl(true, 0)) return false;
        if (owns_instance_packing && !InstancePackingControl(true, 0)) return false;
        if (owns_bullet_solver_boundary && !BulletSolverBoundaryControl(true, 0)) return false;
        if (owns_bullet_transform && !BulletTransformControl(true, 0)) return false;
        if (owns_bullet && !BulletControl(true, 0)) return false;
        if (owns_sort_adapter && !SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 0)) {
            std::wcerr << L"TKOMCore reste chargé : l'adaptateur natif n'a pas été restauré.\n";
            return false;
        }
        if (owns_vm_patch && !VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 0)) return false;
        if (owns_dbvt_patch && !SetDbvt(false)) {
            std::wcerr << L"TKOMCore reste chargé : le code natif n'a pas pu être restauré.\n";
            return false;
        }
        return DropCoreReference();
    }

    bool DropCoreReference() {
        if (!owns_reference || !owned_module) {
            std::wcerr << L"Aucune référence créée par cette session à retirer.\n";
            return false;
        }
        MODULEENTRY32W module{};
        if (!FindRemoteModule(pid, BaseName(core_path), module) ||
            module.modBaseAddr != reinterpret_cast<BYTE*>(owned_module)) {
            std::wcerr << L"Module déplacé ou absent; retrait refusé.\n";
            return false;
        }
        LPTHREAD_START_ROUTINE remote_free = nullptr;
        if (!RemoteRoutine(process, pid, reinterpret_cast<FARPROC>(FreeLibrary), remote_free)) return false;
        DWORD freed = 0;
        if (!RunRemote(process, remote_free, owned_module, freed) || !freed) return false;
        owned_module = nullptr;
        owns_reference = false;
        std::wcout << L"Référence TKOMCore.dll retirée.\n";
        return true;
    }
};

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || argc > 4) {
        std::wcerr << L"Usage: TKOMAttach.exe <PID> [runtime DLL path] [command]\n";
        return 2;
    }
    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(argv[1], &end, 10);
    if (!end || *end || !parsed || parsed > MAXDWORD) {
        std::wcerr << L"PID invalide.\n";
        return 2;
    }
    Session session;
    if (!session.Open(static_cast<DWORD>(parsed), argc >= 3 ? argv[2] : nullptr)) {
        if (!session.process) std::wcerr << L"Impossible d'ouvrir le processus (" << GetLastError() << L").\n";
        return 3;
    }
    if (argc == 4) {
        const std::wstring command = argv[3];
        const bool physics_mode = command == L"rebirth-physics" || command == L"rebirth-vm-physics" ||
            command == L"rebirth-multicore-physics" || command == L"rebirth-multicore-vm-physics";
        bool ok = false;
        if (command == L"rebirth" || command == L"rebirth-multicore" || command == L"rebirth-multicore-vm" || physics_mode) {
            const bool enable_vm = command == L"rebirth" || command.find(L"-vm") != std::wstring::npos;
            const bool enable_sort = command.find(L"-multicore") != std::wstring::npos;
            if (session.Load()) {
                ok = (!enable_vm || session.VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 1)) &&
                    (!enable_sort || session.SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 1)) &&
                    (!physics_mode || session.BulletControl(true, 1));
                // Transform conversion has independent prologue requirements.
                // Keep it out of the profile, including its rollback path.
                if (!ok) session.Unload();
            }
        } else if (command == L"load") ok = session.Load();
        else if (command == L"vm on") ok = session.VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 1);
        else if (command == L"vm off") ok = session.VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 0);
        else if (command == L"vm count") ok = session.VmControl(TKOM_REMOTE_VM_ADD_BATCH_COUNT);
        else if (command == L"bullet on") ok = session.BulletControl(true, 1);
        else if (command == L"bullet off") ok = session.BulletControl(true, 0);
        else if (command == L"bullet status") ok = session.BulletControl(false);
        else if (command == L"bullet reasons") ok = session.BulletReasons();
        else if (command == L"bullet boundary on") ok = session.BulletSolverBoundaryControl(true, 1);
        else if (command == L"bullet boundary off") ok = session.BulletSolverBoundaryControl(true, 0);
        else if (command == L"bullet boundary status") ok = session.BulletSolverBoundaryControl(false);
        else if (command == L"bullet boundary stats") ok = session.BulletSolverBoundaryStats();
        else if (command == L"bullet transform on") ok = session.BulletTransformControl(true, 1);
        else if (command == L"bullet transform off") ok = session.BulletTransformControl(true, 0);
        else if (command == L"bullet transform status") ok = session.BulletTransformControl(false);
        else if (command == L"render pack on") ok = session.InstancePackingControl(true, 1);
        else if (command == L"render pack off") ok = session.InstancePackingControl(true, 0);
        else if (command == L"render pack status") ok = session.InstancePackingControl(false);
        else if (command == L"render gather on") ok = session.OpaqueGatherControl(true, 1);
        else if (command == L"render gather off") ok = session.OpaqueGatherControl(true, 0);
        else if (command == L"render gather status") ok = session.OpaqueGatherControl(false);
        else if (command == L"sort on") ok = session.SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 1);
        else if (command == L"sort off") ok = session.SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 0);
        else if (command == L"sort status") ok = session.SortStats(TKOM_REMOTE_QUERY_PIPELINE_SORT);
        else if (command == L"sort stats") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_STATS);
        else if (command == L"sort routing") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_ROUTING);
        else if (command == L"sort policy") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_POLICY);
        else if (command == L"sort handoff") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_HANDOFF);
        else if (command == L"sort timing") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_TIMING);
        else if (command == L"sort economics") ok = session.SortStats(TKOM_REMOTE_PIPELINE_SORT_ECONOMICS);
        else if (command == L"sort reasons") ok = session.SortReasons();
        else if (command == L"status") ok = session.Status();
        else { std::wcerr << L"Commande one-shot inconnue.\n"; return 2; }
        const bool changed = command == L"load" || command == L"rebirth" || physics_mode ||
            command == L"rebirth-multicore" || command == L"rebirth-multicore-vm" ||
            command == L"bullet on" || command == L"bullet off" ||
            command == L"bullet boundary on" || command == L"bullet boundary off" ||
            command == L"bullet transform on" || command == L"bullet transform off" ||
            command == L"render pack on" || command == L"render pack off" ||
            command == L"render gather on" || command == L"render gather off" ||
            command == L"vm on" || command == L"vm off" || command == L"sort on" || command == L"sort off";
        if (!changed && session.owns_reference) ok = session.DropCoreReference() && ok;
        return ok ? 0 : 4;
    }
    std::wcout << L"Commandes: load, unload, status, dbvt on/off/status, vm on/off/status/count, sort on/off/status/stats, bullet on/off/status/reasons, bullet boundary on/off/status/stats, bullet transform on/off/status, render pack on/off/status, render gather on/off/status, quit\n";
    std::wstring command;
    while (std::wcout << L"TKOMAttach> " && std::getline(std::wcin, command)) {
        if (command == L"load") session.Load();
        else if (command == L"unload") session.Unload();
        else if (command == L"status") session.Status();
        else if (command == L"dbvt on") session.SetDbvt(true);
        else if (command == L"dbvt off") session.SetDbvt(false);
        else if (command == L"dbvt status") session.DbvtStatus();
        else if (command == L"vm on") session.VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 1);
        else if (command == L"vm off") session.VmControl(TKOM_REMOTE_SET_VM_ADD_BATCH, 0);
        else if (command == L"vm status") session.VmControl(TKOM_REMOTE_QUERY_VM_ADD_BATCH);
        else if (command == L"vm count") session.VmControl(TKOM_REMOTE_VM_ADD_BATCH_COUNT);
        else if (command == L"bullet on") session.BulletControl(true, 1);
        else if (command == L"bullet off") session.BulletControl(true, 0);
        else if (command == L"bullet status") session.BulletControl(false);
        else if (command == L"bullet reasons") session.BulletReasons();
        else if (command == L"bullet boundary on") session.BulletSolverBoundaryControl(true, 1);
        else if (command == L"bullet boundary off") session.BulletSolverBoundaryControl(true, 0);
        else if (command == L"bullet boundary status") session.BulletSolverBoundaryControl(false);
        else if (command == L"bullet boundary stats") session.BulletSolverBoundaryStats();
        else if (command == L"bullet transform on") session.BulletTransformControl(true, 1);
        else if (command == L"bullet transform off") session.BulletTransformControl(true, 0);
        else if (command == L"bullet transform status") session.BulletTransformControl(false);
        else if (command == L"render pack on") session.InstancePackingControl(true, 1);
        else if (command == L"render pack off") session.InstancePackingControl(true, 0);
        else if (command == L"render pack status") session.InstancePackingControl(false);
        else if (command == L"render gather on") session.OpaqueGatherControl(true, 1);
        else if (command == L"render gather off") session.OpaqueGatherControl(true, 0);
        else if (command == L"render gather status") session.OpaqueGatherControl(false);
        else if (command == L"sort on") session.SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 1);
        else if (command == L"sort off") session.SortControl(TKOM_REMOTE_SET_PIPELINE_SORT, 0);
        else if (command == L"sort status") session.SortStats(TKOM_REMOTE_QUERY_PIPELINE_SORT);
        else if (command == L"sort stats") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_STATS);
        else if (command == L"sort routing") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_ROUTING);
        else if (command == L"sort policy") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_POLICY);
        else if (command == L"sort handoff") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_HANDOFF);
        else if (command == L"sort timing") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_TIMING);
        else if (command == L"sort economics") session.SortStats(TKOM_REMOTE_PIPELINE_SORT_ECONOMICS);
        else if (command == L"sort reasons") session.SortReasons();
        else if (command == L"quit") break;
        else if (!command.empty()) std::wcerr << L"Commande inconnue.\n";
    }
    if (session.owns_reference && !session.Unload())
        std::wcerr << L"Échec du retrait; le processus de jeu doit être fermé normalement.\n";
    return 0;
}
