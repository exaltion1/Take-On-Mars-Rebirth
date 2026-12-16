#pragma once
#if defined(_M_IX86)
#include <windows.h>
#include <tlhelp32.h>
#include <array>
#include <cstdint>

namespace tkom::patch {
class SuspendedThreads {
public:
    ~SuspendedThreads() { Resume(); }

    bool SuspendAllExceptCurrent(uintptr_t target, uintptr_t target_end) {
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
                    if (item.th32OwnerProcessID != GetCurrentProcessId() ||
                        item.th32ThreadID == current_id || Contains(item.th32ThreadID))
                        continue;
                    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                        THREAD_QUERY_INFORMATION, FALSE, item.th32ThreadID);
                    if (!thread) {
                        if (GetLastError() != ERROR_INVALID_PARAMETER) ok = false;
                        if (!ok) break;
                        continue;
                    }
                    if (thread_count_ == threads_.size()) {
                        CloseHandle(thread);
                        return false;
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
            if (!ok || (pass == 3 && added)) return false;
            if (pass == 0 || added) continue;
            break;
        }

        for (size_t i = 0; i < thread_count_; ++i) {
            if (!threads_[i]) continue;
            if (SuspendThread(threads_[i]) == static_cast<DWORD>(-1)) return false;
            suspended_[i] = true;
        }
        for (size_t i = 0; i < thread_count_; ++i) {
            if (!threads_[i]) continue;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(threads_[i], &context)) return false;
            const uintptr_t ip = context.Eip;
            if (ip >= target && ip < target_end) return false;
        }
        return true;
    }

private:
    bool Contains(DWORD thread_id) const {
        for (size_t i = 0; i < thread_count_; ++i)
            if (thread_ids_[i] == thread_id) return true;
        return false;
    }

    void Resume() {
        while (thread_count_) {
            const size_t index = --thread_count_;
            if (!threads_[index]) continue;
            if (suspended_[index]) ResumeThread(threads_[index]);
            CloseHandle(threads_[index]);
        }
    }

    std::array<HANDLE, 4096> threads_{};
    std::array<DWORD, 4096> thread_ids_{};
    std::array<bool, 4096> suspended_{};
    size_t thread_count_ = 0;
};
} // namespace tkom::patch
#endif
