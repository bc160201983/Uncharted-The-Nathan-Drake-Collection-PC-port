/* Crash reporter unit test (runtime_crash.c): first report wins, guest registers/stack/candidates,
 * Windows minidump (all threads) and Linux host-thread sampling. No game binary or GPU needed. */
#define _GNU_SOURCE 1
#include "runtime_crash.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#else
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#endif

#define GUEST_SIZE 65536
static unsigned char *guest;
static uint64_t fake_stack[128];
static char report_text[512 * 1024];
static volatile int worker_stop;

static const char *test_thread_name(void) { return "test-guest"; }

static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

static void *worker(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&worker_stop, __ATOMIC_RELAXED)) sleep_ms(10);
    return NULL;
}

#ifndef _WIN32
static void note_handler(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    gow3_crash_note_thread(context);
}
#endif

static void create_dir(const char *dir) {
#ifdef _WIN32
    if (_mkdir(dir) != 0) {
        fprintf(stderr, "cannot create %s\n", dir);
        exit(1);
    }
#else
    if (mkdir(dir, 0700) != 0) {
        perror("mkdir");
        exit(1);
    }
#endif
}

static int find_file(const char *dir, const char *extension, char *out, size_t size) {
#ifdef _WIN32
    char pattern[1024];
    snprintf(pattern, sizeof(pattern), "%s\\crash-*%s", dir, extension);
    struct _finddata_t data;
    intptr_t handle = _findfirst(pattern, &data);
    if (handle == -1) return 0;
    int found = 0;
    do {
        size_t n = strlen(data.name);
        if (n > strlen(extension) && !_stricmp(data.name + n - strlen(extension), extension)) {
            snprintf(out, size, "%s\\%s", dir, data.name);
            found = 1;
            break;
        }
    } while (_findnext(handle, &data) == 0);
    _findclose(handle);
    return found;
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(d)) != NULL) {
        size_t n = strlen(entry->d_name);
        if (n > strlen(extension) && strcmp(entry->d_name + n - strlen(extension), extension) == 0) {
            snprintf(out, size, "%s/%s", dir, entry->d_name);
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
#endif
}

static size_t read_text(const char *path, char *out, size_t capacity) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0;
    size_t got = fread(out, 1, capacity - 1, file);
    fclose(file);
    out[got] = 0;
    return got;
}

static uint64_t hash_text(const char *text, size_t length) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < length; ++i) {
        hash ^= (unsigned char)text[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

static void prepare_guest(void) {
#ifdef _WIN32
    guest = (unsigned char *)VirtualAlloc(NULL, GUEST_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    guest = (unsigned char *)malloc(GUEST_SIZE);
#endif
    assert(guest);
    memset(guest, 0x90, GUEST_SIZE);
    memset(fake_stack, 0, sizeof(fake_stack));
    fake_stack[0] = (uint64_t)(uintptr_t)(guest + 0x1234); /* guest return-address candidate */
    fake_stack[1] = 0x1122334455667788ull;
    fake_stack[2] = (uint64_t)(uintptr_t)(guest + 0x2468);
    fake_stack[8] = (uint64_t)(uintptr_t)&fake_stack[16]; /* rbp chain frame */
    fake_stack[9] = (uint64_t)(uintptr_t)(guest + 0x3456);
    fake_stack[16] = 0;
    fake_stack[17] = 0;
}

static void fill_synthetic_context(
#ifdef _WIN32
    CONTEXT *ctx, EXCEPTION_RECORD *record, EXCEPTION_POINTERS *info
#else
    ucontext_t *uc
#endif
) {
#ifdef _WIN32
    memset(ctx, 0, sizeof(*ctx));
    RtlCaptureContext(ctx);
    ctx->Rip = (DWORD64)((uintptr_t)guest + 0x1234);
    ctx->Rsp = (DWORD64)(uintptr_t)&fake_stack[0];
    ctx->Rbp = (DWORD64)(uintptr_t)&fake_stack[8];
    ctx->Rax = 0x1122334455667788ull;
    ctx->Rbx = 0x2233445566778899ull;
    ctx->Xmm0.Low = 0x0102030405060708ull;
    ctx->Xmm0.High = 0x1112131415161718ull;
    memset(record, 0, sizeof(*record));
    record->ExceptionCode = 0xC0000005u;
    record->ExceptionAddress = (void *)(uintptr_t)ctx->Rip;
    record->NumberParameters = 2;
    record->ExceptionInformation[0] = 0;
    record->ExceptionInformation[1] = 0x20;
    info->ExceptionRecord = record;
    info->ContextRecord = ctx;
#else
    memset(uc, 0, sizeof(*uc));
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)((uintptr_t)guest + 0x1234);
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)(uintptr_t)&fake_stack[0];
    uc->uc_mcontext.gregs[REG_RBP] = (greg_t)(uintptr_t)&fake_stack[8];
    uc->uc_mcontext.gregs[REG_RAX] = (greg_t)0x1122334455667788ull;
    uc->uc_mcontext.gregs[REG_RBX] = (greg_t)0x2233445566778899ull;
    uc->uc_mcontext.gregs[REG_EFL] = 0x246;
#endif
}

static void check_common(const char *text, int graphics) {
    assert(strstr(text, "Uncharted PC port crash report"));
    assert(strstr(text, graphics ? "Kind: graphics failure" : "Kind: fault"));
    assert(strstr(text, graphics ? "test graphics failure" : "test synthetic guest fault"));
    assert(strstr(text, "Registers:"));
    if (!graphics) assert(strstr(text, "rax=0x1122334455667788"));
    assert(strstr(text, "Frame-pointer chain from rbp:"));
    assert(strstr(text, "Guest stack bytes at rsp"));
    assert(strstr(text, "Stack return-address candidates"));
    assert(strstr(text, "Local-only diagnostics"));
    if (!graphics) {
        assert(strstr(text, "Thread: "));
        assert(strstr(text, "test-guest"));
        assert(strstr(text, "Guest image: base 0x"));
        assert(strstr(text, "guest offset 0x1234"));
        assert(strstr(text, "guest offset 0x2468"));
        assert(strstr(text, "guest offset 0x3456"));
    }
}

static void cleanup(const char *dir, const char *txt, const char *dmp) {
    if (txt && *txt) remove(txt);
    if (dmp && *dmp) remove(dmp);
#ifdef _WIN32
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--optout")) {
#ifdef _WIN32
        _putenv("GOW3_CRASH_REPORT=0");
#else
        setenv("GOW3_CRASH_REPORT", "0", 1);
#endif
        assert(!gow3_crash_configure(argv[2]));
        assert(!gow3_crash_report(GOW3_CRASH_FAULT, NULL, "opt-out must not write"));
        char txt[1024], dmp[1024];
        assert(!find_file(argv[2], ".txt", txt, sizeof(txt)));
        assert(!find_file(argv[2], ".dmp", dmp, sizeof(dmp)));
        puts("Crash report opt-out tests passed");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--default-text-only")) {
#ifdef _WIN32
        _putenv("GOW3_CRASH_DUMP=");
#else
        unsetenv("GOW3_CRASH_DUMP");
#endif
        create_dir(argv[2]);
        assert(gow3_crash_configure(argv[2]));
        gow3_crash_set_guest_image(guest, GUEST_SIZE);
        gow3_crash_set_thread_name_provider(test_thread_name);
        assert(gow3_crash_report(GOW3_CRASH_GRAPHICS, NULL, "text report only") == 1);
        char txt[1024], dmp[1024];
        assert(find_file(argv[2], ".txt", txt, sizeof(txt)));
        assert(!find_file(argv[2], ".dmp", dmp, sizeof(dmp)));
        assert(read_text(txt, report_text, sizeof(report_text)) > 200);
        cleanup(argv[2], txt, dmp);
        puts("Crash report default text-only tests passed");
        return 0;
    }
    int graphics = argc == 3 && !strcmp(argv[1], "--graphics");
    char dir[512];
    if (argc == 3 && (graphics || !strcmp(argv[1], "--plain"))) {
        snprintf(dir, sizeof(dir), "%s", argv[2]);
    } else {
        snprintf(dir, sizeof(dir), "crash-report-test-%lu", (unsigned long)
#ifdef _WIN32
                 GetCurrentProcessId()
#else
                 getpid()
#endif
        );
    }
    create_dir(dir);
    prepare_guest();
#ifdef _WIN32
    /* Minidumps are opt-in; exercise the explicit training/debugging switch here. */
    _putenv("GOW3_CRASH_DUMP=1");
#endif
    assert(gow3_crash_configure(dir));
    gow3_crash_set_guest_image(guest, GUEST_SIZE);
    gow3_crash_set_thread_name_provider(test_thread_name);
    gow3_crash_refresh_modules();

    pthread_t thread;
    pthread_create(&thread, NULL, worker, NULL);
    sleep_ms(80);
#ifndef _WIN32
    if (!graphics) {
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_sigaction = note_handler;
        action.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR2, &action, NULL);
        gow3_crash_enable_thread_capture(1);
    }
#endif
    int result;
    if (graphics) {
        result = gow3_crash_report(GOW3_CRASH_GRAPHICS, NULL, "test graphics failure");
    } else {
#ifdef _WIN32
        CONTEXT ctx;
        EXCEPTION_RECORD record;
        EXCEPTION_POINTERS info;
        fill_synthetic_context(&ctx, &record, &info);
        result = gow3_crash_report(GOW3_CRASH_FAULT, &info, "test synthetic guest fault");
#else
        ucontext_t uc;
        fill_synthetic_context(&uc);
        result = gow3_crash_report(GOW3_CRASH_FAULT, &uc, "test synthetic guest fault");
#endif
    }
    assert(result == 1);
    char txt[1024], dmp[1024];
    assert(find_file(dir, ".txt", txt, sizeof(txt)));
    size_t length = read_text(txt, report_text, sizeof(report_text));
    assert(length > 500);
    check_common(report_text, graphics);
    (void)graphics;
#ifdef _WIN32
    if (!graphics) assert(strstr(report_text, "xmm0=11121314151617180102030405060708"));
#endif
#ifndef _WIN32
    if (!graphics) {
        assert(strstr(report_text, "Other host threads sampled with SIGUSR2"));
        assert(!strstr(report_text, "(none captured"));
        assert(strstr(report_text, "  thread "));
    }
#else
    assert(find_file(dir, ".dmp", dmp, sizeof(dmp)));
    FILE *dump = fopen(dmp, "rb");
    assert(dump);
    unsigned char header[4] = {0};
    assert(fread(header, 1, 4, dump) == 4);
    assert(!memcmp(header, "MDMP", 4));
    fseek(dump, 0, SEEK_END);
    long dump_size = ftell(dump);
    fclose(dump);
    assert(dump_size > 4096);
#endif
    /* A second fault must not overwrite the first report (text or dump). */
    uint64_t before = hash_text(report_text, length);
    char txt_copy[1024];
    snprintf(txt_copy, sizeof(txt_copy), "%s", txt);
#ifdef _WIN32
    char dmp_copy[1024];
    snprintf(dmp_copy, sizeof(dmp_copy), "%s", dmp);
#endif
    int second = gow3_crash_report(GOW3_CRASH_FAULT, NULL, "second report must not overwrite");
    assert(second == 0);
    assert(read_text(txt, report_text, sizeof(report_text)) == length);
    assert(hash_text(report_text, length) == before);
    assert(!strstr(report_text, "second report must not overwrite"));
    assert(find_file(dir, ".txt", txt, sizeof(txt)));
    assert(!strcmp(txt_copy, txt));
#ifdef _WIN32
    assert(find_file(dir, ".dmp", dmp, sizeof(dmp)));
    assert(!strcmp(dmp_copy, dmp));
#endif
    __atomic_store_n(&worker_stop, 1, __ATOMIC_RELAXED);
    pthread_join(thread, NULL);
    puts(graphics ? "Crash report graphics tests passed" : "Crash report tests passed");
    if (!graphics && argc == 1) {
        char child_dir[600], child_txt[1024], child_dmp[1024];
        snprintf(child_dir, sizeof(child_dir), "%.500s-graphics", dir);
        cleanup(dir, txt, dmp);
        /* Exercise the no-exception (graphics failure) path in a fresh process. */
#ifdef _WIN32
        intptr_t status = _spawnl(_P_WAIT, argv[0], argv[0], "--graphics", child_dir, NULL);
        assert(status == 0);
#else
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            execl(argv[0], argv[0], "--graphics", child_dir, (char *)NULL);
            _exit(127);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
        (void)child_txt; (void)child_dmp;
        char text_only_dir[600];
        snprintf(text_only_dir, sizeof(text_only_dir), "%.500s-textonly", dir);
        cleanup(text_only_dir, NULL, NULL);
#ifdef _WIN32
        intptr_t text_status = _spawnl(_P_WAIT, argv[0], argv[0], "--default-text-only", text_only_dir, NULL);
        assert(text_status == 0);
#else
        pid_t text_child = fork();
        assert(text_child >= 0);
        if (text_child == 0) {
            execl(argv[0], argv[0], "--default-text-only", text_only_dir, (char *)NULL);
            _exit(127);
        }
        int text_status = 0;
        assert(waitpid(text_child, &text_status, 0) == text_child);
        assert(WIFEXITED(text_status) && WEXITSTATUS(text_status) == 0);
#endif
        puts("Crash report full tests passed");
    } else {
        cleanup(dir, txt, dmp);
    }
    return 0;
}
