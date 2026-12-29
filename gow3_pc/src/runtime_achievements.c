/* Recomp Achievements (https://github.com/elripalda/RecompAchievements): RecompLauncher starts the
 * game with a channel (RL_SESSION) and the trophies the game unlocks go to it as events,
 * "u3_trophy_12" for trophy 12 of Uncharted 3. The achievement lists live with the launcher.
 *
 * The library is used from one thread of ours only: guest threads (small stacks, the game's locks)
 * just leave a note in the queue. That thread also gives it its regular call, about 60 a second,
 * so nothing is added to the game's frame.
 *
 * Without RecompLauncher (no RL_SESSION/RL_ACH_TEST) nothing starts, scans or persists: every
 * entry point returns at once so the port keeps its normal behaviour. With cheats or modifications
 * nothing is unlocked at all (runtime_achievements_blocked). */
#define _GNU_SOURCE
#include "runtime_achievements.h"
#include "rl_achievements.h"
#include "gpu/gow3gpu.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#endif

/* A start reports up to 128 trophies the player already has. */
#define NOTES 512
typedef struct { enum { NOTE_TROPHY, NOTE_SAVE } kind; int list, id, earlier; } Note;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;
    Note notes[NOTES];
    unsigned head, count;
    int running, stopping;
} ach={.lock=PTHREAD_MUTEX_INITIALIZER,.wake=PTHREAD_COND_INITIALIZER};
static pthread_mutex_t stop_lock=PTHREAD_MUTEX_INITIALIZER;
static atomic_int quiet;
static atomic_int tracking;

static void deliver(const Note *note) {
    if (note->kind==NOTE_SAVE) { rl_ach_save_loaded(); return; }
    char name[40];
    snprintf(name,sizeof(name),"u%d_trophy_%d",note->list,note->id);
    if (note->earlier) rl_ach_event_earlier(name);
    else rl_ach_event(name);
}
/* ---- Memory editors ----
 * A program made to change a game's memory that is open while the game runs counts as a modification
 * until the game is closed. Only program names are compared, here on the PC, and none is sent. */
static atomic_int editor;
static int editor_name(const char *program) {
    /* The start of the file's name, in lower case. */
    static const char *const known[]={"cheatengine","cheat engine","artmoney","squalr","tsearch","wemod",
                                      "x64dbg","x32dbg","reclass"};
    char name[64];
    size_t n=0;
    for (;program[n] && n+1<sizeof(name);++n)
        name[n]=(char)(program[n]>='A' && program[n]<='Z' ? program[n]+32 : program[n]);
    name[n]=0;
    for (size_t i=0;i<sizeof(known)/sizeof(*known);++i)
        if (!strncmp(name,known[i],strlen(known[i]))) return 1;
    return 0;
}
static void editor_found(const char *program) {
    if (!atomic_exchange(&editor,1))
        printf("Recomp Achievements: off until the game is closed, a memory editor is open (%s)\n",program);
}
void runtime_achievements_look(void) {
    if (!runtime_achievements_active()) return;
#ifdef _WIN32
    if (atomic_load(&editor)) return;
    if (IsDebuggerPresent()) { editor_found("debugger"); return; }
    const HANDLE all=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if (all==INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry={.dwSize=sizeof(entry)};
    for (BOOL more=Process32FirstW(all,&entry);more;more=Process32NextW(all,&entry)) {
        char program[64];
        size_t n=0;
        for (;entry.szExeFile[n] && n+1<sizeof(program);++n)
            program[n]=entry.szExeFile[n]<128 ? (char)entry.szExeFile[n] : '?';
        program[n]=0;
        if (editor_name(program)) { editor_found(program); break; }
    }
    CloseHandle(all);
#endif
}

static void *channel(void *unused) {
    (void)unused;
    runtime_achievements_look();
    const char *version=getenv("GOW3_PORT_VERSION"), *casual=runtime_achievements_blocked();
    int told=atomic_load(&editor);
    time_t looked=time(NULL);
    rl_ach_set_info(NULL,version);
    const int connected=rl_ach_init("",NULL,NULL);
    printf("Recomp Achievements: %s\n",connected ? "connected to RecompLauncher" : "no connection yet");
    if (casual) {
        rl_ach_casual(casual);
        printf("Recomp Achievements: off, nothing is unlocked (%s)\n",casual);
    }
    fflush(stdout);
    for (int stop=0;!stop;) {
        Note notes[32];
        unsigned count=0;
        pthread_mutex_lock(&ach.lock);
        if (!ach.count && !ach.stopping) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME,&until);
            until.tv_nsec+=16000000;
            if (until.tv_nsec>=1000000000) { until.tv_nsec-=1000000000; ++until.tv_sec; }
            pthread_cond_timedwait(&ach.wake,&ach.lock,&until);
        }
        for (;ach.count && count<32;--ach.count,ach.head=(ach.head+1)%NOTES) notes[count++]=ach.notes[ach.head];
        stop=ach.stopping && !ach.count;
        pthread_mutex_unlock(&ach.lock);
        for (unsigned i=0;i<count;++i) deliver(&notes[i]);
        const time_t now=time(NULL);
        if (now-looked>=3 || now<looked) { looked=now; runtime_achievements_look(); }
        if (!told && atomic_load(&editor)) {
            told=1;
            rl_ach_casual("memory_editor");
            gow3gpu_notice("Achievements are off","A memory editor is open.\nClose it and start the game again.");
            fflush(stdout);
        }
        rl_ach_frame();
        atomic_store(&quiet,rl_ach_quiet_toasts() && rl_ach_connected());
    }
    rl_ach_shutdown();
    pthread_mutex_lock(&ach.lock);
    ach.running=0;
    ach.stopping=0;
    pthread_mutex_unlock(&ach.lock);
    atomic_store(&tracking,0);
    return NULL;
}
static void leave(Note note) {
    pthread_mutex_lock(&ach.lock);
    if (ach.running && !ach.stopping) {
        if (ach.count<NOTES) {
            ach.notes[(ach.head+ach.count++)%NOTES]=note;
            pthread_cond_signal(&ach.wake);
        } else puts("Recomp Achievements: queue full, one report dropped");
    }
    pthread_mutex_unlock(&ach.lock);
}

void runtime_achievements_start(void) {
    const char *session=getenv("RL_SESSION"), *test=getenv("RL_ACH_TEST");
    const int testing=test && *test && strcmp(test,"0")!=0; /* RL_ACH_TEST=0: off, as in the SDK */
    if (!(session && *session) && !testing) return;
    pthread_mutex_lock(&stop_lock);
    pthread_mutex_lock(&ach.lock);
    if (!ach.running) {
        ach.stopping=0;
        ach.running=1;
        atomic_store(&tracking,1);
        atomic_store(&quiet,0);
        const int error=pthread_create(&ach.thread,NULL,channel,NULL);
        if (error) {
            ach.running=0;
            atomic_store(&tracking,0);
            printf("Recomp Achievements: no thread (error %d)\n",error);
        }
    }
    pthread_mutex_unlock(&ach.lock);
    pthread_mutex_unlock(&stop_lock);
}
void runtime_achievements_trophy(int list, int id, int earlier) {
    if (!runtime_achievements_active()) return;
    if (!earlier && runtime_achievements_blocked()) return;
    leave((Note){.kind=NOTE_TROPHY,.list=list,.id=id,.earlier=earlier});
}

/* ---- Off with cheats or modifications ----
 * GOW3_ACH_BLOCK (tools/probe_uncharted.py achievement_blocks): this start has some. The same for switches given
 * straight to the runtime. A campaign played with them stays marked (runtime_savedata.c): going on with
 * it later is off too. All of this is inert without RecompLauncher (runtime_achievements_active). */
static atomic_int tainted;
static const char *start_reason(void) {
    const char *reason=getenv("GOW3_ACH_BLOCK"), *poke=getenv("GOW3_POKE"), *mods=getenv("GOW3_MODS_DIR");
    if (reason && *reason) return reason;
    /* The launcher's own quality options are pokes too: it repeats them here, and nothing else passes. */
    const char *known=getenv("GOW3_ACH_POKE_OK");
    if (poke && *poke && (!known || strcmp(poke,known))) return "memory_edits";
    if (mods && *mods) return "mods";
    if (atomic_load(&editor)) return "memory_editor";
    /* Test switches that change how the game plays (analysis/uncharted-user/test-env.txt can set them). */
    const char *scale=getenv("GOW3_TIME_SCALE");
    if (scale && atof(scale)>1.0) return "slow_motion";
    static const char *const other[]={"GOW3_COOP_BOOT","GOW3_COOP_CMD","GOW3_COOP_NPC"};
    for (size_t i=0;i<sizeof(other)/sizeof(*other);++i) {
        const char *value=getenv(other[i]);
        if (value && *value && strcmp(value,"0")) return "coop";
    }
    return NULL;
}
int runtime_achievements_modified_start(void) {
    if (!runtime_achievements_active()) return 0;
    return start_reason()!=NULL;
}
const char *runtime_achievements_blocked(void) {
    if (!runtime_achievements_active()) return NULL;
    const char *reason=start_reason();
    return reason ? reason : atomic_load(&tainted) ? "modified_save" : NULL;
}
void runtime_achievements_campaign(int modified) {
    if (!runtime_achievements_active()) return;
    const int changed=modified!=0;
    if (atomic_exchange(&tainted,changed)!=changed) {
        printf("Recomp Achievements: %s\n",changed ? "off: this campaign was played with cheats or modifications"
                                                    : "this campaign is clean");
        if (changed)
            gow3gpu_notice("Achievements are off",
                "This campaign was played with\ncheats or modifications.\nStart it over to earn achievements.");
    }
}
int runtime_achievements_active(void) {
    return atomic_load(&tracking)!=0;
}
int runtime_achievements_percent(const char *subtitle) {
    for (const char *sign=subtitle;(sign=strchr(sign,'%'));++sign) {
        const char *digit=sign;
        /* Before the sign, also with a space or a no-break space (C2 A0, E2 80 AF) between them. */
        while (digit>subtitle && (digit[-1]==' ' || (unsigned char)digit[-1]>=0x80)) --digit;
        const char *end=digit;
        while (digit>subtitle && digit[-1]>='0' && digit[-1]<='9') --digit;
        if (digit==end) digit=sign+1; /* or after it */
        if (*digit>='0' && *digit<='9') {
            const long value=strtol(digit,NULL,10);
            if (value<=100) return (int)value;
        }
    }
    return -1;
}
void runtime_achievements_save_loaded(void) {
    if (!runtime_achievements_active()) return;
    leave((Note){.kind=NOTE_SAVE});
}
int runtime_achievements_quiet(void) { return atomic_load(&quiet); }
/* Idempotent: flushes what is queued, closes the channel and joins its thread. Safe to call more
 * than once and safe to call from a process exit path; start() can open a new channel afterwards. */
void runtime_achievements_stop(void) {
    pthread_mutex_lock(&stop_lock);
    pthread_mutex_lock(&ach.lock);
    const pthread_t thread=ach.thread;
    const int running=ach.running;
    const int self=running && pthread_equal(pthread_self(),thread);
    if (running && !ach.stopping) {
        ach.stopping=1;
        pthread_cond_broadcast(&ach.wake);
    }
    if (!running) ach.stopping=0;
    pthread_mutex_unlock(&ach.lock);
    atomic_store(&tracking,0);
    if (running && !self) {
        pthread_join(thread,NULL);
        pthread_mutex_lock(&ach.lock);
        if (ach.running && pthread_equal(ach.thread,thread)) { ach.running=0; ach.stopping=0; }
        pthread_mutex_unlock(&ach.lock);
    }
    pthread_mutex_unlock(&stop_lock);
}
