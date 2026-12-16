#include "WorkerProtocol.h"
#include <objbase.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace tkom_worker;

struct Session {
    HANDLE mapping_handle = nullptr;
    HANDLE request_event = nullptr;
    HANDLE response_event = nullptr;
    HANDLE space_event = nullptr;
    SharedMapping* mapping = nullptr;
    PROCESS_INFORMATION process{};
    std::wstring prefix;

    ~Session() {
        if (process.hProcess) {
            if (WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT) {
                TerminateProcess(process.hProcess, 99);
                WaitForSingleObject(process.hProcess, 5000);
            }
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
        }
        if (mapping) UnmapViewOfFile(mapping);
        if (response_event) CloseHandle(response_event);
        if (space_event) CloseHandle(space_event);
        if (request_event) CloseHandle(request_event);
        if (mapping_handle) CloseHandle(mapping_handle);
    }

    bool Start(const std::wstring& worker_path) {
        GUID guid{};
        if (FAILED(CoCreateGuid(&guid))) return false;
        wchar_t guid_text[40]{};
        if (!StringFromGUID2(guid, guid_text, 40)) return false;
        prefix = L"Local\\TKOMWorker64-" + std::wstring(guid_text + 1, 36);
        const std::wstring map_name = prefix + L"-map";
        const std::wstring req_name = prefix + L"-req";
        const std::wstring resp_name = prefix + L"-resp";
        const std::wstring space_name = prefix + L"-space";

        mapping_handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
            static_cast<DWORD>(sizeof(SharedMapping)), map_name.c_str());
        if (!mapping_handle || GetLastError() == ERROR_ALREADY_EXISTS) return false;
        mapping = static_cast<SharedMapping*>(MapViewOfFile(mapping_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedMapping)));
        request_event = CreateEventW(nullptr, FALSE, FALSE, req_name.c_str());
        response_event = CreateEventW(nullptr, FALSE, FALSE, resp_name.c_str());
        space_event = CreateEventW(nullptr, FALSE, FALSE, space_name.c_str());
        if (!mapping || !request_event || !response_event || !space_event) return false;
        Initialize(*mapping);

        std::wstring command = L"\"" + worker_path + L"\" --mapping \"" + map_name +
            L"\" --request-event \"" + req_name + L"\" --response-event \"" + resp_name +
            L"\" --space-event \"" + space_name + L"\"";
        std::vector<wchar_t> mutable_command(command.begin(), command.end());
        mutable_command.push_back(L'\0');
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        if (!CreateProcessW(worker_path.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return false;
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (GetTickCount64() < deadline) {
            if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT) return false;
            DWORD wait = WaitForSingleObject(response_event, 100);
            if (wait == WAIT_OBJECT_0) return ReadIndex(&mapping->header.state) == kMappingStateReady;
            if (wait == WAIT_FAILED) return false;
        }
        return false;
    }

    bool Send(uint32_t id, uint32_t op, const void* payload, uint32_t bytes, bool corrupt = false) {
        const ULONGLONG deadline = GetTickCount64() + 2000;
        while (GetTickCount64() < deadline) {
            if (Push(mapping->requests, mapping->request_slots, id, op, payload, bytes, StatusOk, corrupt))
                return SetEvent(request_event) != FALSE;
            if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT) return false;
            Sleep(1);
        }
        return false;
    }

    bool Receive(Slot& response, DWORD timeout_ms = 3000) {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        for (;;) {
            if (Pop(mapping->responses, mapping->response_slots, response)) { SetEvent(space_event); return true; }
            if (ReadIndex(&mapping->header.state) == kMappingStateFailed) return false;
            if (WaitForSingleObject(process.hProcess, 0) != WAIT_TIMEOUT) return false;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return false;
            DWORD wait = WaitForSingleObject(response_event, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 100)));
            if (wait == WAIT_FAILED) return false;
        }
    }
};

static int Fail(const char* message) { std::fprintf(stderr, "FAIL: %s\n", message); return 1; }

int wmain() {
    wchar_t self[32768]{};
    DWORD n = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    if (!n || n >= std::size(self) - 1) return Fail("find host executable path");
    std::wstring directory(self, n);
    size_t slash = directory.find_last_of(L"\\/");
    directory.resize(slash == std::wstring::npos ? 0 : slash + 1);
    std::wstring worker_path = directory + L"..\\x64\\TKOMWorker64.exe";
    DWORD full = GetFullPathNameW(worker_path.c_str(), static_cast<DWORD>(std::size(self)), self, nullptr);
    if (!full || full >= std::size(self)) return Fail("resolve worker executable path");
    worker_path.assign(self, full);

    Session session;
    if (!session.Start(worker_path)) return Fail("start worker64 or open shared session");
    std::puts("worker64 ready over named shared memory");

    if (!session.Send(1, OpPing, nullptr, 0) || !session.Send(2, 0x7fffffffu, nullptr, 0))
        return Fail("submit asynchronous requests");
    int64_t pairs[200]{};
    uint32_t count = 100;
    for (uint32_t i = 0; i < count; ++i) { pairs[i * 2] = i; pairs[i * 2 + 1] = int64_t(i) * 3; }
    std::vector<uint8_t> add_payload(sizeof(count) + sizeof(pairs));
    std::memcpy(add_payload.data(), &count, sizeof(count));
    std::memcpy(add_payload.data() + sizeof(count), pairs, sizeof(pairs));
    if (!session.Send(3, OpAddI64Array, add_payload.data(), static_cast<uint32_t>(add_payload.size())))
        return Fail("submit shared-memory data request");
    if (!session.Send(4, OpPing, nullptr, 0, true)) return Fail("submit corrupt-checksum request");

    Slot response{};
    if (!session.Receive(response) || response.request_id != 1 || response.status != StatusOk ||
        !ValidChecksum(response) || std::string(reinterpret_cast<char*>(response.payload), response.payload_bytes) != "TKOMWorker64/1")
        return Fail("ping serialization/response");
    if (!session.Receive(response) || response.request_id != 2 || response.status != StatusUnsupported)
        return Fail("unsupported-operation response");
    if (!session.Receive(response) || response.request_id != 3 || response.status != StatusOk ||
        !ValidChecksum(response) || response.payload_bytes != sizeof(count) + count * sizeof(int64_t))
        return Fail("numeric request response");
    uint32_t response_count = 0;
    std::memcpy(&response_count, response.payload, sizeof(response_count));
    if (response_count != count) return Fail("numeric response count");
    const auto* sums = reinterpret_cast<const int64_t*>(response.payload + sizeof(response_count));
    for (uint32_t i = 0; i < count; ++i) if (sums[i] != int64_t(i) * 4) return Fail("numeric result verification");
    if (!session.Receive(response) || response.request_id != 4 || response.status != StatusBadChecksum)
        return Fail("bad checksum rejected without killing worker");

    uint32_t invalid_count = UINT32_MAX;
    if (!session.Send(5, OpAddI64Array, &invalid_count, sizeof(invalid_count)) ||
        !session.Receive(response) || response.request_id != 5 || response.status != StatusInvalidRequest)
        return Fail("malformed numeric request rejected");

    uint32_t overflow_count = 1;
    int64_t overflow_pair[2] = {(std::numeric_limits<int64_t>::max)(), 1};
    std::vector<uint8_t> overflow_payload(sizeof(overflow_count) + sizeof(overflow_pair));
    std::memcpy(overflow_payload.data(), &overflow_count, sizeof(overflow_count));
    std::memcpy(overflow_payload.data() + sizeof(overflow_count), overflow_pair, sizeof(overflow_pair));
    if (!session.Send(6, OpAddI64Array, overflow_payload.data(), static_cast<uint32_t>(overflow_payload.size())) ||
        !session.Receive(response) || response.request_id != 6 || response.status != StatusInvalidRequest)
        return Fail("integer overflow rejected");
    if (!session.Send(7, OpPing, nullptr, 0) || !session.Receive(response) ||
        response.request_id != 7 || response.status != StatusOk)
        return Fail("worker remains available after invalid numeric requests");

    for (uint32_t i = 0; i < 32; ++i)
        if (!session.Send(100 + i, OpPing, nullptr, 0)) return Fail("fill asynchronous rings");
    for (uint32_t i = 0; i < 32; ++i)
        if (!session.Receive(response, 10000) || response.request_id != 100 + i || response.status != StatusOk)
            return Fail("ring backpressure and recovery");

    if (!session.Send(8, OpShutdown, nullptr, 0) || !session.Receive(response) ||
        response.request_id != 8 || response.status != StatusOk) return Fail("graceful worker shutdown request");
    if (WaitForSingleObject(session.process.hProcess, 5000) != WAIT_OBJECT_0) return Fail("worker exit after shutdown");
    DWORD exit_code = 1;
    if (!GetExitCodeProcess(session.process.hProcess, &exit_code) || exit_code != 0) return Fail("worker clean exit code");
    std::puts("PASS: x86/x64 shared-memory rings, malformed/overflow rejection, async batch, protocol-error continuation, and backpressure");
    return 0;
}
