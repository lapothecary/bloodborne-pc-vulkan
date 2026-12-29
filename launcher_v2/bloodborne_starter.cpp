// Native C++20 zero-Python Windows starter for Bloodborne PC Vulkan (root Bloodborne.exe).
//
// Design:
//   - Steady-state launches (< 5 ms, 0% Python): verifies out/launch_env.txt & out/boot-linked.bin
//     are up to date, opens logs/<timestamp>.log, spawns bin/Bloodborne.exe directly with
//     CREATE_NO_WINDOW, and exits immediately so only ONE Bloodborne.exe process runs.
//   - First launch / changed config, mods, or patches: runs bin/bb-helper.exe --prepare-only,
//     waits for preparation to finish and exit, then launches bin/Bloodborne.exe and exits.
//   - Backward compatibility: forwards `--run-script ...` transparently to bin/bb-helper.exe.

#ifndef _WIN32
int main() { return 0; }
#else

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include "../gpu/shim/bbport_crash_shm.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring QuoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(c);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }
    out.push_back(L'"');
    return out;
}

std::wstring BuildCmdLine(const std::vector<std::wstring>& args) {
    std::wstring cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmd.push_back(L' ');
        cmd += QuoteArg(args[i]);
    }
    return cmd;
}

struct LaunchManifest {
    int manifest_version = 0;
    std::wstring exe;
    std::wstring cwd;
    std::wstring boot;
    std::wstring content;
    std::wstring patches;
    std::wstring app0;
    std::wstring user;
    std::wstring timeout = L"0";
    DWORD coop_server_pid = 0;
    std::vector<std::pair<std::wstring, std::wstring>> env;
};

bool ParseManifest(const fs::path& path, LaunchManifest& m) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("ENV:", 0) == 0) {
            size_t eq = line.find('=', 4);
            if (eq != std::string::npos) {
                std::string k = line.substr(4, eq - 4);
                std::string v = line.substr(eq + 1);
                if (!k.empty()) {
                    m.env.emplace_back(Utf8ToWide(k), Utf8ToWide(v));
                }
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "MANIFEST_VERSION") m.manifest_version = std::atoi(v.c_str());
        else if (k == "EXE") m.exe = Utf8ToWide(v);
        else if (k == "CWD") m.cwd = Utf8ToWide(v);
        else if (k == "BOOT") m.boot = Utf8ToWide(v);
        else if (k == "CONTENT") m.content = Utf8ToWide(v);
        else if (k == "PATCHES") m.patches = Utf8ToWide(v);
        else if (k == "APP0") m.app0 = Utf8ToWide(v);
        else if (k == "USER") m.user = Utf8ToWide(v);
        else if (k == "TIMEOUT") m.timeout = Utf8ToWide(v);
        else if (k == "COOP_SERVER_PID") m.coop_server_pid = static_cast<DWORD>(std::strtoul(v.c_str(), nullptr, 10));
    }
    // Manifest v3 guarantees isolated per-port paths (refs #51) and stops overriding
    // bbport.ini's object_motion setting with BB_OBJECT_MOTION=0 (refs #55); pre-v3
    // manifests auto-regenerate on the first launch after updating.
    return m.manifest_version >= 3 && !m.exe.empty() && !m.boot.empty() && !m.content.empty() &&
           !m.patches.empty() && !m.app0.empty() && !m.user.empty();
}

void StopManagedCoopServer(DWORD pid, const fs::path& user_dir) {
    if (pid == 0) return;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
    if (hProc) {
        wchar_t img_path[MAX_PATH * 2]{};
        DWORD img_len = static_cast<DWORD>(std::size(img_path));
        bool is_coop_server = false;
        if (QueryFullProcessImageNameW(hProc, 0, img_path, &img_len)) {
            std::wstring lower(img_path, img_len);
            for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
            if (lower.find(L"bb-coop-server") != std::wstring::npos) {
                is_coop_server = true;
            }
        }
        if (is_coop_server) {
            TerminateProcess(hProc, 0);
        }
        CloseHandle(hProc);
    }
    if (!user_dir.empty()) {
        std::error_code ec;
        fs::remove(user_dir / L"coop_server_data" / L"server.pid", ec);
    }
}

bool FileNewerThan(const fs::path& p, fs::file_time_type ref_time) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return false;
    auto t = fs::last_write_time(p, ec);
    return !ec && t > ref_time;
}

bool EnvEquals(const wchar_t* name, const wchar_t* expected) {
    wchar_t buf[64]{};
    DWORD n = GetEnvironmentVariableW(name, buf, 64);
    if (n == 0 || n >= 64) return false;
    return wcscmp(buf, expected) == 0;
}

std::string ReadIniValue(const fs::path& ini_path, const char* key) {
    std::ifstream f(ini_path);
    if (!f) return {};
    std::string line;
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string{};
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        if (trim(t.substr(0, eq)) == key) {
            return trim(t.substr(eq + 1));
        }
    }
    return {};
}

bool IniRequestsOnline(const fs::path& ini_path) {
    const std::string v = ReadIniValue(ini_path, "online_pool");
    return !v.empty() && v != "offline";
}

fs::path ResolveWatchedModsDir(const fs::path& data_dir) {
    wchar_t env_buf[4096]{};
    DWORD n = GetEnvironmentVariableW(L"BB_MODS_DIR", env_buf, 4096);
    if (n > 0 && n < 4096) {
        return fs::path(env_buf);
    }
    const std::string ini_mods = ReadIniValue(data_dir / L"bbport.ini", "mods_dir");
    if (!ini_mods.empty()) {
        std::error_code ec;
        fs::path ext(Utf8ToWide(ini_mods));
        if (fs::is_directory(ext, ec)) {
            return ext;
        }
    }
    return data_dir / L"mods";
}

bool NeedsPrepare(const fs::path& pkg_dir,
                  const fs::path& data_dir,
                  const fs::path& manifest_path,
                  const std::wstring& requested_game_dir,
                  LaunchManifest& m) {
    std::error_code ec;
    if (!fs::is_regular_file(manifest_path, ec)) return true;
    if (!ParseManifest(manifest_path, m)) return true;

    if (!fs::is_regular_file(fs::path(m.exe), ec)) return true;
    if (!fs::is_regular_file(fs::path(m.boot), ec)) return true;
    if (!fs::is_regular_file(fs::path(m.content), ec)) return true;
    if (!fs::is_regular_file(fs::path(m.patches), ec)) return true;
    if (!fs::is_regular_file(fs::path(m.app0) / L"eboot.bin", ec)) return true;

    if (!requested_game_dir.empty()) {
        std::error_code eq_ec;
        const fs::path req_path(requested_game_dir);
        const fs::path app_path(m.app0);
        const bool is_overlay = app_path.filename().wstring().rfind(L"mod-game-", 0) == 0;
        if (!is_overlay && !fs::equivalent(req_path, app_path, eq_ec)) {
            return true;
        }
    }

    if (EnvEquals(L"BB_ONLINE", L"1") || IniRequestsOnline(data_dir / L"bbport.ini")) {
        return true;
    }

    auto ref_time = fs::last_write_time(manifest_path, ec);
    if (ec) return true;

    const fs::path watch_files[] = {
        data_dir / L"bbport.ini",
        data_dir / L"patches.json",
        data_dir / L"mods.json",
        data_dir / L"launcher-win.json",
        pkg_dir / L"test-env.txt",
        pkg_dir / L"bin" / L"bb-helper.exe",
        pkg_dir / L"bin" / L"Bloodborne.exe",
        pkg_dir / L"scripts" / L"game_check.py",
        pkg_dir / L"scripts" / L"patches.py",
        pkg_dir / L"scripts" / L"prepare.py",
        pkg_dir / L"scripts" / L"mods.py",
    };
    for (const auto& wf : watch_files) {
        if (FileNewerThan(wf, ref_time)) return true;
    }

    const fs::path mods_dir = ResolveWatchedModsDir(data_dir);
    if (fs::is_directory(mods_dir, ec)) {
        if (FileNewerThan(mods_dir, ref_time)) return true;
        for (const auto& entry : fs::directory_iterator(mods_dir, ec)) {
            if (FileNewerThan(entry.path(), ref_time)) return true;
        }
    }
    return false;
}

int RunProcessAndWait(const fs::path& exe,
                      const std::vector<std::wstring>& args,
                      const fs::path& cwd,
                      bool inherit_stdio) {
    std::wstring cmdline = BuildCmdLine(args);
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const DWORD flags = inherit_stdio ? 0 : CREATE_NO_WINDOW;
    if (!CreateProcessW(
            exe.wstring().c_str(),
            cmd_buf.data(),
            nullptr,
            nullptr,
            inherit_stdio ? TRUE : FALSE,
            flags,
            nullptr,
            cwd.wstring().c_str(),
            &si,
            &pi)) {
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
}

HANDLE OpenTimestampedLog(const fs::path& data_dir) {
    std::error_code ec;
    fs::path logs_dir = data_dir / L"logs";
    fs::create_directories(logs_dir, ec);

    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_s(&tm_now, &now);
    wchar_t name[64]{};
    swprintf_s(name, L"%04d%02d%02d_%02d%02d%02d.log",
               tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
               tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    fs::path log_path = logs_dir / name;
    HANDLE h = CreateFileW(
        log_path.wstring().c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    return h;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    wchar_t exe_buf[MAX_PATH * 4]{};
    DWORD n = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    if (n == 0) return 1;
    const fs::path pkg_dir = fs::path(exe_buf).parent_path();
    const fs::path helper_exe = pkg_dir / L"bin" / L"bb-helper.exe";

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> raw_args;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            raw_args.emplace_back(argv[i]);
        }
        LocalFree(argv);
    }

    // Legacy compatibility: forward `--run-script ...` straight to bin/bb-helper.exe.
    if (!raw_args.empty() && raw_args[0] == L"--run-script") {
        std::vector<std::wstring> fwd;
        fwd.push_back(helper_exe.wstring());
        for (const auto& a : raw_args) fwd.push_back(a);
        return RunProcessAndWait(helper_exe, fwd, pkg_dir, true);
    }

    // Parse launcher / RecompLauncher CLI flags (--game, --data, --wait) without forwarding
    // wrapper-only switches to bin/Bloodborne.exe.
    std::wstring cli_game_dir;
    std::wstring cli_data_dir;
    bool wait_for_exit = EnvEquals(L"RECOMPLAUNCHER", L"1");
    std::vector<std::wstring> engine_extra_args;
    for (size_t i = 0; i < raw_args.size(); ++i) {
        const std::wstring& a = raw_args[i];
        if (a == L"--play" || a == L"--prepare-only") {
            continue;
        }
        if (a == L"--wait") {
            wait_for_exit = true;
            continue;
        }
        if (a.rfind(L"--game=", 0) == 0) {
            cli_game_dir = a.substr(7);
            continue;
        }
        if (a == L"--game" && i + 1 < raw_args.size()) {
            cli_game_dir = raw_args[++i];
            continue;
        }
        if (a.rfind(L"--data=", 0) == 0) {
            cli_data_dir = a.substr(7);
            continue;
        }
        if (a == L"--data" && i + 1 < raw_args.size()) {
            cli_data_dir = raw_args[++i];
            continue;
        }
        engine_extra_args.push_back(a);
    }

    std::error_code ec;
    fs::path data_dir = pkg_dir;
    wchar_t data_env[MAX_PATH * 4]{};
    if (!cli_data_dir.empty()) {
        data_dir = fs::path(cli_data_dir);
        SetEnvironmentVariableW(L"BB_DATA_DIR", data_dir.wstring().c_str());
    } else if (GetEnvironmentVariableW(L"BB_DATA_DIR", data_env, static_cast<DWORD>(std::size(data_env))) > 0) {
        data_dir = fs::path(data_env);
    } else if (GetEnvironmentVariableW(L"RECOMPLAUNCHER_DATA", data_env, static_cast<DWORD>(std::size(data_env))) > 0) {
        data_dir = fs::path(data_env);
        SetEnvironmentVariableW(L"BB_DATA_DIR", data_dir.wstring().c_str());
    }

    if (!cli_game_dir.empty()) {
        SetEnvironmentVariableW(L"BB_GAME_DIR", cli_game_dir.c_str());
    }
    std::wstring effective_game_dir = cli_game_dir;
    if (effective_game_dir.empty()) {
        wchar_t game_env[MAX_PATH * 4]{};
        if (GetEnvironmentVariableW(L"BB_GAME_DIR", game_env, static_cast<DWORD>(std::size(game_env))) > 0) {
            effective_game_dir = game_env;
        }
    }

    // Special online mode with local Python BBSC server: let bb-helper manage its lifecycle.
    if (EnvEquals(L"BB_ONLINE", L"1") && EnvEquals(L"BB_BBSC", L"1")) {
        std::vector<std::wstring> fwd;
        fwd.push_back(helper_exe.wstring());
        for (const auto& a : engine_extra_args) {
            fwd.push_back(a);
        }
        return RunProcessAndWait(helper_exe, fwd, pkg_dir, false);
    }

    const fs::path manifest_path = data_dir / L"out" / L"launch_env.txt";

    LaunchManifest manifest;
    if (NeedsPrepare(pkg_dir, data_dir, manifest_path, effective_game_dir, manifest)) {
        if (!fs::is_regular_file(helper_exe, ec)) {
            MessageBoxW(nullptr,
                        L"Missing bin\\bb-helper.exe required for first-time game preparation.",
                        L"Bloodborne Vulkan Remaster",
                        MB_OK | MB_ICONERROR);
            return 1;
        }
        const int prep_rc = RunProcessAndWait(
            helper_exe,
            {helper_exe.wstring(), L"--prepare-only"},
            pkg_dir,
            false);
        if (prep_rc != 0) {
            return prep_rc;
        }
        manifest = LaunchManifest{};
        if (!ParseManifest(manifest_path, manifest)) {
            MessageBoxW(nullptr,
                        L"Game preparation finished without generating out\\launch_env.txt.\n"
                        L"Please check logs\\ or open Launcher.exe to select your game folder.",
                        L"Bloodborne Vulkan Remaster",
                        MB_OK | MB_ICONERROR);
            return 1;
        }
    }

    // Apply prepared BB_* / driver environment variables (preserving explicit user overrides).
    for (const auto& kv : manifest.env) {
        if (GetEnvironmentVariableW(kv.first.c_str(), nullptr, 0) == 0) {
            SetEnvironmentVariableW(kv.first.c_str(), kv.second.c_str());
        }
    }

    std::vector<std::wstring> engine_args = {
        manifest.exe,
        manifest.boot,
        L"--content-profile", manifest.content,
        L"--patches", manifest.patches,
        L"--app0", manifest.app0,
        L"--user", manifest.user,
        L"--timeout", manifest.timeout,
    };
    for (const auto& a : engine_extra_args) {
        engine_args.push_back(a);
    }

    std::wstring cmdline = BuildCmdLine(engine_args);
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    HANDLE hLog = OpenTimestampedLog(data_dir);

    // Crash Black-Box V3 (Out-of-Process Crash Monitor): allocate a 33 KiB shared-memory
    // Flight Recorder visible to both `bin\Bloodborne.exe` and this sleeping watcher process.
    // Even if Windows kills the game instantaneously (`0xC0000409 __fastfail`, `0xC0000374` heap
    // corruption, driver abort, or stolen UEF), we catch the exact exit code, query Windows
    // Application Event Log ID 1000 (faulting DLL + offset), and dump the last 128 Flight Events.
    const bool watch_crashes = !EnvEquals(L"BB_NO_CRASH_WATCHER", L"1");
    HANDLE hShm = nullptr;
    BbCrashShm::Block* shm_block = nullptr;
    if (watch_crashes) {
        wchar_t shm_name[128]{};
        std::swprintf(shm_name, std::size(shm_name), L"Local\\BbVulkanCrashShm_%lu_%llu",
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      static_cast<unsigned long long>(GetTickCount64()));
        hShm = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  static_cast<DWORD>(sizeof(BbCrashShm::Block)), shm_name);
        if (hShm) {
            void* view = MapViewOfFile(hShm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BbCrashShm::Block));
            if (view) {
                shm_block = static_cast<BbCrashShm::Block*>(view);
                std::memset(shm_block, 0, sizeof(BbCrashShm::Block));
                SetEnvironmentVariableW(L"BB_CRASH_SHM_NAME", shm_name);
            } else {
                CloseHandle(hShm);
                hShm = nullptr;
            }
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    BOOL inherit = FALSE;
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = INVALID_HANDLE_VALUE;
        inherit = TRUE;
    }

    PROCESS_INFORMATION pi{};
    const std::wstring cwd = manifest.cwd.empty() ? data_dir.wstring() : manifest.cwd;
    if (!CreateProcessW(
            manifest.exe.c_str(),
            cmd_buf.data(),
            nullptr,
            nullptr,
            inherit,
            CREATE_NO_WINDOW,
            nullptr,
            cwd.c_str(),
            &si,
            &pi)) {
        StopManagedCoopServer(manifest.coop_server_pid, fs::path(manifest.user));
        if (shm_block) UnmapViewOfFile(shm_block);
        if (hShm) CloseHandle(hShm);
        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
        MessageBoxW(nullptr,
                    L"Failed to launch bin\\Bloodborne.exe.",
                    L"Bloodborne Vulkan Remaster",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    const ULONGLONG launch_tick = GetTickCount64();
    DWORD exit_code = 0;
    if (wait_for_exit || watch_crashes) {
        // Sleep at 0.0% CPU waiting on the game process handle. Handles BOTH RecompLauncher
        // lifecycle tracking and Out-of-Process Crash Black-Box V3 reporting.
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &exit_code);

        const auto describe_exit_code = [](DWORD code) -> const char* {
            switch (code) {
            case 0: return "CLEAN_EXIT";
            case 23: return "BBGPU_ASSERTION_FAILED";
            case 134: return "SIGABRT / CRT_ABORT";
            case 136: return "SIGFPE";
            case 139: return "SIGSEGV";
            case 0xC0000005UL: return "STATUS_ACCESS_VIOLATION";
            case 0xC0000006UL: return "STATUS_IN_PAGE_ERROR";
            case 0xC000001DUL: return "STATUS_ILLEGAL_INSTRUCTION";
            case 0xC000008CUL: return "STATUS_ARRAY_BOUNDS_EXCEEDED";
            case 0xC0000094UL: return "STATUS_INTEGER_DIVIDE_BY_ZERO";
            case 0xC00000FDUL: return "STATUS_STACK_OVERFLOW";
            case 0xC0000135UL: return "STATUS_DLL_NOT_FOUND";
            case 0xC000013AUL: return "STATUS_CONTROL_C_EXIT";
            case 0xC0000374UL: return "STATUS_HEAP_CORRUPTION";
            case 0xC0000409UL: return "STATUS_STACK_BUFFER_OVERRUN (__fastfail)";
            case 0xE06D7363UL: return "UNHANDLED_MSVC_CXX_EXCEPTION";
            default: return "ABNORMAL_EXIT";
            }
        };
        const auto append_to_log = [&](const std::string& msg) {
            if (hLog == INVALID_HANDLE_VALUE || msg.empty()) return;
            LARGE_INTEGER zero{};
            SetFilePointerEx(hLog, zero, nullptr, FILE_END);
            DWORD written = 0;
            WriteFile(hLog, msg.data(), static_cast<DWORD>(msg.size()), &written, nullptr);
        };

        const bool shm_valid = shm_block && shm_block->magic == BbCrashShm::kMagic &&
                               shm_block->version == BbCrashShm::kVersion;
        const bool clean = (exit_code == 0) || (shm_valid && shm_block->clean_exit != 0u);
        const bool already_reported = shm_valid && shm_block->in_process_report_written != 0u;
        const double uptime_s = static_cast<double>(GetTickCount64() - launch_tick) / 1000.0;

        char summary_line[512]{};
        if (clean) {
            std::snprintf(summary_line, sizeof(summary_line),
                          "\n[BB-WATCHER] Game exited cleanly (code=%lu, uptime=%.1fs)\n",
                          static_cast<unsigned long>(exit_code), uptime_s);
            append_to_log(summary_line);
        } else {
            std::snprintf(summary_line, sizeof(summary_line),
                          "\n[BB-WATCHER] ABNORMAL EXIT: pid=%lu code=0x%08lX (%lu, %s) uptime=%.1fs "
                          "in_process_report=%d\n",
                          static_cast<unsigned long>(pi.dwProcessId),
                          static_cast<unsigned long>(exit_code),
                          static_cast<unsigned long>(exit_code),
                          describe_exit_code(exit_code), uptime_s, already_reported ? 1 : 0);
            append_to_log(summary_line);

            if (!already_reported) {
                // Allow Windows Error Reporting up to 250 ms to flush Event ID 1000 to Event Log.
                Sleep(250);
                std::string ev_summary;
                if (HANDLE hEv = OpenEventLogW(nullptr, L"Application")) {
                    std::vector<BYTE> ev_buf(65536);
                    DWORD read_bytes = 0, needed_bytes = 0;
                    const std::time_t now_t = std::time(nullptr);
                    wchar_t pid_hex[32]{};
                    std::swprintf(pid_hex, std::size(pid_hex), L"0x%lx",
                                  static_cast<unsigned long>(pi.dwProcessId));
                    int checked_records = 0;
                    while (checked_records < 40 &&
                           ReadEventLogW(hEv, EVENTLOG_BACKWARDS_READ | EVENTLOG_SEQUENTIAL_READ,
                                         0, ev_buf.data(), static_cast<DWORD>(ev_buf.size()),
                                         &read_bytes, &needed_bytes)) {
                        DWORD off = 0;
                        while (off < read_bytes && checked_records < 40) {
                            const auto* rec = reinterpret_cast<const EVENTLOGRECORD*>(
                                ev_buf.data() + off);
                            ++checked_records;
                            const DWORD eid = rec->EventID & 0xFFFFu;
                            const bool recent =
                                (static_cast<std::time_t>(rec->TimeGenerated) + 30 >= now_t);
                            if (eid == 1000u && recent && rec->NumStrings >= 8u) {
                                const wchar_t* s = reinterpret_cast<const wchar_t*>(
                                    reinterpret_cast<const BYTE*>(rec) + rec->StringOffset);
                                std::vector<std::wstring> parts;
                                for (WORD si_idx = 0; si_idx < rec->NumStrings; ++si_idx) {
                                    parts.emplace_back(s);
                                    s += parts.back().size() + 1;
                                }
                                // Event ID 1000 strings: [0]=app, [1]=ver, [3]=module, [4]=modver,
                                // [6]=exception_code, [7]=fault_offset, [8]=pid_hex
                                const bool app_match =
                                    parts[0].find(L"Bloodborne") != std::wstring::npos ||
                                    parts[0].find(L"bloodborne") != std::wstring::npos;
                                const bool pid_match =
                                    parts.size() > 8 && _wcsicmp(parts[8].c_str(), pid_hex) == 0;
                                if (app_match || pid_match) {
                                    auto w2a = [](const std::wstring& w) -> std::string {
                                        std::string r;
                                        r.reserve(w.size());
                                        for (wchar_t c : w) {
                                            r.push_back((c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '?');
                                        }
                                        return r;
                                    };
                                    ev_summary =
                                        "  Windows Event Log (Application Error, Event ID 1000):\n"
                                        "    Faulting App     : " + w2a(parts[0]) + " (" + w2a(parts[1]) + ")\n" +
                                        "    Faulting Module  : " + w2a(parts[3]) + " (" + w2a(parts[4]) + ")\n" +
                                        "    Exception Code   : 0x" + w2a(parts[6]) + "\n" +
                                        "    Fault Offset     : 0x" + w2a(parts[7]) + "\n" +
                                        (parts.size() > 8 ? ("    Faulting PID     : " + w2a(parts[8]) + "\n") : "");
                                    break;
                                }
                            }
                            off += rec->Length;
                        }
                        if (!ev_summary.empty()) break;
                    }
                    CloseEventLog(hEv);
                }

                // Write standalone `logs/crash-external-YYYYMMDD_HHMMSS.log` so logs.zip always has it.
                const fs::path logs_dir = data_dir / L"logs";
                std::error_code dir_ec;
                fs::create_directories(logs_dir, dir_ec);
                const std::time_t now_t = std::time(nullptr);
                struct tm tm_buf{};
                localtime_s(&tm_buf, &now_t);
                char stamp[32]{};
                std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm_buf);
                const fs::path ext_path = logs_dir / (std::string("crash-external-") + stamp + ".log");
                std::ofstream out(ext_path, std::ios::binary | std::ios::trunc);
                if (out) {
                    out << "================================================================================\n"
                        << "  BLOODBORNE PC VULKAN — OUT-OF-PROCESS CRASH BLACK-BOX V3 (WINDOWS)\n"
                        << "================================================================================\n";
                    char hdr_buf[512]{};
                    std::snprintf(hdr_buf, sizeof(hdr_buf),
                                  "  Exit Code   : 0x%08lX (%lu) — %s\n"
                                  "  Process PID : %lu | Uptime: %.1f s\n",
                                  static_cast<unsigned long>(exit_code),
                                  static_cast<unsigned long>(exit_code),
                                  describe_exit_code(exit_code),
                                  static_cast<unsigned long>(pi.dwProcessId), uptime_s);
                    out << hdr_buf;
                    if (shm_valid) {
                        char meta_buf[512]{};
                        std::snprintf(meta_buf, sizeof(meta_buf),
                                      "  Build       : %.31s (commit %.31s)\n"
                                      "  Last Frame  : %u\n",
                                      shm_block->build_tag[0] ? shm_block->build_tag : "unknown",
                                      shm_block->build_commit[0] ? shm_block->build_commit : "unknown",
                                      shm_block->frame_counter);
                        out << meta_buf;
                        if (shm_block->has_player_pos) {
                            char pos_buf[160]{};
                            std::snprintf(pos_buf, sizeof(pos_buf),
                                          "  Player Pos  : (%.2f, %.2f, %.2f)\n",
                                          shm_block->player_x, shm_block->player_y, shm_block->player_z);
                            out << pos_buf;
                        }
                    }
                    out << "  Note        : Process terminated without in-process crash report\n"
                        << "                (typical for __fastfail 0xC0000409, heap check 0xC0000374,\n"
                        << "                GPU driver abort, or external termination).\n";
                    if (!ev_summary.empty()) {
                        out << "\n--------------------------------------------------------------------------------\n"
                            << ev_summary;
                    }
                    if (shm_valid) {
                        out << "\n--------------------------------------------------------------------------------\n"
                            << "  SHARED-MEMORY FLIGHT RECORDER (LAST 128 EVENTS, OLDEST -> NEWEST)\n"
                            << "--------------------------------------------------------------------------------\n";
                        std::vector<const BbCrashShm::FlightEntryShm*> entries;
                        entries.reserve(BbCrashShm::kFlightCap);
                        for (std::size_t i = 0; i < BbCrashShm::kFlightCap; ++i) {
                            const auto& e = shm_block->entries[i];
                            if (e.seq != 0ULL && (e.seq & 1ULL) == 0ULL) {
                                entries.push_back(&e);
                            }
                        }
                        std::sort(entries.begin(), entries.end(),
                                  [](const BbCrashShm::FlightEntryShm* a,
                                     const BbCrashShm::FlightEntryShm* b) { return a->seq < b->seq; });
                        for (const auto* e : entries) {
                            char line_buf[320]{};
                            std::snprintf(line_buf, sizeof(line_buf),
                                          "  [+%8.3fs f=%-6u tid=%-6u %-16.16s] %-12.12s %.167s\n",
                                          static_cast<double>(e->time_us) / 1e6, e->frame, e->tid,
                                          e->thread, e->category, e->detail);
                            out << line_buf;
                        }
                    }
                    out << "================================================================================\n";
                    out.flush();
                    append_to_log(std::string("[BB-WATCHER] Saved out-of-process crash report -> logs/crash-external-") +
                                  stamp + ".log\n");
                    if (!ev_summary.empty()) {
                        append_to_log(ev_summary);
                    }
                }
            }
        }
    }

    if (manifest.coop_server_pid != 0) {
        // Always stop the auto-started local bb-coop-server.exe when the game exits (refs #87).
        StopManagedCoopServer(manifest.coop_server_pid, fs::path(manifest.user));
    }
    if (shm_block) UnmapViewOfFile(shm_block);
    if (hShm) CloseHandle(hShm);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    return static_cast<int>(exit_code);
}

#endif
