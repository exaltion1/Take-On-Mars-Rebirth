#define UNICODE
#define _UNICODE
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
#include <filesystem>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#pragma comment(lib, "Advapi32.lib")

namespace fs = std::filesystem;

static fs::path SelfPath() {
    std::wstring self(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (!length || length >= self.size()) return {};
    self.resize(length);
    return self;
}

static std::int64_t SeekBundle(std::ifstream& input) {
    const auto end = input.tellg();
    if (end < 16) return 0;
    input.seekg(-16, std::ios::end);
    std::int64_t size = 0;
    std::array<char, 8> marker{};
    if (!input.read(reinterpret_cast<char*>(&size), sizeof(size)) ||
        !input.read(marker.data(), marker.size()) ||
        (std::string(marker.data(), marker.size()) != "TKOMMOD3" &&
         std::string(marker.data(), marker.size()) != "TKOMMOD5" &&
         std::string(marker.data(), marker.size()) != "TKOMMOD7") ||
        size <= 0 || size > end - std::streamoff(16)) return 0;
    input.seekg(end - std::streamoff(16) - size);
    return input ? size : 0;
}

static int ExportBundledMods(const fs::path& destination) {
    std::ifstream input(SelfPath(), std::ios::binary | std::ios::ate);
    auto size = SeekBundle(input);
    if (!size) {
        std::wcerr << L"Archive des mods embarques introuvable.\n";
        return 3;
    }

    HANDLE output = CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        std::wcerr << L"Creation impossible (" << GetLastError() << L"): " << destination << L"\n";
        return 3;
    }
    std::array<char, 65536> buffer{};
    bool ok = true;
    while (size > 0) {
        const auto count = static_cast<DWORD>(size < static_cast<std::int64_t>(buffer.size()) ? size : buffer.size());
        DWORD written = 0;
        if (!input.read(buffer.data(), count) || !WriteFile(output, buffer.data(), count, &written, nullptr) ||
            written != count) { ok = false; break; }
        size -= count;
    }
    CloseHandle(output);
    if (!ok) {
        DeleteFileW(destination.c_str());
        return 3;
    }
    return 0;
}

static fs::path FindGame() {
    std::vector<fs::path> candidates;
    wchar_t steam[MAX_PATH]{};
    const DWORD override_size = GetEnvironmentVariableW(L"STEAM_INSTALL_PATH", steam, MAX_PATH);
    if (override_size && override_size < MAX_PATH)
        candidates.emplace_back(steam);
    constexpr wchar_t installed_game[] =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App 244030";
    for (const DWORD registry_view : {RRF_SUBKEY_WOW6464KEY, RRF_SUBKEY_WOW6432KEY}) {
        std::array<wchar_t, 32768> install_location{};
        DWORD bytes = static_cast<DWORD>(sizeof(install_location));
        if (RegGetValueW(HKEY_LOCAL_MACHINE, installed_game, L"InstallLocation",
                RRF_RT_REG_SZ | registry_view, nullptr, install_location.data(), &bytes) == ERROR_SUCCESS)
            candidates.emplace_back(install_location.data());
    }
    candidates.emplace_back(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Take On Mars");
    candidates.emplace_back(L"C:\\Program Files\\Steam\\steamapps\\common\\Take On Mars");
    for (const auto& p : candidates)
        if (fs::exists(p / L"TKOM.exe") && fs::exists(p / L"enforce3_ltcg.dll")) return p;
    return {};
}

static bool StartHidden(const fs::path& exe, const std::wstring& args, const fs::path& cwd,
    PROCESS_INFORMATION& pi, const fs::path& log = {}) {
    STARTUPINFOW si{sizeof(si)};
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    HANDLE output = INVALID_HANDLE_VALUE, input = INVALID_HANDLE_VALUE;
    if (!log.empty()) {
        output = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_NEW, 0, nullptr);
        input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            &inheritable, OPEN_EXISTING, 0, nullptr);
    }
    const bool redirect = output != INVALID_HANDLE_VALUE && input != INVALID_HANDLE_VALUE;
    if (redirect) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = input;
        si.hStdOutput = si.hStdError = output;
    }
    std::wstring cmd = L"\"" + exe.wstring() + L"\"" + (args.empty() ? L"" : L" " + args);
    std::vector<wchar_t> buffer(cmd.begin(), cmd.end()); buffer.push_back(0);
    const bool started = CreateProcessW(exe.c_str(), buffer.data(), nullptr, nullptr, redirect, CREATE_NO_WINDOW,
        nullptr, cwd.wstring().c_str(), &si, &pi) != FALSE;
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    return started;
}

static bool RunAndWait(const fs::path& exe, const std::wstring& args, const fs::path& cwd,
    const fs::path& log = {}) {
    PROCESS_INFORMATION process{};
    if (!StartHidden(exe, args, cwd, process, log)) return false;
    CloseHandle(process.hThread);
    DWORD code = 1;
    const bool success = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(process.hProcess, &code) && code == 0;
    CloseHandle(process.hProcess);
    return success;
}

static bool GameIsClosed() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool closed = Process32FirstW(snapshot, &entry) != FALSE;
    if (closed) do {
        if (_wcsicmp(entry.szExeFile, L"TKOM.exe") == 0 || _wcsicmp(entry.szExeFile, L"TKOM_dev.exe") == 0) {
            closed = false;
            break;
        }
    } while (Process32NextW(snapshot, &entry));
    CloseHandle(snapshot);
    return closed;
}

struct ModuleSnapshot {
    bool game_running = false;
    bool engine_loaded = false;
    bool core_loaded = false;
    bool hud_running = false;
    bool module_scan_available = true;
};

static ModuleSnapshot ReadModuleSnapshot() {
    ModuleSnapshot result{};
    HANDLE processes = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (processes == INVALID_HANDLE_VALUE) {
        result.module_scan_available = false;
        return result;
    }
    PROCESSENTRY32W process{};
    process.dwSize = sizeof(process);
    if (Process32FirstW(processes, &process)) {
        do {
            if (_wcsicmp(process.szExeFile, L"TKOM-Rebirth-HUD.exe") == 0)
                result.hud_running = true;
            if (_wcsicmp(process.szExeFile, L"TKOM.exe") != 0 &&
                _wcsicmp(process.szExeFile, L"TKOM_dev.exe") != 0)
                continue;
            result.game_running = true;
            HANDLE modules = CreateToolhelp32Snapshot(
                TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, process.th32ProcessID);
            if (modules == INVALID_HANDLE_VALUE) {
                result.module_scan_available = false;
                continue;
            }
            MODULEENTRY32W module{};
            module.dwSize = sizeof(module);
            if (Module32FirstW(modules, &module)) {
                do {
                    if (_wcsicmp(module.szModule, L"Enforce3_ltcg.dll") == 0 ||
                        _wcsicmp(module.szModule, L"Enforce3.dll") == 0)
                        result.engine_loaded = true;
                    if (_wcsicmp(module.szModule, L"TKOMCore.dll") == 0)
                        result.core_loaded = true;
                } while (Module32NextW(modules, &module));
            }
            CloseHandle(modules);
        } while (Process32NextW(processes, &process));
    }
    CloseHandle(processes);
    return result;
}

static fs::path ModuleLogPath(const wchar_t* name) {
    const fs::path log_dir = SelfPath().parent_path() / L"logs";
    std::error_code error;
    fs::create_directories(log_dir, error);
    if (error) return {};
    return log_dir / (std::wstring(name) + L"-" + std::to_wstring(GetCurrentProcessId()) +
        L"-" + std::to_wstring(GetTickCount64()) + L".log");
}

static void PrintLog(const fs::path& log) {
    if (log.empty()) return;
    std::ifstream input(log, std::ios::binary);
    if (!input) return;
    std::cerr << input.rdbuf();
}

struct BundleDirectory {
    fs::path path;
    BundleDirectory() = default;
    BundleDirectory(const BundleDirectory&) = delete;
    BundleDirectory& operator=(const BundleDirectory&) = delete;
    ~BundleDirectory() {
        if (!path.empty()) {
            std::error_code error;
            fs::remove_all(path, error);
        }
    }
};

static bool PrepareModProfile(const fs::path& game, BundleDirectory& bundle, bool restore) {
    if (!GameIsClosed()) {
        std::wcerr << L"Ferme Take On Mars avant de changer son profil.\n";
        return false;
    }
    wchar_t system[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    const fs::path candidate = fs::temp_directory_path() /
        (L"TKOM-Rebirth-V7-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(candidate)) return false;
    bundle.path = candidate;
    const auto archive = bundle.path / L"bundle.zip";
    if (ExportBundledMods(archive) != 0 ||
        !RunAndWait(fs::path(system) / L"tar.exe", L"-xf \"" + archive.wstring() + L"\"", bundle.path)) {
        std::wcerr << L"Extraction du contenu Rebirth impossible.\n";
        return false;
    }
    const auto installer = bundle.path / L"Install-V2Profile.ps1";
    const auto arguments = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
        installer.wstring() + L"\" -GameDirectory \"" + game.wstring() + L"\"" + (restore ? L" -Restore" : L"");
    const auto installer_log = bundle.path / L"profile-install.log";
    if (!RunAndWait(fs::path(system) / L"WindowsPowerShell\\v1.0\\powershell.exe", arguments, bundle.path, installer_log)) {
        std::wcerr << L"Configuration du profil Rebirth impossible.\n";
        std::ifstream diagnostic(installer_log, std::ios::binary);
        if (diagnostic) std::cerr << diagnostic.rdbuf();
        return false;
    }
    std::wcout << (restore ? L"Profil precedent restaure.\n" : L"Les deux mods Rebirth sont selectionnes dans le profil.\n");
    return true;
}

struct ReadyGameWindow {
    DWORD pid;
    HWND window = nullptr;
};

static BOOL CALLBACK FindGameWindow(HWND window, LPARAM state) {
    auto& found = *reinterpret_cast<ReadyGameWindow*>(state);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != found.pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
    wchar_t title[128]{};
    GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    if (_wcsicmp(title, L"Take On Mars") != 0) return TRUE;
    found.window = window;
    return FALSE;
}

static bool WaitForGameWindow(HANDLE process, DWORD pid) {
    const auto deadline = GetTickCount64() + 30000;
    unsigned responsive = 0;
    do {
        ReadyGameWindow ready{pid};
        EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&ready));
        if (ready.window && SendMessageTimeoutW(ready.window, WM_NULL, 0, 0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK, 200, nullptr)) {
            if (++responsive >= 4) return true;
        } else {
            responsive = 0;
        }
        if (WaitForSingleObject(process, 250) != WAIT_TIMEOUT) return false;
    } while (GetTickCount64() < deadline);
    return false;
}

static int Run(const fs::path& game, bool safe, bool hud, bool vm_batching, bool multicore, bool physics,
    bool render_pack, bool opaque_gather,
    const fs::path& bundle) {
    STARTUPINFOW si{sizeof(si)}; PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + (game / L"TKOM.exe").wstring() + L"\"";
    if (safe) cmd += L" -nosplash";
    std::vector<wchar_t> buffer(cmd.begin(), cmd.end()); buffer.push_back(0);
    std::wstring application = (game / L"TKOM.exe").wstring();
    if (!CreateProcessW(application.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        game.wstring().c_str(), &si, &pi)) {
        std::wcerr << L"TKOM-Rebirth: lancement impossible (" << GetLastError() << L")\n";
        return 3;
    }
    std::wcout << L"Take On Mars lancé (PID " << pi.dwProcessId << L")\n";
    // The distribution is self-contained.  Never search historical build
    // directories: the launcher and its sibling runtime/helper are one ABI
    // unit and are replaced together by the packaging step.
    const fs::path root = bundle.empty() ? SelfPath().parent_path() : bundle;
    const fs::path runtime = root / L"TKOMCore.dll";
    const fs::path attach = root / L"TKOMAttach.exe";
    if ((vm_batching || multicore || physics || render_pack || opaque_gather) && !safe) {
        std::wstring mode = L"rebirth";
        if (multicore) mode += L"-multicore";
        if (vm_batching && (multicore || physics)) mode += L"-vm";
        if (physics) mode += L"-physics";
        if (!vm_batching && !multicore && !physics) mode = L"load";
        const std::wstring args = std::to_wstring(pi.dwProcessId) + L" \"" + runtime.wstring() + L"\" " + mode;
        PROCESS_INFORMATION api{};
        const bool runtime_ready = fs::exists(runtime) && fs::exists(attach) &&
            WaitForGameWindow(pi.hProcess, pi.dwProcessId);
        bool activated = false;
        const fs::path runtime_log = ModuleLogPath(L"runtime");
        if (runtime_ready) {
            if (StartHidden(attach, args, root, api, runtime_log)) {
                CloseHandle(api.hThread);
                DWORD result = 1;
                const DWORD wait = WaitForSingleObject(api.hProcess, 45000);
                activated = wait == WAIT_OBJECT_0 && GetExitCodeProcess(api.hProcess, &result) && result == 0;
                CloseHandle(api.hProcess);
                PrintLog(runtime_log);
            }
        }
        if (activated) {
            if (multicore) std::wcout << L"[actif] Tri multicœur adaptatif.\n";
            if (vm_batching) std::wcout << L"[actif] Regroupement d’opcodes VM.\n";
            if (physics) {
                std::wcout << L"[actif] Maintenance Bullet et recherche des contraintes par îlot installées.\n";
            }
            if (render_pack) {
                PROCESS_INFORMATION pack{};
                const std::wstring pack_args = std::to_wstring(pi.dwProcessId) + L" \"" +
                    runtime.wstring() + L"\" \"render pack on\"";
                const fs::path pack_log = ModuleLogPath(L"render-pack");
                if (StartHidden(attach, pack_args, root, pack, pack_log)) {
                    CloseHandle(pack.hThread);
                    DWORD pack_result = 1;
                    const DWORD pack_wait = WaitForSingleObject(pack.hProcess, 45000);
                    const bool pack_active = pack_wait == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(pack.hProcess, &pack_result) && pack_result == 0;
                    PrintLog(pack_log);
                    if (pack_active)
                        std::wcout << L"[actif] Visibilité, boîtes statiques et préparation des instances installées.\n";
                    else
                        std::wcerr << L"[refus] Activation du rendu non confirmée. Consulter le journal render-pack.\n";
                    CloseHandle(pack.hProcess);
                } else {
                    std::wcerr << L"[échec] Impossible d'activer instance packing renderer.\n";
                }
            }
        } else {
            std::wcerr << L"[incompatible/non charge] Runtime absent, fenêtre non prête ou contrôle d’intégrité refusé.\n";
        }
        if (activated && opaque_gather) {
            PROCESS_INFORMATION gather{};
            const std::wstring gather_args = std::to_wstring(pi.dwProcessId) + L" \"" +
                runtime.wstring() + L"\" \"render gather on\"";
            const fs::path gather_log = ModuleLogPath(L"opaque-gather");
            if (StartHidden(attach, gather_args, root, gather,
                    gather_log)) {
                CloseHandle(gather.hThread);
                DWORD result = 1;
                const DWORD wait = WaitForSingleObject(gather.hProcess, 45000);
                const bool gather_active = wait == WAIT_OBJECT_0 &&
                    GetExitCodeProcess(gather.hProcess, &result) && result == 0;
                PrintLog(gather_log);
                if (gather_active)
                    std::wcout << L"[diagnostic] Opaque Gather : réordonnancement verrouillé, contrat d'ordre non vérifié.\n";
                else {
                    std::wcerr << L"[incompatible/non charge] Opaque Gather n’a pas été confirmé.\n";
                }
                CloseHandle(gather.hProcess);
            } else std::wcerr << L"[échec] Impossible de démarrer le diagnostic Opaque Gather.\n";
        }
    }
    PROCESS_INFORMATION hpi{};
    const fs::path hudExe = root / L"TKOM-Rebirth-HUD.exe";
    if (hud && !safe && fs::exists(hudExe)) {
        if (StartHidden(hudExe, std::to_wstring(pi.dwProcessId), root, hpi))
            std::wcout << L"HUD Rebirth actif.\n";
        else
            std::wcerr << L"HUD Rebirth indisponible (" << GetLastError() << L").\n";
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code=0; GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess);
    if (hpi.hProcess) {
        WaitForSingleObject(hpi.hProcess, 2000);
        CloseHandle(hpi.hThread); CloseHandle(hpi.hProcess);
    }
    return (int)code;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && _wcsicmp(argv[1], L"--export-mods") == 0) {
        const auto destination = SelfPath().parent_path() / L"Rebirth-V7-Bundle.zip";
        const int result = ExportBundledMods(destination);
        if (!result) std::wcout << destination << L"\n";
        return result;
    }
    bool safe=false, hud=true, vm_batching=false, multicore=false, physics=false, render_pack=false,
        opaque_gather=false, restore=false;
    for (int i=1;i<argc;++i) {
        if (_wcsicmp(argv[i], L"--help")==0 || _wcsicmp(argv[i], L"-h")==0) {
            std::wcout << L"Take On Mars: Rebirth V7 - EXALBOR\n"
                       << L"  Double-clic : multicœur, VM, Bullet, rendu expérimental et HUD.\n"
                       << L"  Une sélection explicite de modules remplace ce profil.\n"
                       << L"  --safe / --classic  lancer le jeu sans runtime ni HUD\n"
                       << L"  --no-hud             désactiver le HUD\n"
                       << L"  --hud                activer le HUD (défaut)\n"
                       << L"  --vm-batching        activer le batching VM expérimental (empreintes requises)\n"
                       << L"  --multicore          armer le tri natif adaptatif expérimental\n"
                       << L"  --physics            maintenance Bullet et recherche de contraintes par îlot\n"
                       << L"  --render-pack        visibilité, instances et réutilisation des matériaux\n"
                       << L"  --aggressive         profil expérimental V7 (VM, tri et Bullet avec replis natifs)\n"
                       << L"  --opaque-gather      indisponible : protection du hook en cours\n"
                       << L"  --modules            afficher le catalogue et l'état d'intégration des modules\n"
                       << L"  --export-mods        exporter les deux mods embarqués\n"
                       << L"  --restore-profile   restaurer la configuration du profil avant Rebirth V2\n";
            return 0;
        }
        if (_wcsicmp(argv[i], L"--safe")==0 || _wcsicmp(argv[i], L"--classic")==0) safe=true;
        if (_wcsicmp(argv[i], L"--no-hud")==0) hud=false;
        if (_wcsicmp(argv[i], L"--hud")==0) hud=true;
        if (_wcsicmp(argv[i], L"--vm-batching")==0) vm_batching=true;
        if (_wcsicmp(argv[i], L"--multicore")==0) multicore=true;
        if (_wcsicmp(argv[i], L"--physics")==0) physics=true;
        if (_wcsicmp(argv[i], L"--render-pack")==0) render_pack=true;
        if (_wcsicmp(argv[i], L"--bullet-mt")==0) {
            std::wcerr << L"Diagnostic retiré. Utiliser --physics pour la recherche de contraintes par îlot.\n";
            return 3;
        }
        if (_wcsicmp(argv[i], L"--aggressive")==0) { vm_batching=true; multicore=true; physics=true; }
        if (_wcsicmp(argv[i], L"--opaque-gather")==0) opaque_gather=true;
        if (_wcsicmp(argv[i], L"--modules")==0) {
            const ModuleSnapshot snapshot = ReadModuleSnapshot();
            std::wcout << L"TKOM-Rebirth V7 modules (état par défaut):\n"
                       << L"  Rebirth addon profile : prêt, activé par installation réversible\n"
                       << L"  HUD                   : " << (snapshot.hud_running ? L"processus détecté; rattachement non vérifié" : L"prêt, lancé par défaut") << L"\n"
                       << L"  Jeu                   : " << (snapshot.game_running ? L"en cours" : L"arrêté") << L"\n"
                       << L"  Enforce               : " << (snapshot.engine_loaded ? L"chargé" : L"non détecté") << L"\n"
                       << L"  TKOMCore              : " << (snapshot.core_loaded ? L"chargé; état des fonctions non interrogé" :
                            L"non chargé actuellement") << L"\n"
                       << L"  Double-clic           : multicœur, VM, Bullet, rendu et HUD\n"
                       << L"  VM batching           : expérimental, --vm-batching\n"
                       << L"  Multicore sort        : expérimental, --multicore\n"
                       << L"  Visibilité et instances : expérimental, --render-pack\n"
                       << L"  Bullet maintenance    : expérimental, --physics\n"
                       << L"  Contraintes par îlot  : solveur adaptatif avec repli natif\n"
                       << L"  Opaque Gather         : indisponible, sécurité du hook non vérifiée\n"
                       << L"  Worker64              : absent / en développement\n"
                       << L"  D3D9 state cache      : outil de diagnostic séparé, non chargé par le jeu\n";
            if (!snapshot.module_scan_available)
                std::wcout << L"  Diagnostic             : analyse partielle; accès aux modules refusé ou indisponible\n";
            return 0;
        }
        if (_wcsicmp(argv[i], L"--restore-profile")==0) restore=true;
    }
    if (opaque_gather) {
        std::wcerr << L"Opaque Gather indisponible : installation/restauration du hook non sécurisée. Aucun jeu lancé.\n";
        return 3;
    }
    // HUD switches alone must not disable the default engine profile.
    // Keep explicit module selections available for isolated comparisons.
    if (!safe && !restore && !vm_batching && !multicore && !physics && !render_pack) {
        vm_batching = multicore = physics = render_pack = true;
    }
    auto game=FindGame();
    if (game.empty()) { std::wcerr << L"Installation Take On Mars introuvable.\n"; return 2; }
    std::wcout << L"Take On Mars: Rebirth V7 - EXALBOR\nInstallation: " << game << L"\n";
    try {
        BundleDirectory bundle;
        if (restore || !safe) {
            std::ifstream input(SelfPath(), std::ios::binary | std::ios::ate);
            if (restore || SeekBundle(input)) {
                if (!PrepareModProfile(game, bundle, restore)) return 4;
                if (restore) return 0;
            }
        }
        return Run(game, safe, hud, vm_batching, multicore, physics, render_pack,
            opaque_gather, bundle.path);
    } catch (const std::exception& error) {
        std::cerr << "Rebirth V7: " << error.what() << "\n";
        return 4;
    }
}
