/* Recomp Achievements (RecompLauncher): the games' trophies as code events. */
#ifndef RUNTIME_ACHIEVEMENTS_H
#define RUNTIME_ACHIEVEMENTS_H
/* Starts the channel's thread when RecompLauncher started the game (RL_SESSION) or a tester set
 * RL_ACH_TEST (any non-empty value other than "0"); otherwise nothing runs and every call below
 * returns at once. */
void runtime_achievements_start(void);
/* Trophy `id` of list 1-3 (Uncharted 1-3): the event "u<list>_trophy_<id>". earlier: the player had
 * it before this session (kept by the launcher, never Ranked). Any thread; never waits. */
void runtime_achievements_trophy(int list, int id, int earlier);
/* The game opened a campaign save to load it (read-only mount of a save with a percentage). */
void runtime_achievements_save_loaded(void);
/* Why trophies unlock nothing now (cheats, a mod, a campaign played with them...), NULL when they do
 * or when RecompLauncher is not there (runtime_achievements_active() == 0). */
const char *runtime_achievements_blocked(void);
/* Looks for an open memory editor (Cheat Engine and the like; Windows): from then on this start counts as
 * modified. Inert when RecompLauncher is not there; the channel's thread looks every 3 s; a trophy and a
 * campaign's save look too. */
void runtime_achievements_look(void);
/* 1 when this start itself has cheats or modifications; 0 when RecompLauncher is not there. */
int runtime_achievements_modified_start(void);
/* The campaign in play, as its save says: played with cheats or modifications at some point, or not.
 * Inert when RecompLauncher is not there. */
void runtime_achievements_campaign(int modified);
/* The campaign's percentage in a save's subtitle ("Campaign 2% Complete - ..."), in any of the games'
 * languages ("2%", "2 %", "%2"); -1 when it has none (profiles, other saves). */
int runtime_achievements_percent(const char *subtitle);
/* 1 while RecompLauncher (or RL_ACH_TEST) has a live tracking channel. */
int runtime_achievements_active(void);
/* 1 when the launcher shows the popup and asked the game to hide its own. */
int runtime_achievements_quiet(void);
/* Flushes what is waiting and closes the channel (normal exit, _exit, LoadExec, restart); at most ~0.5 s.
 * Idempotent and safe after exit/stop; start() may open a new channel afterwards. */
void runtime_achievements_stop(void);
#endif
