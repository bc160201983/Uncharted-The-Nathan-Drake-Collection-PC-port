/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Crash-time diagnostics: one bounded, local-only crash report per process, plus a Windows
 * minidump (guest registers/stack, host stack, loaded modules and every host thread's stack).
 *
 * Adapted design ideas (no code copied verbatim) from:
 *  - cuesta4, GOW3rehooked commits 938b548b, 31e47700 and cc0053c0 (GPL-2.0-or-later): route
 *    guest-thread faults to the dump writer, write the dump on a helper thread with its own
 *    watchdog budget, persist the failure reason before ending the process, report graphics
 *    failures (device lost) before closing, and make a second fault wait for the first report.
 *  - Jhojan Jimenez, Supermedo/uncharted_pc commit a26f1b6 (GPL-2.0-or-later): write a small
 *    Windows minidump (indirectly referenced memory, thread info, no full heap) from a helper
 *    thread with a timeout; dbghelp resolved at startup; [rsp] and executable stack candidates.
 * This port's implementation keeps the first report and never overwrites an earlier file, adds
 * a plain-text report readable without a debugger, and samples host threads on Linux too. */
#if !defined(_WIN32)
#define _GNU_SOURCE 1
#endif
#include "runtime_crash.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#else
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <link.h>
#include <execinfo.h>
#endif

#define CRASH_DIR_MAX 1024
#define CRASH_PATH_MAX 1200
#define CRASH_TEXT_MAX (256 * 1024)
#define CRASH_MAX_MODULES 256
#define CRASH_NAME_MAX 128
#define CRASH_STACK_SCAN 32768
#define CRASH_STACK_DUMP 1024
#define CRASH_MAX_FRAMES 40
#define CRASH_MAX_RBP 24
#define CRASH_MAX_CANDIDATES 32
#define CRASH_MAX_THREADS 64
#define CRASH_THREAD_FRAMES 24
#define CRASH_WAIT_MS 30000
#define CRASH_THREAD_WAIT_MS 250

typedef struct {
    uintptr_t base, end;
    char name[CRASH_NAME_MAX];
} CrashModule;

typedef struct {
    uint64_t rip, rsp, rbp, rax, rbx, rcx, rdx, rsi, rdi;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, eflags;
    uint64_t xmm[16][2];
    int have_xmm;
} CrashRegs;

typedef struct {
    char *data;
    size_t len, cap;
    int truncated;
} Builder;

static char g_dir[CRASH_DIR_MAX];
static char g_base[96];
static char g_utc_time[32];
static int g_ready;
static volatile int g_state; /* 0 idle, 1 writing, 2 done */
static _Thread_local int t_in_report;
static uint64_t g_guest_base, g_guest_size;
static Gow3CrashThreadNameFn g_name_provider;
static unsigned g_dump_timeout_ms = 15000;
static CrashModule g_modules[2][CRASH_MAX_MODULES];
static int g_module_counts[2];
static volatile int g_module_active;
static char g_report[CRASH_TEXT_MAX];

static void crash_write_stderr(const char *text) {
#ifdef _WIN32
    HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    if (handle && handle != INVALID_HANDLE_VALUE) {
        WriteFile(handle, text, (DWORD)strlen(text), &written, NULL);
    }
#else
    size_t left = strlen(text);
    while (left > 0) {
        ssize_t n = write(2, text, left);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        text += n;
        left -= (size_t)n;
    }
#endif
}

static void crash_print_paths(const char *txt_path, const char *dmp_path, int txt_ok, int dump_wanted,
                              int dump_ok, int timed_out) {
    char line[CRASH_PATH_MAX + 160];
    if (txt_ok) {
        snprintf(line, sizeof(line), "Crash report: %.*s\n", CRASH_PATH_MAX - 1, txt_path);
    } else if (timed_out) {
        snprintf(line, sizeof(line), "Crash report: %.*s (writer timed out)\n", CRASH_PATH_MAX - 1, txt_path);
    } else {
        snprintf(line, sizeof(line), "Crash report: could not be written (%.*s)\n", CRASH_PATH_MAX - 1, txt_path);
    }
    crash_write_stderr(line);
    if (dump_wanted && dmp_path && *dmp_path) {
        if (dump_ok) {
            snprintf(line, sizeof(line), "Crash dump: %.*s\n", CRASH_PATH_MAX - 1, dmp_path);
        } else {
            snprintf(line, sizeof(line), "Crash dump: not written (%s)\n",
                     timed_out ? "timed out" : "dbghelp failed");
        }
        crash_write_stderr(line);
    }
}

static void bprintf(Builder *b, const char *format, ...) {
    if (b->len + 1 >= b->cap) {
        b->truncated = 1;
        return;
    }
    va_list args;
    va_start(args, format);
    int n = vsnprintf(b->data + b->len, b->cap - b->len, format, args);
    va_end(args);
    if (n < 0) {
        b->truncated = 1;
        return;
    }
    if ((size_t)n >= b->cap - b->len) {
        b->len = b->cap - 1;
        b->truncated = 1;
        return;
    }
    b->len += (size_t)n;
}

static int crash_read(uintptr_t address, void *out, size_t size) {
    if (!address || !out || !size) return 0;
#ifdef _WIN32
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)address, out, size, &got) && got == size;
#else
    struct iovec local = {out, size};
    struct iovec remote = {(void *)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
#endif
}

#ifndef _WIN32
static unsigned long crash_thread_id(void) {
    return (unsigned long)syscall(SYS_gettid);
}
#endif

static uint64_t crash_pid(void) {
#ifdef _WIN32
    return (uint64_t)GetCurrentProcessId();
#else
    return (uint64_t)getpid();
#endif
}

/* UTC civil time from the epoch, without localtime/gmtime locks. */
static void crash_utc(time_t t, int *year, int *month, int *day, int *hour, int *minute, int *second) {
    long long seconds = (long long)t;
    int days = (int)(seconds / 86400);
    int rem = (int)(seconds % 86400);
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    *hour = rem / 3600;
    *minute = (rem % 3600) / 60;
    *second = rem % 60;
    /* Howard Hinnant's civil_from_days. */
    long long z = (long long)days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    *year = (int)y;
    *month = (int)m;
    *day = (int)d;
}

#ifdef _WIN32
static int path_exists(const char *path) {
    wchar_t wide[CRASH_PATH_MAX];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)(sizeof(wide) / sizeof(wide[0])));
    return n > 0 && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
}
#endif

static void path_join(char *out, size_t size, const char *dir, const char *name) {
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    size_t n = strlen(dir);
    if (n > 0 && (dir[n - 1] == '/' || dir[n - 1] == '\\')) {
        snprintf(out, size, "%s%s", dir, name);
    } else {
        snprintf(out, size, "%s%c%s", dir, sep, name);
    }
}

#ifndef _WIN32
typedef struct {
    CrashModule *out;
    int *count;
} CrashModuleWalk;

static int crash_modules_callback(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    CrashModuleWalk *walk = data;
    uintptr_t low = UINTPTR_MAX, high = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X)) {
            uintptr_t start = info->dlpi_addr + ph->p_vaddr;
            uintptr_t end = start + ph->p_memsz;
            if (start < low) low = start;
            if (end > high) high = end;
        }
    }
    if (high <= low || *walk->count >= CRASH_MAX_MODULES) return 0;
    CrashModule *m = &walk->out[(*walk->count)++];
    m->base = low;
    m->end = high;
    const char *name = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : "(main executable)";
    const char *slash = strrchr(name, '/');
    snprintf(m->name, sizeof(m->name), "%.*s", (int)sizeof(m->name) - 1, slash ? slash + 1 : name);
    return 0;
}
#endif

static void crash_modules_refresh(void) {
    CrashModule temp[CRASH_MAX_MODULES];
    int count = 0;
    memset(temp, 0, sizeof(temp));
#ifdef _WIN32
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot != INVALID_HANDLE_VALUE) {
        MODULEENTRY32 entry;
        entry.dwSize = sizeof(entry);
        if (Module32First(snapshot, &entry)) {
            do {
                if (count >= CRASH_MAX_MODULES) break;
                CrashModule *m = &temp[count++];
                m->base = (uintptr_t)entry.modBaseAddr;
                m->end = m->base + entry.modBaseSize;
                const char *name = entry.szModule[0] ? entry.szModule : entry.szExePath;
                const char *slash = strrchr(name, '\\');
                if (!slash) slash = strrchr(name, '/');
                snprintf(m->name, sizeof(m->name), "%.*s", (int)sizeof(m->name) - 1, slash ? slash + 1 : name);
            } while (Module32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }
#else
    CrashModuleWalk walk = {temp, &count};
    dl_iterate_phdr(crash_modules_callback, &walk);
#endif
    int next = 1 - __atomic_load_n(&g_module_active, __ATOMIC_RELAXED);
    if (count > 0) memcpy(g_modules[next], temp, sizeof(CrashModule) * (size_t)count);
    g_module_counts[next] = count;
    __atomic_store_n(&g_module_active, next, __ATOMIC_RELEASE);
}

void gow3_crash_refresh_modules(void) {
    crash_modules_refresh();
}

static void crash_describe(char *out, size_t size, uintptr_t address) {
    if (g_guest_size && address >= g_guest_base && address - g_guest_base < g_guest_size) {
        snprintf(out, size, "guest offset 0x%llx", (unsigned long long)(address - g_guest_base));
        return;
    }
    int active = __atomic_load_n(&g_module_active, __ATOMIC_ACQUIRE);
    const CrashModule *modules = g_modules[active];
    int count = g_module_counts[active];
    for (int i = 0; i < count; ++i) {
        if (address >= modules[i].base && address < modules[i].end) {
            snprintf(out, size, "%s+0x%llx", modules[i].name, (unsigned long long)(address - modules[i].base));
            return;
        }
    }
    snprintf(out, size, "0x%llx", (unsigned long long)address);
}

static int crash_is_guest(uintptr_t address) {
    return g_guest_size && address >= g_guest_base && address - g_guest_base < g_guest_size;
}

static int crash_is_host_code(uintptr_t address) {
    if (address < 0x10000) return 0;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery((LPCVOID)address, &info, sizeof(info)) || info.State != MEM_COMMIT) return 0;
    DWORD protect = info.Protect & 0xff;
    return protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
           protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
#else
    int active = __atomic_load_n(&g_module_active, __ATOMIC_ACQUIRE);
    const CrashModule *modules = g_modules[active];
    int count = g_module_counts[active];
    for (int i = 0; i < count; ++i) {
        if (address >= modules[i].base && address < modules[i].end) return 1;
    }
    return 0;
#endif
}

static void crash_append_stack(Builder *b, const CrashRegs *regs) {
    char where[CRASH_NAME_MAX + 64];
    uintptr_t rsp = (uintptr_t)regs->rsp;
    bprintf(b, "Guest stack bytes at rsp (0x%llx):\n", (unsigned long long)rsp);
    if (!rsp) {
        bprintf(b, "  (no stack pointer)\n");
    } else {
        int any = 0;
        for (size_t offset = 0; offset < CRASH_STACK_DUMP; offset += 16) {
            unsigned char bytes[16];
            if (!crash_read(rsp + offset, bytes, sizeof(bytes))) {
                if (!any) bprintf(b, "  (stack memory is not readable)\n");
                break;
            }
            any = 1;
            bprintf(b, "  +0x%04zx:", offset);
            for (size_t i = 0; i < sizeof(bytes); ++i) bprintf(b, " %02x", bytes[i]);
            bprintf(b, "  ");
            for (size_t i = 0; i < sizeof(bytes); ++i) {
                unsigned char c = bytes[i];
                bprintf(b, "%c", c >= 0x20 && c < 0x7f ? (char)c : '.');
            }
            bprintf(b, "\n");
        }
    }
    bprintf(b, "Stack return-address candidates (first %d, scan of %d bytes from rsp):\n",
            CRASH_MAX_CANDIDATES, CRASH_STACK_SCAN);
    int shown = 0, unreadable = 0;
    uint64_t last = 0;
    for (size_t offset = 0; offset < CRASH_STACK_SCAN && shown < CRASH_MAX_CANDIDATES; offset += 8) {
        uint64_t value = 0;
        if (!crash_read((rsp + offset) & ~(uintptr_t)7, &value, sizeof(value))) {
            if (++unreadable > 64) break;
            continue;
        }
        unreadable = 0;
        if (!value || value == last || value < 0x10000) continue;
        last = value;
        if (crash_is_guest((uintptr_t)value) || crash_is_host_code((uintptr_t)value)) {
            crash_describe(where, sizeof(where), (uintptr_t)value);
            bprintf(b, "  [rsp+0x%04zx] 0x%016llx %s\n", offset, (unsigned long long)value, where);
            ++shown;
        }
    }
    if (!shown) bprintf(b, "  (none found)\n");
}

static void crash_append_registers(Builder *b, const CrashRegs *regs, uint64_t tid, int have_tid,
                                   const char *thread_name) {
    if (have_tid) {
        bprintf(b, "Thread: %llu%s%s%s\n", (unsigned long long)tid,
                thread_name && *thread_name ? " " : "", thread_name ? thread_name : "",
                thread_name && *thread_name ? "" : "(host)");
    } else {
        bprintf(b, "Thread: %s\n", thread_name && *thread_name ? thread_name : "(host)");
    }
    bprintf(b, "Registers:\n");
    bprintf(b, "  rip=0x%016llx rsp=0x%016llx rbp=0x%016llx rflags=0x%llx\n",
            (unsigned long long)regs->rip, (unsigned long long)regs->rsp,
            (unsigned long long)regs->rbp, (unsigned long long)regs->eflags);
    bprintf(b, "  rax=0x%016llx rbx=0x%016llx rcx=0x%016llx rdx=0x%016llx\n",
            (unsigned long long)regs->rax, (unsigned long long)regs->rbx,
            (unsigned long long)regs->rcx, (unsigned long long)regs->rdx);
    bprintf(b, "  rsi=0x%016llx rdi=0x%016llx\n",
            (unsigned long long)regs->rsi, (unsigned long long)regs->rdi);
    bprintf(b, "  r8 =0x%016llx r9 =0x%016llx r10=0x%016llx r11=0x%016llx\n",
            (unsigned long long)regs->r8, (unsigned long long)regs->r9,
            (unsigned long long)regs->r10, (unsigned long long)regs->r11);
    bprintf(b, "  r12=0x%016llx r13=0x%016llx r14=0x%016llx r15=0x%016llx\n",
            (unsigned long long)regs->r12, (unsigned long long)regs->r13,
            (unsigned long long)regs->r14, (unsigned long long)regs->r15);
    if (regs->have_xmm) {
        for (int i = 0; i < 16; i += 4) {
            bprintf(b, "  xmm%d=%016llx%016llx xmm%d=%016llx%016llx xmm%d=%016llx%016llx xmm%d=%016llx%016llx\n",
                    i, (unsigned long long)regs->xmm[i][1], (unsigned long long)regs->xmm[i][0],
                    i + 1, (unsigned long long)regs->xmm[i + 1][1], (unsigned long long)regs->xmm[i + 1][0],
                    i + 2, (unsigned long long)regs->xmm[i + 2][1], (unsigned long long)regs->xmm[i + 2][0],
                    i + 3, (unsigned long long)regs->xmm[i + 3][1], (unsigned long long)regs->xmm[i + 3][0]);
        }
    }
}

static const char *crash_kind_name(int kind) {
    switch (kind) {
    case GOW3_CRASH_FAULT: return "fault (guest/host CPU exception)";
    case GOW3_CRASH_HOST: return "host crash (abort/terminate/invalid operation)";
    case GOW3_CRASH_GRAPHICS: return "graphics failure (Vulkan device lost/GPU assertion)";
    default: return "unknown";
    }
}

static void crash_append_header(Builder *b, int kind, const char *reason, const char *txt_path,
                                const char *dmp_path, int dump_requested) {
    bprintf(b, "Uncharted PC port crash report\n");
    bprintf(b, "Kind: %s\n", crash_kind_name(kind));
    bprintf(b, "Reason: %s\n", reason && *reason ? reason : "unknown");
    const char *port_version = getenv("GOW3_PORT_VERSION");
    if (port_version && *port_version) {
        bprintf(b, "Port version: %s\n", port_version);
    }
    bprintf(b, "Time (UTC, process start): %s\n", g_utc_time);
    bprintf(b, "Process: %llu\n", (unsigned long long)crash_pid());
    if (g_guest_size) {
        bprintf(b, "Guest image: base 0x%llx size 0x%llx\n",
                (unsigned long long)g_guest_base, (unsigned long long)g_guest_size);
    } else {
        bprintf(b, "Guest image: not mapped yet\n");
    }
    bprintf(b, "Report file: %s\n", txt_path);
    if (dump_requested) {
        bprintf(b, "Minidump file (requested): %s\n", dmp_path);
    } else {
        bprintf(b, "Minidump file: not requested on this platform/run\n");
    }
    bprintf(b, "Local-only diagnostics: nothing is uploaded automatically.\n");
    bprintf(b, "----------------------------------------------------------------\n");
}

static void crash_append_rbp_chain(Builder *b, const CrashRegs *regs) {
    char where[CRASH_NAME_MAX + 64];
    uintptr_t rbp = (uintptr_t)regs->rbp;
    bprintf(b, "Frame-pointer chain from rbp:\n");
    int count = 0;
    for (int depth = 0; depth < CRASH_MAX_RBP && rbp; ++depth) {
        uintptr_t frame[2];
        if (!crash_read(rbp, frame, sizeof(frame)) || frame[0] <= rbp) break;
        crash_describe(where, sizeof(where), frame[1]);
        bprintf(b, "  #%d 0x%016llx %s\n", depth, (unsigned long long)frame[1], where);
        rbp = frame[0];
        ++count;
    }
    if (!count) bprintf(b, "  (no frame-pointer chain)\n");
}

#ifdef _WIN32
typedef BOOL(WINAPI *Gow3MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, int, const void *, const void *, const void *);

#pragma pack(push, 4) /* dbghelp.h declares MINIDUMP_EXCEPTION_INFORMATION packed to 4 bytes */
typedef struct {
    DWORD thread_id;
    EXCEPTION_POINTERS *exception_pointers;
    BOOL client_pointers;
} CrashMinidumpExceptionInfo;
#pragma pack(pop)

typedef struct {
    int kind;
    const void *native_context;
    char reason[300];
    char thread_name[64];
    unsigned long thread_id;
    int dump_wanted;
    int result_wanted;
    HANDLE txt_handle;
    HANDLE dmp_handle;
    char txt_path[CRASH_PATH_MAX];
    char dmp_path[CRASH_PATH_MAX];
    wchar_t txt_path_w[CRASH_PATH_MAX];
    wchar_t dmp_path_w[CRASH_PATH_MAX];
    volatile int txt_ok;
    volatile int dump_ok;
    /* The exception context copied out of the crashing thread's stack: the writer thread may
     * outlive the caller on a timeout, so it must not point into the caller's frame. */
    EXCEPTION_RECORD context_record;
    CONTEXT context_registers;
    EXCEPTION_POINTERS context_pointers;
} CrashJob;

static CrashJob g_job;
static wchar_t g_dir_w[CRASH_DIR_MAX];
static HMODULE g_dbghelp;
static Gow3MiniDumpWriteDumpFn g_minidump_write;
static int g_crash_dump_enabled = 0;
static volatile unsigned long g_helper_tid;

static int utf8_to_wide(const char *text, wchar_t *out, int capacity) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, out, capacity);
    if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, text, -1, out, capacity);
    return n > 0;
}

static int make_directories_w(wchar_t *path) {
    for (wchar_t *p = path + 1; *p; ++p) {
        if (*p != L'\\' && *p != L'/') continue;
        wchar_t saved = *p;
        *p = 0;
        if (!(p - path <= 3 && path[1] == L':')) {
            if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
        }
        *p = saved;
    }
    if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
    return 0;
}

static void crash_regs_windows(const CONTEXT *c, CrashRegs *regs) {
    memset(regs, 0, sizeof(*regs));
    regs->rip = c->Rip;
    regs->rsp = c->Rsp;
    regs->rbp = c->Rbp;
    regs->rax = c->Rax;
    regs->rbx = c->Rbx;
    regs->rcx = c->Rcx;
    regs->rdx = c->Rdx;
    regs->rsi = c->Rsi;
    regs->rdi = c->Rdi;
    regs->r8 = c->R8;
    regs->r9 = c->R9;
    regs->r10 = c->R10;
    regs->r11 = c->R11;
    regs->r12 = c->R12;
    regs->r13 = c->R13;
    regs->r14 = c->R14;
    regs->r15 = c->R15;
    regs->eflags = c->EFlags;
    regs->xmm[0][0] = c->Xmm0.Low; regs->xmm[0][1] = c->Xmm0.High;
    regs->xmm[1][0] = c->Xmm1.Low; regs->xmm[1][1] = c->Xmm1.High;
    regs->xmm[2][0] = c->Xmm2.Low; regs->xmm[2][1] = c->Xmm2.High;
    regs->xmm[3][0] = c->Xmm3.Low; regs->xmm[3][1] = c->Xmm3.High;
    regs->xmm[4][0] = c->Xmm4.Low; regs->xmm[4][1] = c->Xmm4.High;
    regs->xmm[5][0] = c->Xmm5.Low; regs->xmm[5][1] = c->Xmm5.High;
    regs->xmm[6][0] = c->Xmm6.Low; regs->xmm[6][1] = c->Xmm6.High;
    regs->xmm[7][0] = c->Xmm7.Low; regs->xmm[7][1] = c->Xmm7.High;
    regs->xmm[8][0] = c->Xmm8.Low; regs->xmm[8][1] = c->Xmm8.High;
    regs->xmm[9][0] = c->Xmm9.Low; regs->xmm[9][1] = c->Xmm9.High;
    regs->xmm[10][0] = c->Xmm10.Low; regs->xmm[10][1] = c->Xmm10.High;
    regs->xmm[11][0] = c->Xmm11.Low; regs->xmm[11][1] = c->Xmm11.High;
    regs->xmm[12][0] = c->Xmm12.Low; regs->xmm[12][1] = c->Xmm12.High;
    regs->xmm[13][0] = c->Xmm13.Low; regs->xmm[13][1] = c->Xmm13.High;
    regs->xmm[14][0] = c->Xmm14.Low; regs->xmm[14][1] = c->Xmm14.High;
    regs->xmm[15][0] = c->Xmm15.Low; regs->xmm[15][1] = c->Xmm15.High;
    regs->have_xmm = 1;
}

static void crash_append_host_windows(Builder *b, const EXCEPTION_POINTERS *info) {
    char where[CRASH_NAME_MAX + 64];
    bprintf(b, "Host stack (unwound with RtlVirtualUnwind, stops at guest code):\n");
    if (!info || !info->ContextRecord) {
        bprintf(b, "  (no context)\n");
        return;
    }
    CONTEXT ctx = *info->ContextRecord;
    for (int depth = 0; depth < CRASH_MAX_FRAMES; ++depth) {
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, NULL);
        crash_describe(where, sizeof(where), (uintptr_t)ctx.Rip);
        bprintf(b, "  #%d %s\n", depth, where);
        if (!fn) {
            if (depth) break;
            DWORD64 ret = 0;
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), (void *)(uintptr_t)ctx.Rsp, &ret, sizeof(ret), &got) ||
                got != sizeof(ret)) {
                break;
            }
            ctx.Rip = ret;
            ctx.Rsp += 8;
            continue;
        }
        PVOID handler_data = NULL;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher, NULL);
        if (!ctx.Rip) break;
    }
}

static void crash_build_report(CrashJob *job) {
    const EXCEPTION_POINTERS *info = job->native_context;
    CrashRegs regs;
    if (info && info->ContextRecord) {
        crash_regs_windows(info->ContextRecord, &regs);
    } else {
        memset(&regs, 0, sizeof(regs));
    }
    Builder b = {g_report, 0, sizeof(g_report) - 64, 0};
    crash_append_header(&b, job->kind, job->reason, job->txt_path, job->dmp_path, job->dump_wanted);
    crash_append_registers(&b, &regs, job->thread_id, 1, job->thread_name);
    crash_append_host_windows(&b, info);
    crash_append_rbp_chain(&b, &regs);
    crash_append_stack(&b, &regs);
    bprintf(&b, "Host threads: every thread's stack and registers are in the minidump%s.\n",
            job->dump_wanted ? "" : " (disabled: only this thread is described)");
    if (b.truncated) {
        b.cap = sizeof(g_report);
        memcpy(g_report + b.len, "\n(report truncated)\n", 20);
        b.len += 19;
        g_report[b.len] = 0;
    } else {
        g_report[b.len] = 0;
    }
}

static DWORD WINAPI crash_writer_thread(LPVOID unused) {
    (void)unused;
    g_helper_tid = (unsigned long)GetCurrentThreadId();
    CrashJob *job = &g_job;
    crash_build_report(job);
    if (job->txt_handle != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        size_t length = strlen(g_report);
        BOOL ok = WriteFile(job->txt_handle, g_report, (DWORD)length, &written, NULL);
        if (ok && written == length) {
            FlushFileBuffers(job->txt_handle);
            __atomic_store_n(&job->txt_ok, 1, __ATOMIC_RELEASE);
        }
    }
    if (job->dump_wanted && job->dmp_handle != INVALID_HANDLE_VALUE && g_minidump_write) {
        /* MiniDumpNormal | MiniDumpWithThreadInfo: modules, every thread's registers and stack.
         * Do not add IndirectlyReferencedMemory or ProcessThreadData here: dbghelp walks every
         * pointer found on every thread's stack (including guest addresses into multi-GB mappings
         * and driver stacks stopped in a lost device) and can spin past the timeout, leaving a
         * 0-byte .dmp and freezing the game on exit. This dump is deliberately small and is
         * written by a helper thread that the parent stops after GOW3_CRASH_DUMP_TIMEOUT_MS. */
        const unsigned flags = 0x1000u; /* MiniDumpNormal (0) | MiniDumpWithThreadInfo */
        CrashMinidumpExceptionInfo exception = {job->thread_id, (EXCEPTION_POINTERS *)job->native_context, FALSE};
        BOOL ok = g_minidump_write(GetCurrentProcess(), GetCurrentProcessId(), job->dmp_handle, (int)flags,
                                   &exception, NULL, NULL);
        if (ok) {
            FlushFileBuffers(job->dmp_handle);
            LARGE_INTEGER size = {0};
            if (GetFileSizeEx(job->dmp_handle, &size) && size.QuadPart > 0) {
                __atomic_store_n(&job->dump_ok, 1, __ATOMIC_RELEASE);
            }
        }
    }
    return 0;
}
#else /* POSIX/Linux */

typedef struct {
    volatile int ready;
    int tid;
    uint64_t rip, rsp, rbp, rdi;
    uint64_t frames[CRASH_THREAD_FRAMES];
    int depth;
} CrashThreadSlot;

static CrashThreadSlot g_slots[CRASH_MAX_THREADS];
static volatile int g_capture_enabled;
static volatile int g_capture_active;
static volatile int g_slot_next;

static void crash_regs_posix(const ucontext_t *uc, CrashRegs *regs) {
    memset(regs, 0, sizeof(*regs));
    if (!uc) return;
    const greg_t *g = uc->uc_mcontext.gregs;
    regs->rip = (uint64_t)g[REG_RIP];
    regs->rsp = (uint64_t)g[REG_RSP];
    regs->rbp = (uint64_t)g[REG_RBP];
    regs->rax = (uint64_t)g[REG_RAX];
    regs->rbx = (uint64_t)g[REG_RBX];
    regs->rcx = (uint64_t)g[REG_RCX];
    regs->rdx = (uint64_t)g[REG_RDX];
    regs->rsi = (uint64_t)g[REG_RSI];
    regs->rdi = (uint64_t)g[REG_RDI];
    regs->r8 = (uint64_t)g[REG_R8];
    regs->r9 = (uint64_t)g[REG_R9];
    regs->r10 = (uint64_t)g[REG_R10];
    regs->r11 = (uint64_t)g[REG_R11];
    regs->r12 = (uint64_t)g[REG_R12];
    regs->r13 = (uint64_t)g[REG_R13];
    regs->r14 = (uint64_t)g[REG_R14];
    regs->r15 = (uint64_t)g[REG_R15];
    regs->eflags = (uint64_t)g[REG_EFL];
}

/* Graphics failures have no CPU exception context: a best-effort snapshot of the failing
 * thread (its host stack is appended by backtrace() and the rbp chain). */
static void crash_regs_current_posix(CrashRegs *regs) {
    memset(regs, 0, sizeof(*regs));
#if defined(__x86_64__) && defined(__GNUC__)
    uint64_t rsp = 0, rbp = 0;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    __asm__ volatile("mov %%rbp, %0" : "=r"(rbp));
    regs->rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    regs->rsp = rsp + 8;
    regs->rbp = rbp;
#endif
}

void gow3_crash_enable_thread_capture(int enabled) {
    __atomic_store_n(&g_capture_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

int gow3_crash_note_thread(const void *native_context) {
    if (!__atomic_load_n(&g_capture_active, __ATOMIC_ACQUIRE) || !native_context) return 0;
    int slot = __atomic_fetch_add(&g_slot_next, 1, __ATOMIC_RELAXED);
    if (slot < 0 || slot >= CRASH_MAX_THREADS) return 1;
    CrashThreadSlot *s = &g_slots[slot];
    const ucontext_t *uc = native_context;
    const greg_t *g = uc->uc_mcontext.gregs;
    s->tid = (int)syscall(SYS_gettid);
    s->rip = (uint64_t)g[REG_RIP];
    s->rsp = (uint64_t)g[REG_RSP];
    s->rbp = (uint64_t)g[REG_RBP];
    s->rdi = (uint64_t)g[REG_RDI];
    s->frames[0] = s->rip;
    s->depth = 1;
    uintptr_t rbp = (uintptr_t)s->rbp;
    uintptr_t rip = (uintptr_t)s->rip;
    for (int depth = 1; depth < CRASH_THREAD_FRAMES && rbp; ++depth) {
        uintptr_t frame[2];
        if (!crash_read(rbp, frame, sizeof(frame)) || frame[0] <= rbp) break;
        rip = frame[1];
        rbp = frame[0];
        s->frames[s->depth++] = (uint64_t)rip;
    }
    __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
    return 1;
}

static void crash_monotonic(struct timespec *ts) {
    clock_gettime(CLOCK_MONOTONIC, ts);
}

static long crash_ms_since(const struct timespec *start) {
    struct timespec now;
    crash_monotonic(&now);
    return (long)(now.tv_sec - start->tv_sec) * 1000L + (now.tv_nsec - start->tv_nsec) / 1000000L;
}

static int crash_capture_other_threads(void) {
    if (!__atomic_load_n(&g_capture_enabled, __ATOMIC_ACQUIRE)) return 0;
    __atomic_store_n(&g_slot_next, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_capture_active, 1, __ATOMIC_RELEASE);
    int self = (int)syscall(SYS_gettid);
    int sent = 0;
    int dir = open("/proc/self/task", O_RDONLY | O_DIRECTORY);
    char buffer[4096];
    long n;
    while (dir >= 0 && (n = syscall(SYS_getdents64, dir, buffer, sizeof(buffer))) > 0) {
        for (long at = 0; at < n;) {
            struct {
                uint64_t ino;
                int64_t off;
                unsigned short reclen;
                unsigned char type;
                char name[];
            } *entry = (void *)(buffer + at);
            int tid = (int)strtol(entry->name, NULL, 10);
            if (tid > 0 && tid != self) {
                if (syscall(SYS_tgkill, getpid(), tid, SIGUSR2) == 0) ++sent;
            }
            at += entry->reclen;
        }
    }
    if (dir >= 0) close(dir);
    if (sent > 0) {
        struct timespec start;
        crash_monotonic(&start);
        for (;;) {
            int next = __atomic_load_n(&g_slot_next, __ATOMIC_ACQUIRE);
            if (next < 0) next = 0;
            if (next > CRASH_MAX_THREADS) next = CRASH_MAX_THREADS;
            int ready = 0;
            for (int i = 0; i < next; ++i) {
                if (__atomic_load_n(&g_slots[i].ready, __ATOMIC_ACQUIRE)) ++ready;
            }
            if (ready >= sent || next >= sent || crash_ms_since(&start) >= CRASH_THREAD_WAIT_MS) break;
            struct timespec pause = {0, 2 * 1000 * 1000};
            nanosleep(&pause, NULL);
        }
    }
    return sent;
}

static void crash_append_other_threads(Builder *b) {
    int next = __atomic_load_n(&g_slot_next, __ATOMIC_ACQUIRE);
    if (next < 0) next = 0;
    if (next > CRASH_MAX_THREADS) next = CRASH_MAX_THREADS;
    bprintf(b, "Other host threads sampled with SIGUSR2 (up to %d):\n", CRASH_THREAD_WAIT_MS);
    int shown = 0;
    for (int i = 0; i < next; ++i) {
        CrashThreadSlot *s = &g_slots[i];
        if (!__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE)) continue;
        char where[CRASH_NAME_MAX + 64];
        bprintf(b, "  thread %d rip=0x%016llx rsp=0x%016llx rbp=0x%016llx rdi=0x%016llx\n",
                s->tid, (unsigned long long)s->rip, (unsigned long long)s->rsp,
                (unsigned long long)s->rbp, (unsigned long long)s->rdi);
        for (int f = 0; f < s->depth; ++f) {
            crash_describe(where, sizeof(where), (uintptr_t)s->frames[f]);
            bprintf(b, "    #%d 0x%016llx %s\n", f, (unsigned long long)s->frames[f], where);
        }
        ++shown;
    }
    if (!shown) bprintf(b, "  (none captured; other threads may be gone or blocking SIGUSR2)\n");
}

static void crash_append_host_posix(Builder *b, const CrashRegs *regs) {
    char where[CRASH_NAME_MAX + 64];
    void *frames[48];
    int depth = backtrace(frames, 48);
    bprintf(b, "Host stack (backtrace, current thread):\n");
    int start = depth > 2 ? 2 : 0;
    int shown = 0;
    for (int i = start; i < depth; ++i) {
        crash_describe(where, sizeof(where), (uintptr_t)frames[i]);
        bprintf(b, "  #%d 0x%016llx %s\n", i - start, (unsigned long long)(uintptr_t)frames[i], where);
        ++shown;
    }
    if (!shown) bprintf(b, "  (no frames)\n");
    crash_append_rbp_chain(b, regs);
    crash_append_stack(b, regs);
}

static int crash_open_exclusive(const char *path) {
    return open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
}

#endif /* _WIN32 */

int gow3_crash_configure(const char *report_dir) {
    if (g_ready) return 1;
    const char *optout = getenv("GOW3_CRASH_REPORT");
    if (optout && optout[0] == '0' && optout[1] == 0) return 0;
    if (!report_dir || !*report_dir) return 0;
    if (strlen(report_dir) >= sizeof(g_dir)) return 0;
    snprintf(g_dir, sizeof(g_dir), "%.*s", (int)sizeof(g_dir) - 1, report_dir);
    size_t length = strlen(g_dir);
    while (length > 1 && (g_dir[length - 1] == '/' || g_dir[length - 1] == '\\')) g_dir[--length] = 0;
    /* Minidumps can be hundreds of MB: opt in explicitly with GOW3_CRASH_DUMP=1. */
    const char *dump_env = getenv("GOW3_CRASH_DUMP");
    int dump_enabled = dump_env && dump_env[0] == '1' && dump_env[1] == 0;
#ifdef _WIN32
    if (!utf8_to_wide(g_dir, g_dir_w, (int)(sizeof(g_dir_w) / sizeof(g_dir_w[0])))) return 0;
    if (make_directories_w(g_dir_w) != 0) return 0;
    if (dump_enabled) {
        g_dbghelp = LoadLibraryA("dbghelp.dll");
        if (g_dbghelp) {
            FARPROC proc = GetProcAddress(g_dbghelp, "MiniDumpWriteDump");
            if (proc) memcpy(&g_minidump_write, &proc, sizeof(g_minidump_write));
        }
        if (!g_minidump_write) dump_enabled = 0;
    }
    (void)dump_enabled;
#else
    for (char *p = g_dir + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(g_dir, 0755) != 0 && errno != EEXIST) {
            *p = '/';
            return 0;
        }
        *p = '/';
    }
    if (mkdir(g_dir, 0755) != 0 && errno != EEXIST) return 0;
    /* Load libgcc's unwinder now, not in the signal handler. */
    void *warm[2];
    (void)backtrace(warm, 2);
    (void)dump_enabled;
#endif
    time_t now = time(NULL);
    int year, month, day, hour, minute, second;
    crash_utc(now, &year, &month, &day, &hour, &minute, &second);
    snprintf(g_utc_time, sizeof(g_utc_time), "%04d-%02d-%02dT%02d:%02d:%02dZ", year, month, day, hour, minute,
             second);
    snprintf(g_base, sizeof(g_base), "crash-%04d%02d%02d-%02d%02d%02d-%llu", year, month, day, hour, minute, second,
             (unsigned long long)crash_pid());
    const char *timeout_env = getenv("GOW3_CRASH_DUMP_TIMEOUT_MS");
    if (timeout_env && *timeout_env) {
        long value = strtol(timeout_env, NULL, 10);
        if (value >= 100 && value <= 60000) g_dump_timeout_ms = (unsigned)value;
    }
#ifdef _WIN32
    g_crash_dump_enabled = dump_enabled;
#endif
    crash_modules_refresh();
    __atomic_store_n(&g_state, 0, __ATOMIC_RELEASE);
    t_in_report = 0;
    g_ready = 1;
    return 1;
}

void gow3_crash_set_guest_image(const void *base, uint64_t size) {
    g_guest_base = (uint64_t)(uintptr_t)base;
    g_guest_size = base ? size : 0;
}

void gow3_crash_set_thread_name_provider(Gow3CrashThreadNameFn fn) {
    g_name_provider = fn;
}

int gow3_crash_in_progress_or_done(void) {
    return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) != 0;
}

int gow3_crash_report(int kind, const void *native_context, const char *reason) {
    if (!g_ready) return 0;
    if (t_in_report) return 0;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        if ((unsigned long)GetCurrentThreadId() == g_helper_tid) return 0;
        for (unsigned waited = 0; waited < CRASH_WAIT_MS; waited += 5) {
            if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == 2) break;
            Sleep(5);
        }
#else
        struct timespec start;
        crash_monotonic(&start);
        while (crash_ms_since(&start) < CRASH_WAIT_MS) {
            if (__atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == 2) break;
            struct timespec pause = {0, 5 * 1000 * 1000};
            nanosleep(&pause, NULL);
        }
#endif
        return 0;
    }
    t_in_report = 1;
    const char *reason_text = reason && *reason ? reason : "unknown";
    const char *thread_name = g_name_provider ? g_name_provider() : NULL;
#ifdef _WIN32
    CrashJob *job = &g_job;
    memset(job, 0, sizeof(*job));
    job->kind = kind;
    job->thread_id = (unsigned long)GetCurrentThreadId();
    snprintf(job->reason, sizeof(job->reason), "%s", reason_text);
    snprintf(job->thread_name, sizeof(job->thread_name), "%s", thread_name ? thread_name : "");
    job->txt_handle = INVALID_HANDLE_VALUE;
    job->dmp_handle = INVALID_HANDLE_VALUE;
    job->dump_wanted = g_crash_dump_enabled && g_minidump_write != NULL;
    memset(&job->context_record, 0, sizeof(job->context_record));
    memset(&job->context_registers, 0, sizeof(job->context_registers));
    if (native_context) {
        const EXCEPTION_POINTERS *source = native_context;
        if (source->ExceptionRecord) job->context_record = *source->ExceptionRecord;
        if (source->ContextRecord) job->context_registers = *source->ContextRecord;
    } else {
        RtlCaptureContext(&job->context_registers);
        job->context_record.ExceptionCode = 0xE0000001; /* "no CPU exception": graphics failure/abort */
        job->context_record.ExceptionAddress = (void *)(uintptr_t)job->context_registers.Rip;
    }
    job->context_pointers.ExceptionRecord = &job->context_record;
    job->context_pointers.ContextRecord = &job->context_registers;
    job->native_context = &job->context_pointers;
    /* Pick a name no earlier report uses (the first report is never overwritten). */
    int opened = 0;
    for (int attempt = 0; attempt < 100 && !opened; ++attempt) {
        char base[112];
        if (attempt == 0) snprintf(base, sizeof(base), "%s", g_base);
        else snprintf(base, sizeof(base), "%s-%d", g_base, attempt + 1);
        char txt_name[128], dmp_name[128];
        snprintf(txt_name, sizeof(txt_name), "%s.txt", base);
        snprintf(dmp_name, sizeof(dmp_name), "%s.dmp", base);
        path_join(job->txt_path, sizeof(job->txt_path), g_dir, txt_name);
        path_join(job->dmp_path, sizeof(job->dmp_path), g_dir, dmp_name);
        if (path_exists(job->dmp_path)) continue;
        if (!utf8_to_wide(job->txt_path, job->txt_path_w, (int)(sizeof(job->txt_path_w) / sizeof(wchar_t))) ||
            !utf8_to_wide(job->dmp_path, job->dmp_path_w, (int)(sizeof(job->dmp_path_w) / sizeof(wchar_t)))) {
            break;
        }
        HANDLE txt = CreateFileW(job->txt_path_w, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, NULL);
        if (txt == INVALID_HANDLE_VALUE) {
            DWORD error = GetLastError();
            if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) continue;
            break;
        }
        job->txt_handle = txt;
        if (job->dump_wanted) {
            HANDLE dump = CreateFileW(job->dmp_path_w, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
            if (dump == INVALID_HANDLE_VALUE) {
                DWORD error = GetLastError();
                if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
                    CloseHandle(txt);
                    job->txt_handle = INVALID_HANDLE_VALUE;
                    DeleteFileW(job->txt_path_w);
                    continue;
                }
                job->dump_wanted = 0;
            } else {
                job->dmp_handle = dump;
            }
        }
        opened = 1;
    }
    if (!opened) {
        crash_write_stderr("Crash report: could not create a report file\n");
        g_ready = 0;
        __atomic_store_n(&g_state, 2, __ATOMIC_RELEASE);
        t_in_report = 0;
        return 1;
    }
    HANDLE writer = CreateThread(NULL, 1 << 20, crash_writer_thread, NULL, 0, NULL);
    int timed_out = 0;
    if (writer) {
        DWORD wait = WaitForSingleObject(writer, g_dump_timeout_ms + 5000u);
        if (wait == WAIT_TIMEOUT) timed_out = 1;
        else if (wait == WAIT_OBJECT_0) CloseHandle(writer);
    } else {
        /* No thread available: write the text report synchronously and skip the dump. */
        job->dump_wanted = 0;
        crash_build_report(job);
        DWORD written = 0;
        size_t length = strlen(g_report);
        if (WriteFile(job->txt_handle, g_report, (DWORD)length, &written, NULL) && written == length) {
            __atomic_store_n(&job->txt_ok, 1, __ATOMIC_RELEASE);
        }
    }
    if (timed_out && writer) {
        /* The writer is stuck inside dbghelp on a lost device. Stop it, close what it held and
         * remove the incomplete .dmp rather than leave a misleading 0-byte file behind. */
        TerminateThread(writer, 1);
        WaitForSingleObject(writer, 1000);
        CloseHandle(writer);
        if (job->txt_handle != INVALID_HANDLE_VALUE) CloseHandle(job->txt_handle);
        if (job->dmp_handle != INVALID_HANDLE_VALUE) CloseHandle(job->dmp_handle);
        job->txt_handle = INVALID_HANDLE_VALUE;
        job->dmp_handle = INVALID_HANDLE_VALUE;
        DeleteFileW(job->dmp_path_w);
    }
    int txt_ok = __atomic_load_n(&job->txt_ok, __ATOMIC_ACQUIRE);
    int dump_ok = __atomic_load_n(&job->dump_ok, __ATOMIC_ACQUIRE);
    crash_print_paths(job->txt_path, job->dmp_path, txt_ok, job->dump_wanted != 0, dump_ok, timed_out);
    if (!timed_out) {
        if (job->txt_handle != INVALID_HANDLE_VALUE) CloseHandle(job->txt_handle);
        if (job->dmp_handle != INVALID_HANDLE_VALUE) CloseHandle(job->dmp_handle);
        if (job->dump_wanted && !dump_ok && job->dmp_path[0]) {
            /* A failed or empty dump is not useful to a debugger: remove it; the text report
             * and the "Crash dump: not written" line still explain what happened. */
            DeleteFileW(job->dmp_path_w);
        }
    }
#else
    CrashRegs regs;
    if (native_context) crash_regs_posix(native_context, &regs);
    else crash_regs_current_posix(&regs);
    int sent = crash_capture_other_threads();
    (void)sent;
    char txt_path[CRASH_PATH_MAX] = "";
    int fd = -1;
    char base[112], txt_name[128];
    for (int attempt = 0; attempt < 100 && fd < 0; ++attempt) {
        if (attempt == 0) snprintf(base, sizeof(base), "%s", g_base);
        else snprintf(base, sizeof(base), "%s-%d", g_base, attempt + 1);
        snprintf(txt_name, sizeof(txt_name), "%s.txt", base);
        path_join(txt_path, sizeof(txt_path), g_dir, txt_name);
        fd = crash_open_exclusive(txt_path);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) {
        crash_write_stderr("Crash report: could not create a report file\n");
        __atomic_store_n(&g_capture_active, 0, __ATOMIC_RELEASE);
        g_ready = 0;
        __atomic_store_n(&g_state, 2, __ATOMIC_RELEASE);
        t_in_report = 0;
        return 1;
    }
    char dump_path[CRASH_PATH_MAX] = "";
    snprintf(txt_name, sizeof(txt_name), "%s.dmp", base);
    path_join(dump_path, sizeof(dump_path), g_dir, txt_name);
    Builder b = {g_report, 0, sizeof(g_report) - 64, 0};
    crash_append_header(&b, kind, reason_text, txt_path, dump_path, 0);
    crash_append_registers(&b, &regs, (uint64_t)crash_thread_id(), 1, thread_name);
    crash_append_host_posix(&b, &regs);
    crash_append_other_threads(&b);
    bprintf(&b, "Minidump: not available on this platform; this text report and the saved memory\n"
                "bytes above are the crash diagnostics (other host threads are sampled above).\n");
    if (b.truncated) {
        b.cap = sizeof(g_report);
        memcpy(g_report + b.len, "\n(report truncated)\n", 20);
        b.len += 19;
        g_report[b.len] = 0;
    } else {
        g_report[b.len] = 0;
    }
    __atomic_store_n(&g_capture_active, 0, __ATOMIC_RELEASE);
    size_t left = strlen(g_report);
    const char *at = g_report;
    int txt_ok = 1;
    while (left > 0) {
        ssize_t n = write(fd, at, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            txt_ok = 0;
            break;
        }
        at += n;
        left -= (size_t)n;
    }
    close(fd);
    crash_print_paths(txt_path, dump_path, txt_ok, 0, 0, 0);
#endif
    __atomic_store_n(&g_state, 2, __ATOMIC_RELEASE);
    t_in_report = 0;
    return 1;
}
