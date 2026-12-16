#include "WorkerProtocol.h"
#include <string>

using namespace tkom_worker;

static bool ArgValue(int argc, wchar_t** argv, const wchar_t* key, std::wstring& value) {
    for (int i = 1; i + 1 < argc; ++i) if (_wcsicmp(argv[i], key) == 0) { value = argv[i + 1]; return true; }
    return false;
}
static void SetFailed(SharedMapping* mapping, uint32_t error, HANDLE response_event) {
    InterlockedExchange(&mapping->header.error_code, static_cast<LONG>(error));
    InterlockedExchange(&mapping->header.state, kMappingStateFailed);
    SetEvent(response_event);
}

int wmain(int argc, wchar_t** argv) {
    std::wstring mapping_name, request_name, response_name, space_name;
    if (!ArgValue(argc, argv, L"--mapping", mapping_name) ||
        !ArgValue(argc, argv, L"--request-event", request_name) ||
        !ArgValue(argc, argv, L"--response-event", response_name) ||
        !ArgValue(argc, argv, L"--space-event", space_name)) return 2;
    HANDLE mapping_handle = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapping_name.c_str());
    HANDLE request_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, request_name.c_str());
    HANDLE response_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, response_name.c_str());
    HANDLE space_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, space_name.c_str());
    if (!mapping_handle || !request_event || !response_event || !space_event) {
        if (mapping_handle) CloseHandle(mapping_handle);
        if (request_event) CloseHandle(request_event);
        if (response_event) CloseHandle(response_event);
        if (space_event) CloseHandle(space_event);
        return 3;
    }
    auto* mapping = static_cast<SharedMapping*>(MapViewOfFile(mapping_handle, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedMapping)));
    if (!mapping) { CloseHandle(space_event); CloseHandle(response_event); CloseHandle(request_event); CloseHandle(mapping_handle); return 4; }
    if (!ValidHeader(*mapping) || ReadIndex(&mapping->header.state) != kMappingStateStarting) {
        SetFailed(mapping, 1, response_event);
        UnmapViewOfFile(mapping); CloseHandle(space_event); CloseHandle(response_event); CloseHandle(request_event); CloseHandle(mapping_handle);
        return 5;
    }
    InterlockedExchange(&mapping->header.state, kMappingStateReady);
    SetEvent(response_event);
    bool running = true;
    while (running) {
        DWORD wait = WaitForSingleObject(request_event, 5000);
        if (wait == WAIT_FAILED) { SetFailed(mapping, 2, response_event); break; }
        if (wait == WAIT_TIMEOUT) continue;
        Slot request{};
        while (Pop(mapping->requests, mapping->request_slots, request)) {
            Slot response{};
            response.request_id = request.request_id;
            response.operation = request.operation;
            if (request.payload_bytes > kPayloadBytes) response.status = StatusInvalidRequest;
            else if (!ValidChecksum(request)) response.status = StatusBadChecksum;
            else if (request.operation == OpPing) {
                static constexpr char version[] = "TKOMWorker64/1";
                response.payload_bytes = sizeof(version) - 1;
                std::memcpy(response.payload, version, response.payload_bytes);
                response.status = StatusOk;
            } else if (request.operation == OpAddI64Array) {
                if (request.payload_bytes < sizeof(uint32_t)) response.status = StatusInvalidRequest;
                else {
                    uint32_t count = 0; std::memcpy(&count, request.payload, sizeof(count));
                    const uint64_t expected = sizeof(count) + uint64_t(count) * 2 * sizeof(int64_t);
                    if (expected != request.payload_bytes || sizeof(count) + uint64_t(count) * sizeof(int64_t) > kPayloadBytes)
                        response.status = StatusInvalidRequest;
                    else {
                        std::memcpy(response.payload, &count, sizeof(count));
                        auto* input = reinterpret_cast<const int64_t*>(request.payload + sizeof(count));
                        auto* output = reinterpret_cast<int64_t*>(response.payload + sizeof(count));
                        response.status = StatusOk;
                        for (uint32_t i = 0; i < count; ++i) {
                            const int64_t a = input[i * 2], b = input[i * 2 + 1];
                            if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) {
                                response.status = StatusInvalidRequest; break;
                            }
                            output[i] = a + b;
                        }
                        if (response.status == StatusOk) response.payload_bytes = sizeof(count) + count * sizeof(int64_t);
                    }
                }
            } else if (request.operation == OpShutdown) {
                response.status = StatusOk;
                running = false;
                InterlockedExchange(&mapping->header.state, kMappingStateStopping);
            } else response.status = StatusUnsupported;

            while (!Push(mapping->responses, mapping->response_slots, response.request_id, response.operation,
                response.payload, response.payload_bytes, response.status)) {
                DWORD space = WaitForSingleObject(space_event, 5000);
                if (space == WAIT_FAILED) { SetFailed(mapping, 3, response_event); running = false; break; }
            }
            if (!running) break;
            SetEvent(response_event);
            if (!running) break;
        }
    }
    UnmapViewOfFile(mapping); CloseHandle(space_event); CloseHandle(response_event); CloseHandle(request_event); CloseHandle(mapping_handle);
    return 0;
}
