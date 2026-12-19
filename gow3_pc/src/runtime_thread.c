/* Guest threads on host pthreads. Each guest thread owns a FreeBSD-style TCB
 * (variant II: static TLS below the TCB). The loader rewrites the eboot's
 * `mov rax, fs:[0]` into `mov rax, gs:[0]`, so GS base = guest TCB while glibc
 * keeps FS. Priorities/affinity are recorded, not enforced by a PS4 scheduler.
 * Windows: GS is the TEB and cannot be moved. The guest TCB lives in a TLS slot of the TEB
 * instead, and the loader rewrites the load to `mov rax, gs:[0x1480+8*slot]` (TlsSlots),
 * the same 9-byte instruction with another displacement. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <errno.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/syscall.h>
#include <sys/mman.h>
#include <asm/prctl.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define ATTR_MAGIC UINT32_C(0x41545452)
#define STACK_MARGIN (256*1024)
#define MIN_STACK (64*1024)
#define DEFAULT_STACK (1024*1024)
#define DEFAULT_PRIO 700

typedef void *(ABI *GuestEntry)(void *);
typedef struct ThreadAttr {
    uint32_t magic;
    int detached, policy, prio, inherit;
    uint64_t stack, guard, affinity;
    struct ThreadAttr *next;
} ThreadAttr;
typedef struct GuestThread {
    /* Guest-visible TCB is allocated separately; this is the ScePthread handle. */
    uint64_t *tcb;
    unsigned char *tls_block;
    pthread_t host;
    GuestEntry entry;
    void *argument, *result;
    ThreadAttr attr;
    char name[32];
    int detached, finished, joined, host_owned;
#ifdef _WIN32
    gow3_jmp_buf exit_jump; /* no SEH unwinding through guest frames */
#else
    jmp_buf exit_jump;
#endif
    struct GuestThread *next;
} GuestThread;

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static ThreadAttr *attributes;
static GuestThread *threads;
static _Thread_local GuestThread *current;
static _Thread_local int32_t guest_errno;
static const unsigned char *tls_template;
static uint64_t tls_filesz, tls_memsz, tls_align=16;
static size_t created, joined_count, exited;

void runtime_set_main_tls(const void *data,uint64_t filesz,uint64_t memsz,uint64_t align) {
    tls_template=data; tls_filesz=filesz; tls_memsz=memsz; tls_align=align ? align : 16;
}
static uint64_t tls_offset(void) { return (tls_memsz+tls_align-1)&~(tls_align-1); }
int runtime_thread_read_tls_u64(int64_t offset, uint64_t *value) {
    if (!value || !current || !current->tcb) return 0;
    const uint64_t before = tls_offset();
    if (offset < 0) {
        const uint64_t distance = (uint64_t)(-(offset+1))+1;
        if (distance > before) return 0;
    } else if ((uint64_t)offset > 256-sizeof(*value)) return 0;
    memcpy(value, (const unsigned char *)current->tcb+offset, sizeof(*value));
    return 1;
}
#ifdef _WIN32
/* TEB TlsSlots[64] start at gs:0x1480; slots 64+ live elsewhere and cannot be used. */
static DWORD tls_slot=TLS_OUT_OF_INDEXES;
uint32_t runtime_thread_tcb_offset(void) {
    if (tls_slot==TLS_OUT_OF_INDEXES) {
        tls_slot=TlsAlloc();
        if (tls_slot>=64) { fprintf(stderr,"STOP: no TEB TLS slot below 64 (got %lu)\n",tls_slot); exit(21); }
    }
    return 0x1480+8*(uint32_t)tls_slot;
}
/* gow3 1 Nov 2026 (the 2 GB video memory simulation died at start with STATUS_STACK_OVERFLOW in
 * ucrtbase's __chkstk): guest code runs PS4 fibers whose stacks lie in guest memory
 * (0x10'0000'0000 and up). __chkstk probes from the TEB's StackLimit down to the new stack pointer
 * when that is below the limit. While the thread's own stack sits below guest memory (Windows'
 * usual place) a fiber stack is above it and nothing happens; when the address space is crowded
 * (large video memory reservations, as on small cards spilling into system memory) Windows places
 * thread stacks higher, the fiber stack is below StackLimit, and __chkstk walked gigabytes down
 * through the thread's guard page: "stack overflow". Such a thread's stack is now committed in
 * full (no guard page growth needed any more) and its StackLimit set to the start of guest
 * memory, so fiber stacks count as inside the stack. Threads whose stack is below guest memory
 * are left as they are. GOW3_STACK_WIDEN=0: off. */
void runtime_thread_widen_stack_limit(void) {
    static int enabled=-1;
    if (enabled<0) { const char *e=getenv("GOW3_STACK_WIDEN"); enabled=!(e && e[0]=='0'); }
    if (!enabled) return;
    const uintptr_t guest_low=UINT64_C(0x1000000000);
    NT_TIB *tib=(NT_TIB *)NtCurrentTeb();
    const uintptr_t limit=(uintptr_t)tib->StackLimit, base=(uintptr_t)tib->StackBase;
    if (limit<=guest_low) return;
    MEMORY_BASIC_INFORMATION region;
    if (!VirtualQuery((LPCVOID)(base-1),&region,sizeof(region))) return;
    const uintptr_t reservation=(uintptr_t)region.AllocationBase;
    if (reservation<limit) {
        DWORD old;
        if (!VirtualAlloc((void *)reservation,limit-reservation,MEM_COMMIT,PAGE_READWRITE) ||
            !VirtualProtect((void *)reservation,limit-reservation,PAGE_READWRITE,&old)) {
            fprintf(stderr,"Runtime: thread stack at 0x%llx could not be committed (%lu); fiber stacks may stop it\n",
                    (unsigned long long)base,GetLastError());
            return;
        }
    }
    tib->StackLimit=(PVOID)guest_low;
    static int told;
    if (!told) {
        told=1;
        printf("Runtime: thread stacks above guest memory (0x%llx): committed in full, fiber stacks inside "
               "their bounds (GOW3_STACK_WIDEN=0: off)\n",(unsigned long long)base);
        fflush(stdout);
    }
}
static void set_gs(void *base) {
    runtime_thread_tcb_offset();
    if (!TlsSetValue(tls_slot,base)) { fprintf(stderr,"STOP: TlsSetValue failed (%lu)\n",GetLastError()); exit(21); }
}
#define tls_block_alloc(size) _aligned_malloc(size,64)
#else
static void set_gs(void *base) {
    if (syscall(SYS_arch_prctl,ARCH_SET_GS,(unsigned long)base)) { perror("STOP: arch_prctl(ARCH_SET_GS)"); exit(21); }
}
#define tls_block_alloc(size) aligned_alloc(64,size)
#endif
/* Build TCB/static TLS for the calling host thread and point GS at it. */
static void attach(GuestThread *t) {
    uint64_t offset=tls_offset();
    size_t total=offset+256;
    unsigned char *block=tls_block_alloc((total+63)&~(size_t)63);
    if (!block) { fputs("Cannot allocate guest TLS\n",stderr); exit(1); }
    memset(block,0,total);
    if (tls_filesz) memcpy(block,tls_template,tls_filesz);
    uint64_t *tcb=(uint64_t *)(block+offset);
    static uint64_t dtv[3];
    tcb[0]=(uint64_t)(uintptr_t)tcb;         /* tcb_self */
    tcb[1]=(uint64_t)(uintptr_t)dtv;         /* tcb_dtv (static module only) */
    tcb[2]=(uint64_t)(uintptr_t)t;           /* tcb_thread */
    t->tls_block=block; t->tcb=tcb;
    set_gs(tcb);
    current=t;
}
static GuestThread *new_thread(void) {
    GuestThread *t=calloc(1,sizeof(*t));
    if (!t) return NULL;
    t->attr=(ThreadAttr){.magic=ATTR_MAGIC,.policy=1,.prio=DEFAULT_PRIO,.stack=DEFAULT_STACK,.affinity=0x7f};
    return t;
}
static void publish(GuestThread *t) {
    pthread_mutex_lock(&lock); t->next=threads; threads=t; pthread_mutex_unlock(&lock);
}
/* Host threads that call into guest code without being created by the guest
 * (the main thread, test threads) get a record on first use. */
GuestThread *runtime_thread_current(void) {
    if (current) return current;
    GuestThread *t=new_thread();
    if (!t) { fputs("Cannot allocate guest thread\n",stderr); exit(1); }
    t->host=pthread_self(); t->host_owned=1;
    snprintf(t->name,sizeof(t->name),"host");
    attach(t); publish(t);
    return t;
}
/* Fourth TCB word is the active fiber context, shared by all fibers of a thread. */
void **runtime_thread_fiber_slot(void) {
    GuestThread *t=runtime_thread_current();
    return (void **)&t->tcb[3];
}
/* Host threads that call guest code (HLE decoders invoking guest callbacks) need
 * a TCB/TLS like guest threads; the record lives until process exit. */
void runtime_thread_attach_host(const char *name) {
    GuestThread *t=runtime_thread_current();
    snprintf(t->name,sizeof(t->name),"%s",name ? name : "host");
}
/* For crash reports (no allocation, safe from a fault handler): this host thread's guest name
 * ("main", "host", a guest thread's name), or NULL on a pure host thread. */
const char *runtime_thread_name_here(void) { return current ? current->name : NULL; }
#ifdef _WIN32
/* gow3 diagnostics: GOW3_PROFILE_GUEST=<prefixes> (with GOW3_PROFILE=<s>) samples the guest
 * threads whose name starts with one of the comma-separated prefixes; "*" samples them all,
 * "main" the guest main thread (20 Oct 2026: which game thread holds up a frame on a laptop). */
static int profile_guest_wanted(const char *name) {
    const char *e=getenv("GOW3_PROFILE_GUEST");
    if (!e || !*e) return 0;
    while (*e) {
        const char *end=strchr(e,',');
        size_t n=end ? (size_t)(end-e) : strlen(e);
        if ((n==1 && e[0]=='*') || (n && strncmp(name,e,n)==0)) return 1;
        if (!end) break;
        e=end+1;
    }
    return 0;
}
#endif
void runtime_thread_attach_main(void) {
    GuestThread *t=runtime_thread_current();
    snprintf(t->name,sizeof(t->name),"main");
#ifdef _WIN32
    extern void gow3_profile_current(const char *name);
    if (profile_guest_wanted(t->name)) gow3_profile_current(t->name);
#endif
}
/* gow3 (Supermedo/uncharted_pc #180, ngin): guest threads start with the PS4's FPU state: MXCSR
 * 0x9fc0 (the value the fibers in gow3_fiber.cpp use for a fresh FPU state: flush to zero,
 * denormals are zero) and the x87 control word 0x037f. The games' fibers already ran with it
 * while their host threads used the host default 0x1f80, so the same physics job could compute
 * differently depending on where it ran (U2's floating NPCs, issue #33).
 * GOW3_GUEST_MXCSR=<hex> picks another value; GOW3_GUEST_MXCSR=1f80 is the old host default;
 * 0 leaves the host state untouched. */
void runtime_set_guest_fpu(void) {
    unsigned value=0x9fc0;
    const char *env=getenv("GOW3_GUEST_MXCSR");
    if (env) value=(unsigned)strtoul(env,NULL,16);
    if (!value) return;
    uint32_t mxcsr=value;
    uint16_t fpucw=0x037f;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
    __asm__ volatile("fldcw %0" : : "m"(fpucw));
}
/* Records are never removed (games create threads again during every load), so a found
 * thread moves to the front: the threads the game asks about (priorities, affinity) are not
 * behind every finished one (from Awakenchan/BloodBorneButPc 0.9.34 beta 9.9, via
 * Jgamrot/bloodborne_pc ba609a7b98 and SpartanPort 201a00f, Jgamrot, 2026-10-23; also TLOU
 * 31be05d, Caio Magalhaes). GOW3_THREAD_FRONT=0: the list keeps its order as before. */
static GuestThread *find_thread(void *handle) {
    GuestThread *found=NULL;
    pthread_mutex_lock(&lock);
    /* Lazy environment read under the registry lock (also on the first lookup). */
    static int front=-1;
    if (front<0) { const char *e=getenv("GOW3_THREAD_FRONT"); front=!(e && e[0]=='0'); }
    GuestThread **link=&threads;
    for (GuestThread *t=threads;t;link=&t->next,t=t->next) {
        if (t!=handle) continue;
        found=t;
        if (front && link!=&threads) { *link=t->next; t->next=threads; threads=t; }
        break;
    }
    pthread_mutex_unlock(&lock);
    return found;
}
static ThreadAttr *find_attr(ThreadAttr **slot) {
    if (!slot || !*slot) return NULL;
    ThreadAttr *found=NULL;
    pthread_mutex_lock(&lock);
    for (ThreadAttr *a=attributes;a;a=a->next) if (a==*slot && a->magic==ATTR_MAGIC) { found=a; break; }
    pthread_mutex_unlock(&lock);
    return found;
}

static ABI void *thread_self(void) { return runtime_thread_current(); }
static ABI int32_t *guest_error(void) { return &guest_errno; }
int32_t *runtime_errno(void) { return &guest_errno; }

static ABI int32_t attr_init(ThreadAttr **out) {
    if (!out) return ERR(22);
    ThreadAttr *a=calloc(1,sizeof(*a));
    if (!a) return ERR(12);
    *a=(ThreadAttr){.magic=ATTR_MAGIC,.policy=1,.prio=DEFAULT_PRIO,.inherit=4,.stack=DEFAULT_STACK,.guard=4096,.affinity=0x7f};
    pthread_mutex_lock(&lock); a->next=attributes; attributes=a; pthread_mutex_unlock(&lock);
    *out=a; return 0;
}
static ABI int32_t attr_destroy(ThreadAttr **slot) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    pthread_mutex_lock(&lock);
    ThreadAttr **link=&attributes;
    while (*link!=a) link=&(*link)->next;
    *link=a->next; a->magic=0;
    pthread_mutex_unlock(&lock);
    free(a); *slot=NULL; return 0;
}
static ABI int32_t attr_get(void *thread,ThreadAttr **out) {
    ThreadAttr *a=find_attr(out);
    if (!a || !thread) return ERR(22);
    GuestThread *t=find_thread(thread);
    if (!t) return ERR(3);
    ThreadAttr *next=a->next;
    *a=t->attr; a->magic=ATTR_MAGIC; a->next=next;
    a->detached=t->detached;
    return 0;
}
static ABI int32_t attr_set_stack(ThreadAttr **slot,uint64_t size) {
    ThreadAttr *a=find_attr(slot);
    if (!a || size<16384) return ERR(22);
    a->stack=size; return 0;
}
static ABI int32_t attr_get_stack(ThreadAttr **slot,uint64_t *size) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !size) return ERR(22);
    *size=a->stack; return 0;
}
static ABI int32_t attr_set_detach(ThreadAttr **slot,int state) {
    ThreadAttr *a=find_attr(slot);
    if (!a || (state!=0 && state!=1)) return ERR(22);
    a->detached=state; return 0;
}
static ABI int32_t attr_get_detach(ThreadAttr **slot,int *state) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !state) return ERR(22);
    *state=a->detached; return 0;
}
static ABI int32_t attr_set_policy(ThreadAttr **slot,int policy) {
    ThreadAttr *a=find_attr(slot);
    if (!a || policy<1 || policy>3) return ERR(22);
    a->policy=policy; return 0;
}
static ABI int32_t attr_set_inherit(ThreadAttr **slot,int inherit) {
    ThreadAttr *a=find_attr(slot);
    if (!a || (inherit!=0 && inherit!=4)) return ERR(22);
    a->inherit=inherit; return 0;
}
static ABI int32_t attr_set_param(ThreadAttr **slot,const int *param) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !param) return ERR(22);
    a->prio=*param; return 0;
}
static ABI int32_t attr_get_param(ThreadAttr **slot,int *param) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !param) return ERR(22);
    *param=a->prio; return 0;
}
static ABI int32_t attr_set_affinity(ThreadAttr **slot,uint64_t mask) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    a->affinity=mask; return 0;
}
static ABI int32_t attr_affinity(ThreadAttr **slot,uint64_t *mask) {
    ThreadAttr *a=find_attr(slot);
    if (!a || !mask) return ERR(22);
    *mask=a->affinity; return 0;
}
static ABI int32_t attr_set_guard(ThreadAttr **slot,uint64_t size) {
    ThreadAttr *a=find_attr(slot);
    if (!a) return ERR(22);
    a->guard=size; return 0;
}

/* Linux thread names hold 15 characters; longer ones would be rejected. */
static void set_host_name(const char *name) {
    char host[16]={0};
    memcpy(host,name,strnlen(name,sizeof(host)-1));
    pthread_setname_np(pthread_self(),host);
#ifdef _WIN32
    /* gow3: the Windows thread description too (Task Manager, profilers, debuggers). */
    wchar_t wide[64]={0};
    MultiByteToWideChar(CP_UTF8,0,name,-1,wide,63);
    SetThreadDescription(GetCurrentThread(),wide);
#endif
}
#ifdef _WIN32
#define exit_setjmp(t) gow3_setjmp((t)->exit_jump)
#define exit_longjmp(t) gow3_longjmp((t)->exit_jump,1)
#else
#define exit_setjmp(t) setjmp((t)->exit_jump)
#define exit_longjmp(t) longjmp((t)->exit_jump,1)
#endif
/* gow3 diagnostics (16 Oct, Uncharted 3's cloth flicker above 30 FPS): GOW3_GUEST_AFFINITY=1
 * pins guest threads to the PS4 cores they ask for (guest core i -> host logical CPU
 * i*GOW3_GUEST_CORE_STRIDE, default 2: one thread per physical core with SMT);
 * GOW3_GUEST_PRIORITY=1 maps PS4 priorities (256 high .. 767 low) to Windows ones. Both log the
 * requests. Off by default: priorities/affinity are only recorded. */
#ifdef _WIN32
static int guest_affinity_enabled(void) {
    static int value=-1;
    if (value<0) { const char *e=getenv("GOW3_GUEST_AFFINITY"); value=e && e[0]=='1'; }
    return value;
}
static int guest_priority_enabled(void) {
    static int value=-1;
    if (value<0) { const char *e=getenv("GOW3_GUEST_PRIORITY"); value=e && e[0]=='1'; }
    return value;
}
static DWORD_PTR host_mask(uint64_t guest) {
    static int stride=-1;
    if (stride<0) { const char *e=getenv("GOW3_GUEST_CORE_STRIDE"); stride=e && atoi(e)>0 ? atoi(e) : 2; }
    DWORD_PTR mask=0;
    for (int i=0;i<8;++i) if (guest & (1ull<<i)) mask|=(DWORD_PTR)1<<(i*stride);
    return mask;
}
static int host_priority(int prio) {
    if (prio<=300) return THREAD_PRIORITY_HIGHEST;
    if (prio<=500) return THREAD_PRIORITY_ABOVE_NORMAL;
    if (prio<=700) return THREAD_PRIORITY_NORMAL;
    return THREAD_PRIORITY_BELOW_NORMAL;
}
static void apply_guest_scheduling(GuestThread *t,HANDLE h,const char *why) {
    static volatile LONG logged;
    if (guest_affinity_enabled() && t->attr.affinity && (t->attr.affinity&0x7f)!=0x7f) {
        SetThreadAffinityMask(h,host_mask(t->attr.affinity));
    }
    if (guest_priority_enabled()) SetThreadPriority(h,host_priority(t->attr.prio));
    if ((guest_affinity_enabled() || guest_priority_enabled()) && InterlockedIncrement(&logged)<=200) {
        printf("Runtime: guest thread '%s' %s: affinity %#llx, prio %d\n",t->name,why,
               (unsigned long long)t->attr.affinity,t->attr.prio);
        fflush(stdout);
    }
}
#endif
static void *host_start(void *p) {
    GuestThread *t=p;
    attach(t);
    set_host_name(t->name);
    runtime_set_guest_fpu();
#ifdef _WIN32
    runtime_thread_widen_stack_limit();
    apply_guest_scheduling(t,GetCurrentThread(),"started");
    { /* gow3 diagnostics: GOW3_PROFILE_GUEST=<prefixes> (see profile_guest_wanted) */
        extern void gow3_profile_current(const char *name);
        if (profile_guest_wanted(t->name)) gow3_profile_current(t->name);
    }
#endif
    if (!exit_setjmp(t)) t->result=t->entry(t->argument);
    runtime_thread_keys_cleanup();
    pthread_mutex_lock(&lock); t->finished=1; ++exited; pthread_mutex_unlock(&lock);
    return t->result;
}
static int32_t create(GuestThread **out,ThreadAttr **attr_slot,GuestEntry entry,void *argument,const char *name) {
    if (!out || !entry) return ERR(22);
    ThreadAttr *a=NULL;
    if (attr_slot && !(a=find_attr(attr_slot))) return ERR(22);
    GuestThread *t=new_thread();
    if (!t) return ERR(12);
    if (a) { t->attr=*a; t->attr.next=NULL; }
    t->entry=entry; t->argument=argument; t->detached=t->attr.detached;
    snprintf(t->name,sizeof(t->name),"%s",name ? name : "guest");
    pthread_attr_t host;
    pthread_attr_init(&host);
    uint64_t stack=t->attr.stack<MIN_STACK ? MIN_STACK : t->attr.stack;
    /* Stacks below 1 TiB as on PS4; guest code may pack stack addresses. */
    size_t stack_bytes=(size_t)stack+STACK_MARGIN;
#ifdef _WIN32
    /* Windows places the stack itself (low: no high-entropy ASLR) and commits all of it:
     * guest code has no stack probes and would step over the guard page. */
    pthread_attr_setstacksize(&host,stack_bytes);
#else
    void *stack_memory=runtime_low_map(stack_bytes,PROT_READ|PROT_WRITE);
    if (stack_memory) pthread_attr_setstack(&host,stack_memory,stack_bytes);
    else pthread_attr_setstacksize(&host,stack_bytes);
#endif
    if (t->detached) pthread_attr_setdetachstate(&host,PTHREAD_CREATE_DETACHED);
    publish(t);
    /* Publish the handle before the thread can run and inspect itself. */
    *out=t;
    int e=pthread_create(&t->host,&host,host_start,t);
    pthread_attr_destroy(&host);
    if (e) { fprintf(stderr,"STOP: host pthread_create failed: %d\n",e); exit(21); }
    pthread_mutex_lock(&lock); ++created; pthread_mutex_unlock(&lock);
    printf("Runtime: guest thread '%s' created (stack=%llu, prio=%d)\n",t->name,(unsigned long long)stack,t->attr.prio);
    return 0;
}
static ABI int32_t thread_create(GuestThread **out,ThreadAttr **attr,GuestEntry entry,void *argument,const char *name) {
    return create(out,attr,entry,argument,name);
}
static ABI int32_t thread_join(GuestThread *t,void **result) {
    if (!find_thread(t) || t->host_owned) return ERR(3);
    if (t==current) return ERR(11);
    if (t->detached || t->joined) return ERR(22);
    t->joined=1;
    void *value=NULL;
    int e=pthread_join(t->host,&value);
    if (e) { fprintf(stderr,"STOP: host pthread_join failed: %d\n",e); exit(21); }
    if (result) *result=t->result;
    pthread_mutex_lock(&lock); ++joined_count; pthread_mutex_unlock(&lock);
    return 0;
}
static ABI int32_t thread_detach(GuestThread *t) {
    if (!find_thread(t)) return ERR(3);
    if (t->detached) return ERR(22);
    t->detached=1;
    if (!t->host_owned) pthread_detach(t->host);
    return 0;
}
static ABI __attribute__((noreturn)) void thread_exit(void *value) {
    GuestThread *t=runtime_thread_current();
    if (t->host_owned) { fputs("STOP: pthread_exit on host-owned/main thread\n",stderr); exit(21); }
    t->result=value;
    /* No host unwinder: guest frames have no registered FDEs. */
    exit_longjmp(t);
}
static ABI int32_t thread_yield(void) { sched_yield(); return 0; }
static ABI int32_t thread_get_prio(GuestThread *t,int *prio) {
    if (!find_thread(t)) return ERR(3);
    if (!prio) return ERR(22);
    *prio=t->attr.prio; return 0;
}
static ABI int32_t thread_set_prio(GuestThread *t,int prio) {
    if (!find_thread(t)) return ERR(3);
    t->attr.prio=prio;
#ifdef _WIN32
    if (!t->host_owned && !t->finished) apply_guest_scheduling(t,pthread_gethandle(t->host),"set prio");
#endif
    return 0;
}
static ABI int32_t thread_set_affinity(GuestThread *t,uint64_t mask) {
    if (!find_thread(t)) return ERR(3);
    t->attr.affinity=mask;
#ifdef _WIN32
    if (!t->host_owned && !t->finished) apply_guest_scheduling(t,pthread_gethandle(t->host),"set affinity");
    else if (t==current) apply_guest_scheduling(t,GetCurrentThread(),"set affinity");
#endif
    return 0;
}
static ABI int32_t thread_get_affinity(GuestThread *t,uint64_t *mask) {
    if (!find_thread(t)) return ERR(3);
    if (!mask) return ERR(22);
    *mask=t->attr.affinity; return 0;
}
static ABI int32_t thread_rename(GuestThread *t,const char *name) {
    if (!find_thread(t)) return ERR(3);
    if (!name) return ERR(22);
    snprintf(t->name,sizeof(t->name),"%s",name);
    if (t==current) set_host_name(t->name);
    return 0;
}
static ABI int32_t thread_equal(GuestThread *a,GuestThread *b) { return a==b; }

/* POSIX (libScePosix) variants return positive errno values. */
static int32_t posix(int32_t r) { return r ? (int32_t)((uint32_t)r&0xffff) : 0; }
static ABI int32_t posix_attr_init(ThreadAttr **a) { return posix(attr_init(a)); }
static ABI int32_t posix_attr_destroy(ThreadAttr **a) { return posix(attr_destroy(a)); }
static ABI int32_t posix_attr_set_detach(ThreadAttr **a,int s) { return posix(attr_set_detach(a,s)); }
static ABI int32_t posix_attr_set_stack(ThreadAttr **a,uint64_t s) { return posix(attr_set_stack(a,s)); }
static ABI int32_t posix_attr_set_param(ThreadAttr **a,const int *p) { return posix(attr_set_param(a,p)); }
static ABI int32_t posix_create(GuestThread **t,ThreadAttr **a,GuestEntry e,void *arg) { return posix(create(t,a,e,arg,"posix")); }
static ABI int32_t posix_create_name(GuestThread **t,ThreadAttr **a,GuestEntry e,void *arg,const char *name) { return posix(create(t,a,e,arg,name)); }
static ABI int32_t posix_join(GuestThread *t,void **r) { return posix(thread_join(t,r)); }

uintptr_t runtime_thread_resolve(const char *name) {
    static const struct { const char *nid; void *fn; } table[]={
        {"aI+OeCz8xrQ#libkernel",thread_self}, {"EotR8a3ASf4#libkernel",thread_self},
        {"9BcDykPmo1I#libkernel",guest_error},
        {"nsYoNRywwNg#libkernel",attr_init}, {"62KCwEMmzcM#libkernel",attr_destroy},
        {"x1X76arYMxU#libkernel",attr_get}, {"8+s5BzZjxSg#libkernel",attr_affinity},
        {"UTXzJbWhhTE#libkernel",attr_set_stack}, {"-Wreprtu0Qs#libkernel",attr_set_detach},
        {"4+h9EzwKF4I#libkernel",attr_set_policy}, {"DzES9hQF4f4#libkernel",attr_set_param},
        {"3qxgM4ezETA#libkernel",attr_set_affinity}, {"eXbUSpEaTsA#libkernel",attr_set_inherit},
        {"JaRMy+QcpeU#libkernel",attr_get_detach}, {"-fA+7ZlGDQs#libkernel",attr_get_stack},
        {"FXPWHNk8Of0#libkernel",attr_get_param}, {"El+cQ20DynU#libkernel",attr_set_guard},
        {"6UgtwV+0zb4#libkernel",thread_create}, {"onNY9Byn-W8#libkernel",thread_join},
        {"4qGrR6eoP9Y#libkernel",thread_detach}, {"3kg7rT0NQIs#libkernel",thread_exit},
        {"T72hz6ffq08#libkernel",thread_yield}, {"1tKyG7RlMJo#libkernel",thread_get_prio},
        {"W0Hpm2X0uPE#libkernel",thread_set_prio}, {"bt3CTBKmGyI#libkernel",thread_set_affinity}, {"rcrVFJsQWRY#libkernel",thread_get_affinity},
        {"GBUY7ywdULE#libkernel",thread_rename}, {"3PtV6p3QNX4#libkernel",thread_equal},
        {"wtkt-teR1so#libkernel",posix_attr_init}, {"zHchY8ft5pk#libkernel",posix_attr_destroy},
        {"E+tyo3lp5Lw#libkernel",posix_attr_set_detach}, {"2Q0z6rnBrTE#libkernel",posix_attr_set_stack},
        {"euKRgm0Vn2M#libkernel",posix_attr_set_param}, {"OxhIB8LB-PQ#libkernel",posix_create},
        {"Jmi+9w9u0E4#libkernel",posix_create_name}, {"h9CcP3J0oVM#libkernel",posix_join},
        {"FJrT5LuUBAU#libkernel",thread_exit},
    };
    for (size_t i=0;i<sizeof(table)/sizeof(*table);++i)
        if (!strcmp(name,table[i].nid)) return (uintptr_t)table[i].fn;
    return 0;
}
void runtime_thread_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: guest threads created=%zu, exited=%zu, joined=%zu\n",created,exited,joined_count);
    pthread_mutex_unlock(&lock);
}
/* Read-only test/diagnostic snapshot of the registry order, not exposed to guest code. */
size_t runtime_thread_order(void **handles, size_t capacity) {
    pthread_mutex_lock(&lock);
    size_t n=0;
    for (GuestThread *t=threads;t;t=t->next) {
        if (handles && n<capacity) handles[n]=(void *)t;
        ++n;
    }
    pthread_mutex_unlock(&lock);
    return n;
}
