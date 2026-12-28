// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport Windows: the POSIX calls of the compatibility headers in include/ (sys/mman.h, dlfcn.h,
// sys/resource.h, sys/uio.h, execinfo.h) over the Win32 API. Only what the GPU library uses.
#include <windows.h>
#include "shim/bb_env.h"
#include <timeapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <psapi.h>

#include <dlfcn.h>
#include <execinfo.h>
#include <io.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <sys/ucontext.h>

#include <atomic>

namespace {

thread_local std::string dl_error;

std::wstring Wide(const char* utf8) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), n);
    if (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

void SetDlError(const char* what) {
    dl_error = std::string(what) + " (Windows error " + std::to_string(GetLastError()) + ")";
}

// sigaction (bbport_signal.h): the handlers, and the one vectored exception handler that runs them.
std::atomic<bool> handler_added{false};
struct sigaction actions[BB_NSIG];
SRWLOCK actions_lock = SRWLOCK_INIT;
thread_local bool sigaction_pass_to_seh = false;

LONG CALLBACK DispatchException(EXCEPTION_POINTERS* pointers) {
    const EXCEPTION_RECORD* record = pointers->ExceptionRecord;
    int sig = 0;
    siginfo_t info{};
    unsigned long long error = 0;
    unsigned long long rip_adjust = 0;
    switch (record->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
        sig = SIGSEGV;
        info.si_addr = reinterpret_cast<void*>(record->ExceptionInformation[1]);
        info.si_code = SEGV_ACCERR;
        // Page fault error code bits as Linux reports them: 2 a write, 16 an instruction fetch.
        error = record->ExceptionInformation[0] == 1 ? 2 : record->ExceptionInformation[0] == 8 ? 16 : 0;
        break;
    case EXCEPTION_STACK_OVERFLOW:
        sig = SIGSEGV;
        info.si_addr = record->ExceptionAddress;
        info.si_code = SEGV_ACCERR;
        error = 0x10000ULL; // Marker for BbCrashBlackBox: STACK OVERFLOW (0xC00000FD)
        break;
    case EXCEPTION_BREAKPOINT:
        sig = SIGTRAP;
        rip_adjust = 1; // Linux reports the instruction after the int3
        info.si_addr = record->ExceptionAddress;
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
        sig = SIGILL;
        info.si_addr = record->ExceptionAddress;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
        sig = SIGFPE;
        info.si_addr = record->ExceptionAddress;
        break;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        sig = SIGBUS;
        info.si_addr = record->ExceptionAddress;
        break;
    case 0xC0000374UL: // STATUS_HEAP_CORRUPTION (ntdll host heap check)
        sig = SIGABRT;
        info.si_addr = record->ExceptionAddress;
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
    struct sigaction action;
    AcquireSRWLockShared(&actions_lock);
    action = actions[sig];
    ReleaseSRWLockShared(&actions_lock);
    if (action.sa_handler == SIG_DFL || action.sa_handler == SIG_IGN) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    info.si_signo = sig;
    ucontext_t context{};
    CONTEXT* c = pointers->ContextRecord;
    BbWin32ToUcontext(c, error, &context);
    context.uc_mcontext.gregs[REG_RIP] += greg_t(rip_adjust);
    context.uc_mcontext.gregs[REG_TRAPNO] = sig == SIGSEGV ? 14 : sig == SIGTRAP ? 3 : 0;
    context.uc_mcontext.gregs[REG_CR2] = greg_t(reinterpret_cast<unsigned long long>(info.si_addr));
    context.uc_mcontext.fpregs = &c->FltSave;
    sigaction_pass_to_seh = false;
    if (action.sa_flags & SA_SIGINFO) {
        action.sa_sigaction(sig, &info, &context);
    } else {
        action.sa_handler(sig);
    }
    if (sigaction_pass_to_seh) {
        sigaction_pass_to_seh = false;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    BbUcontextToWin32(&context, c);
    return EXCEPTION_CONTINUE_EXECUTION;
}

} // namespace

extern "C" {

void bb_win32_sigaction_pass_to_seh(void) {
    sigaction_pass_to_seh = true;
}

int sigaction(int sig, const struct sigaction* action, struct sigaction* previous) {
    if (sig <= 0 || sig >= BB_NSIG) {
        errno = EINVAL;
        return -1;
    }
    AcquireSRWLockExclusive(&actions_lock);
    if (previous) {
        *previous = actions[sig];
    }
    if (action) {
        actions[sig] = *action;
    }
    ReleaseSRWLockExclusive(&actions_lock);
    if (action && !handler_added.exchange(true)) {
        AddVectoredExceptionHandler(1, DispatchException);
    }
    return 0;
}

int pause(void) {
    Sleep(INFINITE);
    return -1;
}


int madvise(void* address, size_t size, int advice) {
    if (advice == MADV_DONTNEED) {
        // The pages read as zero again: decommitted and committed afresh.
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(address, &info, sizeof(info)) && info.Type == MEM_PRIVATE) {
            VirtualAlloc(address, size, MEM_RESET, PAGE_NOACCESS);
        }
    }
    return 0;
}

void* dlopen(const char* path, int flags) {
    HMODULE module = nullptr;
    if (!path) {
        module = GetModuleHandleW(nullptr);
    } else if (flags & RTLD_NOLOAD) {
        module = GetModuleHandleW(Wide(path).c_str());
    } else {
        module = LoadLibraryExW(Wide(path).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!module) SetDlError(path ? path : "(self)");
    return module;
}

void* dlsym(void* module, const char* name) {
    void* p = reinterpret_cast<void*>(
        GetProcAddress(module ? static_cast<HMODULE>(module) : GetModuleHandleW(nullptr), name));
    if (!p) SetDlError(name);
    return p;
}

int dlclose(void* module) {
    return module && FreeLibrary(static_cast<HMODULE>(module)) ? 0 : -1;
}

const char* dlerror(void) {
    if (dl_error.empty()) return nullptr;
    thread_local std::string last;
    last = std::move(dl_error);
    dl_error.clear();
    return last.c_str();
}

int dladdr(const void* address, Dl_info* info) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &module)) {
        return 0;
    }
    thread_local char path[MAX_PATH * 3];
    wchar_t wide[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, wide, MAX_PATH);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, int(n), path, sizeof(path) - 1, nullptr, nullptr);
    path[bytes > 0 ? bytes : 0] = 0;
    info->dli_fname = path;
    info->dli_fbase = module;
    info->dli_sname = nullptr;
    info->dli_saddr = nullptr;
    return 1;
}

int getrusage(int who, struct rusage* usage) {
    FILETIME created, exited, kernel, user;
    const BOOL ok = who == RUSAGE_THREAD
                        ? GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)
                        : GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    if (!ok) return -1;
    const auto us = [](FILETIME t) {
        return ((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10;
    };
    std::memset(usage, 0, sizeof(*usage));
    usage->ru_utime.tv_sec = long(us(user) / 1000000);
    usage->ru_utime.tv_usec = long(us(user) % 1000000);
    usage->ru_stime.tv_sec = long(us(kernel) / 1000000);
    usage->ru_stime.tv_usec = long(us(kernel) % 1000000);
    return 0;
}

ssize_t process_vm_readv(int pid, const struct iovec* local, unsigned long local_count,
                         const struct iovec* remote, unsigned long remote_count,
                         unsigned long flags) {
    (void)pid;
    (void)flags;
    if (local_count != 1 || remote_count != 1) {
        errno = EINVAL;
        return -1;
    }
    SIZE_T done = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), remote->iov_base, local->iov_base,
                           std::min(local->iov_len, remote->iov_len), &done)) {
        errno = EFAULT;
        return done ? ssize_t(done) : -1;
    }
    return ssize_t(done);
}

ssize_t process_vm_writev(int pid, const struct iovec* local, unsigned long local_count,
                          const struct iovec* remote, unsigned long remote_count,
                          unsigned long flags) {
    (void)pid;
    (void)flags;
    if (local_count != 1 || remote_count != 1) {
        errno = EINVAL;
        return -1;
    }
    const size_t total = std::min(local->iov_len, remote->iov_len);
    if (total == 0) {
        return 0;
    }
    // Use ntdll!NtWriteVirtualMemory directly instead of VirtualQuery + WriteProcessMemory:
    //  1) VirtualQuery walks every 4 KiB PTE of a contiguous protection run to compute
    //     RegionSize — inside Bloodborne's 2.3 GiB single-view guest heap (see posix_memory.cpp),
    //     a single VirtualQuery burns 5-16 ms of kernel CPU time, dropping Rest-at-Lamps (7
    //     SafeWrite/f) to ~22 FPS and Fly/NoClip (6 SafeWrite/f) to ~26 FPS.
    //  2) Unlike kernelbase!WriteProcessMemory (which temporarily alters PAGE_READONLY and calls
    //     NtFlushInstructionCache), raw NtWriteVirtualMemory natively enforces writable page
    //     permissions (exact Linux process_vm_writev FOLL_WRITE without FOLL_FORCE parity),
    //     rejecting PAGE_READONLY, PAGE_EXECUTE_READ, PAGE_NOACCESS, uncommitted, unmapped, and
    //     RW->RO straddles with STATUS_PARTIAL_COPY (0x8000000D) in ~1-2 us with zero bytes
    //     modified.
    const uintptr_t start = reinterpret_cast<uintptr_t>(remote->iov_base);
    const uintptr_t end = start + total;
    if (end < start) {
        errno = EFAULT;
        return -1;
    }
    using NtWriteVirtualMemoryFn = LONG(NTAPI*)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);
    static const NtWriteVirtualMemoryFn nt_write_vm = []() noexcept -> NtWriteVirtualMemoryFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll) {
            return nullptr;
        }
        return reinterpret_cast<NtWriteVirtualMemoryFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "NtWriteVirtualMemory")));
    }();
    if (!nt_write_vm) {
        errno = ENOSYS;
        return -1;
    }
    SIZE_T done = 0;
    const LONG status = nt_write_vm(GetCurrentProcess(), remote->iov_base, local->iov_base,
                                    total, &done);
    if (status != 0 || done != total) {
        errno = EFAULT;
        return -1;
    }
    return ssize_t(done);
}

long syscall(long number, ...) {
    if (number == 186) { // SYS_gettid
        return long(GetCurrentThreadId());
    }
    errno = ENOSYS;
    return -1;
}

int bb_guest_tls_slot(void) {
    // A slot of the TEB's inline array (64 of them), the same for every thread.
    static const int slot = [] {
        const DWORD index = TlsAlloc();
        if (index == TLS_OUT_OF_INDEXES || index >= 64) {
            std::fprintf(stderr, "STOP: no TEB TLS slot below 64 for the guest's thread pointer\n");
            std::exit(21);
        }
        return int(index);
    }();
    return slot;
}

int bb_clock_nanosleep(clockid_t clock, int flags, const struct timespec* request,
                       struct timespec* remain) {
    long long ns = (long long)request->tv_sec * 1000000000ll + request->tv_nsec;
    if (flags & TIMER_ABSTIME) {
        struct timespec now{};
        if (clock_gettime(clock, &now) != 0) {
            return EINVAL;
        }
        ns -= (long long)now.tv_sec * 1000000000ll + now.tv_nsec;
    }
    if (remain) {
        *remain = {};
    }
    if (ns <= 0) {
        return 0;
    }
    // A timer per thread: high resolution (Windows 10 1803+), else the 1 ms period (timeBeginPeriod).
    static thread_local HANDLE timer = [] {
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        return t ? t : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }();
    LARGE_INTEGER due{};
    due.QuadPart = -std::max(1ll, ns / 100);
    if (!timer || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        Sleep(DWORD((ns + 999999) / 1000000));
        return 0;
    }
    WaitForSingleObject(timer, INFINITE);
    return 0;
}


namespace {
// BB_SAMPLE_THREAD=<name> (diagnostics, Windows): where that thread runs, sampled every 0.5 ms by
// suspending it; every 10 s the top addresses as exe+offset (llvm-symbolizer on the unstripped
// bb-probe.exe), with the share of samples outside the exe (system DLLs: drivers, ntdll).
void SampleThread(HANDLE thread, std::string name) {
    std::unordered_map<DWORD64, unsigned> counts;
    std::unordered_map<DWORD64, unsigned> callers;
    unsigned total = 0;
    const auto base = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    MODULEINFO info{};
    K32GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &info, sizeof(info));
    const DWORD64 end = base + info.SizeOfImage;
    // Return addresses only in the code section (data holds function pointers that look alike).
    DWORD64 text_lo = base, text_hi = end;
    {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const auto* section = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
            if (std::memcmp(section->Name, ".text", 5) == 0) {
                text_lo = base + section->VirtualAddress;
                text_hi = text_lo + section->Misc.VirtualSize;
            }
        }
    }
    DWORD last = GetTickCount();
    for (;;) {
        const timespec pause{0, 500000};
        bb_clock_nanosleep(CLOCK_MONOTONIC, 0, &pause, nullptr);
        if (SuspendThread(thread) == DWORD(-1)) {
            return;
        }
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(thread, &context)) {
            if (context.Rip >= base && context.Rip < end) {
                ++counts[context.Rip - base];
            } else {
                // Outside the exe: the module, and the exe code that called it (the first return
                // address into the exe on the stack), as a key with bit 62 set.
                ++counts[context.Rip];
                const auto* stack = reinterpret_cast<const DWORD64*>(context.Rsp);
                for (int i = 0; i < 512; ++i) {
                    const DWORD64 value = stack[i];
                    if (value >= text_lo && value < text_hi) {
                        ++callers[value - base];
                        break;
                    }
                }
            }
            ++total;
        }
        ResumeThread(thread);
        if (GetTickCount() - last >= 10000 && total) {
            last = GetTickCount();
            std::vector<std::pair<unsigned, DWORD64>> top;
            for (const auto& [rip, n] : counts) {
                top.emplace_back(n, rip);
            }
            std::sort(top.rbegin(), top.rend());
            std::printf("Thread samples %s (%u):", name.c_str(), total);
            std::unordered_map<std::string, unsigned> modules; // outside the exe, by module
            for (const auto& [n, rip] : top) {
                if (rip < end - base) continue;
                HMODULE module = nullptr;
                char path[MAX_PATH] = "?";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCSTR>(rip), &module)) {
                    GetModuleFileNameA(module, path, MAX_PATH);
                }
                const char* slash = std::strrchr(path, '\\');
                modules[slash ? slash + 1 : path] += n;
            }
            for (const auto& [module, n] : modules) {
                std::printf(" [%s %.1f%%]", module.c_str(), 100.0 * n / total);
            }
            for (size_t i = 0, shown = 0; i < top.size() && shown < 40; ++i) {
                if (top[i].second >= end - base) continue;
                ++shown;
                std::printf(" exe+%#llx %.1f%%", (unsigned long long)top[i].second, 100.0 * top[i].first / total);
            }
            std::vector<std::pair<unsigned, DWORD64>> top_callers;
            for (const auto& [rip, n] : callers) {
                top_callers.emplace_back(n, rip);
            }
            std::sort(top_callers.rbegin(), top_callers.rend());
            std::printf(" | callers outside:");
            for (size_t i = 0; i < top_callers.size() && i < 25; ++i) {
                std::printf(" exe+%#llx %.1f%%", (unsigned long long)top_callers[i].second,
                            100.0 * top_callers[i].first / total);
            }
            callers.clear();
            std::printf("\n");
            std::fflush(stdout);
            counts.clear();
            total = 0;
        }
    }
}

struct Win32TopologyMasks {
    DWORD_PTR game_main = 0;
    DWORD_PTR gpu_comm = 0;
    DWORD_PTR draw_rec = 0;
    DWORD_PTR vk_recorder = 0;
    DWORD_PTR present = 0;
    DWORD_PTR game_workers = 0;
    DWORD_PTR gx_workers = 0;
    DWORD_PTR gpu = 0;
    DWORD_PTR helper = 0;
    uint32_t logical_cpus = 0;
};

const DWORD g_main_thread_id = GetCurrentThreadId();
std::atomic<DWORD> g_gpu_comm_thread_id{0};
std::atomic<DWORD> g_draw_rec_thread_id{0};
std::atomic<DWORD> g_vk_recorder_thread_id{0};
std::atomic<DWORD> g_present_thread_id{0};

const Win32TopologyMasks& GetWin32Topology() {
    static const Win32TopologyMasks topo = [] {
        Win32TopologyMasks res{};
        const char* env_ccd = bb_env("BB_GPU_CCD");
        const char* env_topo = bb_env("BB_THREAD_TOPOLOGY");
        if ((env_ccd && (env_ccd[0] == 'o' || env_ccd[0] == '-')) ||
            (env_topo && (env_topo[0] == '0' || env_topo[0] == 'o' || env_topo[0] == '-'))) {
            return res;
        }

        DWORD_PTR proc_mask = 0, sys_mask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) ||
            __builtin_popcountll(proc_mask) <= 2) {
            return res;
        }
        res.logical_cpus = static_cast<uint32_t>(__builtin_popcountll(proc_mask));

        struct PhysCore {
            DWORD_PTR mask = 0;
            DWORD_PTR primary = 0;
            DWORD_PTR smt = 0;
            int eff_class = 0;
            int domain = 0;
            bool partial = false;
        };
        std::vector<PhysCore> cores;
        int min_eff = 9999;
        int max_eff = 0;

        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        if (len > 0) {
            std::vector<uint8_t> buf(len);
            if (GetLogicalProcessorInformationEx(
                    RelationProcessorCore,
                    reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
                uint8_t* ptr = buf.data();
                uint8_t* end = ptr + len;
                while (ptr < end) {
                    auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(ptr);
                    if (info->Relationship == RelationProcessorCore &&
                        info->Processor.GroupCount >= 1 &&
                        info->Processor.GroupMask[0].Group == 0) {
                        const DWORD_PTR full_m = info->Processor.GroupMask[0].Mask;
                        const DWORD_PTR m = full_m & proc_mask;
                        if (m != 0) {
                            const DWORD_PTR prim = m & (~m + 1);
                            const int eff = int(info->Processor.EfficiencyClass);
                            min_eff = std::min(min_eff, eff);
                            max_eff = std::max(max_eff, eff);
                            cores.push_back(
                                PhysCore{m, prim, m & ~prim, eff, 0, m != full_m});
                        }
                    }
                    ptr += info->Size;
                }
            }
        }
        if (cores.size() < 6) {
            // Compact CPU (< 6 physical cores, e.g. 4c/8t): keep all cores shared and rely on priorities.
            return res;
        }

        struct L3Domain {
            DWORD_PTR mask = 0;
            DWORD size_bytes = 0;
            int max_eff = 0;
            int phys_count = 0;
        };
        std::vector<L3Domain> domains;
        DWORD cache_len = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &cache_len);
        if (cache_len > 0) {
            std::vector<uint8_t> buf(cache_len);
            if (GetLogicalProcessorInformationEx(
                    RelationCache,
                    reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                    &cache_len)) {
                uint8_t* ptr = buf.data();
                uint8_t* end = ptr + cache_len;
                while (ptr < end) {
                    auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(ptr);
                    if (info->Relationship == RelationCache && info->Cache.Level == 3 &&
                        info->Cache.GroupMask.Group == 0) {
                        const DWORD_PTR m = info->Cache.GroupMask.Mask & proc_mask;
                        if (m != 0) {
                            bool found = false;
                            for (auto& d : domains) {
                                if (d.mask == m) {
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                domains.push_back(L3Domain{m, info->Cache.CacheSize, 0, 0});
                            }
                        }
                    }
                    ptr += info->Size;
                }
            }
        }

        if (domains.empty()) {
            domains.push_back(L3Domain{proc_mask, 0, 0, int(cores.size())});
        }
        for (auto& c : cores) {
            for (size_t di = 0; di < domains.size(); ++di) {
                if ((domains[di].mask & c.mask) != 0) {
                    c.domain = int(di);
                    domains[di].max_eff = std::max(domains[di].max_eff, c.eff_class);
                    domains[di].phys_count++;
                    break;
                }
            }
        }

        // Sort domains by (size_bytes DESC, max_eff DESC, phys_count DESC) so 3D V-Cache / CCD0 / P-cores come first.
        std::vector<int> dom_order(domains.size());
        for (size_t i = 0; i < domains.size(); ++i) {
            dom_order[i] = int(i);
        }
        std::sort(dom_order.begin(), dom_order.end(), [&](int a, int b) {
            if (domains[a].size_bytes != domains[b].size_bytes)
                return domains[a].size_bytes > domains[b].size_bytes;
            if (domains[a].max_eff != domains[b].max_eff)
                return domains[a].max_eff > domains[b].max_eff;
            return domains[a].phys_count > domains[b].phys_count;
        });

        // Pick the best available core index from `cores` matching `pred`, preferring non-partial
        // physical cores (avoiding Process Lasso half-SMT cores) and avoiding CPU 0
        // (Windows's default DPC/ISR/DWM core, primary bit == 1).
        std::vector<uint8_t> core_used(cores.size(), 0);
        auto pick_core = [&](auto&& pred, bool avoid_cpu0) -> size_t {
            int max_e = -1;
            for (size_t i = 0; i < cores.size(); ++i) {
                if (!core_used[i] && !cores[i].partial && pred(cores[i])) {
                    max_e = std::max(max_e, cores[i].eff_class);
                }
            }
            if (max_e < 0) {
                for (size_t i = 0; i < cores.size(); ++i) {
                    if (!core_used[i] && pred(cores[i])) {
                        max_e = std::max(max_e, cores[i].eff_class);
                    }
                }
            }
            if (max_e < 0) {
                return size_t(-1);
            }
            if (avoid_cpu0) {
                for (size_t i = 0; i < cores.size(); ++i) {
                    if (!core_used[i] && !cores[i].partial && pred(cores[i]) &&
                        cores[i].eff_class == max_e && cores[i].primary != DWORD_PTR(1)) {
                        return i;
                    }
                }
            }
            for (size_t i = 0; i < cores.size(); ++i) {
                if (!core_used[i] && !cores[i].partial && pred(cores[i]) &&
                    cores[i].eff_class == max_e) {
                    return i;
                }
            }
            for (size_t i = 0; i < cores.size(); ++i) {
                if (!core_used[i] && pred(cores[i]) && cores[i].eff_class == max_e) {
                    return i;
                }
            }
            return size_t(-1);
        };

        // Carve `isolated_count` dedicated primary physical cores (marking them used so their
        // primary + SMT siblings are excluded from worker pools), plus `shared_failover_count`
        // additional primary cores added to the returned mask without removing them from workers
        // so critical threads always have >= 2 physical cores to escape OS/DWM/DPC preemptions.
        auto carve_pool = [&](auto&& pred, int isolated_count, int shared_failover_count,
                              bool avoid_cpu0) -> DWORD_PTR {
            DWORD_PTR mask = 0;
            for (int k = 0; k < isolated_count; ++k) {
                const size_t idx = pick_core(pred, avoid_cpu0);
                if (idx == size_t(-1)) {
                    break;
                }
                core_used[idx] = 1;
                mask |= cores[idx].primary;
            }
            std::vector<size_t> temp_failover;
            for (int k = 0; k < shared_failover_count; ++k) {
                const size_t idx = pick_core(pred, avoid_cpu0);
                if (idx == size_t(-1)) {
                    break;
                }
                core_used[idx] = 1;
                temp_failover.push_back(idx);
                mask |= cores[idx].primary;
            }
            for (size_t idx : temp_failover) {
                core_used[idx] = 0;
            }
            return mask;
        };

        int game_dom = dom_order[0];
        if (domains.size() >= 2) {
            // CASE 1: Multi-CCD / Multi-L3-Domain CPU (e.g. Ryzen 9 5900X/5950X/7900X/7950X/7950X3D/9950X/9950X3D).
            // - Primary L3 domain (CCD0 / 3D V-Cache):
            //   * Main game thread (`main`) gets a dedicated 2-core failover pool avoiding CPU 0
            //     (SMT siblings idle when >= 8 phys cores; 1 isolated + 1 failover on 6-core CCD).
            //   * Remaining physical + SMT threads in CCD0 run Havok, CSChr, CSCloth, SpCloth,
            //     FD4Job, GXRenderThread, and GXWorker* inside the exact same L3 cache.
            // - Secondary L3 domain(s) (CCD1+):
            //   * bb:GpuComm, bb:DrawRec, bb:VkRecorder, and bb:Present share a dedicated 2-4 core
            //     primary-only RHI critical pool (SMT siblings idle, zero single-core starvation).
            //   * Remaining CCD1 cores host bb:Resolve*, driver workers, EzWorkPool*, Core.Res.*, FMOD*.
            int gpu_dom = -1;
            if (env_ccd && env_ccd[0] >= '0' && env_ccd[0] <= '9') {
                gpu_dom = std::clamp(std::atoi(env_ccd), 0, int(domains.size()) - 1);
                if (gpu_dom == game_dom) {
                    game_dom = (gpu_dom == dom_order[0]) ? dom_order[1] : dom_order[0];
                }
            }

            auto in_game_dom = [&](const PhysCore& c) { return c.domain == game_dom; };
            auto in_gpu_dom = [&](const PhysCore& c) {
                return c.domain != game_dom && (gpu_dom < 0 || c.domain == gpu_dom);
            };
            int gpu_phys = 0;
            for (const auto& c : cores) {
                if (in_gpu_dom(c)) {
                    ++gpu_phys;
                }
            }

            if (domains[game_dom].phys_count >= 8) {
                res.game_main = carve_pool(in_game_dom, 2, 0, true);
            } else if (domains[game_dom].phys_count >= 6) {
                res.game_main = carve_pool(in_game_dom, 1, 1, true);
            }

            DWORD_PTR rhi_crit = 0;
            if (gpu_phys >= 8) {
                rhi_crit = carve_pool(in_gpu_dom, 4, 0, true);
            } else if (gpu_phys >= 6) {
                rhi_crit = carve_pool(in_gpu_dom, 3, 0, true);
            } else if (gpu_phys >= 4) {
                rhi_crit = carve_pool(in_gpu_dom, 2, 0, true);
            }

            for (size_t i = 0; i < cores.size(); ++i) {
                if (core_used[i]) {
                    continue;
                }
                const auto& c = cores[i];
                if (in_game_dom(c)) {
                    res.game_workers |= c.mask;
                } else if (in_gpu_dom(c)) {
                    res.gpu |= c.mask;
                    res.helper |= c.mask;
                }
            }
            if (res.game_main == 0) {
                res.game_main = domains[game_dom].mask;
                res.game_workers = domains[game_dom].mask;
            }
            if (res.gpu == 0) {
                res.gpu = res.game_workers;
            }
            if (rhi_crit == 0) {
                rhi_crit = res.gpu;
            }
            res.gpu_comm = rhi_crit;
            res.draw_rec = rhi_crit;
            res.vk_recorder = rhi_crit;
            res.present = rhi_crit;
            if (res.helper == 0) {
                res.helper = res.gpu;
            }
            const char* env_gx_gpu = bb_env("BB_GX_WORKERS_GPU_CCD");
            const bool gx_on_gpu_ccd = env_gx_gpu && env_gx_gpu[0] == '1';
            res.gx_workers = (gx_on_gpu_ccd && __builtin_popcountll(res.gpu) >= 4)
                                 ? res.gpu
                                 : res.game_workers;
        } else {
            // Single L3 domain: check Intel Hybrid P+E (`max_eff > min_eff`) vs Homogeneous (`>= 6` cores).
            DWORD_PTR p_mask = 0, e_mask = 0;
            size_t p_phys = 0;
            if (max_eff > min_eff) {
                for (size_t i = 0; i < cores.size(); ++i) {
                    if (cores[i].eff_class == max_eff) {
                        p_mask |= cores[i].mask;
                        ++p_phys;
                    } else {
                        e_mask |= cores[i].mask;
                    }
                }
            }

            if (p_phys >= 4 && e_mask != 0) {
                // CASE 2: Single-L3 Hybrid P-Core + E-Core (Intel 12th-15th Gen).
                // Main + critical RHI stay on P-cores; on <= 7P CPUs allow game/GX workers to
                // overflow onto E-cores so 5 P-cores do not oversubscribe and stall ThreadSync.
                auto is_p_core = [&](const PhysCore& c) { return c.eff_class == max_eff; };
                DWORD_PTR rhi_crit = 0;
                if (p_phys >= 8) {
                    res.game_main = carve_pool(is_p_core, 2, 0, true);
                    rhi_crit = (p_phys >= 10) ? carve_pool(is_p_core, 3, 0, true)
                                              : carve_pool(is_p_core, 2, 1, true);
                } else if (p_phys >= 6) {
                    res.game_main = carve_pool(is_p_core, 1, 1, true);
                } else {
                    res.game_main = p_mask;
                }
                DWORD_PTR p_remaining = 0;
                for (size_t i = 0; i < cores.size(); ++i) {
                    if (!core_used[i] && is_p_core(cores[i])) {
                        p_remaining |= cores[i].mask;
                    }
                }
                if (p_remaining == 0) {
                    p_remaining = p_mask;
                }
                res.gpu = p_remaining;
                if (rhi_crit == 0) {
                    rhi_crit = p_remaining;
                }
                res.gpu_comm = rhi_crit;
                res.draw_rec = rhi_crit;
                res.vk_recorder = rhi_crit;
                res.present = rhi_crit;
                res.game_workers = p_remaining | e_mask;
                res.gx_workers = (p_phys >= 8) ? p_remaining : (p_remaining | e_mask);
                res.helper = e_mask;
            } else {
                // CASE 3: Single-L3 Homogeneous CPU.
                // On < 8 physical cores (e.g. 6c/6t i5-8400/i5-9400F, 6c/12t R5 5600X), carving
                // an exclusive core for `main` forces `bb:GpuComm`/`bb:DrawRec`/`bb:Present` onto
                // the remaining 5 cores together with 6 GX workers and CPU 0 (Windows DPCs),
                // causing 3-7 ms preemption spikes in uncapped play. Leave affinity unpinned so
                // Windows schedules freely across all cores, and rely on thread priorities alone.
                if (cores.size() < 8) {
                    std::printf("GPU: Win32 thread topology: %zu physical cores (%u logical) across "
                                "%zu L3 domain (unpinned; balanced NORMAL priority inside "
                                "ABOVE_NORMAL process class)\n",
                                cores.size(), res.logical_cpus, domains.size());
                    std::fflush(stdout);
                    return res;
                }
                // >= 8 physical cores: give main a 2-core failover pool (avoiding CPU 0) and share
                // a dedicated 2-3 core RHI critical pool, leaving >= 5 cores for workers.
                auto any_core = [](const PhysCore&) { return true; };
                DWORD_PTR rhi_crit = 0;
                if (cores.size() >= 10) {
                    res.game_main = carve_pool(any_core, 2, 0, true);
                    rhi_crit = carve_pool(any_core, 3, 0, true);
                } else {
                    res.game_main = carve_pool(any_core, 1, 1, true);
                    rhi_crit = carve_pool(any_core, 2, 1, true);
                }
                for (size_t i = 0; i < cores.size(); ++i) {
                    if (!core_used[i]) {
                        res.game_workers |= cores[i].mask;
                    }
                }
                if (res.game_workers == 0) {
                    res.game_workers = proc_mask;
                }
                res.gx_workers = res.game_workers;
                res.gpu = res.game_workers;
                if (rhi_crit == 0) {
                    rhi_crit = res.gpu;
                }
                res.gpu_comm = rhi_crit;
                res.draw_rec = rhi_crit;
                res.vk_recorder = rhi_crit;
                res.present = rhi_crit;
                res.helper = res.game_workers;
            }
        }

        std::printf("GPU: Win32 thread topology: %zu physical cores across %zu L3 domains "
                    "(main=%#llx, rhi_crit=%#llx, workers=%#llx, gx_workers=%#llx, gpu=%#llx, helper=%#llx)\n",
                    cores.size(), domains.size(),
                    static_cast<unsigned long long>(res.game_main),
                    static_cast<unsigned long long>(res.gpu_comm),
                    static_cast<unsigned long long>(res.game_workers),
                    static_cast<unsigned long long>(res.gx_workers),
                    static_cast<unsigned long long>(res.gpu),
                    static_cast<unsigned long long>(res.helper));
        std::fflush(stdout);
        return res;
    }();
    return topo;
}

// B7 (M8-5): Win10/11 CPU Sets (`SetProcessDefaultCpuSets` + `SetThreadSelectedCpuSets`).
// Using process default CPU Sets keeps unlisted Vulkan driver / WDDM / audio / overlay threads off
// dedicated `main` & RHI-Crit cores while remaining scheduler-friendly under Thread Director.
// Override via BB_WIN32_CPU_SETS=0 to revert to hard SetThreadAffinityMask.
struct Win32CpuSetsApi {
    using GetInfoFn = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    using SetProcFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    using SetThrFn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);

    GetInfoFn get_info = nullptr;
    SetProcFn set_proc = nullptr;
    SetThrFn set_thr = nullptr;
    ULONG bit_to_id[64]{};
    bool ready = false;
    bool process_default_set = false;

    static Win32CpuSetsApi& Get() noexcept {
        static Win32CpuSetsApi api = [] {
            Win32CpuSetsApi a{};
            const char* env = bb_env("BB_WIN32_CPU_SETS");
            if (env && env[0] == '0') {
                return a;
            }
            HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
            if (!k32) {
                return a;
            }
            a.get_info = reinterpret_cast<GetInfoFn>(
                GetProcAddress(k32, "GetSystemCpuSetInformation"));
            a.set_proc = reinterpret_cast<SetProcFn>(
                GetProcAddress(k32, "SetProcessDefaultCpuSets"));
            a.set_thr = reinterpret_cast<SetThrFn>(
                GetProcAddress(k32, "SetThreadSelectedCpuSets"));
            if (!a.get_info || !a.set_proc || !a.set_thr) {
                return a;
            }
            ULONG needed = 0;
            a.get_info(nullptr, 0, &needed, GetCurrentProcess(), 0);
            if (needed == 0) {
                return a;
            }
            std::vector<uint8_t> buf(needed);
            if (!a.get_info(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buf.data()), needed,
                            &needed, GetCurrentProcess(), 0)) {
                return a;
            }
            ULONG mapped = 0;
            size_t off = 0;
            while (off + sizeof(SYSTEM_CPU_SET_INFORMATION) <= needed) {
                auto* entry = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
                if (entry->Size == 0) {
                    break;
                }
                if (entry->Type == CpuSetInformation && entry->CpuSet.Group == 0 &&
                    entry->CpuSet.LogicalProcessorIndex < 64 && entry->CpuSet.Id != 0) {
                    a.bit_to_id[entry->CpuSet.LogicalProcessorIndex] = entry->CpuSet.Id;
                    ++mapped;
                }
                off += entry->Size;
            }
            a.ready = (mapped > 0);
            return a;
        }();
        return api;
    }

    ULONG MaskToIds(DWORD_PTR mask, ULONG (&out)[64]) const noexcept {
        ULONG n = 0;
        for (unsigned bit = 0; bit < 64u && mask != 0; ++bit) {
            if ((mask & (DWORD_PTR(1) << bit)) != 0) {
                const ULONG id = bit_to_id[bit];
                if (id != 0) {
                    out[n++] = id;
                }
                mask &= ~(DWORD_PTR(1) << bit);
            }
        }
        return n;
    }
};

std::atomic<bool> g_win32_cpu_sets_disabled_for_bake{false};

void EnsureWin32ProcessDefaultCpuSets(const Win32TopologyMasks& topo) noexcept {
    if (g_win32_cpu_sets_disabled_for_bake.load(std::memory_order_acquire) ||
        topo.game_main == 0) {
        return;
    }
    auto& api = Win32CpuSetsApi::Get();
    if (!api.ready) {
        return;
    }
    static std::atomic<bool> applied{false};
    if (applied.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    const DWORD_PTR reserved = topo.game_main | topo.gpu_comm | topo.draw_rec |
                               topo.vk_recorder | topo.present;
    DWORD_PTR shared_mask = (topo.game_workers | topo.gx_workers | topo.gpu | topo.helper) & ~reserved;
    if (shared_mask == 0) {
        shared_mask = topo.game_workers | topo.gpu | topo.helper;
    }
    ULONG ids[64]{};
    const ULONG n = api.MaskToIds(shared_mask, ids);
    if (n > 0 && api.set_proc(GetCurrentProcess(), ids, n)) {
        api.process_default_set = true;
        std::printf("GPU: Win32 CPU Sets active (SetProcessDefaultCpuSets=%lu shared CPUs, "
                    "isolating main=%#llx & rhi_crit=%#llx from driver/OS threads)\n",
                    static_cast<unsigned long>(n),
                    static_cast<unsigned long long>(topo.game_main),
                    static_cast<unsigned long long>(topo.gpu_comm));
        std::fflush(stdout);
    }
}

void ApplyWin32ThreadPin(HANDLE thread_handle, DWORD_PTR mask) noexcept {
    if (g_win32_cpu_sets_disabled_for_bake.load(std::memory_order_acquire) || mask == 0) {
        return;
    }
    auto& api = Win32CpuSetsApi::Get();
    if (api.ready) {
        ULONG ids[64]{};
        const ULONG n = api.MaskToIds(mask, ids);
        if (n > 0 && api.set_thr(thread_handle, ids, n)) {
            return;
        }
    }
    SetThreadAffinityMask(thread_handle, mask);
}

HANDLE g_gx_worker_handles[16]{};
DWORD g_gx_worker_tids[16]{};
std::atomic<uint32_t> g_gx_worker_count{0u};
SRWLOCK g_gx_reg_lock = SRWLOCK_INIT;

void RegisterWin32GxWorkerHandle() {
    const DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_gx_reg_lock);
    const uint32_t cur = g_gx_worker_count.load(std::memory_order_relaxed);
    bool exists = false;
    for (uint32_t i = 0; i < cur; ++i) {
        if (g_gx_worker_tids[i] == tid) {
            exists = true;
            break;
        }
    }
    if (!exists && cur < 16u) {
        HANDLE dup = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                            THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
            g_gx_worker_handles[cur] = dup;
            g_gx_worker_tids[cur] = tid;
            g_gx_worker_count.store(cur + 1u, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&g_gx_reg_lock);
}

bool Win32ThreadBoostAllowed(const Win32TopologyMasks& topo) noexcept {
    static const int override_mode = [] {
        const char* env = bb_env("BB_WIN32_THREAD_BOOST");
        if (!env || !*env) {
            return -1;
        }
        return (env[0] == '0') ? 0 : 1;
    }();
    if (override_mode >= 0) {
        return override_mode != 0;
    }
    // Only boost critical game/RHI threads when we have >= 8 physical cores with pinned pools
    // (`topo.game_main != 0`) and > 8 logical threads. On <= 8 logical / unpinned 6-core CPUs
    // (e.g. 6c/6t i5-8400), boosting waiters (`main`, RHI threads) above `GXWorker`/`CSChrThread`
    // causes 16-60 ms priority-inversion stalls and 6-10 ms Stage B timeslice preemptions.
    // Process-level `ABOVE_NORMAL_PRIORITY_CLASS` already prioritizes the entire game over OS apps.
    return topo.game_main != 0 && topo.logical_cpus > 8u;
}

void ApplyWin32ThreadTopologyByName(const char* name) {
    if (!name || !*name) {
        return;
    }
    const auto starts_with = [](const char* s, const char* p) {
        return std::strncmp(s, p, std::strlen(p)) == 0;
    };
    if (starts_with(name, "GXWorker")) {
        RegisterWin32GxWorkerHandle();
    }
    const auto& topo = GetWin32Topology();
    const bool pinned = (topo.game_main != 0);
    const bool allow_boost = Win32ThreadBoostAllowed(topo);
    static const bool fast_load_res = [] {
        return !bb_env_off("BB_FAST_LOAD");
    }();
    DWORD_PTR mask = 0;
    bool boost = false;
    if (std::strcmp(name, "main") == 0) {
        mask = topo.game_main;
        boost = allow_boost;
    } else if (starts_with(name, "GXWorker")) {
        mask = topo.gx_workers ? topo.gx_workers : topo.game_workers;
        boost = allow_boost;
    } else if (starts_with(name, "HavokWorker") ||
               starts_with(name, "CSChrThread") ||
               starts_with(name, "CSClothThread") ||
               starts_with(name, "SpClothVertex") ||
               starts_with(name, "FD4JobWorker") ||
               starts_with(name, "GXRenderThread") ||
               starts_with(name, "Battle Worker") ||
               starts_with(name, "CS Filtering") ||
               starts_with(name, "MorphemeWorker") ||
               starts_with(name, "EzTaskRunner") ||
               starts_with(name, "FD4TaskRunner") ||
               starts_with(name, "CSMenu") ||
               (fast_load_res && starts_with(name, "Core.Res."))) {
        mask = topo.game_workers;
        // Every synchronous worker pool that `main` joins must match `main`'s priority when
        // boosting is active so a spinning waiter never starves its own workers.
        if (allow_boost &&
            (starts_with(name, "HavokWorker") || starts_with(name, "GXRenderThread") ||
             starts_with(name, "CSChrThread") || starts_with(name, "CSClothThread") ||
             starts_with(name, "SpClothVertex") || starts_with(name, "FD4JobWorker"))) {
            boost = true;
        }
    } else if (std::strcmp(name, "bb:GpuComm") == 0) {
        DWORD expected = 0;
        const DWORD self_tid = GetCurrentThreadId();
        g_gpu_comm_thread_id.compare_exchange_strong(expected, self_tid, std::memory_order_relaxed);
        mask = (g_gpu_comm_thread_id.load(std::memory_order_relaxed) == self_tid && topo.gpu_comm != 0)
                   ? topo.gpu_comm
                   : topo.gpu;
        boost = allow_boost;
    } else if (std::strcmp(name, "bb:DrawRec") == 0) {
        DWORD expected = 0;
        const DWORD self_tid = GetCurrentThreadId();
        g_draw_rec_thread_id.compare_exchange_strong(expected, self_tid, std::memory_order_relaxed);
        mask = (g_draw_rec_thread_id.load(std::memory_order_relaxed) == self_tid && topo.draw_rec != 0)
                   ? topo.draw_rec
                   : topo.gpu;
        boost = allow_boost;
    } else if (std::strcmp(name, "bb:VkRecorder") == 0) {
        DWORD expected = 0;
        const DWORD self_tid = GetCurrentThreadId();
        g_vk_recorder_thread_id.compare_exchange_strong(expected, self_tid, std::memory_order_relaxed);
        mask = (g_vk_recorder_thread_id.load(std::memory_order_relaxed) == self_tid && topo.vk_recorder != 0)
                   ? topo.vk_recorder
                   : topo.gpu;
        boost = allow_boost;
    } else if (std::strcmp(name, "bb:Present") == 0) {
        DWORD expected = 0;
        const DWORD self_tid = GetCurrentThreadId();
        g_present_thread_id.compare_exchange_strong(expected, self_tid, std::memory_order_relaxed);
        mask = (g_present_thread_id.load(std::memory_order_relaxed) == self_tid && topo.present != 0)
                   ? topo.present
                   : topo.gpu;
        boost = allow_boost;
    } else if (starts_with(name, "bb:Resolve") ||
               std::strcmp(name, "bb:TexBind") == 0 ||
               starts_with(name, "bb:VkRecorder")) {
        mask = topo.gpu;
        boost = allow_boost;
    } else if (starts_with(name, "bb:") ||
               starts_with(name, "bb-probe:") ||
               std::strcmp(name, "MOMainThread") == 0 ||
               starts_with(name, "MO Update") ||
               starts_with(name, "Mv_") ||
               starts_with(name, "CSChrBackInit") ||
               starts_with(name, "NexusRevolution") ||
               starts_with(name, "FrpgSaveLoad") ||
               starts_with(name, "DLUserPreferenc") ||
               starts_with(name, "Core.Logging") ||
               starts_with(name, "EzWorkPool") ||
               starts_with(name, "Core.Res.") ||
               starts_with(name, "FMOD") ||
               starts_with(name, "FSBank") ||
               starts_with(name, "SLSession") ||
               starts_with(name, "SL ") ||
               starts_with(name, "CSTrophy") ||
               starts_with(name, "SaveData") ||
               starts_with(name, "FrpgNet") ||
               starts_with(name, "SystemService") ||
               starts_with(name, "ImeEvent") ||
               starts_with(name, "FaceGen") ||
               starts_with(name, "KatanaMain")) {
        mask = topo.helper;
    }
    if (pinned && mask != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), mask);
    }
    if (boost) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
}
} // namespace
void bb_win32_set_thread_name(const char* name) {
    ULONG stack_guarantee = 65536;
    SetThreadStackGuarantee(&stack_guarantee);
    wchar_t wide[64];
    const int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 64);
    if (n > 0) {
        wide[63] = 0;
        SetThreadDescription(GetCurrentThread(), wide);
    }
    ApplyWin32ThreadTopologyByName(name);
    static const char* sampled = bb_env("BB_SAMPLE_THREAD");
    if (sampled && *sampled && std::strcmp(sampled, name) == 0) {
        HANDLE self = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self,
                            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                            FALSE, 0)) {
            std::printf("Runtime: sampling thread %s\n", name);
            std::thread{SampleThread, self, std::string{name}}.detach();
        }
    }
}

void bb_win32_describe_address(const void* address, char* text, unsigned size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(address, &mbi, sizeof(mbi))) {
        std::snprintf(text, size, "VirtualQuery failed (%lu)", GetLastError());
        return;
    }
    std::snprintf(text, size, "region %p+%#llx state %#lx protect %#lx type %#lx, allocation %p protect %#lx",
                  mbi.BaseAddress, (unsigned long long)mbi.RegionSize, mbi.State, mbi.Protect, mbi.Type,
                  mbi.AllocationBase, mbi.AllocationProtect);
}

void bb_guest_tls_set(void* tcb) {
    TlsSetValue(DWORD(bb_guest_tls_slot()), tcb);
}

} // extern "C"

// The slot is taken while the process starts: the GPU driver and the libraries take TLS indices
// as they load (NVIDIA's took the last of the 64 inline ones on a GTX 1050 laptop, Windows 10,
// before the guest asked for its slot).
namespace {
[[maybe_unused]] const int early_guest_tls_slot = bb_guest_tls_slot();
// Sleeps (libc++'s sleep_for, condition variable timeouts) in 1 ms steps, not 15.6 ms.
[[maybe_unused]] const bool timer_period = timeBeginPeriod(1) == TIMERR_NOERROR;

// The game first, the system not starved: the process a class above normal (the CPU goes to it
// before the system's and other programs' normal-priority work; audio, input and the compositor
// run higher anyway), no power throttling (EcoQoS: lower clocks, efficiency cores), and its GPU
// work above the other processes'. The threads keep their order among themselves: raising some
// alone (BB_STAGE_PRIORITY) had the game hand over half-written command buffers at loads.
// BB_PROCESS_PRIORITY=normal|above|high (default above).
bool RaiseProcessPriority() {
    const char* env = bb_env("BB_PROCESS_PRIORITY");
    const std::string level = env && *env ? env : "above";
    if (level == "normal" || level == "0") {
        return false;
    }
    const bool high = level == "high";
    const HANDLE process = GetCurrentProcess();
    const bool cpu =
        SetPriorityClass(process, high ? HIGH_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE throttling{
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                       PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        .StateMask = 0,
    };
    bool power =
        SetProcessInformation(process, ProcessPowerThrottling, &throttling, sizeof(throttling));
    if (!power) {
        // Windows 10 refuses the timer resolution flag (Windows 11).
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        power =
            SetProcessInformation(process, ProcessPowerThrottling, &throttling, sizeof(throttling));
    }
    // gdi32's D3DKMTSetProcessSchedulingPriorityClass: 3 above normal, 4 high.
    using SetGpuPriority = LONG(WINAPI*)(HANDLE, int);
    bool gpu = false;
    if (const HMODULE gdi = LoadLibraryA("gdi32.dll")) {
        const auto proc = GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass");
        if (const auto set = reinterpret_cast<SetGpuPriority>(reinterpret_cast<void*>(proc))) {
            gpu = set(process, high ? 4 : 3) == 0;
        }
    }
    std::fprintf(stderr, "Process priority: %s (CPU %s, power throttling %s, GPU %s)\n",
                 high ? "high" : "above normal", cpu ? "set" : "refused", power ? "off" : "kept",
                 gpu ? "set" : "refused");
    return cpu;
}
[[maybe_unused]] const bool process_priority = RaiseProcessPriority();

// Eagerly resolve Win8+ WaitOnAddress / WakeByAddress* at startup (safe even from fault handlers,
// no loader lock at wait time). Replaces MinGW libc++ std::atomic::wait yield/Sleep(0) polling.
using Win32WaitOnAddressFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using Win32WakeByAddressFn = VOID(WINAPI*)(PVOID);
struct Win32WaitAddrApi {
    Win32WaitOnAddressFn wait = nullptr;
    Win32WakeByAddressFn wake_one = nullptr;
    Win32WakeByAddressFn wake_all = nullptr;
    bool ready = false;
};
const Win32WaitAddrApi g_wait_addr_api = [] {
    Win32WaitAddrApi r{};
    HMODULE mod = LoadLibraryA("api-ms-win-core-synch-l1-2-0.dll");
    if (!mod) {
        mod = GetModuleHandleA("kernelbase.dll");
    }
    if (mod) {
        r.wait = reinterpret_cast<Win32WaitOnAddressFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, "WaitOnAddress")));
        r.wake_one = reinterpret_cast<Win32WakeByAddressFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, "WakeByAddressSingle")));
        r.wake_all = reinterpret_cast<Win32WakeByAddressFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, "WakeByAddressAll")));
        r.ready = (r.wait != nullptr && r.wake_one != nullptr && r.wake_all != nullptr);
    }
    return r;
}();
}

extern "C" {

int gettid(void) {
    return int(GetCurrentThreadId());
}

long sysconf(int name) {
    switch (name) {
    case _SC_PAGESIZE:
        return 4096;
    case _SC_NPROCESSORS_ONLN:
        return long(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    default:
        errno = EINVAL;
        return -1;
    }
}

unsigned bb_win32_available_cpus(void) {
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) {
        return unsigned(__builtin_popcountll(process));
    }
    return std::max(1u, unsigned(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
}

void bb_win32_background_thread(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
}

void bb_win32_critical_thread(int level) {
    // Never THREAD_PRIORITY_TIME_CRITICAL: bb:Present waits on Stage B, which waits on workers.
    // On <= 8 logical / unpinned CPUs, avoid boosting individual threads above workers at all.
    if (!Win32ThreadBoostAllowed(GetWin32Topology())) {
        return;
    }
    SetThreadPriority(GetCurrentThread(),
                      level >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
}

void bb_win32_pin_gpu_comm_core(void) {
    const auto& topo = GetWin32Topology();
    const DWORD self_tid = GetCurrentThreadId();
    g_gpu_comm_thread_id.store(self_tid, std::memory_order_relaxed);
    const DWORD_PTR m = topo.gpu_comm != 0 ? topo.gpu_comm : topo.gpu;
    if (m != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), m);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
}

void bb_win32_pin_draw_rec_core(void) {
    const auto& topo = GetWin32Topology();
    const DWORD self_tid = GetCurrentThreadId();
    g_draw_rec_thread_id.store(self_tid, std::memory_order_relaxed);
    const DWORD_PTR m = topo.draw_rec != 0 ? topo.draw_rec : topo.gpu;
    if (m != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), m);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
}

void bb_win32_pin_vk_recorder_core(void) {
    const auto& topo = GetWin32Topology();
    const DWORD self_tid = GetCurrentThreadId();
    g_vk_recorder_thread_id.store(self_tid, std::memory_order_relaxed);
    const DWORD_PTR m = topo.vk_recorder != 0 ? topo.vk_recorder : topo.gpu;
    if (m != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), m);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
}

void bb_win32_pin_present_core(void) {
    const auto& topo = GetWin32Topology();
    const DWORD self_tid = GetCurrentThreadId();
    g_present_thread_id.store(self_tid, std::memory_order_relaxed);
    const DWORD_PTR m = topo.present != 0 ? topo.present : topo.gpu;
    if (m != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), m);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
}

void bb_win32_pin_gpu_domain(void) {
    const auto& topo = GetWin32Topology();
    if (topo.gpu != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), topo.gpu);
    }
}

void bb_win32_pin_helper_domain(void) {
    if (g_win32_cpu_sets_disabled_for_bake.load(std::memory_order_acquire)) {
        return;
    }
    const auto& topo = GetWin32Topology();
    if (topo.helper != 0) {
        EnsureWin32ProcessDefaultCpuSets(topo);
        ApplyWin32ThreadPin(GetCurrentThread(), topo.helper);
    }
}

void bb_win32_disable_cpu_sets_for_bake(void) {
    g_win32_cpu_sets_disabled_for_bake.store(true, std::memory_order_release);
    auto& api = Win32CpuSetsApi::Get();
    if (api.set_proc) {
        (void)api.set_proc(GetCurrentProcess(), nullptr, 0u);
        api.process_default_set = false;
    }
    if (api.set_thr) {
        (void)api.set_thr(GetCurrentThread(), nullptr, 0u);
    }
}

void bb_win32_apply_thread_topology(void) {
    const auto& topo = GetWin32Topology();
    if (topo.game_main == 0) {
        return;
    }
    EnsureWin32ProcessDefaultCpuSets(topo);
    static std::atomic<bool> main_pinned{false};
    if (!main_pinned.exchange(true, std::memory_order_relaxed)) {
        if (HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE,
                                  g_main_thread_id)) {
            ApplyWin32ThreadPin(h, topo.game_main);
            SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
            CloseHandle(h);
        }
    }
}

uint64_t bb_win32_mono_ns(void) {
    static const uint64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? static_cast<uint64_t>(f.QuadPart) : 10000000ULL;
    }();
    LARGE_INTEGER cnt{};
    QueryPerformanceCounter(&cnt);
    return static_cast<uint64_t>((static_cast<unsigned __int128>(cnt.QuadPart) * 1000000000ULL) /
                                 freq);
}

uint32_t bb_win32_tid(void) {
    return static_cast<uint32_t>(GetCurrentThreadId());
}

void bb_win32_wait_u32(const void* addr, uint32_t expected) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        auto* p = static_cast<const uint32_t*>(addr);
        while (__atomic_load_n(p, __ATOMIC_ACQUIRE) == expected) {
            uint32_t cmp = expected;
            g_wait_addr_api.wait(const_cast<void*>(addr), &cmp, sizeof(uint32_t), INFINITE);
        }
        return;
    }
    reinterpret_cast<const std::atomic<uint32_t>*>(addr)->wait(expected,
                                                               std::memory_order_acquire);
}

int bb_win32_wait_u32_until_ns(const void* addr, uint32_t expected, uint64_t deadline_mono_ns) {
    if (!addr) {
        return 1;
    }
    auto* p = static_cast<const uint32_t*>(addr);
    if (__atomic_load_n(p, __ATOMIC_ACQUIRE) != expected) {
        return 1;
    }
    if (deadline_mono_ns == 0) {
        if (g_wait_addr_api.ready) {
            while (__atomic_load_n(p, __ATOMIC_ACQUIRE) == expected) {
                uint32_t cmp = expected;
                if (!g_wait_addr_api.wait(const_cast<void*>(addr), &cmp, sizeof(uint32_t),
                                          INFINITE) &&
                    GetLastError() != ERROR_TIMEOUT) {
                    SwitchToThread();
                }
            }
        } else {
            reinterpret_cast<const std::atomic<uint32_t>*>(addr)->wait(
                expected, std::memory_order_acquire);
        }
        return 1;
    }
    constexpr uint64_t kCoarseNs = 2'500'000ULL;
    constexpr uint64_t kSliceNs = 200'000ULL;
    constexpr uint64_t kSpinNs = 40'000ULL;
    for (;;) {
        if (__atomic_load_n(p, __ATOMIC_ACQUIRE) != expected) {
            return 1;
        }
        const uint64_t now = bb_win32_mono_ns();
        if (now >= deadline_mono_ns) {
            return 0;
        }
        const uint64_t left = deadline_mono_ns - now;
        if (left > kCoarseNs && g_wait_addr_api.ready) {
            const uint64_t ms64 = (left / 1'000'000ULL) - 1ULL;
            const DWORD ms = static_cast<DWORD>(ms64 > 0x7fffffffULL ? 0x7fffffffULL : ms64);
            uint32_t cmp = expected;
            const BOOL ok =
                g_wait_addr_api.wait(const_cast<void*>(addr), &cmp, sizeof(uint32_t), ms);
            if (__atomic_load_n(p, __ATOMIC_ACQUIRE) != expected) {
                return 1;
            }
            if (!ok && GetLastError() != ERROR_TIMEOUT) {
                SwitchToThread();
            }
            continue;
        }
        if (left > kSpinNs) {
            const uint64_t slice = (left - kSpinNs < kSliceNs) ? (left - kSpinNs) : kSliceNs;
            struct timespec req {
                .tv_sec = static_cast<time_t>(slice / 1'000'000'000ULL),
                .tv_nsec = static_cast<long>(slice % 1'000'000'000ULL),
            };
            bb_clock_nanosleep(CLOCK_MONOTONIC, 0, &req, nullptr);
            if (__atomic_load_n(p, __ATOMIC_ACQUIRE) != expected) {
                return 1;
            }
            continue;
        }
        while (bb_win32_mono_ns() < deadline_mono_ns) {
            if (__atomic_load_n(p, __ATOMIC_ACQUIRE) != expected) {
                return 1;
            }
            __builtin_ia32_pause();
        }
        return __atomic_load_n(p, __ATOMIC_ACQUIRE) != expected ? 1 : 0;
    }
}

void bb_win32_wake_one_u32(void* addr) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        g_wait_addr_api.wake_one(addr);
        return;
    }
    reinterpret_cast<std::atomic<uint32_t>*>(addr)->notify_one();
}

void bb_win32_wake_all_u32(void* addr) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        g_wait_addr_api.wake_all(addr);
        return;
    }
    reinterpret_cast<std::atomic<uint32_t>*>(addr)->notify_all();
}

void bb_win32_wait_u64(const void* addr, uint64_t expected) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        auto* p = static_cast<const uint64_t*>(addr);
        while (__atomic_load_n(p, __ATOMIC_ACQUIRE) == expected) {
            uint64_t cmp = expected;
            g_wait_addr_api.wait(const_cast<void*>(addr), &cmp, sizeof(uint64_t), INFINITE);
        }
        return;
    }
    reinterpret_cast<const std::atomic<uint64_t>*>(addr)->wait(expected,
                                                               std::memory_order_acquire);
}

void bb_win32_wake_one_u64(void* addr) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        g_wait_addr_api.wake_one(addr);
        return;
    }
    reinterpret_cast<std::atomic<uint64_t>*>(addr)->notify_one();
}

void bb_win32_wake_all_u64(void* addr) {
    if (!addr) {
        return;
    }
    if (g_wait_addr_api.ready) {
        g_wait_addr_api.wake_all(addr);
        return;
    }
    reinterpret_cast<std::atomic<uint64_t>*>(addr)->notify_all();
}

void bb_win32_yield_thread(void) {
    SwitchToThread();
}

void bb_win32_snapshot_gx_worker_cycles(uint64_t* out_self_cyc, uint64_t out_worker_cyc[16],
                                        uint32_t out_worker_tids[16], uint32_t* out_count) {
    ULONG64 self_c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &self_c);
    if (out_self_cyc) {
        *out_self_cyc = static_cast<uint64_t>(self_c);
    }
    const uint32_t n = std::min<uint32_t>(g_gx_worker_count.load(std::memory_order_acquire), 16u);
    if (out_count) {
        *out_count = n;
    }
    for (uint32_t i = 0; i < n; ++i) {
        ULONG64 wc = 0;
        if (g_gx_worker_handles[i]) {
            QueryThreadCycleTime(g_gx_worker_handles[i], &wc);
        }
        if (out_worker_cyc) {
            out_worker_cyc[i] = static_cast<uint64_t>(wc);
        }
        if (out_worker_tids) {
            out_worker_tids[i] = static_cast<uint32_t>(g_gx_worker_tids[i]);
        }
    }
}

int backtrace(void** buffer, int size) {
    return RtlCaptureStackBackTrace(1, DWORD(size), buffer, nullptr);
}

void backtrace_symbols_fd(void* const* buffer, int size, int fd) {
    for (int i = 0; i < size; ++i) {
        Dl_info info{};
        char line[600];
        const int n = dladdr(buffer[i], &info)
                          ? std::snprintf(line, sizeof(line), "%s+%#llx\n", info.dli_fname,
                                          (unsigned long long)(static_cast<const char*>(buffer[i]) -
                                                               static_cast<const char*>(info.dli_fbase)))
                          : std::snprintf(line, sizeof(line), "%p\n", buffer[i]);
        _write(fd, line, unsigned(n));
    }
}

size_t bb_win32_format_thread_stack(unsigned tid, char* out, size_t cap) {
    if (!out || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (tid == 0 || tid == GetCurrentThreadId()) {
        return 0;
    }
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                          FALSE, DWORD(tid));
    if (!h) {
        return 0;
    }
    DWORD64 pcs[24] = {};
    unsigned count = 0;
    if (SuspendThread(h) != DWORD(-1)) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(h, &ctx)) {
            UNWIND_HISTORY_TABLE hist{};
            bool leaf_stepped = false;
            for (unsigned f = 0; f < 24 && ctx.Rip != 0; ++f) {
                pcs[count++] = ctx.Rip;
                DWORD64 img_base = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &img_base, &hist);
                if (fn) {
                    PVOID handler_data = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, img_base, ctx.Rip, fn, &ctx, &handler_data,
                                     &establisher, nullptr);
                } else if (!leaf_stepped && ctx.Rsp != 0 && (ctx.Rsp & 7u) == 0) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rsp), &mbi, sizeof(mbi)) &&
                        mbi.State == MEM_COMMIT &&
                        !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                        ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                        ctx.Rsp += sizeof(DWORD64);
                        leaf_stepped = true;
                    } else {
                        break;
                    }
                } else {
                    break;
                }
            }
        }
        ResumeThread(h);
    }
    CloseHandle(h);

    size_t pos = 0;
    for (unsigned i = 0; i < count && pos + 1 < cap; ++i) {
        HMODULE mod = nullptr;
        char mod_name[MAX_PATH] = "?";
        DWORD64 rva = pcs[i];
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(pcs[i]), &mod) &&
            mod) {
            char full[MAX_PATH] = {};
            if (GetModuleFileNameA(mod, full, MAX_PATH) > 0) {
                const char* s1 = std::strrchr(full, '\\');
                const char* s2 = std::strrchr(full, '/');
                const char* base = (s1 && s2) ? (s1 > s2 ? s1 + 1 : s2 + 1)
                                              : (s1 ? s1 + 1 : (s2 ? s2 + 1 : full));
                std::snprintf(mod_name, sizeof(mod_name), "%s", base);
            }
            rva = pcs[i] - reinterpret_cast<DWORD64>(mod);
        }
        const int n = std::snprintf(out + pos, cap - pos, "    #%02u %s+%#llx\n", i, mod_name,
                                    static_cast<unsigned long long>(rva));
        if (n <= 0) {
            break;
        }
        const size_t avail = cap - pos - 1;
        pos += static_cast<size_t>(n) < avail ? static_cast<size_t>(n) : avail;
    }
    return pos;
}

} // extern "C"

// bb_setjmp/bb_longjmp (bbport_jmp.h): the Win64 callee-saved state, no SEH unwinding (guest
// frames between them have no unwind data). Slots: rbx rbp rdi rsi r12-r15, the caller's rsp
// and rip, MXCSR and the x87 control word, xmm6-15.
// bb_run_on_stack(function, argument, low, high): calls function(argument) on the stack
// [low, high), the TEB's stack bounds set to it meanwhile (Windows checks them).
asm(R"(
    .text
    .globl bb_setjmp
    .def bb_setjmp; .scl 2; .type 32; .endef
bb_setjmp:
    mov %rbx, 0(%rcx)
    mov %rbp, 8(%rcx)
    mov %rdi, 16(%rcx)
    mov %rsi, 24(%rcx)
    mov %r12, 32(%rcx)
    mov %r13, 40(%rcx)
    mov %r14, 48(%rcx)
    mov %r15, 56(%rcx)
    lea 8(%rsp), %rdx
    mov %rdx, 64(%rcx)
    mov (%rsp), %rdx
    mov %rdx, 72(%rcx)
    stmxcsr 80(%rcx)
    fnstcw 84(%rcx)
    movdqu %xmm6, 96(%rcx)
    movdqu %xmm7, 112(%rcx)
    movdqu %xmm8, 128(%rcx)
    movdqu %xmm9, 144(%rcx)
    movdqu %xmm10, 160(%rcx)
    movdqu %xmm11, 176(%rcx)
    movdqu %xmm12, 192(%rcx)
    movdqu %xmm13, 208(%rcx)
    movdqu %xmm14, 224(%rcx)
    movdqu %xmm15, 240(%rcx)
    xor %eax, %eax
    ret

    .globl bb_longjmp
    .def bb_longjmp; .scl 2; .type 32; .endef
bb_longjmp:
    mov %edx, %eax
    test %eax, %eax
    jnz 1f
    inc %eax
1:
    mov 0(%rcx), %rbx
    mov 8(%rcx), %rbp
    mov 16(%rcx), %rdi
    mov 24(%rcx), %rsi
    mov 32(%rcx), %r12
    mov 40(%rcx), %r13
    mov 48(%rcx), %r14
    mov 56(%rcx), %r15
    ldmxcsr 80(%rcx)
    fnclex
    fldcw 84(%rcx)
    movdqu 96(%rcx), %xmm6
    movdqu 112(%rcx), %xmm7
    movdqu 128(%rcx), %xmm8
    movdqu 144(%rcx), %xmm9
    movdqu 160(%rcx), %xmm10
    movdqu 176(%rcx), %xmm11
    movdqu 192(%rcx), %xmm12
    movdqu 208(%rcx), %xmm13
    movdqu 224(%rcx), %xmm14
    movdqu 240(%rcx), %xmm15
    mov 64(%rcx), %rsp
    jmp *72(%rcx)

    .globl bb_run_on_stack
    .def bb_run_on_stack; .scl 2; .type 32; .endef
bb_run_on_stack:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %rsi
    push %rdi
    push %r12
    mov %gs:8, %r12
    push %r12
    mov %gs:16, %r12
    push %r12
    mov %r9, %gs:8
    mov %r8, %gs:16
    mov %rcx, %rax
    mov %rdx, %rcx
    mov %r9, %rsp
    and $-16, %rsp
    sub $32, %rsp
    call *%rax
    lea -48(%rbp), %rsp
    pop %r12
    mov %r12, %gs:16
    pop %r12
    mov %r12, %gs:8
    pop %r12
    pop %rdi
    pop %rsi
    pop %rbx
    pop %rbp
    ret
)");
