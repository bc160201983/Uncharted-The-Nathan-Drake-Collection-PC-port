/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Crash-time diagnostics: the first fatal event writes one bounded, local report (and a minidump
 * on Windows); later events never overwrite it. Design adapted from cuesta4's GOW3rehooked
 * commits 938b548b/31e47700/cc0053c0 and Jhojan Jimenez's Supermedo/uncharted_pc commit
 * a26f1b6 (both GPL-2.0-or-later); see runtime_crash.c. */
#ifndef GOW3_RUNTIME_CRASH_H
#define GOW3_RUNTIME_CRASH_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

enum Gow3CrashKind {
    GOW3_CRASH_FAULT = 0,    /* a CPU fault in guest code, the loader or the runtime */
    GOW3_CRASH_HOST = 1,     /* abort / std::terminate / invalid parameter / pure virtual call */
    GOW3_CRASH_GRAPHICS = 2, /* Vulkan device lost, GPU assertion, graphics failure */
};

/* Prepares the report directory (creates it), snapshots loaded modules, loads dbghelp on
 * Windows (at startup, not while crashing), and reads the optional environment switches:
 * GOW3_CRASH_REPORT=0 disables crash reports entirely. Text logs are on by default; the
 * Windows minidump is opt-in with GOW3_CRASH_DUMP=1 (unset or 0 keeps only the text report).
 * Returns 1 when reports are enabled and the directory is ready. */
int gow3_crash_configure(const char *report_dir);
void gow3_crash_set_guest_image(const void *base, uint64_t size);

/* The guest thread's name for the crashing thread ("main", "host", ...), or NULL. Called on
 * the thread that enters gow3_crash_report, before any writer thread starts. */
typedef const char *(*Gow3CrashThreadNameFn)(void);
void gow3_crash_set_thread_name_provider(Gow3CrashThreadNameFn fn);

/* Refresh the host module snapshot (normal process context, e.g. after Vulkan loads its DLLs). */
void gow3_crash_refresh_modules(void);

/* Writes the first crash report (and, on Windows, a minidump) for this process. native_context
 * is EXCEPTION_POINTERS* on Windows and const ucontext_t* on POSIX; NULL captures the calling
 * thread (graphics failures and host aborts without an exception record). Bounded: the Windows
 * dump writer gets its own timeout and later callers wait only up to a fixed limit. Returns 1
 * only for the caller that claimed and wrote the first report; later calls return 0 and leave
 * the first report untouched. Safe to call from a signal/exception handler (the writer thread
 * on Windows; direct, lock-free file I/O on POSIX). */
int gow3_crash_report(int kind, const void *native_context, const char *reason);

/* Nonzero once any crash report has been claimed (being written or finished). Fatal handlers
 * use this to let additional faults wait for the first report instead of starting another. */
int gow3_crash_in_progress_or_done(void);

#ifndef _WIN32
/* Linux: after probe.c installs its SIGUSR2 handler, enable other-thread sampling. The handler
 * calls gow3_crash_note_thread(context); it returns 1 when the thread was recorded for the
 * report being written (the caller then skips its normal hang-dump printing). */
void gow3_crash_enable_thread_capture(int enabled);
int gow3_crash_note_thread(const void *native_context);
#endif

#ifdef __cplusplus
}
#endif
#endif
