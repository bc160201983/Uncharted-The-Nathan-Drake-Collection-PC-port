#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Focused tests for the rwlock, semaphore and thread registries (SpartanPort 201a00f).
 * Links only runtime_rwlock.c, runtime_sema.c and runtime_thread.c, with the few runtime
 * services those files call when they create or retire a thread stubbed here. */
void runtime_thread_keys_cleanup(void) {}
void gow3_profile_current(const char *name) { (void)name; }
#ifdef _WIN32
int gow3_setjmp(gow3_jmp_buf buffer) { (void)buffer; return 0; }
void gow3_longjmp(gow3_jmp_buf buffer, int value) { (void)buffer; (void)value; abort(); }
#else
void *runtime_low_map(size_t size, int prot) { (void)size; (void)prot; return NULL; }
#endif

typedef int32_t (ABI *RwInit)(void **, void *const *, const char *);
typedef int32_t (ABI *RwOp)(void **);
typedef int32_t (ABI *SemCreate)(uint32_t *, const char *, uint32_t, int32_t, int32_t,
                                 const void *);
typedef int32_t (ABI *SemCountOp)(uint32_t, int32_t);
typedef int32_t (ABI *SemDelete)(uint32_t);
typedef void *(ABI *GuestEntryFn)(void *);
typedef int32_t (ABI *ThreadCreate)(void **, void **, GuestEntryFn, void *, const char *);
typedef int32_t (ABI *ThreadJoin)(void *, void **);
typedef int32_t (ABI *ThreadGetPrio)(void *, int *);

static int enabled(const char *name) {
    const char *e = getenv(name);
    return !(e && e[0] == '0');
}

static void expect_rw_order(const void *const *want, size_t count) {
    void *seen[16];
    size_t n = runtime_rwlock_order(seen, 16);
    assert(n == count);
    for (size_t i = 0; i < count; ++i) assert(seen[i] == want[i]);
}

static void expect_sema_order(const uint32_t *want, size_t count) {
    uint32_t seen[16];
    size_t n = runtime_sema_order(seen, 16);
    assert(n == count);
    for (size_t i = 0; i < count; ++i) assert(seen[i] == want[i]);
}

static void expect_thread_order(const void *const *want, size_t count) {
    void *seen[16];
    size_t n = runtime_thread_order(seen, 16);
    assert(n >= count);
    for (size_t i = 0; i < count; ++i) assert(seen[i] == want[i]);
}

static void test_rwlock(int front) {
    RwInit init = (RwInit)runtime_rwlock_resolve("6ULAa0fq4jA#libkernel");
    RwOp destroy = (RwOp)runtime_rwlock_resolve("BB+kb08Tl9A#libkernel");
    RwOp read = (RwOp)runtime_rwlock_resolve("Ox9i0c7L5w0#libkernel");
    RwOp unlock = (RwOp)runtime_rwlock_resolve("+L98PIbGttk#libkernel");
    assert(init && destroy && read && unlock);

    void *a = NULL, *b = NULL, *c = NULL;
    assert(init(&a, NULL, "a") == 0);
    assert(init(&b, NULL, "b") == 0);
    assert(init(&c, NULL, "c") == 0);
    const void *initial[3] = {c, b, a}; /* new entries go in front */
    expect_rw_order(initial, 3);
    /* The snapshot reports the full count when the caller's buffer is short. */
    void *slot[2] = {(void *)(uintptr_t)0x11, (void *)(uintptr_t)0x22};
    assert(runtime_rwlock_order(slot, 1) == 3);
    assert(slot[0] == c && slot[1] == (void *)(uintptr_t)0x22);

    assert(read(&a) == 0);
    const void *after_read[3] = {front ? a : c, front ? c : b, front ? b : a};
    expect_rw_order(after_read, 3);
    assert(unlock(&a) == 0);
    expect_rw_order(after_read, 3);

    /* Destroying a non-head entry moves it to the front and then unlinks it. */
    assert(destroy(&b) == 0);
    const void *after_b[2] = {front ? a : c, front ? c : a};
    expect_rw_order(after_b, 2);
    assert(destroy(&c) == 0);
    const void *only_a[1] = {a};
    expect_rw_order(only_a, 1);
    assert(destroy(&a) == 0);
    assert(runtime_rwlock_order(NULL, 0) == 0);
}

static void test_sema(int front) {
    SemCreate create = (SemCreate)runtime_sema_resolve("188x57JYp0g#libkernel");
    SemCountOp poll_sem = (SemCountOp)runtime_sema_resolve("12wOHk8ywb0#libkernel");
    SemCountOp signal_sem = (SemCountOp)runtime_sema_resolve("4czppHBiriw#libkernel");
    SemDelete delete_sem = (SemDelete)runtime_sema_resolve("R1Jvn8bSCW8#libkernel");
    assert(create && poll_sem && signal_sem && delete_sem);

    uint32_t a = 0, b = 0, c = 0;
    assert(create(&a, "a", 1, 1, 4, NULL) == 0);
    assert(create(&b, "b", 1, 1, 4, NULL) == 0);
    assert(create(&c, "c", 1, 1, 4, NULL) == 0);
    const uint32_t initial[3] = {c, b, a};
    expect_sema_order(initial, 3);

    /* The read-only waiter snapshot leaves the order alone, also for a non-head id. */
    assert(runtime_sema_waiters(b) == 0);
    expect_sema_order(initial, 3);

    assert(poll_sem(a, 1) == 0);
    const uint32_t after_poll[3] = {front ? a : c, front ? c : b, front ? b : a};
    expect_sema_order(after_poll, 3);
    assert(runtime_sema_waiters(b) == 0);
    expect_sema_order(after_poll, 3);

    assert(signal_sem(b, 1) == 0);
    const uint32_t after_signal[3] = {front ? b : c, front ? a : b, front ? c : a};
    expect_sema_order(after_signal, 3);

    /* Deletion scans the list itself; it must still find an entry wherever it was moved. */
    assert(delete_sem(a) == 0);
    const uint32_t after_delete_a[2] = {front ? b : c, front ? c : b};
    expect_sema_order(after_delete_a, 2);
    assert(delete_sem(b) == 0);
    const uint32_t only_c[1] = {c};
    expect_sema_order(only_c, 1);
    assert(delete_sem(c) == 0);
    assert(runtime_sema_order(NULL, 0) == 0);
    assert((uint32_t)delete_sem(a) == UINT32_C(0x80020003));
}

static ABI void *worker_entry(void *arg) { return arg; }

static void test_threads(int front) {
    ThreadCreate create = (ThreadCreate)runtime_thread_resolve("6UgtwV+0zb4#libkernel");
    ThreadJoin join = (ThreadJoin)runtime_thread_resolve("onNY9Byn-W8#libkernel");
    ThreadGetPrio get_prio =
        (ThreadGetPrio)runtime_thread_resolve("1tKyG7RlMJo#libkernel");
    assert(create && join && get_prio);

    runtime_thread_attach_main();
    void *main_thread = NULL;
    assert(runtime_thread_order(&main_thread, 1) == 1 && main_thread != NULL);
    void *first = NULL, *second = NULL;
    assert(create(&first, NULL, worker_entry, (void *)(uintptr_t)1, "first") == 0);
    assert(create(&second, NULL, worker_entry, (void *)(uintptr_t)2, "second") == 0);
    const void *initial[3] = {second, first, main_thread};
    expect_thread_order(initial, 3);

    int prio = 0;
    assert(get_prio(first, &prio) == 0 && prio == 700);
    const void *after_first[3] = {front ? first : second, front ? second : first, main_thread};
    expect_thread_order(after_first, 3);

    /* An unknown handle is not in the registry and changes nothing. */
    assert((uint32_t)get_prio((void *)(uintptr_t)0x1234, &prio) == UINT32_C(0x80020003));
    expect_thread_order(after_first, 3);

    assert(get_prio(second, &prio) == 0 && prio == 700);
    const void *after_second[3] = {second, first, main_thread};
    expect_thread_order(after_second, 3);

    assert(join(first, NULL) == 0);
    const void *after_join_first[3] = {front ? first : second, front ? second : first,
                                       main_thread};
    expect_thread_order(after_join_first, 3);
    assert(join(second, NULL) == 0);
    expect_thread_order(after_second, 3);
}

typedef struct {
    void *locks[3];
    uint32_t sems[3];
    void *threads[2];
    int rounds;
    size_t thread_count;
} Stress;

static void *stress_worker(void *context) {
    Stress *s = context;
    RwOp read = (RwOp)runtime_rwlock_resolve("Ox9i0c7L5w0#libkernel");
    RwOp unlock = (RwOp)runtime_rwlock_resolve("+L98PIbGttk#libkernel");
    SemCountOp poll_sem = (SemCountOp)runtime_sema_resolve("12wOHk8ywb0#libkernel");
    SemCountOp signal_sem = (SemCountOp)runtime_sema_resolve("4czppHBiriw#libkernel");
    ThreadGetPrio get_prio = (ThreadGetPrio)runtime_thread_resolve("1tKyG7RlMJo#libkernel");
    for (int i = 0; i < s->rounds; ++i) {
        for (int j = 0; j < 3; ++j) {
            assert(read(&s->locks[j]) == 0);
            assert(unlock(&s->locks[j]) == 0);
            assert(poll_sem(s->sems[j], 1) == 0);
            assert(signal_sem(s->sems[j], 1) == 0);
        }
        for (int j = 0; j < 2; ++j) {
            int prio = 0;
            assert(get_prio(s->threads[j], &prio) == 0 && prio == 700);
        }
        void *seen[16];
        assert(runtime_rwlock_order(seen, 16) == 3);
        uint32_t ids[16];
        assert(runtime_sema_order(ids, 16) == 3);
        assert(runtime_thread_order(seen, 16) == s->thread_count);
    }
    return NULL;
}

static void test_stress(void) {
    enum { WORKERS = 4, ROUNDS = 400 };
    RwInit rw_init = (RwInit)runtime_rwlock_resolve("6ULAa0fq4jA#libkernel");
    RwOp rw_destroy = (RwOp)runtime_rwlock_resolve("BB+kb08Tl9A#libkernel");
    SemCreate sem_create = (SemCreate)runtime_sema_resolve("188x57JYp0g#libkernel");
    SemDelete sem_delete = (SemDelete)runtime_sema_resolve("R1Jvn8bSCW8#libkernel");
    ThreadCreate thread_create =
        (ThreadCreate)runtime_thread_resolve("6UgtwV+0zb4#libkernel");
    ThreadJoin thread_join = (ThreadJoin)runtime_thread_resolve("onNY9Byn-W8#libkernel");
    ThreadGetPrio get_prio =
        (ThreadGetPrio)runtime_thread_resolve("1tKyG7RlMJo#libkernel");
    Stress s = {.rounds = ROUNDS};
    void *main_thread = NULL;
    assert(runtime_thread_order(&main_thread, 1) >= 1);
    assert(thread_create(&s.threads[0], NULL, worker_entry, NULL, "s0") == 0);
    assert(thread_create(&s.threads[1], NULL, worker_entry, NULL, "s1") == 0);
    s.thread_count = runtime_thread_order(NULL, 0);
    assert(s.thread_count >= 2);
    for (int j = 0; j < 3; ++j) {
        assert(rw_init(&s.locks[j], NULL, "stress") == 0);
        assert(sem_create(&s.sems[j], "stress", 1, WORKERS * ROUNDS, WORKERS * ROUNDS, NULL) ==
               0);
    }
    pthread_t workers[WORKERS];
    for (int i = 0; i < WORKERS; ++i)
        assert(pthread_create(&workers[i], NULL, stress_worker, &s) == 0);
    for (int i = 0; i < WORKERS; ++i) assert(pthread_join(workers[i], NULL) == 0);
    /* The stress workers never leave an entry behind or corrupt a link. */
    assert(runtime_rwlock_order(NULL, 0) == 3);
    uint32_t ids[16];
    assert(runtime_sema_order(ids, 16) == 3);
    for (int j = 0; j < 3; ++j) assert(sem_delete(s.sems[j]) == 0);
    assert(runtime_sema_order(NULL, 0) == 0);
    for (int j = 0; j < 3; ++j) assert(rw_destroy(&s.locks[j]) == 0);
    assert(runtime_rwlock_order(NULL, 0) == 0);
    int prio = 0;
    assert(get_prio(s.threads[0], &prio) == 0 && get_prio(s.threads[1], &prio) == 0);
    assert(thread_join(s.threads[0], NULL) == 0 && thread_join(s.threads[1], NULL) == 0);
}

int main(void) {
    const int rw_front = enabled("GOW3_RWLOCK_FRONT");
    const int sema_front = enabled("GOW3_SEMA_FRONT");
    const int thread_front = enabled("GOW3_THREAD_FRONT");
    test_rwlock(rw_front);
    test_sema(sema_front);
    test_threads(thread_front);
    test_stress();
    printf("PASS: runtime registry move-to-front (rw=%d sema=%d thread=%d)\n", rw_front,
           sema_front, thread_front);
    return 0;
}
