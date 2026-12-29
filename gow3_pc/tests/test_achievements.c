/* Recomp Achievements: the events of runtime_achievements.c. The library is stood in for. */
#undef NDEBUG
#include "../src/runtime_achievements.c"
#include <assert.h>

static char sent[4096]; /* written by the channel's thread, read after it ended */
static void add(const char *kind, const char *name) {
    const size_t used=strlen(sent);
    snprintf(sent+used,sizeof(sent)-used,"%s%s ",kind,name);
}
static pthread_mutex_t stub_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stub_wake=PTHREAD_COND_INITIALIZER;
static int init_done;
void rl_ach_set_info(const char *id, const char *version) { (void)id; (void)version; }
int rl_ach_init(const char *console, rl_ach_read_fn read, void *ud) {
    (void)console; (void)read; (void)ud;
    /* The channel reads the environment before this call; the test mutates it only afterwards. */
    pthread_mutex_lock(&stub_lock); init_done=1; pthread_cond_broadcast(&stub_wake); pthread_mutex_unlock(&stub_lock);
    return 1;
}
void rl_ach_frame(void) {}
void rl_ach_event(const char *name) { add("",name); }
void rl_ach_event_earlier(const char *name) { add("-",name); }
void rl_ach_save_loaded(void) { add("","load"); }
void rl_ach_casual(const char *reason) { add("casual:",reason); }
int rl_ach_quiet_toasts(void) { return 0; }
int rl_ach_connected(void) { return 1; }
void rl_ach_shutdown(void) {}

void gow3gpu_notice(const char *title, const char *text) { (void)title; (void)text; }

static void wait_init(void) {
    pthread_mutex_lock(&stub_lock);
    while (!init_done) pthread_cond_wait(&stub_wake,&stub_lock);
    init_done=0;
    pthread_mutex_unlock(&stub_lock);
}
static void set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name,value);
#else
    setenv(name,value,1);
#endif
}
static void clear_env(void) {
    static const char *const names[]={"RL_SESSION","RL_ACH_TEST","GOW3_ACH_BLOCK","GOW3_POKE","GOW3_ACH_POKE_OK",
        "GOW3_MODS_DIR","GOW3_TIME_SCALE","GOW3_COOP_BOOT","GOW3_COOP_CMD","GOW3_COOP_NPC"};
    for (size_t i=0;i<sizeof(names)/sizeof(*names);++i) set(names[i],"");
}
static int percent(const char *text) { return runtime_achievements_percent(text); }
int main(void) {
    /* The subtitle in several languages; profiles have no percentage. */
    assert(percent("Campaign 2% Complete - Chapter")==2);
    assert(percent("Campagna 47% Completo - Tra l'incudine e il martello")==47);
    assert(percent("Campagne 47 % - Test")==47 && percent("Kampagne 47\xc2\xa0% - Test")==47);
    assert(percent("Test %47 Test")==47 && percent("100%")==100 && percent("0%")==0);
    assert(percent("Profilo")==-1 && percent("$90,000")==-1 && percent("%")==-1 && percent("")==-1 && percent("900%")==-1);

    /* Memory editors, by the start of the program's name in any case; other programs are left alone. */
    assert(editor_name("cheatengine-x86_64-SSE4-AVX2.exe") && editor_name("Cheat Engine.exe") && editor_name("WeMod.exe"));
    assert(!editor_name("Uncharted.exe") && !editor_name("RecompLauncher.exe") && !editor_name("explorer.exe") && !editor_name(""));

    /* Without RecompLauncher nothing starts, scans, queues or persists, even with blockers set. */
    clear_env();
    set("GOW3_ACH_BLOCK","cheats");
    set("GOW3_POKE","17faa91");
    set("GOW3_MODS_DIR","mods");
    runtime_achievements_start();
    assert(!runtime_achievements_active() && !ach.running && !ach.count);
    assert(runtime_achievements_blocked()==NULL && !runtime_achievements_modified_start());
    runtime_achievements_look();
    runtime_achievements_trophy(3,1,0);
    runtime_achievements_save_loaded();
    runtime_achievements_campaign(1);
    runtime_achievements_stop();
    assert(!runtime_achievements_blocked() && !ach.running && !ach.count);
    clear_env();

    /* RL_ACH_TEST=0 is off (as in the SDK); RL_SESSION still starts the channel. */
    set("RL_ACH_TEST","0");
    runtime_achievements_start();
    assert(!runtime_achievements_active() && !ach.running && !ach.count);
    set("RL_SESSION","pipe-test");
    runtime_achievements_start();
    wait_init();
    assert(runtime_achievements_active());
    runtime_achievements_stop();
    assert(!runtime_achievements_active() && !ach.running);
    clear_env();

    /* Active start: blockers, campaign taint and the memory editor are judged while active. */
    set("RL_ACH_TEST","1");
    runtime_achievements_start();
    wait_init();
    assert(runtime_achievements_active() && !runtime_achievements_blocked() && !runtime_achievements_modified_start());
    runtime_achievements_trophy(3,5,1);
    runtime_achievements_save_loaded();
    runtime_achievements_trophy(3,4,0);
    set("GOW3_ACH_BLOCK","cheats");
    assert(!strcmp(runtime_achievements_blocked(),"cheats") && runtime_achievements_modified_start());
    runtime_achievements_trophy(3,6,0);
    set("GOW3_ACH_BLOCK",""); set("GOW3_POKE","17faa91");
    assert(!strcmp(runtime_achievements_blocked(),"memory_edits"));
    runtime_achievements_trophy(3,7,0);
    set("GOW3_ACH_POKE_OK","1"); /* only the exact pokes the launcher made for its quality options */
    assert(!strcmp(runtime_achievements_blocked(),"memory_edits"));
    set("GOW3_ACH_POKE_OK","17faa91");
    assert(!runtime_achievements_blocked());
    set("GOW3_TIME_SCALE","1"); assert(!runtime_achievements_blocked());
    set("GOW3_TIME_SCALE","2"); assert(!strcmp(runtime_achievements_blocked(),"slow_motion"));
    set("GOW3_TIME_SCALE","");
    set("GOW3_COOP_BOOT","boot.txt"); assert(!strcmp(runtime_achievements_blocked(),"coop"));
    set("GOW3_COOP_BOOT","");
    set("GOW3_MODS_DIR","mods");
    assert(!strcmp(runtime_achievements_blocked(),"mods"));
    set("GOW3_MODS_DIR","");
    runtime_achievements_campaign(1);
    assert(!strcmp(runtime_achievements_blocked(),"modified_save") && !runtime_achievements_modified_start());
    runtime_achievements_trophy(3,8,0);
    runtime_achievements_campaign(0);
    runtime_achievements_trophy(3,9,0);
    editor_found("cheatengine-x86_64.exe"); /* opened during the game: off until it is closed */
    assert(!strcmp(runtime_achievements_blocked(),"memory_editor") && runtime_achievements_modified_start());
    runtime_achievements_campaign(0);
    runtime_achievements_trophy(3,10,0);
    runtime_achievements_stop();
    runtime_achievements_stop(); /* idempotent */
    assert(!runtime_achievements_active() && !ach.running && !ach.stopping);
    puts(sent);
    assert(strstr(sent,"casual:memory_editor"));
    assert(strstr(sent,"-u3_trophy_5 load u3_trophy_4 u3_trophy_9 "));
    assert(!strstr(sent,"u3_trophy_6") && !strstr(sent,"u3_trophy_7") && !strstr(sent,"u3_trophy_8") && !strstr(sent,"u3_trophy_10"));

    /* After stop everything is inert again and start() can open a fresh channel. */
    assert(runtime_achievements_blocked()==NULL && !runtime_achievements_modified_start());
    runtime_achievements_trophy(3,11,0);
    runtime_achievements_campaign(1);
    assert(!runtime_achievements_blocked() && !ach.count);
    atomic_store(&editor,0);
    set("GOW3_ACH_BLOCK","cheats"); /* set before start: no env mutation races the channel */
    runtime_achievements_start();
    wait_init();
    assert(runtime_achievements_active() && !strcmp(runtime_achievements_blocked(),"cheats"));
    runtime_achievements_stop();
    assert(!runtime_achievements_active() && !ach.running);
    assert(strstr(sent,"casual:cheats"));
    puts("achievements test: ok");
    return 0;
}
