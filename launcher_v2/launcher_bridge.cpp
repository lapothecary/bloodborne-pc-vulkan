#include "launcher_bridge.h"

#include "fsb_ui_sfx.h"
#include "gfx_font_extract.h"
#include "tpf_hero_art.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bb_launcher {
namespace {

namespace fs = std::filesystem;

std::string Trim(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

struct KnownBbEnvVar {
    const char* name;
    const char* kind;
    const char* desc;
};

constexpr KnownBbEnvVar kKnownBbEnvVars[] = {
#define BB_ENV(NAME, KIND, DESC) {#NAME, #KIND, DESC},
#include "../gpu/shim/bb_env_vars.def"
#undef BB_ENV
};

const std::unordered_map<std::string, const KnownBbEnvVar*>& KnownBbEnvMap() {
    static const std::unordered_map<std::string, const KnownBbEnvVar*> kMap = [] {
        std::unordered_map<std::string, const KnownBbEnvVar*> m;
        m.reserve(std::size(kKnownBbEnvVars) * 2);
        for (const auto& entry : kKnownBbEnvVars) {
            m.emplace(entry.name, &entry);
        }
        return m;
    }();
    return kMap;
}

struct ParsedDebugEnvResult {
    std::vector<std::pair<std::string, std::string>> valid_overrides;
    int valid_count = 0;
    int invalid_count = 0;
};

ParsedDebugEnvResult ParseDebugEnvText(const std::string& raw) {
    ParsedDebugEnvResult res;
    const auto& known = KnownBbEnvMap();
    std::unordered_map<std::string, size_t> valid_index;

    std::istringstream lines(raw);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '#') continue;

        // Strip optional bash `export ` prefix when pasting snippets.
        if (trimmed.size() > 7 && trimmed.compare(0, 7, "export ") == 0) {
            trimmed = Trim(trimmed.substr(7));
            if (trimmed.empty() || trimmed[0] == '#') continue;
        }

        // Tokenize whitespace-separated KEY=VALUE entries while respecting quotes and `#` comments.
        size_t i = 0;
        while (i < trimmed.size()) {
            while (i < trimmed.size() && std::isspace(static_cast<unsigned char>(trimmed[i]))) ++i;
            if (i >= trimmed.size() || trimmed[i] == '#') break;

            std::string tok;
            char quote = 0;
            while (i < trimmed.size()) {
                const char c = trimmed[i];
                if (quote != 0) {
                    if (c == quote) {
                        quote = 0;
                        tok.push_back(c);
                    } else if (c == '\\' && quote == '"' && i + 1 < trimmed.size()) {
                        tok.push_back(trimmed[i + 1]);
                        ++i;
                    } else {
                        tok.push_back(c);
                    }
                    ++i;
                } else {
                    if (std::isspace(static_cast<unsigned char>(c))) break;
                    if (c == '#' && tok.empty()) {
                        i = trimmed.size();
                        break;
                    }
                    if (c == '"' || c == '\'') quote = c;
                    tok.push_back(c);
                    ++i;
                }
            }
            if (tok.empty()) continue;

            const size_t eq = tok.find('=');
            if (eq == std::string::npos || eq == 0 || eq + 1 >= tok.size()) {
                ++res.invalid_count;
                continue;
            }
            const std::string key = tok.substr(0, eq);
            std::string val = tok.substr(eq + 1);
            if (val.size() >= 2 &&
                ((val.front() == '"' && val.back() == '"') ||
                 (val.front() == '\'' && val.back() == '\''))) {
                val = val.substr(1, val.size() - 2);
            }
            if (val.empty() || !known.contains(key)) {
                ++res.invalid_count;
                continue;
            }
            auto it = valid_index.find(key);
            if (it != valid_index.end()) {
                res.valid_overrides[it->second].second = val;
            } else {
                valid_index.emplace(key, res.valid_overrides.size());
                res.valid_overrides.emplace_back(key, val);
            }
        }
    }
    res.valid_count = static_cast<int>(res.valid_overrides.size());
    return res;
}

bool HasJsonKey(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    return pos != std::string::npos;
}

std::string ExtractJsonField(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size()) return {};
    if (json[pos] == '"') {
        ++pos;
        std::string out;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) {
                ++pos;
                switch (json[pos]) {
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(json[pos]); break;
                }
            } else {
                out.push_back(json[pos]);
            }
            ++pos;
        }
        return out;
    }
    size_t end = pos;
    while (end < json.size() && json[end] != ',' && json[end] != '}' &&
           !std::isspace(static_cast<unsigned char>(json[end]))) {
        ++end;
    }
    return json.substr(pos, end - pos);
}

std::string ExtractKvToken(const std::string& line, const std::string& key) {
    const std::string pat = key + "=";
    size_t pos = line.find(pat);
    if (pos == std::string::npos) return {};
    pos += pat.size();
    size_t end = pos;
    while (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end]))) ++end;
    return line.substr(pos, end - pos);
}

#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring w(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), need);
    return w;
}

std::wstring QuoteWinArg(const std::wstring& a) {
    if (a.empty()) return L"\"\"";
    if (a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    for (wchar_t c : a) {
        if (c == L'"') out += L"\\\"";
        else out.push_back(c);
    }
    out += L"\"";
    return out;
}

void SpawnDetached(const std::vector<std::string>& argv, const fs::path& cwd) {
    if (argv.empty()) return;
    std::wstring cmd;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) cmd += L' ';
        cmd += QuoteWinArg(Utf8ToWide(argv[i]));
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cwd_w = cwd.wstring();
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                       DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr,
                       cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

int RunProcessStreaming(const std::vector<std::string>& argv,
                        const fs::path& cwd,
                        std::atomic<int>* pid_out,
                        const std::function<void(const std::string&)>& on_line) {
    if (argv.empty()) return -1;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_h = nullptr, write_h = nullptr;
    if (!CreatePipe(&read_h, &write_h, &sa, 0)) return -1;
    SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i > 0) cmd += L' ';
        cmd += QuoteWinArg(Utf8ToWide(argv[i]));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write_h;
    si.hStdError = write_h;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    std::wstring cwd_w = cwd.wstring();
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr,
                             cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi);
    CloseHandle(write_h);
    if (!ok) {
        CloseHandle(read_h);
        return -1;
    }

    if (pid_out) pid_out->store(static_cast<int>(pi.dwProcessId));

    std::string pending;
    char buf[1024];
    DWORD got = 0;
    while (ReadFile(read_h, buf, sizeof(buf), &got, nullptr) && got > 0) {
        pending.append(buf, got);
        size_t nl = 0;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (on_line) on_line(line);
        }
    }
    if (!pending.empty()) {
        if (pending.back() == '\r') pending.pop_back();
        if (on_line) on_line(pending);
    }
    CloseHandle(read_h);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (pid_out) pid_out->store(-1);
    return static_cast<int>(exit_code);
}
#else
void SpawnDetached(const std::vector<std::string>& argv, const fs::path& cwd) {
    if (argv.empty()) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (!cwd.empty()) (void)chdir(cwd.c_str());
        std::vector<char*> cargs;
        cargs.reserve(argv.size() + 1);
        for (const auto& a : argv) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        execvp(cargs[0], cargs.data());
        _exit(127);
    }
}

int RunProcessStreaming(const std::vector<std::string>& argv,
                        const fs::path& cwd,
                        std::atomic<int>* pid_out,
                        const std::function<void(const std::string&)>& on_line) {
    int pipefd[2]{-1, -1};
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        if (!cwd.empty()) (void)chdir(cwd.c_str());
        std::vector<char*> cargs;
        cargs.reserve(argv.size() + 1);
        for (const auto& a : argv) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        execvp(cargs[0], cargs.data());
        _exit(127);
    }

    close(pipefd[1]);
    if (pid_out) pid_out->store(static_cast<int>(pid));

    FILE* fp = fdopen(pipefd[0], "r");
    if (fp) {
        char buf[1024];
        while (std::fgets(buf, sizeof(buf), fp)) {
            std::string line(buf);
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
            if (on_line) on_line(line);
        }
        std::fclose(fp);
    } else {
        close(pipefd[0]);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (pid_out) pid_out->store(-1);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

#ifdef _WIN32
void EnsureWinsock() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}
#endif

bool IsTcpPortOpen(const char* host, uint16_t port, int timeout_ms = 120) {
#ifdef _WIN32
    EnsureWinsock();
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) return false;
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
#ifdef _WIN32
        closesocket(fd);
#else
        close(fd);
#endif
        return false;
    }

    int rc = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    bool open = false;
    if (rc == 0) {
        open = true;
    } else {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(static_cast<int>(fd + 1), nullptr, &wfds, nullptr, &tv) > 0) {
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) == 0 && err == 0) {
                open = true;
            }
        }
    }
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    return open;
}

std::string DetectLanIp() {
#ifdef _WIN32
    EnsureWinsock();
    SOCKET fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd == INVALID_SOCKET) return "127.0.0.1";
#else
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return "127.0.0.1";
#endif
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(80);
    inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);
    std::string out = "127.0.0.1";
    if (connect(fd, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf)) && buf[0] != '\0') {
                out = buf;
            }
        }
    }
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    return out;
}

struct HostIpEntry {
    std::string ip;
    std::string label;
    std::string iface;
    int priority = 50;
};

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

HostIpEntry ClassifyHostIp(const std::string& ip,
                           const std::string& iface,
                           const std::string& default_lan_ip) {
    HostIpEntry e{ip, iface, iface, 50};
    const std::string low = ToLowerAscii(iface);

    unsigned a = 0, b = 0, c = 0, d = 0;
    const bool parsed = (std::sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4);

    if (low.find("radmin") != std::string::npos || (parsed && a == 26u)) {
        e.label = "Radmin VPN";
        e.priority = 10;
    } else if (low.find("tailscale") != std::string::npos ||
               (parsed && a == 100u && b >= 64u && b <= 127u)) {
        e.label = "Tailscale";
        e.priority = 15;
    } else if (low.find("zerotier") != std::string::npos ||
               (low.size() >= 2 && low[0] == 'z' && low[1] == 't')) {
        e.label = "ZeroTier";
        e.priority = 20;
    } else if (low.find("hamachi") != std::string::npos || (parsed && a == 25u)) {
        e.label = "Hamachi";
        e.priority = 25;
    } else if (ip == default_lan_ip) {
        e.label = "LAN";
        e.priority = 30;
    } else if (parsed && (a == 192u && b == 168u)) {
        e.label = "LAN";
        e.priority = 35;
    } else if (low.find("wg") == 0 || low.find("wireguard") != std::string::npos) {
        e.label = "WireGuard";
        e.priority = 28;
    } else {
        e.label = iface.empty() ? "IPv4" : iface;
        e.priority = 45;
    }
    return e;
}

bool IsUsableHostIpv4(const std::string& ip) {
    if (ip.empty()) return false;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a == 0u || a == 127u) return false;                  // 0.0.0.0/8, loopback
    if (a == 169u && b == 254u) return false;                // APIPA link-local
    if (a >= 224u) return false;                             // multicast/reserved
    return true;
}

#ifdef _WIN32
std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return {};
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), need - 1, nullptr, nullptr);
    return out;
}
#endif

std::vector<HostIpEntry> EnumerateHostIps(const std::string& default_lan_ip) {
    std::vector<HostIpEntry> entries;
    auto push_unique = [&](const std::string& ip, const std::string& iface) {
        if (!IsUsableHostIpv4(ip)) return;
        for (const auto& cur : entries) {
            if (cur.ip == ip) return;
        }
        entries.push_back(ClassifyHostIp(ip, iface, default_lan_ip));
    };

#ifdef _WIN32
    EnsureWinsock();
    ULONG buf_len = 16384;
    std::vector<char> buf(buf_len);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                     reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW && buf_len > 0 && buf_len <= 1024 * 1024) {
        buf.resize(buf_len);
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
    }
    if (ret == NO_ERROR) {
        for (const auto* aa = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data());
             aa != nullptr; aa = aa->Next) {
            if (aa->OperStatus != IfOperStatusUp) continue;
            if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            std::string iface = WideToUtf8(aa->FriendlyName);
            if (iface.empty() && aa->Description) iface = WideToUtf8(aa->Description);
            for (const auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
                char ip_buf[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) {
                    push_unique(ip_buf, iface);
                }
            }
        }
    }
#else
    ifaddrs* ifas = nullptr;
    if (getifaddrs(&ifas) == 0 && ifas) {
        for (const ifaddrs* ifa = ifas; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
            char ip_buf[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) {
                push_unique(ip_buf, ifa->ifa_name ? ifa->ifa_name : "");
            }
        }
        freeifaddrs(ifas);
    }
#endif

    if (entries.empty() && IsUsableHostIpv4(default_lan_ip)) {
        entries.push_back(ClassifyHostIp(default_lan_ip, "LAN", default_lan_ip));
    }
    std::stable_sort(entries.begin(), entries.end(), [](const HostIpEntry& x, const HostIpEntry& y) {
        if (x.priority != y.priority) return x.priority < y.priority;
        return x.ip < y.ip;
    });
    return entries;
}

std::string SanitizeHostInput(std::string s) {
    s = Trim(std::move(s));
    const size_t scheme = s.find("://");
    if (scheme != std::string::npos) s = s.substr(scheme + 3);
    const size_t slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);
    if (!s.empty() && s[0] != '[') {
        const size_t colon = s.find(':');
        if (colon != std::string::npos) s = s.substr(0, colon);
    }
    std::string clean;
    clean.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') clean.push_back(static_cast<char>(c));
    }
    return clean;
}

std::string SanitizeNickname(std::string s) {
    s = Trim(std::move(s));
    std::string clean;
    clean.reserve(std::min<size_t>(s.size(), 24));
    for (unsigned char c : s) {
        if (clean.size() >= 24) break;
        if (c >= 0x20 && c < 0x7f && c != '=' && c != '\r' && c != '\n' && c != '\t') {
            clean.push_back(static_cast<char>(c));
        }
    }
    return clean;
}

fs::path PathFromUtf8(const std::string& s) {
#ifdef _WIN32
    return fs::path(Utf8ToWide(s));
#else
    return fs::path(s);
#endif
}

std::string PathToUtf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::string ToUpperAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

bool HasDirectDvdrootChild(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) continue;
        if (ToLowerAscii(PathToUtf8(entry.path().filename())) == "dvdroot_ps4") {
            return true;
        }
    }
    return false;
}

std::vector<std::string> ExtractJsonStringArray(const std::string& json, const std::string& key) {
    std::vector<std::string> out;
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return out;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return out;
    pos = json.find('[', pos + 1);
    if (pos == std::string::npos) return out;
    ++pos;
    while (pos < json.size()) {
        while (pos < json.size() &&
               (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
                json[pos] == '\n' || json[pos] == ',')) {
            ++pos;
        }
        if (pos >= json.size() || json[pos] == ']') break;
        if (json[pos] != '"') break;
        ++pos;
        std::string item;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) {
                ++pos;
                switch (json[pos]) {
                    case '"': item.push_back('"'); break;
                    case '\\': item.push_back('\\'); break;
                    case '/': item.push_back('/'); break;
                    case 'b': item.push_back('\b'); break;
                    case 'f': item.push_back('\f'); break;
                    case 'n': item.push_back('\n'); break;
                    case 'r': item.push_back('\r'); break;
                    case 't': item.push_back('\t'); break;
                    case 'u':
                        if (pos + 4 < json.size()) {
                            unsigned int cp = 0;
                            bool ok = true;
                            for (int i = 1; i <= 4; ++i) {
                                char h = json[pos + i];
                                cp <<= 4;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                                else { ok = false; break; }
                            }
                            if (ok) {
                                pos += 4;
                                if (cp < 0x80) {
                                    item.push_back(static_cast<char>(cp));
                                } else if (cp < 0x800) {
                                    item.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                    item.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                                } else {
                                    item.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                    item.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                    item.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                                }
                            }
                        }
                        break;
                    default: item.push_back(json[pos]); break;
                }
            } else {
                item.push_back(json[pos]);
            }
            ++pos;
        }
        if (pos < json.size() && json[pos] == '"') ++pos;
        out.push_back(std::move(item));
    }
    return out;
}

std::string ReadFileToString(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void WriteModsJsonConfig(const fs::path& cfg_path,
                         const std::vector<std::string>& order,
                         const std::set<std::string>& disabled) {
    std::ostringstream os;
    os << "{\n";
    if (!order.empty()) {
        os << "  \"order\": [";
        for (size_t i = 0; i < order.size(); ++i) {
            if (i > 0) os << ", ";
            os << "\"" << JsonEscape(order[i]) << "\"";
        }
        os << "],\n";
    }
    os << "  \"disabled\": [";
    bool first = true;
    for (const auto& name : disabled) {
        if (!first) os << ", ";
        first = false;
        os << "\"" << JsonEscape(name) << "\"";
    }
    os << "]\n}\n";
    std::ofstream out(cfg_path, std::ios::binary | std::ios::trunc);
    out << os.str();
}

bool EndsWithAsciiCi(const std::string& s, const char* suffix) {
    const std::string sl = ToLowerAscii(s);
    const std::string fl = ToLowerAscii(suffix);
    return sl.size() >= fl.size() && sl.compare(sl.size() - fl.size(), fl.size(), fl) == 0;
}

bool IsGotyTitleId(const std::string& tid) {
    return tid == "CUSA03173" || tid == "CUSA03179" || tid == "CUSA03014" || tid == "CUSA03023";
}

bool IsSupportedTitleId(const std::string& tid) {
    return IsGotyTitleId(tid) || tid == "CUSA00900" || tid == "CUSA00207" ||
           tid == "CUSA00208" || tid == "CUSA00299" || tid == "CUSA01363";
}

bool IsValidEntitlementLabel(const std::string& label) {
    if (label.empty() || label.size() > 16) return false;
    for (unsigned char c : label) {
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

std::string ExtractCusaFromString(const std::string& s) {
    const std::string u = ToUpperAscii(s);
    for (size_t i = 0; i + 9 <= u.size(); ++i) {
        if (u.compare(i, 4, "CUSA") == 0 &&
            std::isdigit(static_cast<unsigned char>(u[i + 4])) &&
            std::isdigit(static_cast<unsigned char>(u[i + 5])) &&
            std::isdigit(static_cast<unsigned char>(u[i + 6])) &&
            std::isdigit(static_cast<unsigned char>(u[i + 7])) &&
            std::isdigit(static_cast<unsigned char>(u[i + 8]))) {
            return u.substr(i, 9);
        }
    }
    return {};
}

// Parse PS4 sce_sys/param.sfo string fields (CATEGORY, TITLE_ID, CONTENT_ID).
std::unordered_map<std::string, std::string> ReadParamSfoStrings(const fs::path& folder) {
    std::unordered_map<std::string, std::string> out;
    std::error_code ec;
    const fs::path sfo_path = folder / "sce_sys" / "param.sfo";
    if (!fs::is_regular_file(sfo_path, ec)) return out;
    std::ifstream f(sfo_path, std::ios::binary);
    if (!f) return out;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < 20 || data[0] != 0 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F') {
        return out;
    }
    auto rd16 = [&](size_t off) -> uint16_t {
        return static_cast<uint16_t>(data[off]) | (static_cast<uint16_t>(data[off + 1]) << 8);
    };
    auto rd32 = [&](size_t off) -> uint32_t {
        return static_cast<uint32_t>(data[off]) |
               (static_cast<uint32_t>(data[off + 1]) << 8) |
               (static_cast<uint32_t>(data[off + 2]) << 16) |
               (static_cast<uint32_t>(data[off + 3]) << 24);
    };
    const uint32_t keys_off = rd32(8);
    const uint32_t vals_off = rd32(12);
    const uint32_t count = rd32(16);
    if (count > 256 || 20u + count * 16u > data.size()) return out;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = 20u + i * 16u;
        const uint16_t key_rel = rd16(entry);
        const uint16_t fmt = rd16(entry + 2);
        const uint32_t size = rd32(entry + 4);
        const uint32_t val_rel = rd32(entry + 12);
        if (fmt == 0x0404) continue;  // integer field
        const size_t kpos = static_cast<size_t>(keys_off) + key_rel;
        const size_t vpos = static_cast<size_t>(vals_off) + val_rel;
        if (kpos >= data.size() || vpos >= data.size() || vpos + size > data.size()) continue;
        size_t kend = kpos;
        while (kend < data.size() && data[kend] != 0) ++kend;
        std::string key(reinterpret_cast<const char*>(data.data() + kpos), kend - kpos);
        size_t vend = vpos + size;
        while (vend > vpos && data[vend - 1] == 0) --vend;
        std::string val(reinterpret_cast<const char*>(data.data() + vpos), vend - vpos);
        out.emplace(std::move(key), std::move(val));
    }
    return out;
}

struct AddcontMatch {
    std::string title_id;
    std::string label;
    fs::path source;
};

bool InspectAddcontDir(const fs::path& folder, const std::string& expected_title, AddcontMatch& match) {
    std::error_code ec;
    if (!fs::is_directory(folder, ec) || fs::is_regular_file(folder / "eboot.bin", ec)) return false;

    const auto sfo = ReadParamSfoStrings(folder);
    auto it_cat = sfo.find("CATEGORY");
    if (it_cat != sfo.end() && ToLowerAscii(it_cat->second) == "ac") {
        std::string tid;
        if (auto it = sfo.find("TITLE_ID"); it != sfo.end()) tid = ToUpperAscii(it->second);
        if (tid.empty()) {
            if (auto it = sfo.find("CONTENT_ID"); it != sfo.end()) tid = ExtractCusaFromString(it->second);
        }
        if (tid.empty()) tid = ExtractCusaFromString(folder.filename().string());
        if (tid.empty()) tid = expected_title;
        if (!expected_title.empty() && !tid.empty() && tid != expected_title) return false;
        if (!IsSupportedTitleId(tid)) return false;

        std::string label;
        if (auto it = sfo.find("CONTENT_ID"); it != sfo.end()) {
            size_t dash = it->second.rfind('-');
            if (dash != std::string::npos) label = it->second.substr(dash + 1);
        }
        if (!IsValidEntitlementLabel(label)) {
            const std::string fn = folder.filename().string();
            if (IsValidEntitlementLabel(fn)) label = fn;
        }
        if (IsValidEntitlementLabel(label)) {
            match = {tid, label, folder};
            return true;
        }
    }

    const std::string fn = folder.filename().string();
    const std::string fn_low = ToLowerAscii(fn);
    if (fn_low == "spexpansiondlc03" || EndsWithAsciiCi(fn_low, "-spexpansiondlc03") ||
        EndsWithAsciiCi(fn_low, "_spexpansiondlc03")) {
        std::string name_tid = ExtractCusaFromString(fn);
        if (name_tid.empty() && folder.has_parent_path()) {
            name_tid = ExtractCusaFromString(folder.parent_path().filename().string());
        }
        if (!expected_title.empty() && !name_tid.empty() && name_tid != expected_title) return false;
        const std::string tid = !name_tid.empty() ? name_tid : expected_title;
        if (IsSupportedTitleId(tid)) {
            match = {tid, "SPEXPANSIONDLC03", folder};
            return true;
        }
    }
    return false;
}

bool ScanAddcontContainer(const fs::path& container, const std::string& expected_title, AddcontMatch& match) {
    std::error_code ec;
    if (!fs::is_directory(container, ec) || fs::is_regular_file(container / "eboot.bin", ec)) return false;
    if (InspectAddcontDir(container, expected_title, match)) return true;

    std::vector<fs::path> roots{container};
    for (const char* sub : {"addcont", "dlc"}) {
        fs::path s = container / sub;
        if (fs::is_directory(s, ec)) roots.push_back(s);
    }
    if (fs::is_directory(container / "user" / "addcont", ec)) {
        roots.push_back(container / "user" / "addcont");
    }

    for (const auto& root : roots) {
        std::error_code it_ec;
        for (const auto& entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, it_ec)) {
            if (!entry.is_directory(it_ec)) continue;
            const std::string fn = entry.path().filename().string();
            if (fn.empty() || fn[0] == '.') continue;
            if (InspectAddcontDir(entry.path(), expected_title, match)) return true;
            const std::string fn_u = ToUpperAscii(fn);
            if ((!expected_title.empty() && fn_u == expected_title) || IsSupportedTitleId(fn_u)) {
                std::error_code sub_ec;
                for (const auto& sub_e : fs::directory_iterator(entry.path(), fs::directory_options::skip_permission_denied, sub_ec)) {
                    if (!sub_e.is_directory(sub_ec)) continue;
                    if (InspectAddcontDir(sub_e.path(), expected_title, match)) return true;
                }
            }
        }
    }
    return false;
}

bool CopyAddcontTree(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    if (fs::exists(dst, ec) && fs::equivalent(src, dst, ec)) return true;
    fs::create_directories(dst, ec);
    if (ec) return false;
    constexpr uintmax_t kMaxCopyBytes = 64ull * 1024ull * 1024ull;
    for (const auto& entry : fs::recursive_directory_iterator(src, fs::directory_options::skip_permission_denied, ec)) {
        if (entry.is_symlink(ec)) continue;
        const fs::path rel = fs::relative(entry.path(), src, ec);
        if (ec || rel.empty()) continue;
        const fs::path target = dst / rel;
        if (entry.is_directory(ec)) {
            fs::create_directories(target, ec);
        } else if (entry.is_regular_file(ec)) {
            if (fs::exists(target, ec)) continue;
            const auto sz = entry.file_size(ec);
            if (ec || sz > kMaxCopyBytes) continue;
            fs::create_directories(target.parent_path(), ec);
            fs::copy_file(entry.path(), target, fs::copy_options::skip_existing, ec);
        }
    }
    return true;
}

}  // namespace

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

LauncherBridge::LauncherBridge(LauncherContext ctx) : ctx_(std::move(ctx)) {}

LauncherBridge::~LauncherBridge() {
    CancelShaderBake();
    CancelThdSignIn();
    if (bake_thread_.joinable()) bake_thread_.join();
    if (upd_thread_.joinable()) upd_thread_.join();
    if (thd_thread_.joinable()) thd_thread_.join();
    if (thd_check_thread_.joinable()) thd_check_thread_.join();
    if (started_coop_server_.load() && !launched_game_.load()) {
        StopCoopServer();
    }
}

bool LauncherBridge::IsValidGameDir(const fs::path& p) const {
    if (p.empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(p / "eboot.bin", ec) &&
           fs::is_directory(p / "dvdroot_ps4", ec);
}

fs::path LauncherBridge::NormalizePickedGameDir(const fs::path& raw) const {
    if (raw.empty()) return {};
    std::error_code ec;
    fs::path p = fs::weakly_canonical(raw, ec);
    if (ec || p.empty()) p = raw;

    if (IsValidGameDir(p)) return p;
    // User clicked inside dvdroot_ps4 or another immediate subfolder of CUSA*
    if (p.has_parent_path() && IsValidGameDir(p.parent_path())) {
        return p.parent_path();
    }
    // User selected a parent folder containing CUSA* / game / uroot (e.g. /mnt/SSD2/testBB)
    static const char* const kKnownNames[] = {
        "CUSA03173", "CUSA03179", "CUSA03014", "CUSA03023",
        "CUSA00900", "CUSA00207", "CUSA00208", "CUSA00299", "CUSA01363",
        "game", "uroot", "app0"
    };
    for (const char* name : kKnownNames) {
        fs::path c = p / name;
        if (IsValidGameDir(c)) return c;
    }
    // Depth-1 scan of immediate child folders
    for (const auto& entry : fs::directory_iterator(p, fs::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_directory(ec)) continue;
        const std::string fn = entry.path().filename().string();
        if (fn.empty() || fn[0] == '.') continue;
        if (IsValidGameDir(entry.path())) return entry.path();
        for (const char* name : kKnownNames) {
            fs::path c = entry.path() / name;
            if (IsValidGameDir(c)) return c;
        }
    }
    return {};
}

fs::path LauncherBridge::ResolveGameDir() const {
    const std::string saved = ReadIniValue("game_dir");
    if (!saved.empty()) {
        fs::path norm = NormalizePickedGameDir(saved);
        if (!norm.empty()) return norm;
    }

    if (const char* env = std::getenv("BB_GAME_DIR")) {
        if (*env) {
            fs::path norm = NormalizePickedGameDir(env);
            if (!norm.empty()) return norm;
        }
    }

    static const char* const kKnownNames[] = {
        "CUSA03173", "CUSA03179", "CUSA03014", "CUSA03023",
        "CUSA00900", "CUSA00207", "CUSA00208", "CUSA00299", "CUSA01363",
        "game", "uroot", "app0"
    };
    auto is_ignored_dir = [](const std::string& fn) {
        return fn.empty() || fn[0] == '.' || fn == "out" || fn == "bin" || fn == "logs" ||
               fn == "user" || fn == "patches" || fn == "scripts" || fn == "gpu" ||
               fn == "mods" || fn == "launcher" || fn == "launcher_v2" || fn == "data" ||
               fn == "fsr4_shaders" || fn == "licenses" || fn == "server" || fn == "online" ||
               fn == "tools" || fn == "dantelion_gx" || fn == "third_party" ||
               fn == "build_gpu" || fn == "build_win32_gpu";
    };

    // Walk up to 3 parent levels: ./, ../, ../../, ../../../
    std::error_code ec;
    fs::path cur = fs::weakly_canonical(ctx_.package_dir, ec);
    if (ec || cur.empty()) cur = ctx_.package_dir;

    std::vector<fs::path> roots;
    for (int depth = 0; depth <= 3; ++depth) {
        if (cur.empty()) break;
        roots.push_back(cur);
        fs::path next = cur.parent_path();
        if (next == cur) break;
        cur = next;
    }

    // Fast pass 1: check well-known folder names at each ancestor level
    for (const auto& root : roots) {
        for (const char* name : kKnownNames) {
            fs::path c = root / name;
            if (IsValidGameDir(c)) return c;
        }
        for (const char* name : kKnownNames) {
            fs::path c = root / "Bloodborne" / name;
            if (IsValidGameDir(c)) return c;
        }
    }

    // Fast pass 2: scan immediate sibling folders at each ancestor level (depth 1 + known sub)
    for (const auto& root : roots) {
        std::error_code it_ec;
        for (const auto& entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, it_ec)) {
            if (!entry.is_directory(it_ec)) continue;
            const std::string fn = entry.path().filename().string();
            if (is_ignored_dir(fn)) continue;
            if (IsValidGameDir(entry.path())) return entry.path();
            for (const char* name : kKnownNames) {
                fs::path c = entry.path() / name;
                if (IsValidGameDir(c)) return c;
            }
        }
    }
    return saved.empty() ? fs::path{} : fs::path(saved);
}

bool LauncherBridge::IsManagedByRecompLauncher() {
    const char* env = std::getenv("RECOMPLAUNCHER");
    return env && std::strcmp(env, "1") == 0;
}

fs::path LauncherBridge::ResolveDataDir() const {
    if (const char* env = std::getenv("BB_DATA_DIR"); env && *env) {
        return fs::path(env);
    }
    if (const char* env = std::getenv("RECOMPLAUNCHER_DATA"); env && *env) {
        return fs::path(env);
    }
    return ctx_.package_dir;
}

fs::path LauncherBridge::ResolveUserDir() const {
    if (const char* env = std::getenv("BB_USER_DIR")) {
        if (*env) return fs::path(env);
    }
    return ResolveDataDir() / "user";
}

fs::path LauncherBridge::ResolveModsDir(bool* is_custom, bool* configured_missing) const {
    if (is_custom) *is_custom = false;
    if (configured_missing) *configured_missing = false;
    std::error_code ec;
    if (const char* env = std::getenv("BB_MODS_DIR"); env && *env) {
        fs::path p = PathFromUtf8(env);
        if (fs::is_directory(p, ec)) {
            if (is_custom) *is_custom = true;
            return p;
        }
    }
    const std::string cfg = ReadIniValue("mods_dir");
    if (!cfg.empty()) {
        fs::path p = PathFromUtf8(cfg);
        if (fs::is_directory(p, ec)) {
            if (is_custom) *is_custom = true;
            return p;
        }
        if (configured_missing) *configured_missing = true;
    }
    return ResolveDataDir() / "mods";
}

void LauncherBridge::InvalidateModsOverlay() const {
    // Force fresh launch preparation so mod toggles or external mods_dir changes take effect
    // immediately on next launch, and clean up stale out/mod-game-* symlink/junction overlays
    // right away (refs #43, #57).
    std::error_code ec;
    const fs::path out_dir = ResolveDataDir() / "out";
    fs::remove(out_dir / "launch_env.txt", ec);
    fs::remove(out_dir / "launch-manifest.json", ec);
    auto remove_overlay_safe = [&](auto&& self, const fs::path& p) -> void {
        std::error_code lec;
        const auto st = fs::symlink_status(p, lec);
        if (lec || !fs::exists(st)) return;
        if (fs::is_symlink(st)) {
            fs::remove(p, lec);
            return;
        }
#ifdef _WIN32
        const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryW(p.wstring().c_str());
            } else {
                DeleteFileW(p.wstring().c_str());
            }
            return;
        }
#endif
        if (fs::is_directory(st)) {
            for (const auto& entry : fs::directory_iterator(p, lec)) {
                self(self, entry.path());
            }
        }
        fs::remove(p, lec);
    };
    if (fs::is_directory(out_dir, ec)) {
        for (const auto& entry : fs::directory_iterator(out_dir, ec)) {
            const std::string fn = PathToUtf8(entry.path().filename());
            if (fn.rfind("mod-game-", 0) == 0) {
                remove_overlay_safe(remove_overlay_safe, entry.path());
            }
        }
    }
}

void LauncherBridge::SetCustomModsDir(const std::string& utf8_dir) const {
    if (utf8_dir.empty()) {
        WriteIniValue("mods_dir", "");
        InvalidateModsOverlay();
        return;
    }
    std::error_code ec;
    fs::path p = PathFromUtf8(utf8_dir);
    fs::path canon = fs::weakly_canonical(p, ec);
    if (!ec && !canon.empty()) p = canon;
    if (fs::is_directory(p, ec)) {
        WriteIniValue("mods_dir", PathToUtf8(p));
        InvalidateModsOverlay();
    }
}

std::string LauncherBridge::ReadIniValue(const std::string& key, const std::string& fallback) const {
    const fs::path ini = ResolveDataDir() / "bbport.ini";
    std::ifstream f(ini);
    if (!f) return fallback;
    std::string line;
    while (std::getline(f, line)) {
        std::string t = Trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = Trim(t.substr(0, eq));
        if (k == key) return Trim(t.substr(eq + 1));
    }
    return fallback;
}

void LauncherBridge::WriteIniValue(const std::string& key, const std::string& value) const {
    const fs::path ini = ResolveDataDir() / "bbport.ini";
    std::vector<std::string> lines;
    bool updated = false;
    {
        std::ifstream f(ini);
        std::string line;
        while (std::getline(f, line)) {
            std::string t = Trim(line);
            size_t eq = t.find('=');
            if (!t.empty() && t[0] != '#' && t[0] != ';' && t[0] != '[' && eq != std::string::npos) {
                std::string k = Trim(t.substr(0, eq));
                if (k == key) {
                    lines.push_back(key + "=" + value);
                    updated = true;
                    continue;
                }
            }
            lines.push_back(line);
        }
    }
    if (!updated) lines.push_back(key + "=" + value);
    std::ofstream out(ini, std::ios::trunc);
    for (const auto& l : lines) out << l << "\n";
}

int LauncherBridge::CountCachedShaders(const fs::path& user_dir) const {
    const fs::path cache_root = user_dir / "cache";
    std::error_code ec;
    if (!fs::is_directory(cache_root, ec)) return 0;
    int base_spv = 0;
    for (const auto& entry : fs::recursive_directory_iterator(cache_root, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".spv") continue;
        const std::string fn = entry.path().filename().string();
        if (fn.rfind("opt", 0) == 0) continue;
        ++base_spv;
    }
    return (std::min)(base_spv, 5761);
}

ShaderRecipeStats LauncherBridge::ReadRecipeCatalogStats() const {
    const fs::path bbrc_path = ctx_.package_dir / "data" / "shader_recipes.bbrc";
    std::error_code ec;
    if (!fs::is_regular_file(bbrc_path, ec)) {
        return {};
    }
    const uintmax_t fsize = fs::file_size(bbrc_path, ec);
    if (ec || fsize < 16u || fsize > 64u * 1024u * 1024u) {
        return {};
    }
    const auto mtime = fs::last_write_time(bbrc_path, ec);

    {
        std::lock_guard<std::mutex> lk(recipe_mu_);
        if (recipe_cache_valid_ && recipe_cache_size_ == fsize && recipe_cache_mtime_ == mtime) {
            return recipe_cache_stats_;
        }
    }

    std::ifstream f(bbrc_path, std::ios::binary);
    if (!f) return {};
    std::vector<uint8_t> raw(static_cast<size_t>(fsize));
    if (!f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()))) {
        return {};
    }

    auto read_le32 = [](const uint8_t* p) -> uint32_t {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
               (uint32_t(p[3]) << 24);
    };

    std::vector<uint8_t> inflated;
    const uint8_t* stream = nullptr;
    size_t stream_len = 0;

    if (std::memcmp(raw.data(), "BBRC", 4) == 0) {
        stream = raw.data() + 16u;
        stream_len = raw.size() - 16u;
    } else if (std::memcmp(raw.data(), "BBRZ", 4) == 0) {
        if (raw.size() < 26u) return {};
        const uint32_t expected_len = read_le32(raw.data() + 16u);
        if (expected_len == 0u || expected_len > 64u * 1024u * 1024u) return {};
        if (!InflateZlibStream(raw.data() + 20u, raw.size() - 20u, inflated, expected_len) ||
            inflated.size() < expected_len) {
            return {};
        }
        stream = inflated.data();
        stream_len = expected_len;
    } else {
        return {};
    }

    ShaderRecipeStats stats{};
    size_t pos = 0;
    while (pos + 12u <= stream_len) {
        const uint8_t kind = stream[pos];
        const uint32_t payload_bytes = read_le32(stream + pos + 4u);
        pos += 12u;
        if (payload_bytes == 0u || pos + payload_bytes > stream_len) break;
        pos += payload_bytes;
        if (kind == 1u) {
            ++stats.stages;
        } else if (kind == 2u) {
            ++stats.gfx_psos;
        } else if (kind == 3u) {
            ++stats.cs_psos;
        }
    }
    stats.total = stats.stages + stats.gfx_psos + stats.cs_psos;

    {
        std::lock_guard<std::mutex> lk(recipe_mu_);
        recipe_cache_valid_ = true;
        recipe_cache_size_ = fsize;
        recipe_cache_mtime_ = mtime;
        recipe_cache_stats_ = stats;
    }
    return stats;
}

std::string LauncherBridge::ReadVersionTag() const {
    const fs::path vf = ctx_.package_dir / ".bbport-version.json";
    std::ifstream f(vf);
    if (!f) return "v1.2.8";
    std::stringstream ss;
    ss << f.rdbuf();
    std::string tag = ExtractJsonField(ss.str(), "tag");
    return tag.empty() ? "v1.2.8" : tag;
}

std::string LauncherBridge::ResolveUpdateChannel() const {
    std::string ch = ToLowerAscii(Trim(ReadIniValue("update_channel", "")));
    if (ch == "stable" || ch == "beta") return ch;
    const std::string tag = ToLowerAscii(ReadVersionTag());
    if (tag.find("-beta") != std::string::npos || tag.find("-rc") != std::string::npos ||
        tag.find("-alpha") != std::string::npos) {
        return "beta";
    }
    return "stable";
}

std::string LauncherBridge::BuildModsJson() const {
    bool is_custom = false;
    const fs::path mods_dir = ResolveModsDir(&is_custom, nullptr);
    const std::string cfg_raw = ReadFileToString(ResolveDataDir() / "mods.json");
    const auto disabled_vec = ExtractJsonStringArray(cfg_raw, "disabled");
    const std::set<std::string> disabled_set(disabled_vec.begin(), disabled_vec.end());

    std::error_code ec;
    std::unordered_map<std::string, bool> mod_map;
    if (fs::is_directory(mods_dir, ec)) {
        if (HasDirectDvdrootChild(mods_dir)) {
            std::string name = PathToUtf8(mods_dir.filename());
            if (!name.empty()) {
                mod_map[name] = (disabled_set.count(name) == 0);
            }
        } else {
            for (const auto& entry : fs::directory_iterator(mods_dir, ec)) {
                if (!entry.is_directory(ec)) continue;
                std::string name = PathToUtf8(entry.path().filename());
                if (name.empty() || name[0] == '.') continue;
                const bool suffix_disabled = EndsWithAsciiCi(name, ".disabled") && name.size() > 9;
                if (suffix_disabled) {
                    if (is_custom) {
                        // Never touch or expose legacy .disabled folders inside shared external
                        // directories — mods.py skips them and we must not rename foreign folders.
                        continue;
                    }
                    std::string display = name.substr(0, name.size() - 9);
                    if (mod_map.find(display) == mod_map.end()) {
                        mod_map[display] = false;
                    }
                    continue;
                }
                mod_map[name] = (disabled_set.count(name) == 0);
            }
        }
    }
    std::vector<std::pair<std::string, bool>> mods(mod_map.begin(), mod_map.end());
    std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) {
        const std::string la = ToLowerAscii(a.first);
        const std::string lb = ToLowerAscii(b.first);
        return la != lb ? la < lb : a.first < b.first;
    });
    std::string out = "[";
    for (size_t i = 0; i < mods.size(); ++i) {
        if (i > 0) out += ",";
        out += "{\"name\":\"" + JsonEscape(mods[i].first) + "\",\"enabled\":" +
               (mods[i].second ? "true" : "false") + "}";
    }
    out += "]";
    return out;
}

void LauncherBridge::ToggleMod(const std::string& mod_name, bool enabled) const {
    if (mod_name.empty() || mod_name.find('/') != std::string::npos ||
        mod_name.find('\\') != std::string::npos || mod_name.find("..") != std::string::npos) {
        return;
    }
    bool is_custom = false;
    const fs::path mods_dir = ResolveModsDir(&is_custom, nullptr);
    const fs::path cfg_path = ResolveDataDir() / "mods.json";
    const std::string cfg_raw = ReadFileToString(cfg_path);
    const auto order = ExtractJsonStringArray(cfg_raw, "order");
    const auto disabled_vec = ExtractJsonStringArray(cfg_raw, "disabled");
    std::set<std::string> disabled(disabled_vec.begin(), disabled_vec.end());

    // Store enabled/disabled toggles non-destructively in our local data/mods.json so shared
    // external mod folders (used across multiple Bloodborne ports) are NEVER modified or renamed
    // on disk (refs #57). When re-enabling a legacy local `*.disabled` folder, cleanly migrate it
    // back to its original folder name once.
    std::error_code ec;
    if (enabled) {
        disabled.erase(mod_name);
        if (!is_custom) {
            const fs::path active = mods_dir / PathFromUtf8(mod_name);
            const fs::path inactive = mods_dir / PathFromUtf8(mod_name + ".disabled");
            if (fs::is_directory(inactive, ec) && !fs::exists(active, ec)) {
                fs::rename(inactive, active, ec);
            }
        }
    } else {
        disabled.insert(mod_name);
    }
    WriteModsJsonConfig(cfg_path, order, disabled);
    InvalidateModsOverlay();
}

bool LauncherBridge::ClearShaderCache() const {
    const fs::path cache_root = ResolveUserDir() / "cache";
    std::error_code ec;
    if (!fs::is_directory(cache_root, ec)) return true;
    for (const auto& entry : fs::directory_iterator(cache_root, ec)) {
        const auto fn = entry.path().filename();
        if (fn == "ui_sfx" || fn == "ui_assets" || fn == "webview2") continue;
        fs::remove_all(entry.path(), ec);
    }
    return true;
}

bool LauncherBridge::ResetGraphicsSafeMode() const {
    WriteIniValue("output_res", "auto");
    WriteIniValue("window_mode", "borderless");
    WriteIniValue("upscaler", "off");
    WriteIniValue("aa_mode", "off");
    WriteIniValue("fps_limit", "60");
    WriteIniValue("ssao_quality", "0");
    WriteIniValue("ssr_quality", "0");
    WriteIniValue("contact_shadows", "0");
    WriteIniValue("true_black_hdr", "0");
    WriteIniValue("ui_upscale", "1");
    return true;
}

bool LauncherBridge::OpenSystemFolder(const std::string& which) const {
    const fs::path data_dir = ResolveDataDir();
    fs::path target = data_dir;
    bool create_if_missing = true;
    if (which == "mods") {
        bool is_custom = false;
        target = ResolveModsDir(&is_custom, nullptr);
        create_if_missing = !is_custom;
    } else if (which == "saves") {
        target = ResolveUserDir() / "savedata";
    } else if (which == "logs") {
        target = data_dir / "logs";
    }
    std::error_code ec;
    if (create_if_missing) {
        fs::create_directories(target, ec);
    }
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", target.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    SpawnDetached({"xdg-open", target.string()}, ctx_.package_dir);
#endif
    return true;
}

bool LauncherBridge::OpenExternalUrl(const std::string& url) const {
    const std::string trimmed = Trim(url);
    if (trimmed.rfind("https://", 0) != 0 && trimmed.rfind("http://", 0) != 0) {
        return false;
    }
    for (unsigned char c : trimmed) {
        if (c < 0x21 || c == 0x7f || c == '"' || c == '\'' || c == '<' || c == '>') {
            return false;
        }
    }
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", Utf8ToWide(trimmed).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    SpawnDetached({"xdg-open", trimmed}, ctx_.package_dir);
#endif
    return true;
}

fs::path LauncherBridge::ResolveDebugEnvPath() const {
    return ResolveUserDir() / "debug_env.txt";
}

std::string LauncherBridge::ReadDebugEnvRaw() const {
    const fs::path p = ResolveDebugEnvPath();
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return {};
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void LauncherBridge::WriteDebugEnvRaw(const std::string& raw) const {
    const fs::path p = ResolveDebugEnvPath();
    std::error_code ec;
    if (Trim(raw).empty()) {
        fs::remove(p, ec);
        return;
    }
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (f) {
        f.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    }
}

namespace {

std::string NormalizeGameTextLang(const std::string& raw) {
    static constexpr const char* kValid[] = {
        "auto", "jajp", "engb", "frfr", "itit", "dede", "eses", "esar",
        "ptbr", "enus", "nlnl", "plpl", "ruru", "dadk", "nono", "fifi",
        "svse", "trtr", "ptpt", "zhtw", "kokr", "zhcn",
    };
    for (const char* v : kValid) {
        if (raw == v) return raw;
    }
    return "auto";
}

std::string NormalizeGameVoiceLang(const std::string& raw) {
    static constexpr const char* kValid[] = {
        "auto", "jajp", "engb", "frfr", "itit", "dede", "eses", "esar", "ptbr",
    };
    for (const char* v : kValid) {
        if (raw == v) return raw;
    }
    return "auto";
}

bool IsSupportedLauncherLang(const std::string& lang) {
    static constexpr const char* kLangs[] = {
        "en", "ru", "de", "fr", "es", "it", "pt-BR", "pt-PT",
        "pl", "tr", "ja", "ko", "zh-CN", "zh-TW",
    };
    for (const char* code : kLangs) {
        if (lang == code) return true;
    }
    return false;
}

std::string LauncherLangToGameCode(const std::string& lang) {
    struct MapEntry { const char* ui; const char* game; };
    static constexpr MapEntry kMap[] = {
        {"en", "enus"},   {"ru", "ruru"},   {"de", "dede"},   {"fr", "frfr"},
        {"es", "eses"},   {"it", "itit"},   {"pt-BR", "ptbr"},{"pt-PT", "ptpt"},
        {"pl", "plpl"},   {"tr", "trtr"},   {"ja", "jajp"},   {"ko", "kokr"},
        {"zh-CN", "zhcn"},{"zh-TW", "zhtw"},
    };
    for (const auto& e : kMap) {
        if (lang == e.ui) return e.game;
    }
    return {};
}

int GameLangCodeToOrbis(const std::string& code) {
    struct MapEntry { const char* code; int orbis; };
    static constexpr MapEntry kMap[] = {
        {"jajp", 0},  {"enus", 1},  {"frfr", 2},  {"eses", 3},  {"dede", 4},
        {"itit", 5},  {"nlnl", 6},  {"ptpt", 7},  {"ruru", 8},  {"kokr", 9},
        {"zhtw", 10}, {"zhcn", 11}, {"fifi", 12}, {"svse", 13}, {"dadk", 14},
        {"nono", 15}, {"plpl", 16}, {"ptbr", 17}, {"engb", 18}, {"trtr", 19},
        {"esar", 20},
    };
    for (const auto& e : kMap) {
        if (code == e.code) return e.orbis;
    }
    return 1; // Default English (US)
}

} // namespace

std::string LauncherBridge::BuildDebugEnvCatalogJson() const {
    static const std::string kCatalogJson = [] {
        std::ostringstream os;
        os << "{\"vars\":[";
        for (size_t i = 0; i < std::size(kKnownBbEnvVars); ++i) {
            if (i > 0) os << ",";
            os << "{\"name\":\"" << JsonEscape(kKnownBbEnvVars[i].name)
               << "\",\"kind\":\"" << JsonEscape(kKnownBbEnvVars[i].kind)
               << "\",\"desc\":\"" << JsonEscape(kKnownBbEnvVars[i].desc) << "\"}";
        }
        os << "]}";
        return os.str();
    }();
    return kCatalogJson;
}

bool LauncherBridge::LaunchGameProcess() const {
    const fs::path game_dir = ResolveGameDir();
    const bool has_valid = IsValidGameDir(game_dir);
    if (has_valid) {
        auto u8g = game_dir.u8string();
        std::string gstr(reinterpret_cast<const char*>(u8g.data()), u8g.size());
        if (ReadIniValue("game_dir") != gstr) {
            WriteIniValue("game_dir", gstr);
        }
        ResolveAndSyncDlc(game_dir, ResolveUserDir());
    }

    // Collect strictly validated BB_* debug overrides (unrecognized / typo entries are ignored).
    std::vector<std::pair<std::string, std::string>> debug_env;
    if (ReadIniValue("launcher_debug_env_enabled", "1") != "0") {
        debug_env = ParseDebugEnvText(ReadDebugEnvRaw()).valid_overrides;
    }

    // Ensure BB_LANGUAGE matches the active game text language (or follows launcher_lang when Auto),
    // unless the user explicitly forced BB_LANGUAGE in Debug Launch Env.
    bool has_debug_lang = false;
    for (const auto& [k, _] : debug_env) {
        if (k == "BB_LANGUAGE") {
            has_debug_lang = true;
            break;
        }
    }
    if (!has_debug_lang) {
        std::string effective_game_lang = NormalizeGameTextLang(ReadIniValue("game_text_language", "auto"));
        if (effective_game_lang == "auto") {
            const std::string ui_lang = ReadIniValue("launcher_lang", "");
            if (IsSupportedLauncherLang(ui_lang)) {
                effective_game_lang = LauncherLangToGameCode(ui_lang);
            }
        }
        if (!effective_game_lang.empty() && effective_game_lang != "auto") {
            debug_env.emplace_back("BB_LANGUAGE", std::to_string(GameLangCodeToOrbis(effective_game_lang)));
        }
    }

#ifdef _WIN32
    struct SavedWinEnv {
        std::wstring key;
        std::wstring prev;
        bool had_prev = false;
    };
    std::vector<SavedWinEnv> saved_env;
    saved_env.reserve(debug_env.size());
    if (has_valid) {
        SetEnvironmentVariableW(L"BB_GAME_DIR", game_dir.wstring().c_str());
    }
    for (const auto& [k, v] : debug_env) {
        SavedWinEnv s;
        s.key = Utf8ToWide(k);
        DWORD needed = GetEnvironmentVariableW(s.key.c_str(), nullptr, 0);
        if (needed > 0) {
            s.prev.resize(needed);
            DWORD got = GetEnvironmentVariableW(s.key.c_str(), s.prev.data(), needed);
            s.prev.resize(got);
            s.had_prev = true;
        }
        saved_env.push_back(std::move(s));
        SetEnvironmentVariableW(saved_env.back().key.c_str(), Utf8ToWide(v).c_str());
    }
    const fs::path exe = ctx_.package_dir / "Bloodborne.exe";
    auto u8 = exe.u8string();
    std::string exe_utf8(reinterpret_cast<const char*>(u8.data()), u8.size());
    SpawnDetached({exe_utf8}, ctx_.package_dir);
    for (const auto& s : saved_env) {
        SetEnvironmentVariableW(s.key.c_str(), s.had_prev ? s.prev.c_str() : nullptr);
    }
#else
    const fs::path sh = ctx_.package_dir / "play.sh";
    if (has_valid || !debug_env.empty()) {
        std::vector<std::string> argv;
        argv.reserve(4 + debug_env.size());
        argv.emplace_back("/usr/bin/env");
        if (has_valid) {
            argv.emplace_back("BB_GAME_DIR=" + game_dir.string());
        }
        for (const auto& [k, v] : debug_env) {
            argv.emplace_back(k + "=" + v);
        }
        argv.emplace_back("/bin/bash");
        argv.emplace_back(sh.string());
        SpawnDetached(argv, ctx_.package_dir);
    } else {
        SpawnDetached({"/bin/bash", sh.string()}, ctx_.package_dir);
    }
#endif
    launched_game_.store(true);
    return true;
}

void LauncherBridge::StartShaderBake() {
    {
        std::lock_guard<std::mutex> lk(bake_mu_);
        if (bake_.running) return;
        bake_ = BakeProgress{};
        bake_.running = true;
        bake_.phase = "scanning";
    }
    if (bake_thread_.joinable()) bake_thread_.join();

    const fs::path game_dir = ResolveGameDir();
    const fs::path user_dir = ResolveUserDir();
    const fs::path pkg_dir = ctx_.package_dir;

    bake_thread_ = std::thread([this, game_dir, user_dir, pkg_dir]() {
        std::error_code ec;
        if (!IsValidGameDir(game_dir)) {
            std::lock_guard<std::mutex> lk(bake_mu_);
            bake_.running = false;
            bake_.error = "Game folder with eboot.bin not configured";
            return;
        }
        auto to_utf8 = [](const fs::path& p) -> std::string {
            auto u8 = p.u8string();
            return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
        };
#ifdef _WIN32
        fs::path probe = pkg_dir / "bin" / "Bloodborne.exe";
        if (!fs::is_regular_file(probe, ec)) probe = pkg_dir / "bin" / "bb-probe.exe";
        if (!fs::is_regular_file(probe, ec)) probe = pkg_dir / "out" / "bb-probe.exe";
#else
        fs::path probe = pkg_dir / "bin" / "bb-vulkan";
        if (!fs::is_regular_file(probe, ec)) probe = pkg_dir / "out" / "bb-vulkan";
        if (!fs::is_regular_file(probe, ec)) probe = pkg_dir / "bin" / "bb-probe";
        if (!fs::is_regular_file(probe, ec)) probe = pkg_dir / "out" / "bb-probe";
#endif
        if (!fs::is_regular_file(probe, ec)) {
            std::lock_guard<std::mutex> lk(bake_mu_);
            bake_.running = false;
            bake_.error = "Engine binary not found in bin/";
            return;
        }

        // Persist full shader-baker stdout/stderr to logs/prebake.log so fatal exits (e.g.
        // GPU driver crashes or 0xC0000409 aborts, Issue #31) always leave diagnostics in logs.zip.
        fs::path logs_dir = ResolveDataDir() / "logs";
        fs::create_directories(logs_dir, ec);
        std::ofstream bake_log(logs_dir / "prebake.log", std::ios::out | std::ios::trunc);
        if (bake_log) {
            bake_log << "=== Pre-Bake started: " << to_utf8(probe)
                     << " --bake-shaders \"" << to_utf8(game_dir) << "\" \"" << to_utf8(user_dir)
                     << "\" ===\n" << std::flush;
        }

        const fs::path inflight_path = user_dir / "cache" / "bake_inflight.txt";
        constexpr int kMaxRecoverAttempts = 16;
        int rc = 1;
        for (int attempt = 1; attempt <= kMaxRecoverAttempts; ++attempt) {
            rc = RunProcessStreaming(
                {to_utf8(probe), "--bake-shaders", to_utf8(game_dir), to_utf8(user_dir)},
                pkg_dir, &bake_pid_, [this, &bake_log](const std::string& line) {
                    if (bake_log) {
                        bake_log << line << '\n' << std::flush;
                    }
                    if (line.find("[BB-BAKE] PROGRESS") != std::string::npos) {
                        std::lock_guard<std::mutex> lk(bake_mu_);
                        auto s_pct = ExtractKvToken(line, "pct");
                        auto s_done = ExtractKvToken(line, "done");
                        auto s_tot = ExtractKvToken(line, "total");
                        auto s_ph = ExtractKvToken(line, "phase");
                        if (!s_pct.empty()) bake_.pct = std::atoi(s_pct.c_str());
                        if (!s_done.empty()) bake_.done = std::atoi(s_done.c_str());
                        if (!s_tot.empty()) bake_.total = std::atoi(s_tot.c_str());
                        if (!s_ph.empty()) bake_.phase = s_ph;
                    } else if (line.find("[BB-BAKE] DONE") != std::string::npos) {
                        std::lock_guard<std::mutex> lk(bake_mu_);
                        bake_.pct = 100;
                        bake_.finished = true;
                        bake_.phase = "done";
                        bake_.elapsed = ExtractKvToken(line, "elapsed_s");
                    } else if (line.find("[BB-BAKE] ERROR:") != std::string::npos) {
                        std::lock_guard<std::mutex> lk(bake_mu_);
                        bake_.error = line;
                    }
                });

            if (bake_log) {
                bake_log << "=== Pre-Bake attempt " << attempt << " exited with code " << rc
                         << " (hex 0x" << std::hex << static_cast<uint32_t>(rc) << std::dec
                         << ") ===\n" << std::flush;
            }
            if (rc == 0) {
                break;
            }
            {
                std::lock_guard<std::mutex> lk(bake_mu_);
                if (bake_.cancelled) {
                    break;
                }
            }
            // Self-healing driver-crash recovery (e.g. RTX 50-series Blackwell nvgpucomp64.dll
            // 0xC0000409 __fastfail, refs #31): if the baker left a bake_inflight.txt checkpoint,
            // log the exact crashing PSO hashes and immediately relaunch so the baker quarantines
            // only that PSO and resumes seamlessly from the checkpointed cache.
            std::string inflight_line;
            if (fs::exists(inflight_path, ec)) {
                std::ifstream inf(inflight_path);
                if (inf.is_open()) {
                    std::getline(inf, inflight_line);
                    while (!inflight_line.empty() &&
                           (inflight_line.back() == '\r' || inflight_line.back() == '\n')) {
                        inflight_line.pop_back();
                    }
                }
            }
            if (inflight_line.empty() || attempt >= kMaxRecoverAttempts) {
                break;
            }
            if (bake_log) {
                bake_log << "=== Driver crash on in-flight PSO (" << inflight_line
                         << ") — quarantining and resuming (attempt " << (attempt + 1) << "/"
                         << kMaxRecoverAttempts << ") ===\n" << std::flush;
            }
        }

        std::lock_guard<std::mutex> lk(bake_mu_);
        bake_.running = false;
        if (!bake_.cancelled && rc == 0) {
            bake_.pct = 100;
            bake_.finished = true;
        } else if (!bake_.cancelled && bake_.error.empty()) {
            bake_.error = "Shader baker exited with code " + std::to_string(rc) +
                          " (details saved to logs/prebake.log)";
        }
    });
}

void LauncherBridge::CancelShaderBake() {
    const int pid = bake_pid_.load();
    if (pid > 0) {
        {
            std::lock_guard<std::mutex> lk(bake_mu_);
            bake_.cancelled = true;
        }
#ifdef _WIN32
        if (HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid))) {
            TerminateProcess(hp, 1);
            CloseHandle(hp);
        }
#else
        kill(static_cast<pid_t>(pid), SIGTERM);
#endif
    }
}

void LauncherBridge::StartUpdateCheck() {
    if (IsManagedByRecompLauncher()) {
        std::lock_guard<std::mutex> lk(upd_mu_);
        upd_.checking = false;
        upd_.applying = false;
        upd_.checked = true;
        upd_.ok = true;
        upd_.up_to_date = true;
        upd_.local_tag = ReadVersionTag();
        upd_.remote_tag = upd_.local_tag;
        upd_.detail = "RecompLauncher keeps this up to date";
        upd_.error.clear();
        return;
    }
    const std::string channel = ResolveUpdateChannel();
    {
        std::lock_guard<std::mutex> lk(upd_mu_);
        if (upd_.checking || upd_.applying) return;
        upd_.checking = true;
        upd_.channel = channel;
        upd_.error.clear();
    }
    if (upd_thread_.joinable()) upd_thread_.join();

    const fs::path pkg_dir = ctx_.package_dir;
    const fs::path script = pkg_dir / "launcher" / "bbport_updater.py";

    upd_thread_ = std::thread([this, pkg_dir, script, channel]() {
        auto to_utf8 = [](const fs::path& p) -> std::string {
            auto u8 = p.u8string();
            return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
        };
        std::vector<std::string> cmd;
#ifdef _WIN32
        std::error_code ec;
        fs::path runner = pkg_dir / "bin" / "bb-helper.exe";
        if (!fs::is_regular_file(runner, ec)) runner = pkg_dir / "Bloodborne.exe";
        if (fs::is_regular_file(runner, ec)) {
            cmd = {to_utf8(runner), "--run-script", to_utf8(script), "--channel", channel,
                   "--check-json", to_utf8(pkg_dir)};
        } else {
            cmd = {"python", to_utf8(script), "--channel", channel, "--check-json",
                   to_utf8(pkg_dir)};
        }
#else
        cmd = {"python3", to_utf8(script), "--channel", channel, "--check-json", to_utf8(pkg_dir)};
#endif
        std::string last_json;
        const int rc = RunProcessStreaming(
            cmd, pkg_dir, nullptr, [&](const std::string& line) {
                if (!line.empty() && line.front() == '{') last_json = line;
            });
        std::lock_guard<std::mutex> lk(upd_mu_);
        upd_.checking = false;
        upd_.checked = true;
        if (rc == 0 && !last_json.empty()) {
            upd_.ok = ExtractJsonField(last_json, "ok") == "true";
            upd_.up_to_date = ExtractJsonField(last_json, "up_to_date") == "true";
            upd_.remote_tag = ExtractJsonField(last_json, "tag");
            if (upd_.remote_tag.empty()) upd_.remote_tag = ExtractJsonField(last_json, "remote_tag");
            upd_.local_tag = ExtractJsonField(last_json, "local_tag");
            if (upd_.local_tag.empty()) upd_.local_tag = ReadVersionTag();
            const std::string res_ch = ExtractJsonField(last_json, "channel");
            if (!res_ch.empty()) upd_.channel = res_ch;
            upd_.error = ExtractJsonField(last_json, "error");
        } else {
            upd_.ok = false;
            upd_.error = "Could not reach GitHub Releases";
        }
    });
}

void LauncherBridge::StartUpdateApply() {
    if (IsManagedByRecompLauncher()) {
        std::lock_guard<std::mutex> lk(upd_mu_);
        upd_.checking = false;
        upd_.applying = false;
        upd_.checked = true;
        upd_.ok = true;
        upd_.up_to_date = true;
        upd_.detail = "RecompLauncher keeps this up to date";
        upd_.error.clear();
        return;
    }
    const std::string channel = ResolveUpdateChannel();
    {
        std::lock_guard<std::mutex> lk(upd_mu_);
        if (upd_.applying || upd_.checking) return;
        upd_.applying = true;
        upd_.channel = channel;
        upd_.pct = 0;
        upd_.stage = "download";
        upd_.detail = "Starting update...";
        upd_.error.clear();
    }
    if (upd_thread_.joinable()) upd_thread_.join();

    const fs::path pkg_dir = ctx_.package_dir;
    const fs::path script = pkg_dir / "launcher" / "bbport_updater.py";

    upd_thread_ = std::thread([this, pkg_dir, script, channel]() {
        auto to_utf8 = [](const fs::path& p) -> std::string {
            auto u8 = p.u8string();
            return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
        };
        std::vector<std::string> cmd;
#ifdef _WIN32
        std::error_code ec;
        fs::path runner = pkg_dir / "bin" / "bb-helper.exe";
        if (!fs::is_regular_file(runner, ec)) runner = pkg_dir / "Bloodborne.exe";
        if (fs::is_regular_file(runner, ec)) {
            cmd = {to_utf8(runner), "--run-script", to_utf8(script), "--channel", channel,
                   "--apply-json", to_utf8(pkg_dir)};
        } else {
            cmd = {"python", to_utf8(script), "--channel", channel, "--apply-json",
                   to_utf8(pkg_dir)};
        }
#else
        cmd = {"python3", to_utf8(script), "--channel", channel, "--apply-json", to_utf8(pkg_dir)};
#endif
        std::string result_json;
        const int rc = RunProcessStreaming(
            cmd, pkg_dir, nullptr, [&](const std::string& line) {
                if (line.rfind("[UPD] ", 0) == 0) {
                    std::string rest = line.substr(6);
                    size_t p1 = rest.find('|');
                    size_t p2 = (p1 != std::string::npos) ? rest.find('|', p1 + 1) : std::string::npos;
                    std::lock_guard<std::mutex> lk(upd_mu_);
                    if (p1 != std::string::npos) {
                        upd_.pct = std::atoi(rest.substr(0, p1).c_str());
                        upd_.stage = (p2 != std::string::npos) ? rest.substr(p1 + 1, p2 - p1 - 1)
                                                               : rest.substr(p1 + 1);
                        if (p2 != std::string::npos) upd_.detail = rest.substr(p2 + 1);
                    }
                } else if (line.rfind("[UPD-RESULT] ", 0) == 0) {
                    result_json = line.substr(13);
                }
            });
        std::lock_guard<std::mutex> lk(upd_mu_);
        upd_.applying = false;
        if (rc == 0 && ExtractJsonField(result_json, "ok") == "true") {
            upd_.pct = 100;
            upd_.up_to_date = true;
            upd_.restart_needed = true;
            upd_.stage = "done";
        } else {
            upd_.error = ExtractJsonField(result_json, "error");
            if (upd_.error.empty()) upd_.error = "Update failed";
        }
    });
}

std::string LauncherBridge::BuildBakeJson() const {
    std::lock_guard<std::mutex> lk(bake_mu_);
    std::ostringstream os;
    os << "{\"running\":" << (bake_.running ? "true" : "false")
       << ",\"finished\":" << (bake_.finished ? "true" : "false")
       << ",\"cancelled\":" << (bake_.cancelled ? "true" : "false")
       << ",\"pct\":" << bake_.pct
       << ",\"done\":" << bake_.done
       << ",\"total\":" << bake_.total
       << ",\"phase\":\"" << JsonEscape(bake_.phase) << "\""
       << ",\"elapsed\":\"" << JsonEscape(bake_.elapsed) << "\""
       << ",\"error\":\"" << JsonEscape(bake_.error) << "\"}";
    return os.str();
}

std::string LauncherBridge::BuildUpdateJson() const {
    std::lock_guard<std::mutex> lk(upd_mu_);
    std::ostringstream os;
    const std::string eff_ch = upd_.channel.empty() ? ResolveUpdateChannel() : upd_.channel;
    os << "{\"checking\":" << (upd_.checking ? "true" : "false")
       << ",\"applying\":" << (upd_.applying ? "true" : "false")
       << ",\"checked\":" << (upd_.checked ? "true" : "false")
       << ",\"ok\":" << (upd_.ok ? "true" : "false")
       << ",\"upToDate\":" << (upd_.up_to_date ? "true" : "false")
       << ",\"managedByRecompLauncher\":" << (IsManagedByRecompLauncher() ? "true" : "false")
       << ",\"restartNeeded\":" << (upd_.restart_needed ? "true" : "false")
       << ",\"pct\":" << upd_.pct
       << ",\"channel\":\"" << JsonEscape(eff_ch) << "\""
       << ",\"remoteTag\":\"" << JsonEscape(upd_.remote_tag) << "\""
       << ",\"localTag\":\"" << JsonEscape(upd_.local_tag) << "\""
       << ",\"stage\":\"" << JsonEscape(upd_.stage) << "\""
       << ",\"detail\":\"" << JsonEscape(upd_.detail) << "\""
       << ",\"error\":\"" << JsonEscape(upd_.error) << "\"}";
    return os.str();
}

namespace {

std::string SanitizeThdServerUrl(const std::string& raw) {
    std::string out;
    for (unsigned char c : Trim(raw)) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == ':' || c == '/' || c == '_') {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && out.back() == '/') out.pop_back();
    if (out.size() > 160) out.resize(160);
    return out;
}

std::vector<std::string> BuildOnlinePyCommand(const fs::path& pkg_dir,
                                              const std::vector<std::string>& extra_args) {
    auto to_utf8 = [](const fs::path& p) -> std::string {
        auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    };
    const fs::path script = pkg_dir / "scripts" / "online.py";
    std::vector<std::string> cmd;
#ifdef _WIN32
    std::error_code ec;
    fs::path runner = pkg_dir / "bin" / "bb-helper.exe";
    if (!fs::is_regular_file(runner, ec)) runner = pkg_dir / "Bloodborne.exe";
    if (fs::is_regular_file(runner, ec)) {
        cmd = {to_utf8(runner), "--run-script", to_utf8(script)};
    } else {
        cmd = {"python", to_utf8(script)};
    }
#else
    cmd = {"python3", to_utf8(script)};
#endif
    for (const auto& a : extra_args) cmd.push_back(a);
    return cmd;
}

}  // namespace

void LauncherBridge::StartThdSignIn() {
    {
        std::lock_guard<std::mutex> lk(thd_mu_);
        if (thd_.signing_in) return;
        thd_.signing_in = true;
        thd_.cancelled = false;
        thd_.verify_url.clear();
        thd_.user_code.clear();
        thd_.error.clear();
    }
    if (thd_thread_.joinable()) thd_thread_.join();

    const fs::path pkg_dir = ctx_.package_dir;
    const std::string server = SanitizeThdServerUrl(ReadIniValue("thd_server", ""));

    thd_thread_ = std::thread([this, pkg_dir, server]() {
        std::error_code ec;
        if (!fs::is_regular_file(pkg_dir / "scripts" / "online.py", ec)) {
            std::lock_guard<std::mutex> lk(thd_mu_);
            thd_.signing_in = false;
            thd_.error = "scripts/online.py not found";
            return;
        }
        std::vector<std::string> args = {"thd-signin", "--machine"};
        if (!server.empty()) {
            args.push_back("--server");
            args.push_back(server);
        }
        const auto cmd = BuildOnlinePyCommand(pkg_dir, args);
        bool got_ok = false;
        std::string last_err;
        const int rc = RunProcessStreaming(
            cmd, pkg_dir, &thd_pid_, [this, &got_ok, &last_err](const std::string& line) {
                if (line.rfind("THD_CODE\t", 0) == 0) {
                    const size_t t1 = line.find('\t');
                    const size_t t2 = (t1 != std::string::npos) ? line.find('\t', t1 + 1) : std::string::npos;
                    if (t1 != std::string::npos && t2 != std::string::npos) {
                        const std::string url = Trim(line.substr(t1 + 1, t2 - t1 - 1));
                        const std::string code = Trim(line.substr(t2 + 1));
                        {
                            std::lock_guard<std::mutex> lk(thd_mu_);
                            thd_.verify_url = url;
                            thd_.user_code = code;
                        }
                        if (!url.empty()) {
                            OpenExternalUrl(url);
                        }
                    }
                } else if (line.rfind("THD_OK\t", 0) == 0) {
                    const size_t t1 = line.find('\t');
                    const size_t t2 = (t1 != std::string::npos) ? line.find('\t', t1 + 1) : std::string::npos;
                    if (t1 != std::string::npos && t2 != std::string::npos) {
                        const std::string online_id = Trim(line.substr(t1 + 1, t2 - t1 - 1));
                        const std::string token = Trim(line.substr(t2 + 1));
                        if (!online_id.empty() && !token.empty()) {
                            WriteIniValue("thd_online_id", online_id);
                            WriteIniValue("thd_token", token);
                            got_ok = true;
                        }
                    }
                } else if (line.rfind("THD_ERR\t", 0) == 0) {
                    last_err = Trim(line.substr(8));
                }
            });

        std::lock_guard<std::mutex> lk(thd_mu_);
        thd_.signing_in = false;
        thd_.verify_url.clear();
        thd_.user_code.clear();
        if (thd_.cancelled) {
            thd_.error.clear();
        } else if (!got_ok) {
            if (!last_err.empty()) {
                thd_.error = last_err;
            } else if (rc != 0) {
                thd_.error = "Sign-in failed (exit code " + std::to_string(rc) + ")";
            } else {
                thd_.error = "No token returned by server";
            }
        } else {
            thd_.error.clear();
        }
    });
}

void LauncherBridge::CancelThdSignIn() {
    const int pid = thd_pid_.load();
    {
        std::lock_guard<std::mutex> lk(thd_mu_);
        if (thd_.signing_in) {
            thd_.cancelled = true;
            thd_.verify_url.clear();
            thd_.user_code.clear();
        }
    }
    if (pid > 0) {
#ifdef _WIN32
        if (HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid))) {
            TerminateProcess(hp, 1);
            CloseHandle(hp);
        }
#else
        kill(static_cast<pid_t>(pid), SIGTERM);
#endif
    }
}

void LauncherBridge::SignOutThd() {
    CancelThdSignIn();
    WriteIniValue("thd_online_id", "");
    WriteIniValue("thd_token", "");
    std::lock_guard<std::mutex> lk(thd_mu_);
    thd_.error.clear();
    thd_.verify_url.clear();
    thd_.user_code.clear();
}

void LauncherBridge::StartThdCheck() {
    {
        std::lock_guard<std::mutex> lk(thd_mu_);
        if (thd_.checking) return;
        thd_.checking = true;
        thd_.check_done = false;
        thd_.check_ok = false;
        thd_.check_detail.clear();
    }
    if (thd_check_thread_.joinable()) thd_check_thread_.join();

    const fs::path pkg_dir = ctx_.package_dir;
    const std::string server = SanitizeThdServerUrl(ReadIniValue("thd_server", ""));

    thd_check_thread_ = std::thread([this, pkg_dir, server]() {
        std::vector<std::string> args = {"thd-check", "--machine"};
        if (!server.empty()) {
            args.push_back("--server");
            args.push_back(server);
        }
        const auto cmd = BuildOnlinePyCommand(pkg_dir, args);
        std::string last_json;
        const int rc = RunProcessStreaming(
            cmd, pkg_dir, nullptr, [&last_json](const std::string& line) {
                if (!line.empty() && line.front() == '{') last_json = line;
            });
        std::lock_guard<std::mutex> lk(thd_mu_);
        thd_.checking = false;
        thd_.check_done = true;
        if (rc == 0 && !last_json.empty()) {
            thd_.check_ok = (ExtractJsonField(last_json, "ok") == "true");
            thd_.check_detail = ExtractJsonField(last_json, "detail");
        } else {
            thd_.check_ok = false;
            thd_.check_detail = "Connection check failed";
        }
    });
}

std::string LauncherBridge::BuildThdJson() const {
    const std::string thd_id = ReadIniValue("thd_online_id", "");
    const std::string thd_tok = ReadIniValue("thd_token", "");
    const std::string thd_srv = SanitizeThdServerUrl(ReadIniValue("thd_server", ""));
    const bool signed_in = !thd_id.empty() && !thd_tok.empty();
    std::lock_guard<std::mutex> lk(thd_mu_);
    std::ostringstream os;
    os << "{\"signedIn\":" << (signed_in ? "true" : "false")
       << ",\"onlineId\":\"" << JsonEscape(signed_in ? thd_id : "") << "\""
       << ",\"server\":\"" << JsonEscape(thd_srv) << "\""
       << ",\"signingIn\":" << (thd_.signing_in ? "true" : "false")
       << ",\"verifyUrl\":\"" << JsonEscape(thd_.verify_url) << "\""
       << ",\"userCode\":\"" << JsonEscape(thd_.user_code) << "\""
       << ",\"error\":\"" << JsonEscape(thd_.error) << "\""
       << ",\"checking\":" << (thd_.checking ? "true" : "false")
       << ",\"checkDone\":" << (thd_.check_done ? "true" : "false")
       << ",\"checkOk\":" << (thd_.check_ok ? "true" : "false")
       << ",\"checkDetail\":\"" << JsonEscape(thd_.check_detail) << "\"}";
    return os.str();
}

fs::path LauncherBridge::FindCoopServerBinary() const {
    std::error_code ec;
#ifdef _WIN32
    const fs::path cands[] = {
        ctx_.package_dir / "server" / "bb-coop-server.exe",
        ctx_.package_dir / "bin" / "bb-coop-server.exe",
    };
#else
    const fs::path cands[] = {
        ctx_.package_dir / "server" / "bb-coop-server",
        ctx_.package_dir / "out" / "server" / "bb-coop-server",
    };
#endif
    for (const auto& p : cands) {
        if (fs::is_regular_file(p, ec)) return p;
    }
    return {};
}

fs::path LauncherBridge::StageCoopServerData(const fs::path& server_dir,
                                             const fs::path& user_dir) const {
    const fs::path data_dir = user_dir / "coop_server_data";
    std::error_code ec;
    fs::create_directories(data_dir, ec);
    for (const char* fn : {"worlds.cfg", "scoreboards.cfg"}) {
        const fs::path src = server_dir / fn;
        const fs::path dst = data_dir / fn;
        if (fs::is_regular_file(src, ec) && !fs::is_regular_file(dst, ec)) {
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        }
    }
    for (const char* sub : {"data", "backend"}) {
        const fs::path src = server_dir / sub;
        const fs::path dst = data_dir / sub;
        if (fs::is_directory(src, ec)) {
            fs::copy(src, dst,
                     fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        }
    }
    const fs::path cfg = data_dir / "shadnet.cfg";
    if (!fs::is_regular_file(cfg, ec)) {
        const fs::path src_cfg = server_dir / "shadnet.cfg";
        if (fs::is_regular_file(src_cfg, ec)) {
            fs::copy_file(src_cfg, cfg, fs::copy_options::overwrite_existing, ec);
        } else {
            std::ofstream f(cfg);
            if (f) {
                f << "[General]\n"
                  << "Host=0.0.0.0\n"
                  << "UnsecuredPort=31313\n"
                  << "MatchingUdpPort=31314\n"
                  << "WebApiPort=31315\n"
                  << "StatsPort=31320\n"
                  << "BloodborneBackend=true\n"
                  << "BloodborneSeamlessCoop=true\n"
                  << "CheckServerBuild=false\n"
                  << "TcpLocalOnly=false\n"
                  << "MakeAccountsAtSignIn=true\n"
                  << "BackendPort=20443\n"
                  << "BackendFolder=./backend\n"
                  << "Hosted=false\n";
            }
        }
    }
    return data_dir;
}

bool LauncherBridge::StartCoopServer() const {
    if (IsTcpPortOpen("127.0.0.1", 31315, 100)) return true;
    const fs::path bin = FindCoopServerBinary();
    if (bin.empty()) return false;
    const fs::path data_dir = StageCoopServerData(bin.parent_path(), ResolveUserDir());
    const fs::path log_path = data_dir / "server.log";
    const fs::path pid_path = data_dir / "server.pid";
    long long child_pid = -1;

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE hLog = CreateFileW(log_path.wstring().c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = nullptr;
    }
    PROCESS_INFORMATION pi{};
    std::wstring cmd = QuoteWinArg(bin.wstring());
    std::wstring cwd_w = data_dir.wstring();
    BOOL ok = CreateProcessW(bin.wstring().c_str(), cmd.data(), nullptr, nullptr,
                             hLog != INVALID_HANDLE_VALUE ? TRUE : FALSE,
                             CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                             cwd_w.c_str(), &si, &pi);
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    if (!ok) return false;
    child_pid = static_cast<long long>(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    const fs::path srv_lib = bin.parent_path() / "lib";
    std::error_code ec;
    const bool has_srv_lib = fs::is_directory(srv_lib, ec);
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        int fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        setenv("QT_FORCE_STDERR_LOGGING", "1", 1);
        setenv("QT_LOGGING_RULES", "*.debug=false", 1);
        if (has_srv_lib) {
            const char* prev = std::getenv("LD_LIBRARY_PATH");
            std::string ld = srv_lib.string();
            if (prev && prev[0] != '\0') ld += ":" + std::string(prev);
            setenv("LD_LIBRARY_PATH", ld.c_str(), 1);
        }
        (void)chdir(data_dir.c_str());
        execl(bin.c_str(), bin.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    child_pid = static_cast<long long>(pid);
#endif

    if (child_pid > 0) {
        started_coop_server_.store(true);
        std::ofstream pf(pid_path);
        if (pf) pf << child_pid << "\n";
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
    while (std::chrono::steady_clock::now() < deadline) {
        if (IsTcpPortOpen("127.0.0.1", 31315, 80) && IsTcpPortOpen("127.0.0.1", 20443, 80)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    return IsTcpPortOpen("127.0.0.1", 31315, 100);
}

bool LauncherBridge::StopCoopServer() const {
    started_coop_server_.store(false);
    const fs::path pid_path = ResolveUserDir() / "coop_server_data" / "server.pid";
    long long pid_val = -1;
    {
        std::ifstream pf(pid_path);
        if (pf) pf >> pid_val;
    }
    if (pid_val > 0) {
#ifdef _WIN32
        HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid_val));
        if (hProc) {
            TerminateProcess(hProc, 0);
            CloseHandle(hProc);
        }
#else
        kill(static_cast<pid_t>(pid_val), SIGTERM);
#endif
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!IsTcpPortOpen("127.0.0.1", 31315, 50)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    if (IsTcpPortOpen("127.0.0.1", 31315, 60)) {
#ifdef _WIN32
        RunProcessStreaming({"taskkill", "/IM", "bb-coop-server.exe", "/F"},
                            ctx_.package_dir, nullptr, nullptr);
#else
        RunProcessStreaming({"pkill", "-x", "bb-coop-server"},
                            ctx_.package_dir, nullptr, nullptr);
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
#ifndef _WIN32
    if (pid_val > 0) {
        int st = 0;
        waitpid(static_cast<pid_t>(pid_val), &st, WNOHANG);
    }
#endif
    std::error_code ec;
    fs::remove(pid_path, ec);
    return !IsTcpPortOpen("127.0.0.1", 31315, 80);
}

std::string LauncherBridge::BuildCoopServerJson() const {
    const bool avail = !FindCoopServerBinary().empty();
    const bool running = IsTcpPortOpen("127.0.0.1", 31315, 80);
    const std::string lan_ip = DetectLanIp();
    std::ostringstream os;
    os << "{\"available\":" << (avail ? "true" : "false")
       << ",\"running\":" << (running ? "true" : "false")
       << ",\"lanIp\":\"" << JsonEscape(lan_ip) << "\"}";
    return os.str();
}

DlcInfo LauncherBridge::ResolveAndSyncDlc(const fs::path& game_dir,
                                          const fs::path& user_dir) const {
    DlcInfo info;
    if (!IsValidGameDir(game_dir)) return info;

    std::string tid;
    const auto sfo = ReadParamSfoStrings(game_dir);
    if (auto it = sfo.find("TITLE_ID"); it != sfo.end()) {
        tid = ToUpperAscii(it->second);
    }
    if (tid.empty()) {
        tid = ExtractCusaFromString(game_dir.filename().string());
    }
    info.title_id = tid;
    if (IsGotyTitleId(tid)) {
        info.status = "builtin";
        info.label = "SPEXPANSIONDLC03";
        return info;
    }

    std::error_code ec;
    const fs::path addcont_root = user_dir / "addcont";
    if (!tid.empty() && fs::is_directory(addcont_root / tid / "SPEXPANSIONDLC03", ec)) {
        info.status = "installed";
        info.label = "SPEXPANSIONDLC03";
        info.source = PathToUtf8(addcont_root / tid / "SPEXPANSIONDLC03");
        return info;
    }
    if (fs::is_directory(addcont_root, ec)) {
        for (const auto& tdir : fs::directory_iterator(addcont_root, fs::directory_options::skip_permission_denied, ec)) {
            if (!tdir.is_directory(ec)) continue;
            if (fs::is_directory(tdir.path() / "SPEXPANSIONDLC03", ec)) {
                info.status = "installed";
                info.label = "SPEXPANSIONDLC03";
                info.source = PathToUtf8(tdir.path() / "SPEXPANSIONDLC03");
                return info;
            }
        }
    }

    // Try explicit dlc_dir saved in bbport.ini or BB_DLC_DIR, then standard sibling / shadPS4 layouts.
    AddcontMatch match;
    bool found = false;
    const std::string saved_dlc = ReadIniValue("dlc_dir");
    if (!saved_dlc.empty()) {
        found = ScanAddcontContainer(PathFromUtf8(saved_dlc), tid, match);
    }
    if (!found) {
        if (const char* env_dlc = std::getenv("BB_DLC_DIR"); env_dlc && *env_dlc) {
            found = ScanAddcontContainer(PathFromUtf8(env_dlc), tid, match);
        }
    }
    if (!found) {
        std::vector<fs::path> parents;
        if (game_dir.has_parent_path()) parents.push_back(game_dir.parent_path());
        parents.push_back(game_dir);
        for (const auto& parent : parents) {
            if (found) break;
            for (const char* cname : {"addcont", "dlc", "addons"}) {
                if (ScanAddcontContainer(parent / cname, tid, match)) {
                    found = true;
                    break;
                }
            }
            if (found) break;
            if (ScanAddcontContainer(parent / "user" / "addcont", tid, match)) {
                found = true;
                break;
            }
            std::error_code it_ec;
            for (const auto& entry : fs::directory_iterator(parent, fs::directory_options::skip_permission_denied, it_ec)) {
                if (!entry.is_directory(it_ec)) continue;
                if (fs::equivalent(entry.path(), game_dir, it_ec)) continue;
                const std::string fn = entry.path().filename().string();
                if (fn.empty() || fn[0] == '.') continue;
                if (InspectAddcontDir(entry.path(), tid, match)) {
                    found = true;
                    break;
                }
                const std::string low = ToLowerAscii(fn);
                const bool dlc_named =
                    EndsWithAsciiCi(low, "-dlc") || EndsWithAsciiCi(low, "_dlc") ||
                    EndsWithAsciiCi(low, "-addcont") || EndsWithAsciiCi(low, "_addcont") ||
                    EndsWithAsciiCi(low, "-addon") || EndsWithAsciiCi(low, "_addon") ||
                    low.find("old hunter") != std::string::npos ||
                    low.find("old_hunter") != std::string::npos ||
                    low.find("old-hunter") != std::string::npos;
                if (dlc_named && ScanAddcontContainer(entry.path(), tid, match)) {
                    found = true;
                    break;
                }
            }
        }
    }
    // shadPS4 layout: <root>/games/CUSA00900 + <root>/user/addcont/CUSA00900/SPEXPANSIONDLC03
    if (!found && game_dir.has_parent_path() && game_dir.parent_path().has_parent_path()) {
        const fs::path gp = game_dir.parent_path().parent_path();
        if (ScanAddcontContainer(gp / "user" / "addcont", tid, match) ||
            ScanAddcontContainer(gp / "addcont", tid, match) ||
            ScanAddcontContainer(gp / "dlc", tid, match)) {
            found = true;
        }
    }

    if (found) {
        const fs::path dst = addcont_root / match.title_id / match.label;
        if (CopyAddcontTree(match.source, dst)) {
            info.status = "installed";
            info.label = match.label;
            info.source = PathToUtf8(dst);
            return info;
        }
    }

    info.status = "missing";
    return info;
}

bool LauncherBridge::TryIntegrateDlcFromDir(const fs::path& game_dir,
                                            const fs::path& user_dir,
                                            const fs::path& candidate_dir) const {
    if (!IsValidGameDir(game_dir) || candidate_dir.empty()) return false;
    std::string tid;
    const auto sfo = ReadParamSfoStrings(game_dir);
    if (auto it = sfo.find("TITLE_ID"); it != sfo.end()) tid = ToUpperAscii(it->second);
    if (tid.empty()) tid = ExtractCusaFromString(game_dir.filename().string());

    AddcontMatch match;
    if (!ScanAddcontContainer(candidate_dir, tid, match)) return false;
    const fs::path dst = user_dir / "addcont" / match.title_id / match.label;
    if (!CopyAddcontTree(match.source, dst)) return false;
    auto u8 = candidate_dir.u8string();
    WriteIniValue("dlc_dir", std::string(reinterpret_cast<const char*>(u8.data()), u8.size()));
    return true;
}

std::string LauncherBridge::BuildStateJson() const {
    const fs::path game_dir = ResolveGameDir();
    const bool valid = IsValidGameDir(game_dir);
    const fs::path user_dir = ResolveUserDir();
    const DlcInfo dlc = ResolveAndSyncDlc(game_dir, user_dir);
    const int shaders = CountCachedShaders(user_dir);
    const ShaderRecipeStats recipes = ReadRecipeCatalogStats();

    std::string lang = ReadIniValue("launcher_lang", "en");
    if (!IsSupportedLauncherLang(lang)) lang = "en";
    const std::string game_text_lang = NormalizeGameTextLang(ReadIniValue("game_text_language", "auto"));
    const std::string game_voice_lang = NormalizeGameVoiceLang(ReadIniValue("game_voice_language", "auto"));
    const bool sfx_on = ReadIniValue("launcher_sfx", "1") != "0";
    std::string sfx_vol = ReadIniValue("launcher_sfx_vol", "0.30");
    const bool bgm_on = ReadIniValue("launcher_bgm", "1") != "0";
    std::string bgm_vol = ReadIniValue("launcher_bgm_vol", "0.28");
    std::string bgm_track = ReadIniValue("launcher_bgm_track", "hunters_dream");
    if (bgm_track != "hunters_dream" && bgm_track != "omen") bgm_track = "hunters_dream";

    std::string online_pool = ReadIniValue("online_pool", "offline");
    if (online_pool == "seamless") online_pool = "yharnam_together";
    bool online_upnp = ReadIniValue("online_upnp", "1") != "0";
    const bool lamp_bonfire = ReadIniValue("lamp_bonfire_mode", "0") == "1";
    const bool urn_incense = ReadIniValue("urn_incense_fix", "0") == "1";

    std::string coop_mode = ReadIniValue("coop_mode", "host");
    if (coop_mode != "host" && coop_mode != "join") coop_mode = "host";
    std::string coop_ip = ReadIniValue("coop_server_ip", "127.0.0.1");
    if (coop_ip.empty()) coop_ip = "127.0.0.1";
    std::string coop_nick = ReadIniValue("coop_nickname", "");
    bool coop_no_glow = ReadIniValue("coop_no_phantom_glow", "1") != "0";
    const bool coop_srv_avail = !FindCoopServerBinary().empty();
    const bool coop_srv_running = IsTcpPortOpen("127.0.0.1", 31315, 80);
    const std::string coop_lan_ip = DetectLanIp();
    const std::vector<HostIpEntry> host_ips = EnumerateHostIps(coop_lan_ip);
    std::string coop_host_ip = ReadIniValue("coop_host_ip", "");

    std::ostringstream host_ips_json;
    host_ips_json << "[";
    for (size_t i = 0; i < host_ips.size(); ++i) {
        if (i > 0) host_ips_json << ",";
        host_ips_json << "{\"ip\":\"" << JsonEscape(host_ips[i].ip)
                      << "\",\"label\":\"" << JsonEscape(host_ips[i].label)
                      << "\",\"iface\":\"" << JsonEscape(host_ips[i].iface) << "\"}";
    }
    host_ips_json << "]";

    bool mods_dir_custom = false;
    bool mods_dir_missing = false;
    const fs::path mods_dir = ResolveModsDir(&mods_dir_custom, &mods_dir_missing);
    const std::string mods_dir_configured = ReadIniValue("mods_dir");

    const std::string debug_env_raw = ReadDebugEnvRaw();
    const bool debug_env_enabled = ReadIniValue("launcher_debug_env_enabled", "1") != "0";
    const ParsedDebugEnvResult debug_env_parsed = ParseDebugEnvText(debug_env_raw);

    std::ostringstream os;
    os << "{"
       << "\"gameDir\":\"" << JsonEscape(PathToUtf8(game_dir)) << "\","
       << "\"gameValid\":" << (valid ? "true" : "false") << ","
       << "\"gameTitleId\":\"" << JsonEscape(dlc.title_id) << "\","
       << "\"dlcStatus\":\"" << JsonEscape(dlc.status) << "\","
       << "\"dlcLabel\":\"" << JsonEscape(dlc.label) << "\","
       << "\"modsDir\":\"" << JsonEscape(PathToUtf8(mods_dir)) << "\","
       << "\"modsDirConfigured\":\"" << JsonEscape(mods_dir_configured) << "\","
       << "\"modsDirCustom\":" << (mods_dir_custom ? "true" : "false") << ","
       << "\"modsDirMissing\":" << (mods_dir_missing ? "true" : "false") << ","
       << "\"version\":\"" << JsonEscape(ReadVersionTag()) << "\","
       << "\"updateChannel\":\"" << JsonEscape(ResolveUpdateChannel()) << "\","
       << "\"managedByRecompLauncher\":" << (IsManagedByRecompLauncher() ? "true" : "false") << ","
       << "\"lang\":\"" << JsonEscape(lang) << "\","
       << "\"gameTextLang\":\"" << JsonEscape(game_text_lang) << "\","
       << "\"gameVoiceLang\":\"" << JsonEscape(game_voice_lang) << "\","
       << "\"sfxEnabled\":" << (sfx_on ? "true" : "false") << ","
       << "\"sfxVolume\":" << (sfx_vol.empty() ? "0.30" : sfx_vol) << ","
       << "\"bgmEnabled\":" << (bgm_on ? "true" : "false") << ","
       << "\"bgmVolume\":" << (bgm_vol.empty() ? "0.28" : bgm_vol) << ","
       << "\"bgmTrack\":\"" << JsonEscape(bgm_track) << "\","
       << "\"shaderCount\":" << shaders << ","
       << "\"shaderTotal\":5761,"
       << "\"recipeCount\":" << recipes.total << ","
       << "\"recipeStages\":" << recipes.stages << ","
       << "\"recipePsos\":" << (recipes.gfx_psos + recipes.cs_psos) << ","
       << "\"onlinePool\":\"" << JsonEscape(online_pool) << "\","
       << "\"onlineUpnp\":" << (online_upnp ? "true" : "false") << ","
       << "\"lampBonfireMode\":" << (lamp_bonfire ? "true" : "false") << ","
       << "\"urnIncenseFix\":" << (urn_incense ? "true" : "false") << ","
       << "\"coopMode\":\"" << JsonEscape(coop_mode) << "\","
       << "\"coopServerIp\":\"" << JsonEscape(coop_ip) << "\","
       << "\"coopHostIp\":\"" << JsonEscape(coop_host_ip) << "\","
       << "\"coopNickname\":\"" << JsonEscape(coop_nick) << "\","
       << "\"coopNoPhantomGlow\":" << (coop_no_glow ? "true" : "false") << ","
       << "\"coopLanIp\":\"" << JsonEscape(coop_lan_ip) << "\","
       << "\"coopHostIps\":" << host_ips_json.str() << ","
       << "\"coopServerAvailable\":" << (coop_srv_avail ? "true" : "false") << ","
       << "\"coopServerRunning\":" << (coop_srv_running ? "true" : "false") << ","
       << "\"thd\":" << BuildThdJson() << ","
       << "\"debugEnvRaw\":\"" << JsonEscape(debug_env_raw) << "\","
       << "\"debugEnvEnabled\":" << (debug_env_enabled ? "true" : "false") << ","
       << "\"debugEnvValidCount\":" << debug_env_parsed.valid_count << ","
       << "\"debugEnvInvalidCount\":" << debug_env_parsed.invalid_count << ","
       << "\"mods\":" << BuildModsJson()
       << "}";
    return os.str();
}

std::string LauncherBridge::BuildSfxJson() const {
    const fs::path game_dir = ResolveGameDir();
    const fs::path cache_dir = ResolveUserDir() / "cache";
    auto map = LoadOrExtractUiSfx(game_dir, cache_dir);
    std::string out = "{\"authentic\":" + std::string(map.empty() ? "false" : "true") + ",\"clips\":{";
    bool first = true;
    for (const auto& kv : map) {
        if (!first) out += ",";
        first = false;
        out += "\"" + JsonEscape(kv.first) + "\":\"" + kv.second + "\"";
    }
    out += "}}";
    return out;
}

std::string LauncherBridge::BuildHeroArtJson() const {
    const fs::path game_dir = ResolveGameDir();
    const fs::path cache_dir = ResolveUserDir() / "cache";
    const std::string url = LoadOrExtractHeroArtUrl(game_dir, cache_dir);
    if (url.empty()) {
        return "{\"authentic\":false,\"url\":\"\"}";
    }
    return "{\"authentic\":true,\"url\":\"" + JsonEscape(url) + "\"}";
}

std::string LauncherBridge::BuildGameFontJson() const {
    const fs::path game_dir = ResolveGameDir();
    const fs::path cache_dir = ResolveUserDir() / "cache";
    const std::string url = LoadOrExtractGameFontUrl(game_dir, cache_dir);
    if (url.empty()) {
        return "{\"authentic\":false,\"url\":\"\"}";
    }
    return "{\"authentic\":true,\"url\":\"" + JsonEscape(url) + "\"}";
}

std::string LauncherBridge::BuildBgmJson(const std::string& payload) const {
    const fs::path game_dir = ResolveGameDir();
    const fs::path cache_dir = ResolveUserDir() / "cache";
    std::string track = ExtractJsonField(payload, "track");
    if (track.empty()) track = ReadIniValue("launcher_bgm_track", "hunters_dream");
    const BgmTrackInfo info = LoadOrExtractBgmTrack(game_dir, cache_dir, track);
    if (!info.authentic) {
        return "{\"authentic\":false,\"url\":\"\",\"track\":\"" + JsonEscape(info.track_key) +
               "\",\"loopStart\":0,\"loopEnd\":0}";
    }
    std::ostringstream os;
    os << "{\"authentic\":true,\"track\":\"" << JsonEscape(info.track_key)
       << "\",\"url\":\"" << JsonEscape(info.url)
       << "\",\"loopStart\":" << info.loop_start_sec
       << ",\"loopEnd\":" << info.loop_end_sec << "}";
    return os.str();
}

std::string LauncherBridge::HandleCommand(const std::string& action, const std::string& payload) {
    if (action == "getState") return BuildStateJson();
    if (action == "getDebugEnvCatalog") return BuildDebugEnvCatalogJson();
    if (action == "setDebugEnv") {
        if (HasJsonKey(payload, "raw")) {
            WriteDebugEnvRaw(ExtractJsonField(payload, "raw"));
        }
        if (HasJsonKey(payload, "enabled")) {
            const std::string en = ExtractJsonField(payload, "enabled");
            if (en == "true" || en == "false") {
                WriteIniValue("launcher_debug_env_enabled", en == "true" ? "1" : "0");
            }
        }
        return BuildStateJson();
    }
    if (action == "getUiSfx") return BuildSfxJson();
    if (action == "getHeroArt") return BuildHeroArtJson();
    if (action == "getGameFont") return BuildGameFontJson();
    if (action == "getBgm") return BuildBgmJson(payload);
    if (action == "setGameLanguage") {
        if (HasJsonKey(payload, "text")) {
            const std::string text = NormalizeGameTextLang(ExtractJsonField(payload, "text"));
            WriteIniValue("game_text_language", text);
            if (text == "auto") {
                WriteIniValue("language", "");
            } else {
                WriteIniValue("language", std::to_string(GameLangCodeToOrbis(text)));
            }
        }
        if (HasJsonKey(payload, "voice")) {
            const std::string voice = NormalizeGameVoiceLang(ExtractJsonField(payload, "voice"));
            WriteIniValue("game_voice_language", voice);
        }
        return BuildStateJson();
    }
    if (action == "setUiPref") {
        const std::string lang = ExtractJsonField(payload, "lang");
        if (IsSupportedLauncherLang(lang)) {
            WriteIniValue("launcher_lang", lang);
            const std::string game_code = LauncherLangToGameCode(lang);
            if (!game_code.empty()) {
                WriteIniValue("game_text_language", game_code);
                WriteIniValue("language", std::to_string(GameLangCodeToOrbis(game_code)));
            }
        }
        const std::string sfx = ExtractJsonField(payload, "sfxEnabled");
        if (sfx == "true" || sfx == "false") WriteIniValue("launcher_sfx", sfx == "true" ? "1" : "0");
        const std::string vol = ExtractJsonField(payload, "sfxVolume");
        if (!vol.empty()) WriteIniValue("launcher_sfx_vol", vol);
        const std::string bgm = ExtractJsonField(payload, "bgmEnabled");
        if (bgm == "true" || bgm == "false") WriteIniValue("launcher_bgm", bgm == "true" ? "1" : "0");
        const std::string bgm_vol = ExtractJsonField(payload, "bgmVolume");
        if (!bgm_vol.empty()) WriteIniValue("launcher_bgm_vol", bgm_vol);
        const std::string bgm_track = ExtractJsonField(payload, "bgmTrack");
        if (bgm_track == "hunters_dream" || bgm_track == "omen") {
            WriteIniValue("launcher_bgm_track", bgm_track);
        }
        const std::string upd_ch = ExtractJsonField(payload, "updateChannel");
        if (upd_ch == "stable" || upd_ch == "beta") {
            WriteIniValue("update_channel", upd_ch);
        }
        return BuildStateJson();
    }
    if (action == "setOnline") {
        std::string pool = ExtractJsonField(payload, "onlinePool");
        if (pool == "seamless") pool = "yharnam_together";
        if (pool == "offline" || pool == "local_chalice" || pool == "yharnam_together" || pool == "dream") {
            WriteIniValue("online_pool", pool);
        }
        const std::string upnp = ExtractJsonField(payload, "onlineUpnp");
        if (upnp == "true" || upnp == "false") WriteIniValue("online_upnp", upnp == "true" ? "1" : "0");
        return BuildStateJson();
    }
    if (action == "setLampBonfire") {
        const std::string en = ExtractJsonField(payload, "enabled");
        if (en == "true" || en == "false") {
            WriteIniValue("lamp_bonfire_mode", en == "true" ? "1" : "0");
        }
        return BuildStateJson();
    }
    if (action == "setUrnIncenseFix") {
        const std::string en = ExtractJsonField(payload, "enabled");
        if (en == "true" || en == "false") {
            WriteIniValue("urn_incense_fix", en == "true" ? "1" : "0");
        }
        return BuildStateJson();
    }
    if (action == "setCoopSettings") {
        if (HasJsonKey(payload, "coopMode")) {
            const std::string mode = ExtractJsonField(payload, "coopMode");
            if (mode == "host" || mode == "join") WriteIniValue("coop_mode", mode);
        }
        if (HasJsonKey(payload, "coopServerIp")) {
            std::string ip = SanitizeHostInput(ExtractJsonField(payload, "coopServerIp"));
            if (ip.empty()) ip = "127.0.0.1";
            WriteIniValue("coop_server_ip", ip);
        }
        if (HasJsonKey(payload, "coopHostIp")) {
            WriteIniValue("coop_host_ip", SanitizeHostInput(ExtractJsonField(payload, "coopHostIp")));
        }
        if (HasJsonKey(payload, "coopNickname")) {
            WriteIniValue("coop_nickname", SanitizeNickname(ExtractJsonField(payload, "coopNickname")));
        }
        if (HasJsonKey(payload, "coopNoPhantomGlow")) {
            const std::string ng = ExtractJsonField(payload, "coopNoPhantomGlow");
            if (ng == "true" || ng == "false") {
                WriteIniValue("coop_no_phantom_glow", ng == "true" ? "1" : "0");
            }
        }
        return BuildStateJson();
    }
    if (action == "startCoopServer") {
        StartCoopServer();
        return BuildStateJson();
    }
    if (action == "stopCoopServer") {
        StopCoopServer();
        return BuildStateJson();
    }
    if (action == "getCoopStatus") {
        return BuildCoopServerJson();
    }
    if (action == "setThdSettings") {
        if (HasJsonKey(payload, "thdServer")) {
            WriteIniValue("thd_server", SanitizeThdServerUrl(ExtractJsonField(payload, "thdServer")));
        }
        return BuildStateJson();
    }
    if (action == "thdSignIn") {
        StartThdSignIn();
        return BuildThdJson();
    }
    if (action == "thdPoll") {
        return BuildThdJson();
    }
    if (action == "thdCancelSignIn") {
        CancelThdSignIn();
        return BuildThdJson();
    }
    if (action == "thdSignOut") {
        SignOutThd();
        return BuildStateJson();
    }
    if (action == "thdCheck") {
        StartThdCheck();
        return BuildThdJson();
    }
    if (action == "openUrl") {
        const bool ok = OpenExternalUrl(ExtractJsonField(payload, "url"));
        return ok ? "{\"ok\":true}" : "{\"ok\":false}";
    }
    if (action == "pickGameFolder") {
        if (folder_picker_) {
            const std::string chosen = folder_picker_("Select folder containing eboot.bin");
            if (!chosen.empty()) {
                fs::path norm = NormalizePickedGameDir(fs::path(chosen));
                if (!norm.empty()) {
                    auto u8 = norm.u8string();
                    WriteIniValue("game_dir", std::string(reinterpret_cast<const char*>(u8.data()), u8.size()));
                } else {
                    WriteIniValue("game_dir", chosen);
                }
            }
        }
        return BuildStateJson();
    }
    if (action == "pickDlcFolder") {
        bool ok = false;
        bool cancelled = true;
        if (folder_picker_) {
            const std::string chosen =
                folder_picker_("Select The Old Hunters DLC folder (e.g. SPEXPANSIONDLC03 or CUSA00900-dlc)");
            if (!chosen.empty()) {
                cancelled = false;
                ok = TryIntegrateDlcFromDir(ResolveGameDir(), ResolveUserDir(), PathFromUtf8(chosen));
            }
        }
        std::string st = BuildStateJson();
        if (!st.empty() && st.back() == '}') {
            st.pop_back();
            st += ",\"dlcPickOk\":" + std::string(ok ? "true" : "false") +
                  ",\"dlcPickCancelled\":" + std::string(cancelled ? "true" : "false") + "}";
        }
        return st;
    }
    if (action == "pickModsFolder") {
        bool ok = false;
        bool cancelled = true;
        if (folder_picker_) {
            const std::string chosen =
                folder_picker_("Select Mods folder (can be shared with other ports)");
            if (!chosen.empty()) {
                cancelled = false;
                std::error_code ec;
                if (fs::is_directory(PathFromUtf8(chosen), ec)) {
                    SetCustomModsDir(chosen);
                    ok = true;
                }
            }
        }
        std::string st = BuildStateJson();
        if (!st.empty() && st.back() == '}') {
            st.pop_back();
            st += ",\"modsPickOk\":" + std::string(ok ? "true" : "false") +
                  ",\"modsPickCancelled\":" + std::string(cancelled ? "true" : "false") + "}";
        }
        return st;
    }
    if (action == "resetModsFolder") {
        SetCustomModsDir("");
        return BuildStateJson();
    }
    if (action == "toggleMod") {
        ToggleMod(ExtractJsonField(payload, "name"), ExtractJsonField(payload, "enabled") == "true");
        return BuildStateJson();
    }
    if (action == "listMods") {
        bool mods_dir_custom = false;
        bool mods_dir_missing = false;
        const fs::path mods_dir = ResolveModsDir(&mods_dir_custom, &mods_dir_missing);
        const std::string mods_dir_configured = ReadIniValue("mods_dir");
        std::ostringstream os;
        os << "{"
           << "\"modsDir\":\"" << JsonEscape(PathToUtf8(mods_dir)) << "\","
           << "\"modsDirConfigured\":\"" << JsonEscape(mods_dir_configured) << "\","
           << "\"modsDirCustom\":" << (mods_dir_custom ? "true" : "false") << ","
           << "\"modsDirMissing\":" << (mods_dir_missing ? "true" : "false") << ","
           << "\"mods\":" << BuildModsJson()
           << "}";
        return os.str();
    }
    if (action == "clearShaderCache") {
        ClearShaderCache();
        return BuildStateJson();
    }
    if (action == "resetSafeMode") {
        ResetGraphicsSafeMode();
        return BuildStateJson();
    }
    if (action == "openFolder") {
        OpenSystemFolder(ExtractJsonField(payload, "which"));
        return "{\"ok\":true}";
    }
    if (action == "launchGame") {
        LaunchGameProcess();
        return "{\"ok\":true}";
    }
    if (action == "startBake") {
        StartShaderBake();
        return BuildBakeJson();
    }
    if (action == "pollBake") {
        return BuildBakeJson();
    }
    if (action == "cancelBake") {
        CancelShaderBake();
        return BuildBakeJson();
    }
    if (action == "checkUpdate") {
        StartUpdateCheck();
        return BuildUpdateJson();
    }
    if (action == "applyUpdate") {
        StartUpdateApply();
        return BuildUpdateJson();
    }
    if (action == "pollUpdate") {
        return BuildUpdateJson();
    }
    return "{\"error\":\"unknown_action\"}";
}

}  // namespace bb_launcher
