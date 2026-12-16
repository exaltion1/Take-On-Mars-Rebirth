#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define TKOMCORE_BUILD
#include "TKOMCore.h"
#include "WorkerDiagnostics.h"
#include "CodePatchTransaction.h"
#include "EngineBatch.h"
#include "NativeJobOnce.h"

#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>

#if !defined(_M_IX86)
extern "C" TKOM_Result __cdecl TKOM_SetNativePipelineSortParallelism(uint32_t enabled) {
    return enabled <= 1 ? TKOM_ERROR_NOT_SUPPORTED : TKOM_ERROR_INVALID_ARGUMENT;
}

tkom::NativePoolResult tkom::RunWithIdleSortPool(NativePoolTask, void*) {
    return NativePoolResult::unavailable;
}

extern "C" TKOM_Result __cdecl TKOM_GetNativePipelineSortState(
    uint32_t* state, uint32_t* workers, uint32_t* submitted,
    uint32_t* completed, uint32_t* native_fallbacks) {
    if (!state || !workers || !submitted || !completed || !native_fallbacks)
        return TKOM_ERROR_INVALID_ARGUMENT;
    *state = *workers = *submitted = *completed = *native_fallbacks = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
}

void TKOM_ReadSortRouting(uint32_t& foreign_barriers, uint32_t& resumes, uint32_t& latch) {
    foreign_barriers = resumes = latch = 0;
}

void TKOM_ReadSortPolicy(uint32_t& kept_native, uint32_t& largest, uint32_t& lanes) {
    kept_native = largest = lanes = 0;
}
void TKOM_ReadSortHandoff(uint32_t& observed, uint32_t& delivered, uint32_t& in_flight) {
    observed = delivered = in_flight = 0;
}
void TKOM_ReadSortTiming(uint32_t& dispatch_us, uint32_t& callback_us, uint32_t& wait_us) {
    dispatch_us = callback_us = wait_us = 0;
}
void TKOM_ReadSortEconomics(uint32_t& wins, uint32_t& losses, uint32_t& unprofitable) {
    wins = losses = unprofitable = 0;
}
bool TKOM_ReadSortReasons(uint32_t group, uint32_t& a, uint32_t& b, uint32_t& c) {
    a = b = c = 0;
    return group < TKOM_SORT_DECISION_COUNT / 3;
}
#else
namespace {

constexpr uint32_t kPatchLength = 5;
constexpr uint32_t kMaxSortItems = 0x00100000;
constexpr uint32_t kInfinite = 0xFFFFFFFFu;
constexpr uint32_t kProxyCount = 64;
constexpr uint32_t kMinimumItems = 32;
constexpr uint32_t kMinimumCostUs = 30;
constexpr uint32_t kSizeClasses = 21;
// A worker handoff is only useful when it can overlap the owner thread.  Keep
// the first few observations conservative and require a measurable loss before
// reopening a size class for occasional probes.
constexpr uint32_t kMinimumParallelWorkers = 2;
constexpr uint32_t kEconomicWarmupSamples = 4;
constexpr uint32_t kEconomicProbeInterval = 256;
constexpr int32_t kEconomicLossMarginUs = 4;

enum class RouteState : uint32_t {
    Off = 0,
    Arming = 1,
    Active = 2,
    NativeOnly = 3,
    RecoveryRequired = 4
};

struct BuildProfile {
    uint32_t variant;
    uintptr_t submit_rva;
    uintptr_t consumer_sequence_offset;
    uintptr_t vtable_rva;
    uintptr_t callback_rva;
    uintptr_t finalizer_rva;
    std::array<uint8_t, kPatchLength> submit_prologue;
};

constexpr BuildProfile kRetail = {
    TKOM_GAME_PRODUCTION_1, 0x142A30, 0x18, 0x3A6AF0, 0x1B4BD0, 0x1B4BF0,
    {0x55, 0x8B, 0xEC, 0x51, 0x53}
};
constexpr BuildProfile kDevelopment = {
    TKOM_GAME_DEVELOPMENT_1, 0x143C40, 0x118, 0x393B04, 0x1B71B0, 0x1AF0D0,
    {0x55, 0x8B, 0xEC, 0x6A, 0xFF}
};

struct AddressRange {
    uintptr_t begin;
    uintptr_t end;
};

struct PipelineProxy {
    void** vtable;
    void* original_job;
    TKOM_TaskGraph* graph;
    TKOM_TaskGraph* reusable_task;
    AddressRange range;
    PipelineProxy* next;
    tkom::NativeJobOnce native_callback;
    std::atomic<bool> in_use;
    bool registered;
    uint32_t size_class;
    int64_t queued_at;
    int64_t submit_ticks;
    int64_t callback_ticks;
};

std::mutex g_control_mutex;
std::mutex g_submit_gate;
std::mutex g_range_mutex;
std::atomic<uint32_t> g_route_state{static_cast<uint32_t>(RouteState::Off)};
volatile LONG g_hook_entries = 0;
std::atomic<uint32_t> g_live_proxies{0};
std::atomic<uint32_t> g_submitted{0};
std::atomic<uint32_t> g_completed{0};
std::atomic<uint32_t> g_native_fallbacks{0};
std::atomic<uint32_t> g_foreign_barriers{0};
std::atomic<uint32_t> g_resumes{0};
std::atomic<uint32_t> g_kept_native{0};
std::atomic<uint32_t> g_largest_sort{0};
std::atomic<uint32_t> g_lanes{1};
std::atomic<uint32_t> g_in_flight{0};
std::atomic<uint32_t> g_dispatch_cost_us{0};
std::atomic<uint32_t> g_seen_sorts{0};
std::atomic<uint32_t> g_delivered_results{0};
std::atomic<uint32_t> g_worker_cost_us{0};
std::atomic<uint32_t> g_consumer_wait_us{0};
std::atomic<uint32_t> g_cost_wins{0};
std::atomic<uint32_t> g_cost_losses{0};
std::atomic<uint32_t> g_cost_skips{0};
std::array<std::atomic<uint32_t>, TKOM_SORT_DECISION_COUNT> g_decisions{};
std::array<std::atomic<uint32_t>, kSizeClasses> g_sort_cost_us{};
std::array<std::atomic<uint32_t>, kSizeClasses> g_cost_samples{};
std::array<std::atomic<int32_t>, kSizeClasses> g_cost_balance_us{};
std::array<PipelineProxy, kProxyCount> g_proxy_pool{};
uint32_t g_proxy_cursor = 0;
uint32_t g_sample_cursor = 0;
uint32_t g_cost_probe_cursor = 0;
uint32_t g_worker_limit = 1;
uint32_t g_pressure_hits = 0;
ULONGLONG g_last_growth_request = 0;
ULONGLONG g_last_pressure = 0;
int64_t g_clock_frequency = 0;

void CountNativeDecision(TKOM_SortDecision reason) noexcept {
    g_decisions[reason].fetch_add(1, std::memory_order_relaxed);
}
enum class LatchReason : uint32_t { None, InvalidRange, SecondManager, Allocation };
std::atomic<LatchReason> g_latch_reason{LatchReason::None};
TKOM_Scheduler* g_scheduler = nullptr;
void* g_engine_module = nullptr;
void* g_manager = nullptr;
void* g_submit_target = nullptr;
void* g_trampoline = nullptr;
std::array<uint8_t, kPatchLength> g_original_bytes{};
std::array<uint8_t, kPatchLength> g_installed_bytes{};
const BuildProfile* g_profile = nullptr;
PipelineProxy* g_ranges = nullptr;
void* g_expected_vtable = nullptr;
void* g_expected_callback = nullptr;
void* g_expected_finalizer = nullptr;

using SubmitFunction = uint32_t(__thiscall*)(void*, void*);
using JobFunction = int(__thiscall*)(void*);
using FinalizerFunction = void(__thiscall*)(void*, int);

uint32_t __fastcall PipelineSubmitBody(void* manager, void*, void* job);
extern "C" __declspec(naked) uint32_t __fastcall PipelineSubmitEntry(void*, void*, void*) {
    __asm {
        lock inc dword ptr [g_hook_entries]
        jmp PipelineSubmitBody
    }
}

uint32_t RelativeDisplacement(const void* instruction, const void* destination) {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(destination) -
        (reinterpret_cast<uintptr_t>(instruction) + 5));
}

void MakeJump(std::array<uint8_t, kPatchLength>& bytes, const void* from, const void* to) {
    bytes[0] = 0xE9;
    const uint32_t displacement = RelativeDisplacement(from, to);
    std::memcpy(bytes.data() + 1, &displacement, sizeof(displacement));
}

bool SameDirectoryAsExecutable(const std::wstring& module_path, std::wstring& directory) {
    std::array<wchar_t, 32768> executable_path{};
    const DWORD executable_length = GetModuleFileNameW(nullptr, executable_path.data(),
        static_cast<DWORD>(executable_path.size()));
    if (!executable_length || executable_length >= executable_path.size()) return false;
    std::wstring executable(executable_path.data(), executable_length);
    const size_t executable_slash = executable.find_last_of(L"\\/");
    const size_t module_slash = module_path.find_last_of(L"\\/");
    if (executable_slash == std::wstring::npos || module_slash == std::wstring::npos) return false;
    directory = module_path.substr(0, module_slash);
    return _wcsicmp(directory.c_str(), executable.substr(0, executable_slash).c_str()) == 0;
}

bool ResolveProfile(const BuildProfile*& profile, uint8_t*& engine) {
    profile = nullptr;
    engine = nullptr;
    HMODULE retail = GetModuleHandleW(L"Enforce3_ltcg.dll");
    HMODULE development = GetModuleHandleW(L"Enforce3.dll");
    if ((retail != nullptr) == (development != nullptr)) return false;

    HMODULE module = retail ? retail : development;
    profile = retail ? &kRetail : &kDevelopment;
    std::array<wchar_t, 32768> module_path{};
    const DWORD length = GetModuleFileNameW(module, module_path.data(), static_cast<DWORD>(module_path.size()));
    if (!length || length >= module_path.size()) return false;
    std::wstring directory;
    if (!SameDirectoryAsExecutable(std::wstring(module_path.data(), length), directory)) return false;

    TKOM_GameProfile* verified = nullptr;
    if (TKOM_OpenGameProfile(directory.c_str(), profile->variant, &verified) != TKOM_OK || !verified)
        return false;
    TKOM_GameProfileInfo info{};
    info.struct_size = sizeof(info);
    const bool valid = TKOM_GetGameProfileInfo(verified, &info) == TKOM_OK &&
        info.variant == profile->variant;
    TKOM_CloseGameProfile(verified);
    if (!valid) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
        reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
    const uintptr_t maximum_rva = profile->submit_rva + kPatchLength;
    const uintptr_t vtable_end = profile->vtable_rva + 2 * sizeof(void*);
    const uintptr_t required_end = (maximum_rva > vtable_end) ? maximum_rva : vtable_end;
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        nt->OptionalHeader.SizeOfImage < required_end)
        return false;

    engine = reinterpret_cast<uint8_t*>(module);
    g_engine_module = module;
    return true;
}

class SuspendedThreads {
public:
    ~SuspendedThreads() { Resume(); }

    bool SuspendAllExceptCurrent(uintptr_t target, uintptr_t target_end, uintptr_t entry_stub) {
        const DWORD current_id = GetCurrentThreadId();
        for (unsigned pass = 0; pass != 4; ++pass) {
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snapshot == INVALID_HANDLE_VALUE) return false;
            THREADENTRY32 item{};
            item.dwSize = sizeof(item);
            bool added = false;
            bool ok = true;
            if (Thread32First(snapshot, &item)) {
                do {
                    if (item.th32OwnerProcessID != GetCurrentProcessId() || item.th32ThreadID == current_id ||
                        Contains(item.th32ThreadID))
                        continue;
                    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE, item.th32ThreadID);
                    if (!thread) {
                        if (GetLastError() != ERROR_INVALID_PARAMETER) ok = false;
                        if (!ok) break;
                        continue;
                    }
                    if (thread_count_ == threads_.size()) {
                        CloseHandle(thread);
                        ok = false;
                        break;
                    }
                    thread_ids_[thread_count_] = item.th32ThreadID;
                    threads_[thread_count_] = thread;
                    suspended_[thread_count_] = false;
                    ++thread_count_;
                    added = true;
                } while (Thread32Next(snapshot, &item));
            } else {
                ok = false;
            }
            CloseHandle(snapshot);
            if (!ok) return false;

            if (pass == 3 && added) return false;
            if (pass == 0 || added) continue;
            break;
        }

        for (size_t i = 0; i < thread_count_; ++i) {
            if (!threads_[i]) continue;
            if (SuspendThread(threads_[i]) == static_cast<DWORD>(-1)) {
                DWORD exit_code = STILL_ACTIVE;
                if (GetExitCodeThread(threads_[i], &exit_code) && exit_code != STILL_ACTIVE) {
                    CloseHandle(threads_[i]);
                    threads_[i] = nullptr;
                    continue;
                }
                return false;
            }
            suspended_[i] = true;
        }

        for (size_t i = 0; i < thread_count_; ++i) {
            HANDLE thread = threads_[i];
            if (!thread) continue;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(thread, &context)) return false;
            const uintptr_t ip = context.Eip;
            if ((ip >= target && ip < target_end) ||
                (entry_stub && ip >= entry_stub && ip < entry_stub + 7))
                return false;
        }
        return true;
    }

    void Resume() {
        while (thread_count_) {
            const size_t index = --thread_count_;
            HANDLE thread = threads_[index];
            if (!thread) continue;
            if (suspended_[index]) ResumeThread(thread);
            CloseHandle(thread);
        }
    }

private:
    bool Contains(DWORD thread_id) const {
        for (size_t i = 0; i < thread_count_; ++i)
            if (thread_ids_[i] == thread_id) return true;
        return false;
    }
    std::array<HANDLE, 4096> threads_{};
    std::array<DWORD, 4096> thread_ids_{};
    std::array<bool, 4096> suspended_{};
    size_t thread_count_ = 0;
};

tkom::patch::Transaction<kPatchLength> g_patch_transaction{};
SuspendedThreads* g_recovery_suspension = nullptr;

struct PatchTraceEntry { const char* op; uint32_t value; uint32_t ok; uint32_t error; };
PatchTraceEntry g_patch_trace[64]{};
volatile LONG g_patch_trace_count = 0;

void TracePatch(const char* op, uint32_t value, bool ok) {
    const LONG index = g_patch_trace_count;
    if (index >= 64) return;
    g_patch_trace[index] = {op, value, ok ? 1u : 0u, ok ? 0u : GetLastError()};
    g_patch_trace_count = index + 1;
}

// File I/O is only safe once every other thread is running again.
void DumpPatchTrace(const char* reason) {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetTempPathW(MAX_PATH, path);
    if (!length || length + 32 >= MAX_PATH) return;
    wcscat_s(path, L"TKOMCore-patch-trace.log");
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    char line[160];
    int n = _snprintf_s(line, _TRUNCATE, "-- %s (%ld steps)\r\n", reason, g_patch_trace_count);
    DWORD written = 0;
    if (n > 0) WriteFile(file, line, n, &written, nullptr);
    for (LONG i = 0; i < g_patch_trace_count && i < 64; ++i) {
        n = _snprintf_s(line, _TRUNCATE, "%s value=0x%08X ok=%u err=%u\r\n", g_patch_trace[i].op,
            g_patch_trace[i].value, g_patch_trace[i].ok, g_patch_trace[i].error);
        if (n > 0) WriteFile(file, line, n, &written, nullptr);
    }
    CloseHandle(file);
    g_patch_trace_count = 0;
}

bool PatchRead(void*, void* address, uint8_t* bytes, size_t size) {
    bool ok = false;
    __try {
        std::memcpy(bytes, address, size);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    TracePatch("read", size ? bytes[0] : 0, ok);
    return ok;
}

bool PatchWrite(void*, void* address, const uint8_t* bytes, size_t size) {
    bool ok = false;
    __try {
        std::memcpy(address, bytes, size);
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    TracePatch("write", size ? bytes[0] : 0, ok);
    return ok;
}

bool PatchProtect(void*, void* address, size_t size, uint32_t desired, uint32_t* previous) {
    DWORD old_protection = 0;
    const BOOL changed = VirtualProtect(address, size, desired, &old_protection);
    if (previous) *previous = old_protection;
    TracePatch("protect", desired, changed != FALSE);
    return changed != FALSE;
}

bool PatchQueryProtection(void*, void* address, uint32_t* protection) {
    if (!protection) return false;
    MEMORY_BASIC_INFORMATION region{};
    const bool ok = VirtualQuery(address, &region, sizeof(region)) == sizeof(region);
    if (ok) *protection = region.Protect;
    TracePatch("query", ok ? region.Protect : 0, ok);
    return ok;
}

bool PatchFlush(void*, void* address, size_t size) {
    const bool ok = FlushInstructionCache(GetCurrentProcess(), address, size) != FALSE;
    TracePatch("flush", static_cast<uint32_t>(size), ok);
    return ok;
}

// True when the patch site holds exactly the original or the complete detour,
// so no thread can execute a torn instruction and suspension can be released.
bool PatchBytesCoherent() {
    std::array<uint8_t, kPatchLength> current{};
    __try {
        std::memcpy(current.data(), g_submit_target, kPatchLength);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return current == g_original_bytes || current == g_installed_bytes;
}

tkom::patch::Operations NativePatchOperations() {
    return {nullptr, PatchRead, PatchWrite, PatchProtect, PatchQueryProtection,
        PatchFlush, PAGE_EXECUTE_READWRITE};
}

tkom::patch::ApplyResult InstallPatch() {
    auto* suspended = new (std::nothrow) SuspendedThreads;
    if (!suspended) return tkom::patch::ApplyResult::Rejected;
    const uintptr_t target = reinterpret_cast<uintptr_t>(g_submit_target);
    if (!suspended->SuspendAllExceptCurrent(target, target + kPatchLength,
            reinterpret_cast<uintptr_t>(&PipelineSubmitEntry))) {
        delete suspended;
        return tkom::patch::ApplyResult::Rejected;
    }

    const auto operations = NativePatchOperations();
    auto result = tkom::patch::Apply(g_patch_transaction, g_submit_target,
        g_original_bytes, g_installed_bytes, operations);
    if (result == tkom::patch::ApplyResult::RecoveryRequired) {
        if (tkom::patch::Restore(g_patch_transaction, operations)) {
            delete suspended;
            DumpPatchTrace("install: restored");
            return tkom::patch::ApplyResult::Restored;
        }
        const bool stabilized = tkom::patch::StabilizeInstalled(g_patch_transaction, operations);
        if (stabilized || PatchBytesCoherent()) {
            delete suspended;
            DumpPatchTrace("install: recovery-required, threads released");
            return tkom::patch::ApplyResult::RecoveryRequired;
        }
        g_recovery_suspension = suspended;
        return tkom::patch::ApplyResult::RecoveryRequired;
    }
    delete suspended;
    DumpPatchTrace(result == tkom::patch::ApplyResult::Installed ? "install: ok" : "install: rejected");
    return result;
}

bool PrepareTrampoline(uint8_t* target, const BuildProfile& profile) {
    if (g_trampoline) return true;
    auto* trampoline = static_cast<uint8_t*>(VirtualAlloc(nullptr, 10, MEM_COMMIT | MEM_RESERVE,
        PAGE_EXECUTE_READWRITE));
    if (!trampoline) return false;
    std::memcpy(trampoline, profile.submit_prologue.data(), kPatchLength);
    trampoline[5] = 0xE9;
    const uint32_t displacement = RelativeDisplacement(trampoline + 5, target + kPatchLength);
    std::memcpy(trampoline + 6, &displacement, sizeof(displacement));
    if (!FlushInstructionCache(GetCurrentProcess(), trampoline, 10)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        return false;
    }
    g_trampoline = trampoline;
    return true;
}

bool IsWritableRange(uintptr_t begin, uintptr_t end);

bool ReadPipelineRange(void* job, AddressRange* range, uint32_t* items) {
    if (!job || !range) return false;
    __try {
        auto* bytes = static_cast<uint8_t*>(job);
        if (*reinterpret_cast<void**>(bytes) != g_expected_vtable) return false;
        void** vtable = *reinterpret_cast<void***>(bytes);
        if (vtable[0] != g_expected_callback || vtable[1] != g_expected_finalizer) return false;
        auto* descriptor = *reinterpret_cast<uint8_t**>(bytes + 4);
        if (!descriptor || reinterpret_cast<uintptr_t>(descriptor) > UINTPTR_MAX - 0x10) return false;
        const auto* list = *reinterpret_cast<const uint8_t* const*>(descriptor + 4);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(descriptor + 0x0C);
        *items = count;
        if (count < 2) {
            range->begin = range->end = 0;
            return true;
        }
        if (!list || count > kMaxSortItems) return false;
        const uintptr_t begin = reinterpret_cast<uintptr_t>(list);
        const uintptr_t bytes_count = static_cast<uintptr_t>(count) * 12u;
        if (begin > UINTPTR_MAX - bytes_count) return false;
        range->begin = begin;
        range->end = begin + bytes_count;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsPipelineJob(void* job) {
    if (!job) return false;
    __try {
        auto** vtable = *reinterpret_cast<void***>(job);
        return vtable == g_expected_vtable && vtable[0] == g_expected_callback &&
            vtable[1] == g_expected_finalizer;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Overlaps(const AddressRange& a, const AddressRange& b) {
    return a.begin && b.begin && a.begin < b.end && b.begin < a.end;
}

bool IsWritableRange(uintptr_t begin, uintptr_t end) {
    uintptr_t current = begin;
    while (current < end) {
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<const void*>(current), &region, sizeof(region)) != sizeof(region) ||
            region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            return false;
        const DWORD protection = region.Protect & 0xFF;
        if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY &&
            protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY)
            return false;
        const uintptr_t region_begin = reinterpret_cast<uintptr_t>(region.BaseAddress);
        if (region.RegionSize > UINTPTR_MAX - region_begin) return false;
        const uintptr_t region_end = region_begin + region.RegionSize;
        if (region_end <= current) return false;
        current = (region_end < end) ? region_end : end;
    }
    return true;
}

bool RegisterProxy(PipelineProxy* proxy) {
    std::lock_guard<std::mutex> lock(g_range_mutex);
    bool overlaps = false;
    for (PipelineProxy* active = g_ranges; active; active = active->next)
        overlaps = overlaps || Overlaps(active->range, proxy->range);
    proxy->next = g_ranges;
    proxy->registered = true;
    g_ranges = proxy;
    g_live_proxies.fetch_add(1, std::memory_order_release);
    return overlaps;
}

void ReleaseProxyRange(PipelineProxy* proxy) {
    {
        std::lock_guard<std::mutex> lock(g_range_mutex);
        if (proxy->registered) {
            PipelineProxy** cursor = &g_ranges;
            while (*cursor && *cursor != proxy) cursor = &(*cursor)->next;
            if (*cursor == proxy) *cursor = proxy->next;
            proxy->registered = false;
        }
    }
}

int64_t ClockTicks() {
    LARGE_INTEGER ticks{};
    QueryPerformanceCounter(&ticks);
    return ticks.QuadPart;
}

void ObserveCost(std::atomic<uint32_t>& average, int64_t ticks) {
    if (ticks < 0 || !g_clock_frequency) return;
    const int64_t us = ticks * 1000000 / g_clock_frequency;
    const uint32_t sample = us > 10000 ? 10000u : static_cast<uint32_t>(us) + 1;
    const uint32_t prior = average.load(std::memory_order_relaxed);
    average.store(prior ? (7 * prior + sample + 4) / 8 : sample, std::memory_order_relaxed);
}

int RunOriginalJob(PipelineProxy* proxy) {
    return proxy->native_callback.run([&] {
        struct ReleaseRange {
            PipelineProxy* proxy;
            ~ReleaseRange() { ReleaseProxyRange(proxy); }
        } range{proxy};
        auto** vtable = *reinterpret_cast<void***>(proxy->original_job);
        const auto start = ClockTicks();
        if (proxy->queued_at) ObserveCost(g_dispatch_cost_us, start - proxy->queued_at);
        const int result = reinterpret_cast<JobFunction>(vtable[0])(proxy->original_job);
        const auto ticks = ClockTicks() - start;
        proxy->callback_ticks = ticks;
        ObserveCost(g_sort_cost_us[proxy->size_class], ticks);
        if (proxy->queued_at) ObserveCost(g_worker_cost_us, ticks);
        return result;
    });
}

void __cdecl RunPipelineSortTask(void* raw) {
    struct CompleteLane {
        ~CompleteLane() { g_in_flight.fetch_sub(1, std::memory_order_release); }
    } complete_lane;
    RunOriginalJob(static_cast<PipelineProxy*>(raw));
    tkom::RecordNativePipelineSort();
    g_completed.fetch_add(1, std::memory_order_relaxed);
}

int __fastcall ProxyExecute(PipelineProxy* proxy, void*) {
    if (proxy->graph) {
        const auto start = ClockTicks();
        TKOM_WaitGraph(proxy->graph, kInfinite);
        const auto ticks = ClockTicks() - start;
        if (ticks > 0) g_consumer_wait_us.fetch_add(
            static_cast<uint32_t>(ticks * 1000000 / g_clock_frequency), std::memory_order_relaxed);
        proxy->graph = nullptr;
        // A graph reached the workers. Transfer its saved result or exception.
        // The native fallback is only for a job that was never published.
        const int result = proxy->native_callback.result();
        const auto balance_ticks = proxy->callback_ticks - ticks - proxy->submit_ticks;
        const auto raw_us = balance_ticks * 1000000 / g_clock_frequency;
        const int32_t balance_us = static_cast<int32_t>(raw_us < -10000 ? -10000 : raw_us > 10000 ? 10000 : raw_us);
        auto& balance = g_cost_balance_us[proxy->size_class];
        auto& samples = g_cost_samples[proxy->size_class];
        if (samples.load(std::memory_order_relaxed)) {
            const auto prior = balance.load(std::memory_order_relaxed);
            balance.store((7 * prior + balance_us) / 8, std::memory_order_relaxed);
        } else {
            balance.store(balance_us, std::memory_order_relaxed);
        }
        samples.fetch_add(1, std::memory_order_release);
        (balance_ticks > 0 ? g_cost_wins : g_cost_losses).fetch_add(1, std::memory_order_relaxed);
        g_delivered_results.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    g_native_fallbacks.fetch_add(1, std::memory_order_relaxed);
    return RunOriginalJob(proxy);
}

void __fastcall ProxyFinalize(PipelineProxy* proxy, void*, int flags) {
    if (proxy->graph) {
        TKOM_WaitGraph(proxy->graph, kInfinite);
        proxy->graph = nullptr;
    }
    if (proxy->registered) ReleaseProxyRange(proxy);
    auto** vtable = *reinterpret_cast<void***>(proxy->original_job);
    reinterpret_cast<FinalizerFunction>(vtable[1])(proxy->original_job, flags);
    proxy->in_use.store(false, std::memory_order_release);
    g_live_proxies.fetch_sub(1, std::memory_order_acq_rel);
}

void* g_proxy_vtable[] = {
    reinterpret_cast<void*>(&ProxyExecute),
    reinterpret_cast<void*>(&ProxyFinalize)
};

uint32_t OriginalSubmit(void* manager, void* job) {
    return reinterpret_cast<SubmitFunction>(g_trampoline)(manager, job);
}

void LatchNativeOnly(LatchReason reason) {
    g_latch_reason.store(reason, std::memory_order_relaxed);
    g_route_state.store(static_cast<uint32_t>(RouteState::NativeOnly), std::memory_order_release);
}

bool NativeQueueIsIdle(void* manager) {
    // Both validated consumers advance their sequence after callback and cleanup.
    // Submit holds g_submit_gate here, so the producer cannot advance during this check.
    __try {
        const auto* sequence = reinterpret_cast<const volatile uint32_t*>(
            static_cast<uint8_t*>(manager) + g_profile->consumer_sequence_offset);
        const uint32_t produced = sequence[1];
        const uint32_t consumed = sequence[0];
        return produced == consumed && g_live_proxies.load(std::memory_order_acquire) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

PipelineProxy* AcquireProxy() {
    for (uint32_t i = 0; i < kProxyCount; ++i) {
        auto& slot = g_proxy_pool[g_proxy_cursor++ % kProxyCount];
        if (!slot.in_use.load(std::memory_order_acquire)) {
            slot.in_use.store(true, std::memory_order_relaxed);
            return &slot;
        }
    }
    return nullptr;
}

uint32_t SubmitPipelineJob(void* manager, void* job, const AddressRange& range,
    uint32_t size_class, bool offload) {
    auto* proxy = AcquireProxy();
    if (!proxy) {
        // A full proxy pool is backpressure, not a hard error. Let the native
        // barrier drain before handing any later callback to TKOMCore.
        g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
        g_kept_native.fetch_add(1, std::memory_order_relaxed);
        CountNativeDecision(TKOM_SORT_PROXY_POOL_FULL);
        return OriginalSubmit(manager, job);
    }
    proxy->vtable = g_proxy_vtable;
    proxy->original_job = job;
    proxy->range = range;
    proxy->graph = nullptr;
    proxy->size_class = size_class;
    proxy->queued_at = 0;
    proxy->submit_ticks = proxy->callback_ticks = 0;
    proxy->native_callback.reset();
    const bool overlaps_active = RegisterProxy(proxy);

    if (offload && !overlaps_active) {
        TKOM_TaskDesc task{};
        task.function = RunPipelineSortTask;
        task.context = proxy;
        task.priority = TKOM_PRIORITY_HIGH;
        proxy->queued_at = ClockTicks();
        g_in_flight.fetch_add(1, std::memory_order_relaxed);
        if (TKOM_SubmitReusableTask(g_scheduler, &task, &proxy->reusable_task) == TKOM_OK) {
            proxy->submit_ticks = ClockTicks() - proxy->queued_at;
            proxy->graph = proxy->reusable_task;
            g_submitted.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_in_flight.fetch_sub(1, std::memory_order_relaxed);
            proxy->queued_at = 0;
            CountNativeDecision(TKOM_SORT_SCHEDULER_REFUSED);
        }
    } else {
        CountNativeDecision(offload ? TKOM_SORT_RANGE_OVERLAP : TKOM_SORT_NATIVE_SAMPLE);
    }
    if (!proxy->graph) {
        // The proxy now runs on Enforce. Treat it as a barrier before later
        // submissions, including when its inputs overlap an existing proxy.
        g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
    }
    return OriginalSubmit(manager, proxy);
}

struct HookEntryGuard {
    ~HookEntryGuard() { InterlockedDecrement(&g_hook_entries); }
};

uint32_t __fastcall PipelineSubmitBody(void* manager, void*, void* job) {
    HookEntryGuard guard;
    const auto state = static_cast<RouteState>(g_route_state.load(std::memory_order_acquire));
    if (state == RouteState::Off || state == RouteState::NativeOnly ||
        state == RouteState::RecoveryRequired || !manager)
        return OriginalSubmit(manager, job);

    std::unique_lock<std::mutex> gate(g_submit_gate);
    const auto current = static_cast<RouteState>(g_route_state.load(std::memory_order_acquire));
    if (current == RouteState::Off || current == RouteState::NativeOnly ||
        current == RouteState::RecoveryRequired)
        return OriginalSubmit(manager, job);

    const bool pipeline_job = IsPipelineJob(job);
    if (g_manager && manager != g_manager) {
        if (pipeline_job) {
            g_seen_sorts.fetch_add(1, std::memory_order_relaxed);
            CountNativeDecision(TKOM_SORT_OTHER_MANAGER);
            LatchNativeOnly(LatchReason::SecondManager);
            TKOM_WaitIdle(g_scheduler, kInfinite);
        }
        return OriginalSubmit(manager, job);
    }
    if (!pipeline_job) {
        if (current == RouteState::Active) {
            g_foreign_barriers.fetch_add(1, std::memory_order_relaxed);
            g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
        }
        return OriginalSubmit(manager, job);
    }
    g_seen_sorts.fetch_add(1, std::memory_order_relaxed);

    AddressRange range{};
    uint32_t items = 0;
    if (!ReadPipelineRange(job, &range, &items)) {
        CountNativeDecision(TKOM_SORT_INVALID_RANGE);
        LatchNativeOnly(LatchReason::InvalidRange);
        g_native_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return OriginalSubmit(manager, job);
    }
    if (!range.begin) {
        CountNativeDecision(TKOM_SORT_EMPTY);
        return OriginalSubmit(manager, job);
    }
    if (items > g_largest_sort.load(std::memory_order_relaxed))
        g_largest_sort.store(items, std::memory_order_relaxed);
    if (items < kMinimumItems) {
        CountNativeDecision(TKOM_SORT_SMALL);
        g_kept_native.fetch_add(1, std::memory_order_relaxed);
        if (current == RouteState::Active)
            g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
        return OriginalSubmit(manager, job);
    }

    unsigned long size_class = 0;
    _BitScanReverse(&size_class, items);
    const uint32_t observed = g_sort_cost_us[size_class].load(std::memory_order_relaxed);
    // Conservative startup estimate, replaced by timed callbacks in this size class.
    const uint32_t predicted = observed ? observed : (items * (size_class + 1)) / 40;
    const uint32_t dispatch = g_dispatch_cost_us.load(std::memory_order_relaxed);
    const uint32_t cutoff = kMinimumCostUs + (dispatch > 500 ? 1000 : 2 * dispatch);
    const bool expensive = predicted >= cutoff;
    const bool recent_loss = g_cost_samples[size_class].load(std::memory_order_acquire) >=
        kEconomicWarmupSamples &&
        g_cost_balance_us[size_class].load(std::memory_order_relaxed) <= -kEconomicLossMarginUs;
    const bool economically_eligible = expensive &&
        (!recent_loss || (++g_cost_probe_cursor & (kEconomicProbeInterval - 1u)) == 1);
    if (expensive && recent_loss && !economically_eligible)
        g_cost_skips.fetch_add(1, std::memory_order_relaxed);
    const uint32_t in_flight = g_in_flight.load(std::memory_order_acquire);
    uint32_t lanes = g_lanes.load(std::memory_order_relaxed);
    if (!in_flight && predicted < 2 * cutoff) lanes = 1;
    const uint32_t workers = TKOM_GetWorkerCount(g_scheduler);
    if (in_flight == lanes && economically_eligible && predicted >= 2 * cutoff) {
        if (lanes < workers) {
            ++lanes;
        } else if (workers < g_worker_limit) {
            const auto now = GetTickCount64();
            if (now - g_last_pressure > 750) g_pressure_hits = 0;
            g_last_pressure = now;
            if (++g_pressure_hits >= 8 && now - g_last_growth_request >= 500) {
                g_last_growth_request = now;
                g_pressure_hits = 0;
                tkom::RequestWorkerGrowth(g_scheduler, workers + 1);
            }
        }
    }
    g_lanes.store(lanes, std::memory_order_relaxed);

    // Never enqueue a task only to wait for the same single worker.  The
    // original callback remains the sole execution path until real overlap is
    // available, so this gate cannot duplicate or reorder native work.
    const bool offload = workers >= kMinimumParallelWorkers && economically_eligible &&
        in_flight < lanes;
    const bool sample_native = !offload && (++g_sample_cursor & 63u) == 1;
    // A native job on this queue is a barrier. Keep the pool resident and
    // resume only after the native queue has drained, without blocking Submit.
    const bool native_barrier = (offload || sample_native) &&
        current == RouteState::Arming && !NativeQueueIsIdle(manager);
    if ((!offload && !sample_native) || native_barrier) {
        if (native_barrier) CountNativeDecision(TKOM_SORT_NATIVE_BARRIER);
        else if (!expensive) CountNativeDecision(TKOM_SORT_BELOW_COST);
        else if (!economically_eligible) CountNativeDecision(TKOM_SORT_UNPROFITABLE);
        else CountNativeDecision(TKOM_SORT_LANES_FULL);
        g_kept_native.fetch_add(1, std::memory_order_relaxed);
        g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
        return OriginalSubmit(manager, job);
    }
    if (!IsWritableRange(range.begin, range.end)) {
        CountNativeDecision(TKOM_SORT_INVALID_RANGE);
        LatchNativeOnly(LatchReason::InvalidRange);
        g_native_fallbacks.fetch_add(1, std::memory_order_relaxed);
        return OriginalSubmit(manager, job);
    }
    if (current == RouteState::Arming) {
        if (g_manager) g_resumes.fetch_add(1, std::memory_order_relaxed);
        g_manager = manager;
        g_route_state.store(static_cast<uint32_t>(RouteState::Active), std::memory_order_release);
    }
    return SubmitPipelineJob(manager, job, range, size_class, offload);
}

bool RestorePatch() {
    if (!g_submit_target) return true;
    SuspendedThreads* suspended = g_recovery_suspension;
    if (!suspended) {
        suspended = new (std::nothrow) SuspendedThreads;
        if (!suspended) return false;
        const uintptr_t target = reinterpret_cast<uintptr_t>(g_submit_target);
        if (!suspended->SuspendAllExceptCurrent(target, target + kPatchLength,
                reinterpret_cast<uintptr_t>(&PipelineSubmitEntry))) {
            delete suspended;
            return false;
        }
    }
    const auto operations = NativePatchOperations();
    if (!tkom::patch::Restore(g_patch_transaction, operations)) {
        if (tkom::patch::StabilizeInstalled(g_patch_transaction, operations) ||
            PatchBytesCoherent()) {
            g_recovery_suspension = nullptr;
            delete suspended;
            DumpPatchTrace("restore: failed, threads released");
        } else {
            g_recovery_suspension = suspended;
        }
        return false;
    }
    g_submit_target = nullptr;
    g_installed_bytes.fill(0);
    g_recovery_suspension = nullptr;
    delete suspended;
    DumpPatchTrace("restore: ok");
    return true;
}

void ClearUnpatchedSetup() {
    g_route_state.store(static_cast<uint32_t>(RouteState::Off), std::memory_order_release);
    g_submit_target = nullptr;
    g_patch_transaction = {};
    g_original_bytes.fill(0);
    g_installed_bytes.fill(0);
    g_profile = nullptr;
    g_engine_module = nullptr;
    g_manager = nullptr;
    g_expected_vtable = nullptr;
    g_expected_callback = nullptr;
    g_expected_finalizer = nullptr;
    if (g_trampoline) VirtualFree(g_trampoline, 0, MEM_RELEASE);
    g_trampoline = nullptr;
}

TKOM_Result EnableAdapter() {
    if (g_scheduler || g_submit_target) return TKOM_ERROR_BUSY;
#if !defined(_M_IX86)
    return TKOM_ERROR_NOT_SUPPORTED;
#else
    const BuildProfile* profile = nullptr;
    uint8_t* engine = nullptr;
    if (!ResolveProfile(profile, engine)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    const uintptr_t vtable_rva = profile->vtable_rva;
    const uintptr_t image_base = reinterpret_cast<uintptr_t>(engine);
    const auto expected_vtable = reinterpret_cast<void**>(engine + vtable_rva);
    const uintptr_t callback_rva = profile->callback_rva;
    const uintptr_t finalizer_rva = profile->finalizer_rva;
    if (expected_vtable[0] != reinterpret_cast<void*>(image_base + callback_rva) ||
        expected_vtable[1] != reinterpret_cast<void*>(image_base + finalizer_rva))
        return TKOM_ERROR_INCOMPATIBLE_HOST;

    auto* target = engine + profile->submit_rva;
    if (std::memcmp(target, profile->submit_prologue.data(), kPatchLength) != 0)
        return TKOM_ERROR_INCOMPATIBLE_HOST;
    if (!PrepareTrampoline(target, *profile)) return TKOM_ERROR_OUT_OF_MEMORY;

    TKOM_CpuTopology topology{};
    topology.struct_size = sizeof(topology);
    TKOM_Result result = TKOM_GetCpuTopology(&topology);
    if (result != TKOM_OK) {
        ClearUnpatchedSetup();
        return result;
    }
    if (!topology.physical_cores || !topology.recommended_workers) {
        ClearUnpatchedSetup();
        return TKOM_ERROR_NOT_SUPPORTED;
    }

    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.flags = 0;
    const uint32_t physical_budget = topology.physical_cores > 1 ? topology.physical_cores - 1 : 1;
    g_worker_limit = topology.recommended_workers < physical_budget ? topology.recommended_workers : physical_budget;
    const uint32_t initial_budget = topology.physical_cores / 2;
    config.worker_count = initial_budget < 3 ? (initial_budget ? initial_budget : 1) : 3;
    if (config.worker_count > g_worker_limit) config.worker_count = g_worker_limit;
    LARGE_INTEGER clock_frequency{};
    if (!QueryPerformanceFrequency(&clock_frequency) || clock_frequency.QuadPart <= 0) {
        ClearUnpatchedSetup();
        return TKOM_ERROR_NOT_SUPPORTED;
    }
    g_clock_frequency = clock_frequency.QuadPart;
    result = TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_SORT, &g_scheduler);
    if (result != TKOM_OK || !g_scheduler) {
        if (g_scheduler) TKOM_DestroyScheduler(g_scheduler);
        g_scheduler = nullptr;
        ClearUnpatchedSetup();
        return result;
    }

    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<const wchar_t*>(&EnableAdapter), &pinned)) {
        TKOM_DestroyScheduler(g_scheduler);
        g_scheduler = nullptr;
        ClearUnpatchedSetup();
        return TKOM_ERROR_INTERNAL;
    }

    g_profile = profile;
    g_engine_module = engine;
    g_submit_target = target;
    g_original_bytes = profile->submit_prologue;
    g_expected_vtable = expected_vtable;
    g_expected_callback = reinterpret_cast<void*>(image_base + callback_rva);
    g_expected_finalizer = reinterpret_cast<void*>(image_base + finalizer_rva);
    MakeJump(g_installed_bytes, target, reinterpret_cast<void*>(&PipelineSubmitEntry));
    g_patch_transaction = {};
    g_route_state.store(static_cast<uint32_t>(RouteState::RecoveryRequired),
        std::memory_order_release);
    const tkom::patch::ApplyResult patch_result = InstallPatch();
    if (patch_result != tkom::patch::ApplyResult::Installed) {
        if (patch_result == tkom::patch::ApplyResult::RecoveryRequired) {
            return TKOM_ERROR_BUSY;
        }
        TKOM_DestroyScheduler(g_scheduler);
        g_scheduler = nullptr;
        ClearUnpatchedSetup();
        return TKOM_ERROR_BUSY;
    }
    g_manager = nullptr;
    g_ranges = nullptr;
    g_submitted.store(0, std::memory_order_relaxed);
    g_completed.store(0, std::memory_order_relaxed);
    g_native_fallbacks.store(0, std::memory_order_relaxed);
    g_foreign_barriers.store(0, std::memory_order_relaxed);
    g_resumes.store(0, std::memory_order_relaxed);
    g_kept_native.store(0, std::memory_order_relaxed);
    g_largest_sort.store(0, std::memory_order_relaxed);
    g_lanes.store(1, std::memory_order_relaxed);
    g_in_flight.store(0, std::memory_order_relaxed);
    g_dispatch_cost_us.store(0, std::memory_order_relaxed);
    g_seen_sorts.store(0, std::memory_order_relaxed);
    g_delivered_results.store(0, std::memory_order_relaxed);
    g_worker_cost_us.store(0, std::memory_order_relaxed);
    g_consumer_wait_us.store(0, std::memory_order_relaxed);
    g_cost_wins.store(0, std::memory_order_relaxed);
    g_cost_losses.store(0, std::memory_order_relaxed);
    g_cost_skips.store(0, std::memory_order_relaxed);
    for (auto& cost : g_sort_cost_us) cost.store(0, std::memory_order_relaxed);
    for (auto& samples : g_cost_samples) samples.store(0, std::memory_order_relaxed);
    for (auto& balance : g_cost_balance_us) balance.store(0, std::memory_order_relaxed);
    for (auto& decision : g_decisions) decision.store(0, std::memory_order_relaxed);
    g_proxy_cursor = g_sample_cursor = g_cost_probe_cursor = g_pressure_hits = 0;
    g_last_growth_request = g_last_pressure = GetTickCount64();
    g_latch_reason.store(LatchReason::None, std::memory_order_relaxed);
    g_route_state.store(static_cast<uint32_t>(RouteState::Arming), std::memory_order_release);
    return TKOM_OK;
#endif
}

TKOM_Result DisableAdapter() {
    if (!g_scheduler && !g_submit_target) {
        g_route_state.store(static_cast<uint32_t>(RouteState::Off), std::memory_order_release);
        return TKOM_OK;
    }
    g_route_state.store(static_cast<uint32_t>(RouteState::Off), std::memory_order_release);
    if (g_submit_target && !RestorePatch()) {
        g_route_state.store(static_cast<uint32_t>(RouteState::RecoveryRequired),
            std::memory_order_release);
        return TKOM_ERROR_BUSY;
    }

    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (InterlockedCompareExchange(&g_hook_entries, 0, 0) != 0 ||
        g_live_proxies.load(std::memory_order_acquire) != 0) {
        if (GetTickCount64() >= deadline) return TKOM_ERROR_BUSY;
        Sleep(1);
    }
    if (g_scheduler) {
        TKOM_Result result = TKOM_WaitIdle(g_scheduler, 1000);
        if (result != TKOM_OK) return result;
        for (auto& proxy : g_proxy_pool) {
            if (!proxy.reusable_task) continue;
            result = TKOM_DestroyGraph(proxy.reusable_task);
            if (result != TKOM_OK) return result;
            proxy.reusable_task = nullptr;
        }
        result = TKOM_DestroyScheduler(g_scheduler);
        if (result != TKOM_OK) return result;
        g_scheduler = nullptr;
    }
    g_manager = nullptr;
    g_profile = nullptr;
    g_engine_module = nullptr;
    g_expected_vtable = nullptr;
    g_expected_callback = nullptr;
    g_expected_finalizer = nullptr;
    g_patch_transaction = {};
    g_original_bytes.fill(0);
    g_installed_bytes.fill(0);
    if (g_trampoline) VirtualFree(g_trampoline, 0, MEM_RELEASE);
    g_trampoline = nullptr;
    return TKOM_OK;
}

} // namespace

tkom::NativePoolResult tkom::RunWithIdleSortPool(NativePoolTask task, void* context) {
    std::unique_lock<std::mutex> lock(g_control_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return NativePoolResult::busy;
    if (!g_scheduler) return NativePoolResult::unavailable;
    if (TKOM_WaitIdle(g_scheduler, 0) != TKOM_OK) return NativePoolResult::busy;
    return task(g_scheduler, context) ? NativePoolResult::eligible : NativePoolResult::declined;
}

extern "C" TKOM_Result __cdecl TKOM_SetNativePipelineSortParallelism(uint32_t enabled) {
    if (enabled > 1) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_control_mutex);
    if (enabled) {
        const auto state = static_cast<RouteState>(g_route_state.load(std::memory_order_acquire));
        if (state == RouteState::NativeOnly || state == RouteState::RecoveryRequired)
            return TKOM_ERROR_BUSY;
        if (state != RouteState::Off)
            return TKOM_OK;
        return EnableAdapter();
    }
    return DisableAdapter();
}

extern "C" TKOM_Result __cdecl TKOM_GetNativePipelineSortState(
    uint32_t* state, uint32_t* workers, uint32_t* submitted,
    uint32_t* completed, uint32_t* native_fallbacks) {
    if (!state || !workers || !submitted || !completed || !native_fallbacks)
        return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(g_control_mutex);
    *state = g_route_state.load(std::memory_order_acquire);
    *workers = TKOM_GetWorkerCount(g_scheduler);
    *submitted = g_submitted.load(std::memory_order_relaxed);
    *completed = g_completed.load(std::memory_order_relaxed);
    *native_fallbacks = g_native_fallbacks.load(std::memory_order_relaxed);
    return TKOM_OK;
}

void TKOM_ReadSortRouting(uint32_t& foreign_barriers, uint32_t& resumes, uint32_t& latch) {
    foreign_barriers = g_foreign_barriers.load(std::memory_order_relaxed);
    resumes = g_resumes.load(std::memory_order_relaxed);
    latch = static_cast<uint32_t>(g_latch_reason.load(std::memory_order_relaxed));
}

void TKOM_ReadSortPolicy(uint32_t& kept_native, uint32_t& largest, uint32_t& lanes) {
    kept_native = g_kept_native.load(std::memory_order_relaxed);
    largest = g_largest_sort.load(std::memory_order_relaxed);
    lanes = g_lanes.load(std::memory_order_relaxed);
}
void TKOM_ReadSortHandoff(uint32_t& observed, uint32_t& delivered, uint32_t& in_flight) {
    observed = g_seen_sorts.load(std::memory_order_relaxed);
    delivered = g_delivered_results.load(std::memory_order_relaxed);
    in_flight = g_in_flight.load(std::memory_order_relaxed);
}
void TKOM_ReadSortTiming(uint32_t& dispatch_us, uint32_t& callback_us, uint32_t& wait_us) {
    dispatch_us = g_dispatch_cost_us.load(std::memory_order_relaxed);
    callback_us = g_worker_cost_us.load(std::memory_order_relaxed);
    wait_us = g_consumer_wait_us.load(std::memory_order_relaxed);
}
void TKOM_ReadSortEconomics(uint32_t& wins, uint32_t& losses, uint32_t& unprofitable) {
    wins = g_cost_wins.load(std::memory_order_relaxed);
    losses = g_cost_losses.load(std::memory_order_relaxed);
    unprofitable = g_cost_skips.load(std::memory_order_relaxed);
}
bool TKOM_ReadSortReasons(uint32_t group, uint32_t& a, uint32_t& b, uint32_t& c) {
    static_assert(TKOM_SORT_DECISION_COUNT % 3 == 0);
    if (group >= TKOM_SORT_DECISION_COUNT / 3) return false;
    const auto offset = group * 3;
    a = g_decisions[offset].load(std::memory_order_relaxed);
    b = g_decisions[offset + 1].load(std::memory_order_relaxed);
    c = g_decisions[offset + 2].load(std::memory_order_relaxed);
    return true;
}
#endif
