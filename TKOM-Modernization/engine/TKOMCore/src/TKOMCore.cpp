#define TKOMCORE_BUILD
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0601
#include "TKOMCore.h"
#include "EngineBatch.h"
#include "WorkerDiagnostics.h"
#include <xmmintrin.h>
#include <cstdint>

extern "C" TKOM_Result __cdecl TKOM_EnforceBranchIfFlagClear(
    uint8_t flags, const void* instruction_pointer, int16_t displacement,
    void** target, uint32_t* taken) {
    if (!instruction_pointer || !target || !taken)
        return TKOM_ERROR_INVALID_ARGUMENT;

    *taken = (flags & 0x40u) == 0 ? 1u : 0u;
    const auto base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(instruction_pointer));
    const auto offset = static_cast<std::int32_t>(displacement) * 4;
    *target = reinterpret_cast<void*>(static_cast<std::uintptr_t>(base + static_cast<std::uint32_t>(offset)));
    return TKOM_OK;
}

#include <windows.h>
#include <wincrypt.h>
#include <malloc.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kMaxTasks = 100000;
constexpr uint32_t kMaxEdges = 1000000;
constexpr uint32_t kMaxWorkers = 32;
constexpr uint32_t kInfinite = UINT32_MAX;
constexpr int kPriorityCount = 3;
thread_local uint32_t scheduler_callback_depth = 0;

struct WorkerSession {
    char name[64]{};
    DWORD tid = 0;
    HRESULT name_status = E_NOTIMPL;
    uint64_t completed = 0;
    uint64_t failed = 0;
    uint64_t native_sorts = 0;
    uint64_t logged_native_sorts = 0;
    int64_t execute_ticks = 0;
    int64_t wait_ticks = 0;
    int64_t clock_frequency = 0;
    ULONGLONG last_log_tick = 0;
};

thread_local WorkerSession* current_worker = nullptr;

constexpr const char* kWorkerFamilies[] = {"Shared", "Sort", "Physics", "Render", "Simulation", "Scripting"};

struct Node;

struct PriorityQueue {
    std::array<Node*, kPriorityCount> heads{};
    std::array<Node*, kPriorityCount> tails{};

    void PushFront(Node* node, uint32_t priority) noexcept;
    void PushBack(Node* node, uint32_t priority) noexcept;
    Node* PopFront(uint32_t priority) noexcept;
    Node* PopBack(uint32_t priority) noexcept;
};

struct WorkerQueue {
    std::mutex mutex;
    PriorityQueue tasks;
};

struct GraphImpl {
    std::vector<std::unique_ptr<Node>> nodes;
    uint32_t task_count = 0;
    bool done = false; // Protected by done_mutex.
    std::atomic<uint32_t> completed{0};
    std::atomic<uint32_t> failed{0};
    std::mutex done_mutex;
    std::condition_variable done_cv;
};

struct Node {
    GraphImpl* graph = nullptr;
    uint32_t index = 0;
    TKOM_TaskFunction function = nullptr;
    void* context = nullptr;
    uint32_t priority = TKOM_PRIORITY_NORMAL;
    std::atomic<uint32_t> prerequisites{0};
    std::vector<Node*> dependents;
    Node* queue_previous = nullptr;
    Node* queue_next = nullptr;
};

void PriorityQueue::PushFront(Node* node, uint32_t priority) noexcept {
    Node*& head = heads[priority];
    Node*& tail = tails[priority];
    node->queue_previous = nullptr;
    node->queue_next = head;
    if (head) head->queue_previous = node;
    else tail = node;
    head = node;
}

void PriorityQueue::PushBack(Node* node, uint32_t priority) noexcept {
    Node*& head = heads[priority];
    Node*& tail = tails[priority];
    node->queue_next = nullptr;
    node->queue_previous = tail;
    if (tail) tail->queue_next = node;
    else head = node;
    tail = node;
}

Node* PriorityQueue::PopFront(uint32_t priority) noexcept {
    Node* node = heads[priority];
    if (!node) return nullptr;
    Node* next = node->queue_next;
    heads[priority] = next;
    if (next) next->queue_previous = nullptr;
    else tails[priority] = nullptr;
    node->queue_previous = nullptr;
    node->queue_next = nullptr;
    return node;
}

Node* PriorityQueue::PopBack(uint32_t priority) noexcept {
    Node* node = tails[priority];
    if (!node) return nullptr;
    Node* previous = node->queue_previous;
    tails[priority] = previous;
    if (previous) previous->queue_next = nullptr;
    else heads[priority] = nullptr;
    node->queue_previous = nullptr;
    node->queue_next = nullptr;
    return node;
}

} // namespace

struct TKOM_Scheduler {
    std::mutex submission_mutex;
    bool accepting = true;
    bool sequential = false;
    bool worker_only_batches = false;
    std::atomic<bool> stopping{false};
    std::atomic<uint32_t> queued{0};
    std::atomic<uint64_t> outstanding{0};
    PriorityQueue external_tasks;
    std::mutex external_mutex;
    std::vector<std::unique_ptr<WorkerQueue>> queues;
    std::vector<std::thread> workers;
    std::mutex work_mutex;
    std::condition_variable work_cv;
    std::mutex idle_mutex;
    std::condition_variable idle_cv;
    std::mutex sequential_run_mutex;
    PriorityQueue sequential_tasks;
    std::mutex log_mutex;
    TKOM_LogFunction log_function = nullptr;
    void* log_context = nullptr;
    std::atomic<uint32_t> worker_count{0};
    std::atomic<uint32_t> requested_workers{0};
    const char* worker_family = kWorkerFamilies[TKOM_WORKER_SHARED];
    HANDLE worker_log = INVALID_HANDLE_VALUE;

    ~TKOM_Scheduler() {
        if (worker_log != INVALID_HANDLE_VALUE) CloseHandle(worker_log);
    }
};

struct TKOM_TaskGraph {
    GraphImpl impl;
    Node single_task;
};

struct TKOM_GameProfile {
    uint32_t variant = TKOM_GAME_UNKNOWN;
    std::wstring directory;
    std::string executable_hash;
    std::string engine_hash;
};

namespace {

HANDLE OpenWorkerLog() noexcept {
    try {
        std::array<wchar_t, 32768> value{};
        DWORD length = GetEnvironmentVariableW(L"TKOM_WORKER_LOG_DIR", value.data(),
            static_cast<DWORD>(value.size()));
        std::wstring directory;
        if (length && length < value.size()) {
            directory.assign(value.data(), length);
        } else {
            length = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), static_cast<DWORD>(value.size()));
            if (!length || length >= value.size()) return INVALID_HANDLE_VALUE;
            directory.assign(value.data(), length);
            directory += L"\\TKOM-Rebirth";
            if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                return INVALID_HANDLE_VALUE;
            directory += L"\\Logs";
        }
        if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return INVALID_HANDLE_VALUE;
        const auto path = directory + L"\\workers-" + std::to_wstring(GetCurrentProcessId()) + L".log";
        return CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    } catch (...) {
        return INVALID_HANDLE_VALUE;
    }
}

HRESULT DescribeCurrentWorker(const char* name) noexcept {
    using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto set_description = [] {
        for (const wchar_t* dll : {L"Kernel32.dll", L"KernelBase.dll"}) {
            if (const auto module = GetModuleHandleW(dll)) {
                if (const auto entry = GetProcAddress(module, "SetThreadDescription"))
                    return reinterpret_cast<SetDescription>(entry);
            }
        }
        return static_cast<SetDescription>(nullptr);
    }();
    if (!set_description) return E_NOTIMPL;
    wchar_t description[64]{};
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, description,
            static_cast<int>(std::size(description)))) return HRESULT_FROM_WIN32(GetLastError());
    return set_description(GetCurrentThread(), description);
}

uint64_t FileTimeTicks(const FILETIME& time) noexcept {
    return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

int64_t WorkerClock() noexcept {
    LARGE_INTEGER ticks{};
    QueryPerformanceCounter(&ticks);
    return ticks.QuadPart;
}

uint64_t WorkerWallMicroseconds(int64_t ticks, int64_t frequency) noexcept {
    if (!frequency || ticks <= 0) return 0;
    return static_cast<uint64_t>(ticks / frequency) * 1000000 +
        static_cast<uint64_t>(ticks % frequency) * 1000000 / static_cast<uint64_t>(frequency);
}

void LogWorker(TKOM_Scheduler* scheduler, WorkerSession& worker, const char* event) noexcept {
    worker.last_log_tick = GetTickCount64();
    if (scheduler->worker_log == INVALID_HANDLE_VALUE) return;
    FILETIME creation{}, exit{}, kernel{}, user{};
    const BOOL cpu_ok = GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user);
    SYSTEMTIME now{};
    GetSystemTime(&now);
    char line[640]{};
    const int size = std::snprintf(line, sizeof(line),
        "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ event=%s pid=%lu tid=%lu name=%s "
        "named=%d name_hresult=0x%08lX cpu_valid=%d cpu_total_us=%llu cpu_user_100ns=%llu cpu_kernel_100ns=%llu "
        "execute_wall_us=%llu wait_wall_us=%llu "
        "callbacks_ok=%llu callbacks_failed=%llu native_pipeline_sort=%llu native_pipeline_sort_delta=%llu\r\n",
        unsigned(now.wYear), unsigned(now.wMonth), unsigned(now.wDay), unsigned(now.wHour),
        unsigned(now.wMinute), unsigned(now.wSecond), unsigned(now.wMilliseconds), event,
        GetCurrentProcessId(), worker.tid, worker.name, SUCCEEDED(worker.name_status),
        static_cast<unsigned long>(worker.name_status), cpu_ok != FALSE,
        static_cast<unsigned long long>((FileTimeTicks(user) + FileTimeTicks(kernel)) / 10),
        static_cast<unsigned long long>(FileTimeTicks(user)),
        static_cast<unsigned long long>(FileTimeTicks(kernel)),
        static_cast<unsigned long long>(WorkerWallMicroseconds(worker.execute_ticks, worker.clock_frequency)),
        static_cast<unsigned long long>(WorkerWallMicroseconds(worker.wait_ticks, worker.clock_frequency)),
        static_cast<unsigned long long>(worker.completed),
        static_cast<unsigned long long>(worker.failed), static_cast<unsigned long long>(worker.native_sorts),
        static_cast<unsigned long long>(worker.native_sorts - worker.logged_native_sorts));
    if (size > 0 && size < static_cast<int>(sizeof(line))) {
        DWORD written = 0;
        if (WriteFile(scheduler->worker_log, line, static_cast<DWORD>(size), &written, nullptr) &&
            written == static_cast<DWORD>(size)) worker.logged_native_sorts = worker.native_sorts;
    }
}

bool IsPowerOfTwo(size_t n) { return n && ((n & (n - 1)) == 0); }

void Log(TKOM_Scheduler* s, int level, const char* message) {
    if (!s || !s->log_function) return;
    std::lock_guard<std::mutex> lock(s->log_mutex);
    try { s->log_function(level, message, s->log_context); }
    catch (...) {}
}

bool ReadTopology(uint32_t& logical, uint32_t& physical) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    logical = si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1;
    const DWORD all_logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (all_logical) logical = all_logical;
    physical = 0;

    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && bytes) {
        std::vector<uint8_t> storage(bytes);
        auto* p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(storage.data());
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, p, &bytes)) {
            size_t offset = 0;
            while (offset + sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX) <= bytes) {
                auto* item = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(storage.data() + offset);
                if (!item->Size || offset + item->Size > bytes) break;
                if (item->Relationship == RelationProcessorCore) ++physical;
                offset += item->Size;
            }
        }
    }
    if (!physical) physical = logical;
    return true;
}

uint32_t ChooseWorkerCount(uint32_t logical) {
    // Leave capacity for the submitting thread without setting CPU affinity.
    return std::min(logical > 1 ? logical - 1 : 1, kMaxWorkers);
}

bool PopPriority(PriorityQueue& queues, Node*& out, bool from_back) {
    for (int p = kPriorityCount - 1; p >= 0; --p) {
        if (queues.heads[static_cast<size_t>(p)]) {
            out = from_back ? queues.PopBack(static_cast<uint32_t>(p)) :
                queues.PopFront(static_cast<uint32_t>(p));
            return true;
        }
    }
    return false;
}

void Enqueue(TKOM_Scheduler* scheduler, Node* node, int local_worker);
bool Execute(TKOM_Scheduler* scheduler, Node* node, int worker_index);

bool TryTake(TKOM_Scheduler* s, uint32_t worker_index, uint32_t& steal_cursor, Node*& out) {
    if (worker_index < s->queues.size()) {
        auto& own = *s->queues[worker_index];
        {
            std::lock_guard<std::mutex> lock(own.mutex);
            if (PopPriority(own.tasks, out, false)) { s->queued.fetch_sub(1, std::memory_order_relaxed); return true; }
        }
    }
    {
        std::lock_guard<std::mutex> lock(s->external_mutex);
        if (PopPriority(s->external_tasks, out, false)) { s->queued.fetch_sub(1, std::memory_order_relaxed); return true; }
    }
    const uint32_t queue_count = std::max(worker_index + 1, s->worker_count.load(std::memory_order_acquire));
    if (queue_count < 2) return false;
    const uint32_t victim_count = queue_count - 1;
    const uint32_t rotation = steal_cursor++ % victim_count;
    for (uint32_t step = 0; step < victim_count; ++step) {
        const uint32_t victim_index = (worker_index + 1 + (rotation + step) % victim_count) % queue_count;
        auto& victim = *s->queues[victim_index];
        std::lock_guard<std::mutex> lock(victim.mutex);
        if (PopPriority(victim.tasks, out, true)) { s->queued.fetch_sub(1, std::memory_order_relaxed); return true; }
    }
    return false;
}

void WorkerMain(TKOM_Scheduler* s, uint32_t index) {
    WorkerSession worker;
    std::snprintf(worker.name, sizeof(worker.name), "Rebirth.%s.Worker.%02u", s->worker_family, index + 1);
    worker.tid = GetCurrentThreadId();
    worker.name_status = DescribeCurrentWorker(worker.name);
    if (s->worker_log != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER frequency{};
        if (QueryPerformanceFrequency(&frequency)) worker.clock_frequency = frequency.QuadPart;
    }
    current_worker = &worker;
    LogWorker(s, worker, "start");
    uint32_t steal_cursor = 0;
    for (;;) {
        Node* node = nullptr;
        if (s->queued.load(std::memory_order_relaxed) && TryTake(s, index, steal_cursor, node)) {
            const auto before = worker.clock_frequency ? WorkerClock() : 0;
            if (Execute(s, node, static_cast<int>(index))) ++worker.completed;
            else ++worker.failed;
            if (worker.clock_frequency) worker.execute_ticks += WorkerClock() - before;
            if (s->worker_log != INVALID_HANDLE_VALUE &&
                (worker.completed + worker.failed == 1 ||
                 (worker.native_sorts && !worker.logged_native_sorts) ||
                 GetTickCount64() - worker.last_log_tick >= 2000))
                LogWorker(s, worker, "sample");
            if (s->requested_workers.load(std::memory_order_relaxed)) {
                const auto requested = s->requested_workers.exchange(0, std::memory_order_acq_rel);
                if (requested > s->worker_count.load(std::memory_order_acquire))
                    TKOM_SetWorkerCount(s, requested);
            }
            continue;
        }
        if (s->stopping.load(std::memory_order_acquire)) break;
        const auto before_wait = worker.clock_frequency ? WorkerClock() : 0;
        std::unique_lock<std::mutex> lock(s->work_mutex);
        s->work_cv.wait(lock, [&] { return s->stopping.load(std::memory_order_acquire) || s->queued.load(std::memory_order_relaxed) != 0; });
        if (worker.clock_frequency) worker.wait_ticks += WorkerClock() - before_wait;
        if (s->stopping.load(std::memory_order_acquire) && s->queued.load(std::memory_order_relaxed) == 0) break;
    }
    LogWorker(s, worker, "stop");
    current_worker = nullptr;
}

void DrainSequential(TKOM_Scheduler* s) {
    std::lock_guard<std::mutex> run_lock(s->sequential_run_mutex);
    for (;;) {
        Node* node = nullptr;
        {
            std::lock_guard<std::mutex> lock(s->external_mutex);
            if (!PopPriority(s->sequential_tasks, node, false)) return;
            s->queued.fetch_sub(1, std::memory_order_relaxed);
        }
        Execute(s, node, -1);
    }
}

void Enqueue(TKOM_Scheduler* s, Node* node, int local_worker) {
    if (s->sequential) {
        {
            std::lock_guard<std::mutex> lock(s->external_mutex);
            s->sequential_tasks.PushBack(node, node->priority);
            s->queued.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    if (local_worker >= 0 && static_cast<size_t>(local_worker) < s->queues.size()) {
        auto& q = *s->queues[static_cast<size_t>(local_worker)];
        {
            std::lock_guard<std::mutex> lock(q.mutex);
            q.tasks.PushFront(node, node->priority);
            s->queued.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        std::lock_guard<std::mutex> lock(s->external_mutex);
        s->external_tasks.PushBack(node, node->priority);
        s->queued.fetch_add(1, std::memory_order_relaxed);
    }
    { std::lock_guard<std::mutex> wake_lock(s->work_mutex); }
    s->work_cv.notify_one();
}

bool Execute(TKOM_Scheduler* s, Node* node, int worker_index) {
    bool succeeded = true;
    ++scheduler_callback_depth;
    try { node->function(node->context); }
    catch (...) {
        node->graph->failed.fetch_add(1, std::memory_order_relaxed);
        succeeded = false;
    }
    --scheduler_callback_depth;

    for (Node* child : node->dependents) {
        if (child->prerequisites.fetch_sub(1, std::memory_order_acq_rel) == 1)
            Enqueue(s, child, worker_index);
    }
    auto* graph = node->graph;
    const auto task_count = graph->task_count;
    if (graph->completed.fetch_add(1, std::memory_order_acq_rel) + 1 == task_count) {
        std::lock_guard<std::mutex> done_lock(graph->done_mutex);
        graph->done = true;
        graph->done_cv.notify_all();
    }
    if (s->outstanding.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> idle_lock(s->idle_mutex);
        s->idle_cv.notify_all();
    }
    return succeeded;
}

bool HashFileSha256(const std::wstring& path, std::string& result) {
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
        DWORD read = 0;
        for (;;) {
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) goto cleanup;
            if (!read) break;
            if (!CryptHashData(hash, buffer.data(), read, 0)) goto cleanup;
        }
        BYTE digest[32]{};
        DWORD digest_size = sizeof(digest);
        if (!CryptGetHashParam(hash, HP_HASHVAL, digest, &digest_size, 0)) goto cleanup;
        static const char hex[] = "0123456789ABCDEF";
        result.resize(64);
        for (size_t i = 0; i < sizeof(digest); ++i) {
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

std::wstring Combine(const std::wstring& dir, const wchar_t* name) {
    std::wstring p = dir;
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
    p += name;
    return p;
}

} // namespace

void tkom::RecordNativePipelineSort() noexcept {
    if (current_worker) ++current_worker->native_sorts;
}

void tkom::RequestWorkerGrowth(TKOM_Scheduler* scheduler, uint32_t wanted) noexcept {
    if (!scheduler || wanted > kMaxWorkers) return;
    auto current = scheduler->requested_workers.load(std::memory_order_relaxed);
    while (current < wanted && !scheduler->requested_workers.compare_exchange_weak(
        current, wanted, std::memory_order_release, std::memory_order_relaxed)) {}
}

TKOM_Result tkom::RunEngineBatch(TKOM_Scheduler* scheduler, uint32_t count, uint32_t minimum_grain,
    BatchRangeFunction function, void* context) {
    if (!count) return TKOM_OK;
    static constexpr uint32_t exception_flags = 0x3Fu;
    constexpr uint32_t exception_masks = 0x1F80u;
    const uint32_t caller_csr = _mm_getcsr();
    const uint32_t workers = TKOM_GetWorkerCount(scheduler);
    const bool worker_only = scheduler && scheduler->worker_only_batches;
    const bool fp_traps = (caller_csr & exception_masks) != exception_masks;
    if (worker_only) {
        if (scheduler_callback_depth) return TKOM_ERROR_BUSY;
        if (!workers || fp_traps) return TKOM_ERROR_NOT_SUPPORTED;
    }

    const uint32_t owner_chunks = worker_only ? 0u : 1u;
    const uint32_t demand = worker_only ? std::max(1u, count / minimum_grain) : count / minimum_grain;
    const uint32_t chunks = std::min(workers + owner_chunks, demand);
    if (!worker_only && (chunks < 2 || scheduler_callback_depth || fp_traps)) {
        function(context, 0, count);
        return TKOM_OK;
    }
    const uint32_t worker_chunks = chunks - owner_chunks;

    struct Range {
        BatchRangeFunction function;
        void* context;
        uint32_t begin;
        uint32_t end;
        uint32_t csr;
        uint32_t raised = 0;
    };
    std::array<Range, kMaxWorkers> ranges{};
    std::array<TKOM_TaskDesc, kMaxWorkers> tasks{};
    for (uint32_t i = 0; i < worker_chunks; ++i) {
        ranges[i] = {function, context,
            static_cast<uint32_t>(uint64_t(count) * i / chunks),
            static_cast<uint32_t>(uint64_t(count) * (i + 1) / chunks), caller_csr};
        tasks[i] = {[](void* raw) {
            auto& range = *static_cast<Range*>(raw);
            const uint32_t worker_csr = _mm_getcsr();
            _mm_setcsr(range.csr);
            range.function(range.context, range.begin, range.end);
            range.raised = _mm_getcsr() & exception_flags;
            _mm_setcsr(worker_csr);
        }, &ranges[i], TKOM_PRIORITY_NORMAL, 0};
    }

    TKOM_TaskGraph* graph = nullptr;
    const auto submitted = TKOM_SubmitGraph(scheduler, tasks.data(), worker_chunks, nullptr, 0, &graph);
    if (submitted != TKOM_OK) {
        if (worker_only) return submitted;
        function(context, 0, count);
        return TKOM_OK;
    }
    const uint32_t owner_begin = ranges[worker_chunks - 1].end;
    if (owner_chunks) function(context, owner_begin, count);
    const auto completion = TKOM_WaitGraph(graph, kInfinite);
    TKOM_DestroyGraph(graph);
    if (completion != TKOM_OK) {
        if (worker_only) return completion;
        function(context, 0, owner_begin);
        return TKOM_OK;
    }
    uint32_t raised = _mm_getcsr();
    for (uint32_t i = 0; i < worker_chunks; ++i) raised |= ranges[i].raised;
    _mm_setcsr(raised);
    return TKOM_OK;
}

extern "C" {

const char* __cdecl TKOM_GetVersion(void) { return "TKOMCore/0.4.0-v7"; }

TKOM_Result __cdecl TKOM_GetCpuTopology(TKOM_CpuTopology* topology) {
    if (!topology || topology->struct_size < sizeof(TKOM_CpuTopology)) return TKOM_ERROR_INVALID_ARGUMENT;
    uint32_t logical = 1, physical = 1;
    ReadTopology(logical, physical);
    topology->logical_processors = logical;
    topology->physical_cores = physical;
    topology->recommended_workers = ChooseWorkerCount(logical);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_LogMessage(TKOM_Scheduler* scheduler, int level, const char* message) {
    if (!scheduler || !message) return TKOM_ERROR_INVALID_ARGUMENT;
    Log(scheduler, level, message);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_CreateScheduler(const TKOM_SchedulerConfig* config, TKOM_Scheduler** result) {
    return TKOM_CreateSchedulerForFamily(config, TKOM_WORKER_SHARED, result);
}

TKOM_Result __cdecl TKOM_CreateSchedulerForFamily(const TKOM_SchedulerConfig* config,
    uint32_t worker_family, TKOM_Scheduler** result) {
    if (!result) return TKOM_ERROR_INVALID_ARGUMENT;
    *result = nullptr;
    if (worker_family >= std::size(kWorkerFamilies)) return TKOM_ERROR_INVALID_ARGUMENT;
    if (config && config->struct_size < sizeof(TKOM_SchedulerConfig)) return TKOM_ERROR_INVALID_ARGUMENT;
    const uint32_t flags = config ? config->flags : 0;
    constexpr uint32_t serial_flags = TKOM_SCHEDULER_SEQUENTIAL | TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    if (flags & ~(serial_flags | TKOM_SCHEDULER_WORKER_ONLY_BATCHES)) return TKOM_ERROR_INVALID_ARGUMENT;
    if ((flags & TKOM_SCHEDULER_WORKER_ONLY_BATCHES) && (flags & serial_flags))
        return TKOM_ERROR_INVALID_ARGUMENT;
    auto* s = new (std::nothrow) TKOM_Scheduler();
    if (!s) return TKOM_ERROR_OUT_OF_MEMORY;
    if (config) { s->log_function = config->log_function; s->log_context = config->log_context; }
    s->sequential = (flags & TKOM_SCHEDULER_SEQUENTIAL) != 0;
    s->worker_only_batches = (flags & TKOM_SCHEDULER_WORKER_ONLY_BATCHES) != 0;
    s->worker_family = kWorkerFamilies[worker_family];
    uint32_t requested = config ? config->worker_count : 0;
    if (!s->sequential) {
        if (!requested) {
            uint32_t logical = 1, physical = 1;
            ReadTopology(logical, physical);
            requested = ChooseWorkerCount(logical);
        }
        if (!requested || requested > kMaxWorkers) { delete s; return TKOM_ERROR_INVALID_ARGUMENT; }
        s->worker_log = OpenWorkerLog();
        try {
            s->queues.reserve(kMaxWorkers);
            for (uint32_t i = 0; i < kMaxWorkers; ++i) s->queues.emplace_back(new WorkerQueue());
            s->workers.reserve(kMaxWorkers);
            for (uint32_t i = 0; i < requested; ++i) {
                s->workers.emplace_back(WorkerMain, s, i);
                s->worker_count.store(i + 1, std::memory_order_release);
            }
        } catch (...) {
            s->stopping.store(true, std::memory_order_release);
            { std::lock_guard<std::mutex> wake_lock(s->work_mutex); }
            s->work_cv.notify_all();
            for (auto& worker : s->workers) if (worker.joinable()) worker.join();
            s->workers.clear(); s->queues.clear(); s->stopping.store(false, std::memory_order_release);
            s->worker_count.store(0, std::memory_order_release);
            if (!(flags & TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK)) { delete s; return TKOM_ERROR_OUT_OF_MEMORY; }
            s->sequential = true;
            Log(s, 1, "Worker creation failed; using sequential fallback.");
        }
    }
    *result = s;
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_SubmitReusableTask(TKOM_Scheduler* s, const TKOM_TaskDesc* task,
    TKOM_TaskGraph** slot) {
    if (!s || !task || !slot || !task->function || task->priority >= kPriorityCount)
        return TKOM_ERROR_INVALID_ARGUMENT;
    std::unique_ptr<TKOM_TaskGraph> allocated;
    auto* graph = *slot;
    if (!graph) {
        allocated.reset(new (std::nothrow) TKOM_TaskGraph());
        if (!allocated) return TKOM_ERROR_OUT_OF_MEMORY;
        graph = allocated.get();
    }

    auto& node = graph->single_task;
    {
        std::lock_guard<std::mutex> submit_lock(s->submission_mutex);
        if (!s->accepting) return TKOM_ERROR_BUSY;
        {
            std::lock_guard<std::mutex> done_lock(graph->impl.done_mutex);
            if (!graph->impl.nodes.empty()) return TKOM_ERROR_INVALID_ARGUMENT;
            if (graph->impl.task_count && !graph->impl.done) return TKOM_ERROR_BUSY;
            graph->impl.task_count = 1;
            graph->impl.done = false;
            graph->impl.completed.store(0, std::memory_order_relaxed);
            graph->impl.failed.store(0, std::memory_order_relaxed);
            node.graph = &graph->impl;
            node.function = task->function;
            node.context = task->context;
            node.priority = task->priority;
        }
        s->outstanding.fetch_add(1, std::memory_order_relaxed);
        Enqueue(s, &node, -1);
    }
    if (allocated) *slot = allocated.release();
    if (s->sequential) DrainSequential(s);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_SubmitGraph(TKOM_Scheduler* s, const TKOM_TaskDesc* tasks, uint32_t task_count,
    const TKOM_TaskDependency* dependencies, uint32_t dependency_count, TKOM_TaskGraph** result) {
    if (!s || !result || (task_count && !tasks) || (dependency_count && !dependencies) ||
        task_count > kMaxTasks || dependency_count > kMaxEdges) return TKOM_ERROR_INVALID_ARGUMENT;
    *result = nullptr;
    if (task_count == 1) {
        if (dependency_count) return TKOM_ERROR_INVALID_ARGUMENT;
        return TKOM_SubmitReusableTask(s, tasks, result);
    }

    auto* graph = new (std::nothrow) TKOM_TaskGraph();
    if (!graph) return TKOM_ERROR_OUT_OF_MEMORY;
    GraphImpl& g = graph->impl;
    g.task_count = task_count;
    std::vector<uint32_t> indegree;
    try {
        g.nodes.reserve(task_count);
        for (uint32_t i = 0; i < task_count; ++i) {
            if (!tasks[i].function || tasks[i].priority >= kPriorityCount) { delete graph; return TKOM_ERROR_INVALID_ARGUMENT; }
            auto node = std::unique_ptr<Node>(new Node());
            node->graph = &g; node->index = i; node->function = tasks[i].function; node->context = tasks[i].context; node->priority = tasks[i].priority;
            g.nodes.push_back(std::move(node));
        }
        indegree.resize(task_count, 0);
        std::vector<std::pair<uint32_t,uint32_t>> edges;
        edges.reserve(dependency_count);
        for (uint32_t i = 0; i < dependency_count; ++i) {
            const uint32_t from = dependencies[i].prerequisite, to = dependencies[i].dependent;
            if (from >= task_count || to >= task_count || from == to) { delete graph; return TKOM_ERROR_INVALID_ARGUMENT; }
            edges.emplace_back(from, to);
        }
        std::sort(edges.begin(), edges.end());
        if (std::adjacent_find(edges.begin(), edges.end()) != edges.end()) { delete graph; return TKOM_ERROR_INVALID_ARGUMENT; }
        for (auto edge : edges) { g.nodes[edge.first]->dependents.push_back(g.nodes[edge.second].get()); ++indegree[edge.second]; }
        std::vector<uint32_t> remaining_indegree = indegree;
        std::deque<uint32_t> ready;
        for (uint32_t i = 0; i < task_count; ++i) if (!remaining_indegree[i]) ready.push_back(i);
        uint32_t visited = 0;
        while (!ready.empty()) {
            uint32_t current = ready.front(); ready.pop_front(); ++visited;
            for (Node* child : g.nodes[current]->dependents) {
                if (--remaining_indegree[child->index] == 0) ready.push_back(child->index);
            }
        }
        if (visited != task_count) { delete graph; return TKOM_ERROR_INVALID_ARGUMENT; }
        for (uint32_t i = 0; i < task_count; ++i) g.nodes[i]->prerequisites.store(indegree[i], std::memory_order_relaxed);
    } catch (const std::bad_alloc&) { delete graph; return TKOM_ERROR_OUT_OF_MEMORY; }
      catch (...) { delete graph; return TKOM_ERROR_INTERNAL; }

    {
        std::lock_guard<std::mutex> lock(s->submission_mutex);
        if (!s->accepting) { delete graph; return TKOM_ERROR_BUSY; }
        if (task_count) s->outstanding.fetch_add(task_count, std::memory_order_relaxed);
        uint32_t roots = 0;
        {
            std::lock_guard<std::mutex> queue_lock(s->external_mutex);
            auto& queue = s->sequential ? s->sequential_tasks : s->external_tasks;
            for (uint32_t i = 0; i < task_count; ++i) {
                if (indegree[i]) continue;
                auto* node = g.nodes[i].get();
                queue.PushBack(node, node->priority);
                ++roots;
            }
            s->queued.fetch_add(roots, std::memory_order_relaxed);
        }
        if (roots && !s->sequential) {
            { std::lock_guard<std::mutex> wake_lock(s->work_mutex); }
            const auto workers = s->worker_count.load(std::memory_order_relaxed);
            if (roots >= workers) s->work_cv.notify_all();
            else for (uint32_t i = 0; i < roots; ++i) s->work_cv.notify_one();
        }
    }
    *result = graph;
    if (s->sequential) DrainSequential(s);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_WaitGraph(TKOM_TaskGraph* graph, uint32_t timeout_ms) {
    if (!graph) return TKOM_ERROR_INVALID_ARGUMENT;
    auto done = [&] { return graph->impl.done || graph->impl.task_count == 0; };
    std::unique_lock<std::mutex> lock(graph->impl.done_mutex);
    if (timeout_ms == kInfinite) graph->impl.done_cv.wait(lock, done);
    else if (!graph->impl.done_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), done)) return TKOM_ERROR_TIMEOUT;
    return graph->impl.failed.load(std::memory_order_relaxed) ? TKOM_ERROR_INTERNAL : TKOM_OK;
}

TKOM_Result __cdecl TKOM_GetGraphStats(const TKOM_TaskGraph* graph, TKOM_TaskGraphStats* stats) {
    if (!graph || !stats || stats->struct_size < sizeof(TKOM_TaskGraphStats)) return TKOM_ERROR_INVALID_ARGUMENT;
    stats->task_count = graph->impl.task_count;
    stats->completed_count = graph->impl.completed.load(std::memory_order_acquire);
    stats->failed_count = graph->impl.failed.load(std::memory_order_relaxed);
    std::fill(std::begin(stats->reserved), std::end(stats->reserved), 0);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_DestroyGraph(TKOM_TaskGraph* graph) {
    if (!graph) return TKOM_ERROR_INVALID_ARGUMENT;
    {
        std::lock_guard<std::mutex> lock(graph->impl.done_mutex);
        if (!graph->impl.done && graph->impl.task_count != 0) return TKOM_ERROR_BUSY;
    }
    delete graph;
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_WaitIdle(TKOM_Scheduler* s, uint32_t timeout_ms) {
    if (!s) return TKOM_ERROR_INVALID_ARGUMENT;
    std::unique_lock<std::mutex> lock(s->idle_mutex);
    auto idle = [&] { return s->outstanding.load(std::memory_order_acquire) == 0; };
    if (timeout_ms == kInfinite) s->idle_cv.wait(lock, idle);
    else if (!s->idle_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), idle)) return TKOM_ERROR_TIMEOUT;
    return TKOM_OK;
}

uint32_t __cdecl TKOM_GetWorkerCount(const TKOM_Scheduler* s) { return s ? s->worker_count.load(std::memory_order_acquire) : 0; }

TKOM_Result __cdecl TKOM_SetWorkerCount(TKOM_Scheduler* s, uint32_t requested) {
    if (!s || !requested || requested > kMaxWorkers) return TKOM_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(s->submission_mutex);
    if (!s->accepting) return TKOM_ERROR_BUSY;
    if (s->sequential) return TKOM_ERROR_NOT_SUPPORTED;
    const uint32_t current = s->worker_count.load(std::memory_order_acquire);
    if (requested < current) return TKOM_ERROR_NOT_SUPPORTED;
    try {
        for (uint32_t i = current; i < requested; ++i) {
            s->workers.emplace_back(WorkerMain, s, i);
            s->worker_count.store(i + 1, std::memory_order_release);
        }
    } catch (...) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    }
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_DestroyScheduler(TKOM_Scheduler* s) {
    if (!s) return TKOM_ERROR_INVALID_ARGUMENT;
    {
        std::lock_guard<std::mutex> lock(s->submission_mutex);
        s->accepting = false;
    }
    TKOM_WaitIdle(s, kInfinite);
    s->stopping.store(true, std::memory_order_release);
    { std::lock_guard<std::mutex> wake_lock(s->work_mutex); }
    s->work_cv.notify_all();
    for (auto& worker : s->workers) if (worker.joinable()) worker.join();
    delete s;
    return TKOM_OK;
}

void* __cdecl TKOM_Allocate(size_t size, size_t alignment) {
    if (!size || !IsPowerOfTwo(alignment) || alignment < sizeof(void*)) return nullptr;
    return _aligned_malloc(size, alignment);
}

void __cdecl TKOM_Free(void* memory) { if (memory) _aligned_free(memory); }

TKOM_Result __cdecl TKOM_OpenGameProfile(const wchar_t* directory, uint32_t requested_variant, TKOM_GameProfile** result) {
    if (!directory || !*directory || !result) return TKOM_ERROR_INVALID_ARGUMENT;
    if (requested_variant > TKOM_GAME_DEVELOPMENT_1) return TKOM_ERROR_INVALID_ARGUMENT;
    *result = nullptr;
    auto* profile = new (std::nothrow) TKOM_GameProfile();
    if (!profile) return TKOM_ERROR_OUT_OF_MEMORY;
    profile->directory = directory;
    std::string prod_exe, dev_exe, prod_engine, dev_engine;
    if (!HashFileSha256(Combine(profile->directory, L"TKOM.exe"), prod_exe) ||
        !HashFileSha256(Combine(profile->directory, L"TKOM_dev.exe"), dev_exe) ||
        !HashFileSha256(Combine(profile->directory, L"Enforce3_ltcg.dll"), prod_engine) ||
        !HashFileSha256(Combine(profile->directory, L"Enforce3.dll"), dev_engine)) {
        delete profile;
        return TKOM_ERROR_INCOMPATIBLE_HOST;
    }
    if (requested_variant == TKOM_GAME_UNKNOWN) {
        std::vector<wchar_t> active_path(512);
        DWORD length = GetModuleFileNameW(nullptr, active_path.data(), static_cast<DWORD>(active_path.size()));
        std::string active_hash;
        if (length && length < active_path.size() - 1 && HashFileSha256(std::wstring(active_path.data(), length), active_hash) && active_hash == dev_exe)
            requested_variant = TKOM_GAME_DEVELOPMENT_1;
        else requested_variant = TKOM_GAME_PRODUCTION_1;
    }
    if (requested_variant == TKOM_GAME_PRODUCTION_1 &&
        prod_exe == "893FAF34FF6EB988ABCE65A68DD956FF07F3D4438F07BCBC4212716750073355" &&
        prod_engine == "7FE235873EBEDFE1C7EEA0FB82DED30AEE127F6E05C010B57899C10DB010731C") {
        profile->variant = TKOM_GAME_PRODUCTION_1; profile->executable_hash = prod_exe; profile->engine_hash = prod_engine;
    } else if (requested_variant == TKOM_GAME_DEVELOPMENT_1 &&
        dev_exe == "C89D7A8659E21A89549DC9D408794835A4972586FC84596D85458289CA9702AE" &&
        dev_engine == "803CC812061EEBC9FEBF6A0C9A12A3333E1B4FE102CC472D99C8683537247A9F") {
        profile->variant = TKOM_GAME_DEVELOPMENT_1; profile->executable_hash = dev_exe; profile->engine_hash = dev_engine;
    } else { delete profile; return TKOM_ERROR_INCOMPATIBLE_HOST; }
    *result = profile;
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_GetGameProfileInfo(const TKOM_GameProfile* profile, TKOM_GameProfileInfo* info) {
    if (!profile || !info || info->struct_size < sizeof(TKOM_GameProfileInfo)) return TKOM_ERROR_INVALID_ARGUMENT;
    info->variant = profile->variant;
    std::fill(std::begin(info->executable_sha256), std::end(info->executable_sha256), char{0});
    std::fill(std::begin(info->engine_sha256), std::end(info->engine_sha256), char{0});
    std::copy(profile->executable_hash.begin(), profile->executable_hash.end(), info->executable_sha256);
    std::copy(profile->engine_hash.begin(), profile->engine_hash.end(), info->engine_sha256);
    return TKOM_OK;
}

TKOM_Result __cdecl TKOM_ResolveValidatedExport(const TKOM_GameProfile* profile, const char* symbol, void** address) {
    if (!profile || !symbol || !*symbol || !address) return TKOM_ERROR_INVALID_ARGUMENT;
    *address = nullptr;
    const wchar_t* module_name = profile->variant == TKOM_GAME_PRODUCTION_1 ? L"Enforce3_ltcg.dll" :
        profile->variant == TKOM_GAME_DEVELOPMENT_1 ? L"Enforce3.dll" : nullptr;
    if (!module_name) return TKOM_ERROR_INCOMPATIBLE_HOST;
    std::vector<wchar_t> path(512);
    DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size() - 1) return TKOM_ERROR_INCOMPATIBLE_HOST;
    std::string current_executable_hash;
    if (!HashFileSha256(std::wstring(path.data(), length), current_executable_hash) || current_executable_hash != profile->executable_hash)
        return TKOM_ERROR_INCOMPATIBLE_HOST;
    HMODULE module = GetModuleHandleW(module_name);
    if (!module) return TKOM_ERROR_NOT_SUPPORTED;
    path.resize(512);
    for (;;) {
        length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (!length) return TKOM_ERROR_INCOMPATIBLE_HOST;
        if (length < path.size() - 1) break;
        if (path.size() >= 32768) return TKOM_ERROR_INCOMPATIBLE_HOST;
        path.resize(std::min<size_t>(path.size() * 2, 32768));
    }
    std::string loaded_engine_hash;
    if (!HashFileSha256(std::wstring(path.data(), length), loaded_engine_hash) || loaded_engine_hash != profile->engine_hash)
        return TKOM_ERROR_INCOMPATIBLE_HOST;
    FARPROC proc = GetProcAddress(module, symbol);
    if (!proc) return TKOM_ERROR_NOT_SUPPORTED;
    *address = reinterpret_cast<void*>(proc);
    return TKOM_OK;
}

void __cdecl TKOM_CloseGameProfile(TKOM_GameProfile* profile) { delete profile; }

} // extern "C"
