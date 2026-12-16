// Hash-validating injector for the read-only D3D9 capture DLL.
// Usage: TKOMGfxAttach.exe <PID> <explicit path to TKOMGfxCapture.dll> <start|report|stop|unload>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <wincrypt.h>

#include <array>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Profile { const wchar_t* exe; const char* exe_hash; const wchar_t* engine; const char* engine_hash; };
constexpr Profile kProfiles[] = {
    {L"TKOM.exe", "893FAF34FF6EB988ABCE65A68DD956FF07F3D4438F07BCBC4212716750073355",
     L"Enforce3_ltcg.dll", "7FE235873EBEDFE1C7EEA0FB82DED30AEE127F6E05C010B57899C10DB010731C"},
    {L"TKOM_dev.exe", "C89D7A8659E21A89549DC9D408794835A4972586FC84596D85458289CA9702AE",
     L"Enforce3.dll", "803CC812061EEBC9FEBF6A0C9A12A3333E1B4FE102CC472D99C8683537247A9F"},
};

std::wstring BaseName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}

bool HashFile(const std::wstring& path, std::string& out) {
    HCRYPTPROV prov = 0; HCRYPTHASH hash = 0; bool ok = false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) &&
        CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        std::vector<BYTE> buf(65536);
        DWORD n = 0; ok = true;
        while (ok && ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n)
            ok = CryptHashData(hash, buf.data(), n, 0) != 0;
        BYTE digest[32]; DWORD size = 32;
        if (ok && CryptGetHashParam(hash, HP_HASHVAL, digest, &size, 0)) {
            static const char hex[] = "0123456789ABCDEF";
            out.resize(64);
            for (int i = 0; i < 32; ++i) { out[i * 2] = hex[digest[i] >> 4]; out[i * 2 + 1] = hex[digest[i] & 15]; }
        } else ok = false;
    }
    if (hash) CryptDestroyHash(hash);
    if (prov) CryptReleaseContext(prov, 0);
    CloseHandle(file);
    return ok;
}

bool FindModule(DWORD pid, const std::wstring& name, MODULEENTRY32W& found) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W e{}; e.dwSize = sizeof(e);
    bool ok = false;
    for (BOOL r = Module32FirstW(snap, &e); r; r = Module32NextW(snap, &e))
        if (_wcsicmp(e.szModule, name.c_str()) == 0) { found = e; ok = true; break; }
    CloseHandle(snap);
    return ok;
}

bool Validate(HANDLE process, DWORD pid) {
    std::vector<wchar_t> buf(32768);
    DWORD size = static_cast<DWORD>(buf.size());
    if (!QueryFullProcessImageNameW(process, 0, buf.data(), &size)) return false;
    const std::wstring path(buf.data(), size);
    std::string hash;
    if (!HashFile(path, hash)) return false;
    for (const Profile& p : kProfiles) {
        if (_wcsicmp(BaseName(path).c_str(), p.exe) != 0 || hash != p.exe_hash) continue;
        MODULEENTRY32W engine{};
        std::string eh;
        return FindModule(pid, p.engine, engine) && HashFile(engine.szExePath, eh) && eh == p.engine_hash;
    }
    return false;
}

bool RunRemote(HANDLE process, LPTHREAD_START_ROUTINE fn, void* arg, DWORD& code) {
    HANDLE t = CreateRemoteThread(process, nullptr, 0, fn, arg, 0, nullptr);
    if (!t) return false;
    const bool ok = WaitForSingleObject(t, 20000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code);
    CloseHandle(t);
    return ok;
}

// kernel32 is mapped at the same address in every process of the same bitness
// within a boot session, so the local address is valid in the x86 game process.
LPTHREAD_START_ROUTINE RemoteAddress(DWORD pid, HMODULE local_module, FARPROC fn) {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(local_module, path, MAX_PATH)) return nullptr;
    MODULEENTRY32W remote{};
    if (!FindModule(pid, BaseName(path), remote)) return nullptr;
    return reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(remote.modBaseAddr) +
        (reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(local_module)));
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 4) {
        std::wcerr << L"usage: TKOMGfxAttach.exe <PID> <explicit path to TKOMGfxCapture.dll> <start|report|stop|unload>\n";
        return 2;
    }
    const DWORD pid = static_cast<DWORD>(_wtoi(argv[1]));
    const std::wstring dll = argv[2];
    const std::wstring command = argv[3];
    if (dll.size() < 3 || dll[1] != L':') { std::wcerr << L"explicit absolute DLL path required\n"; return 2; }
    BOOL wow = FALSE;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
        PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!process) { std::wcerr << L"OpenProcess failed " << GetLastError() << L"\n"; return 3; }
    if (!IsWow64Process(process, &wow) || !wow) { std::wcerr << L"target is not a 32-bit process\n"; return 3; }
    if (!Validate(process, pid)) { std::wcerr << L"exact-match hash validation failed; refusing\n"; return 4; }

    HMODULE local = LoadLibraryW(dll.c_str());
    if (!local) { std::wcerr << L"local load failed " << GetLastError() << L"\n"; return 5; }
    const std::wstring name = BaseName(dll);
    DWORD code = 0xFFFFFFFF;
    int rc = 0;

    MODULEENTRY32W remote_module{};
    bool remote_loaded = FindModule(pid, name, remote_module);
    if (command == L"start" && !remote_loaded) {
        LPTHREAD_START_ROUTINE load = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
        void* mem = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        DWORD loaded = 0;
        if (!mem || !WriteProcessMemory(process, mem, dll.c_str(), bytes, nullptr) ||
            !RunRemote(process, load, mem, loaded) || !loaded) { std::wcerr << L"remote load failed\n"; return 6; }
        VirtualFreeEx(process, mem, 0, MEM_RELEASE);
        remote_loaded = FindModule(pid, name, remote_module);
    }
    if (!remote_loaded) { std::wcerr << L"capture DLL is not loaded in target\n"; return 7; }

    if (command == L"start" || command == L"report" || command == L"stop") {
        const char* symbol = command == L"start" ? "TKOMGfx_Start" : command == L"report" ? "TKOMGfx_Report" : "TKOMGfx_Stop";
        LPTHREAD_START_ROUTINE fn = RemoteAddress(pid, local, GetProcAddress(local, symbol));
        if (!fn || !RunRemote(process, fn, nullptr, code)) { std::wcerr << L"remote call failed\n"; return 8; }
        std::wcout << command << L" -> result " << code << L"\n";
        rc = (command == L"start" && code != 0) ? 9 : 0;
    } else if (command == L"unload") {
        LPTHREAD_START_ROUTINE stop = RemoteAddress(pid, local, GetProcAddress(local, "TKOMGfx_Stop"));
        if (!stop || !RunRemote(process, stop, nullptr, code) || code != 0) { std::wcerr << L"stop failed; not unloading\n"; return 8; }
        LPTHREAD_START_ROUTINE freefn = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "FreeLibrary"));
        DWORD freed = 0;
        RunRemote(process, freefn, remote_module.modBaseAddr, freed);
        std::wcout << L"unload -> " << freed << L"\n";
    } else {
        std::wcerr << L"unknown command\n";
        rc = 2;
    }
    CloseHandle(process);
    return rc;
}
