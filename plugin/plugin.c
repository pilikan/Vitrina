/* Vitrina's plugin for the system shell (SceShell, "*main"). It opens Vitrina
 * when the Vita starts, when a game or a system app opened from it has ended,
 * and at a press of PS. Each part is switched in Vitrina's settings.
 *
 * What it relies on was measured on consoles by the authors of VitaOS,
 * Vita-Return-to-Launcher, vita-auto-launcher and AutoBoot (no code copied):
 *  - the shell's list of running apps holds only the app in front. One that is
 *    paused behind the home screen drops out of it, but keeps its process;
 *  - an app is opened, or brought back, by ONE request with flags 0x20000. It
 *    is repeated only while the call fails: a second one while the app is
 *    still opening ends on the app's page, or worse;
 *  - at power-on the time to ask is when NPXS10079 shows up, with 0xFFFFF;
 *  - with the shell's own PS lock (type 0x800) held it ignores a short press,
 *    a long one still opens the quick menu, and we see both.
 *
 * PS with a game open is left to the system: opening Vitrina would close the
 * game, and what is not saved would be lost. */
#include <stdint.h>
#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <taihen.h>

#define HOME TITLE_ID
#define DIR "ux0:data/vitrina/"
#define TAP DIR "ps.tap"                /* PS was pressed with Vitrina in front */
#define ON DIR "ps.on"                  /* tells Vitrina that this plugin runs, and its version */
#define AWAY DIR "away"                 /* Vitrina has just opened a system app */
#define LOG DIR "plugin.log"

#define POLL 50                         /* ms between looks at PS */
#define LOOK 200                        /* ms between looks at what is in front */
#define SHORT 500                       /* ms: a longer press is the quick menu */

enum { AT_BOOT = 4, AFTER = 5, PS_BUTTON = 7 };     /* bytes of settings.bin, see home.h */

/* No C library in here, and the compiler asks for this one. */
void *memset(void *p, int c, unsigned int n) { return sceClibMemset(p, c, n); }

static volatile int stop;
static SceUID thread = -1;

static unsigned int ms(void) { return sceKernelGetSystemTimeWide() / 1000; }

/* ---------- files ---------- */

static int exists(const char *p) { SceIoStat s; return sceIoGetstat(p, &s) >= 0; }

static void put(const char *path, const void *data, int n, int how) {
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | how, 0666);
    if (fd < 0) return;
    if (n) sceIoWrite(fd, data, n);
    sceIoClose(fd);
}

static void note(const char *what, int value) {
    char line[64];
    unsigned int t = ms();
    int n = sceClibSnprintf(line, sizeof(line), "%u.%u s: %s %08X\n", t / 1000, t % 1000 / 100, what, value);
    put(LOG, line, n, SCE_O_APPEND);
}

static unsigned char set[8];

static void read_settings(void) {
    SceUID fd = sceIoOpen(DIR "settings.bin", SCE_O_RDONLY, 0);
    int n = fd < 0 ? 0 : sceIoRead(fd, set, sizeof(set));
    if (fd >= 0) sceIoClose(fd);
    if (n != sizeof(set) || sceClibMemcmp(set, "VSE1", 4)) sceClibMemset(set, 0, sizeof(set));
}

/* ---------- what is in front ---------- */

enum { NOTHING, VITRINA, SYSTEM, GAME };                        /* NOTHING: the home screen */
typedef struct { int what, updater; SceUID pid; } Front;       /* updater: it opens Vitrina itself */

static Front front(int *shell_up) {
    Front f = {NOTHING, 0, 0};
    SceInt32 ids[4] = {0};
    int n = sceAppMgrGetRunningAppIdListForShell(ids, 4);
    for (int i = 0; i < n && i < 4; ++i) {
        char name[32] = {0};
        SceUID pid = sceAppMgrGetProcessIdByAppIdForShell(ids[i]);
        if (pid <= 0 || sceAppMgrGetNameById(pid, name) < 0 || !name[0]) continue;
        if (!sceClibStrncmp(name, "NPXS10079", 9)) {            /* the shell's own helper, never on the screen */
            if (shell_up) *shell_up = 1;
            continue;
        }
        int what = !sceClibStrncmp(name, HOME, 9) ? VITRINA : !sceClibStrncmp(name, "NPXS", 4) ? SYSTEM : GAME;
        if (what > f.what) { f.what = what; f.pid = pid; f.updater = !sceClibStrncmp(name, UPDATER_ID, 9); }
    }
    return f;
}

static int alive(SceUID pid) {                                  /* paused is alive, too */
    char name[32];
    return pid > 0 && sceAppMgrGetNameById(pid, name) >= 0;
}

static int home_alive(void) {
    SceUID pid = -1;
    return sceAppMgrGetIdByName(&pid, HOME) >= 0 && pid > 0;
}

/* ---------- the PS button ---------- */

static int (*shell_lock)(int), (*shell_unlock)(int);
static volatile int locked, let_go;                             /* let_go: looks to wait before locking again */
static int pressed;                                             /* a short press has ended */

static void find_lock(void) {
    uintptr_t on = 0, off = 0;
    taiGetModuleExportFunc("SceShellSvc", 0xD2B1C8AE, 0xA9537233, &on);
    taiGetModuleExportFunc("SceShellSvc", 0xD2B1C8AE, 0x21A6CF54, &off);
    if (on && off) { shell_lock = (int (*)(int))on; shell_unlock = (int (*)(int))off; }
    note("PS lock found", on && off);
}

static void lock(int on) {
    static int refused;
    if (on == locked || !shell_lock || (on && refused >= 3)) return;
    int r = on ? shell_lock(0x800) : shell_unlock(0x800);
    locked = on && r >= 0;
    if (on && r < 0) { ++refused; note("PS lock refused", r); }
}

/* A locked PS could not wake the Vita from sleep. */
static int on_power(int id, int count, int info, void *arg) {
    (void)id; (void)count; (void)arg;
    if (info & (SCE_POWER_CB_SYSTEM_SUSPEND | SCE_POWER_CB_APP_SUSPEND | SCE_POWER_CB_BUTTON_POWER_PRESS)) {
        let_go = 3000 / LOOK;
        lock(0);
    }
    return 0;
}

static void look_at_ps(void) {
    static SceCtrlData pad[16];
    static SceUInt64 seen;
    static unsigned int since;
    static int held;
    int n = sceCtrlPeekBufferPositive2(0, pad, 16);
    if (n > 0 && pad[n - 1].timeStamp < seen) seen = 0;         /* some plugins rewrite the times */
    for (int i = 0; i < n; ++i) {
        if (pad[i].timeStamp <= seen) continue;
        seen = pad[i].timeStamp;
        int now = !!(pad[i].buttons & SCE_CTRL_PSBUTTON);
        if (now && !held) since = ms();
        if (!now && held && ms() - since < SHORT) pressed = 1;
        held = now;
    }
}

static void rest(int time) {
    for (; time > 0 && !stop; time -= POLL) { sceKernelDelayThreadCB(POLL * 1000); look_at_ps(); }
}

/* ---------- opening Vitrina ---------- */

static int ask(int flags) {                                     /* one accepted request */
    int r = -1;
    for (int i = 0; i < 50 && !stop && front(0).what < SYSTEM; ++i) {
        r = sceAppMgrLaunchAppByUri(flags, "psgm:play?titleid=" HOME);
        if (r >= 0) break;
        rest(100);
    }
    note(flags == 0x20000 ? "asked" : "asked at power-on", r);
    return r >= 0;
}

static int arrives(int time) {                                  /* 1: in front; 0: not in time, or something else is */
    for (; time > 0 && !stop; time -= LOOK) {
        rest(LOOK);
        int what = front(0).what;
        if (what == VITRINA) { note("in front", 1); return 1; }
        if (what != NOTHING) { note("something else is in front", what); return 0; }
    }
    note("not in front", home_alive());
    return 0;
}

static void open_home(void) {
    for (int t = 0; t < 2 && !stop; ++t) {
        if (!ask(0x20000) || arrives(8000) || front(0).what != NOTHING) break;
        if (home_alive()) {                                     /* it does not come back: start it afresh */
            note("closing it", sceAppMgrDestroyAppByName(HOME));
            for (int i = 0; i < 15 && !stop && home_alive(); ++i) rest(LOOK);
            rest(1000);
        }
    }
    pressed = 0;                        /* impatient presses meanwhile */
}

static void power_on(void) {
    int up = 0;
    for (int t = 0; t < 60000 && !stop && !up; t += LOOK) { rest(LOOK); if (front(&up).what) return; }
    read_settings();
    if (!set[AT_BOOT]) return;
    for (int t = 0; t < 6 && !stop; ++t)                        /* again only much later: the lock screen may be up */
        if (!ask(0xFFFFF) || arrives(10000) || front(0).what || home_alive()) return;
}

/* ---------- */

static int watch(SceSize n, void *arg) {
    (void)n; (void)arg;
    SceUID cb = sceKernelCreateCallback("vitrina_power", 0, on_power, NULL);
    if (cb >= 0) scePowerRegisterCallback(cb);
    power_on();
    sceIoRemove(AWAY);
    find_lock();

    SceUID game = 0, guest = 0;         /* guest: a system app opened from Vitrina */
    int ours = 0, updater = 0, was = NOTHING, look = 0;                      /* ours: the game was opened from Vitrina */
    unsigned int home_seen = 0, game_seen = 0, game_gone = 0, shown = 0;
    pressed = 0;
    while (!stop) {
        for (int t = 0; t < LOOK && !stop && !pressed; t += POLL) rest(POLL);
        Front f = front(0);
        unsigned int now = ms();
        int ps = pressed;
        pressed = 0;
        if (ps || f.what != was || ++look % 10 == 0) read_settings();

        if (f.what == VITRINA) {
            if (was != VITRINA) { shown = now; guest = 0; }
            home_seen = now;
            game = 0;
            if (now - shown < 10000 && !exists(ON)) put(ON, PLUGIN_VERSION, sizeof(PLUGIN_VERSION) - 1, SCE_O_TRUNC);   /* it looks for this when it starts */
        }
        if (let_go) --let_go;
        lock(f.what == VITRINA && set[PS_BUTTON] && !let_go);

        if (f.what == SYSTEM && f.pid != guest && exists(AWAY)) {
            guest = f.pid;
            sceIoRemove(AWAY);
            note("system app opened", guest);
        }
        if (f.what == GAME && f.pid != game) {
            /* a game that closes in front may hand over to another; one that was paused does not */
            ours = game && !alive(game) ? ours && now - game_seen < 2000 : !game && home_seen && now - home_seen < 10000 && !home_alive();
            game = f.pid;
            updater = f.updater;
            guest = 0;
            note(ours ? "game opened from Vitrina" : "game opened", game);
        }

        if (f.what == GAME) game_seen = now;

        if (game && !alive(game)) {     /* 1.5 s: some start themselves again, or hand over to another app */
            if (!game_gone) game_gone = now;
            if (now - game_gone >= (updater ? 15000 : 1500)) {
                note("game closed", game);
                game = game_gone = 0;
                if (ours && set[AFTER] && f.what == NOTHING) open_home();
            }
        } else game_gone = 0;

        if (guest && !alive(guest)) {
            note("system app closed", guest);
            guest = 0;
            if (set[AFTER] && !game) { rest(500); if (front(0).what == NOTHING) open_home(); }
        } else if (ps && f.what == VITRINA) {
            if (locked) put(TAP, 0, 0, SCE_O_TRUNC);
        } else if (ps && (was == NOTHING || was == SYSTEM) && !game && (set[PS_BUTTON] || (guest && set[AFTER]))) {
            note("PS", was);
            for (int t = 0; t < 2000 && !stop && front(0).what == SYSTEM; t += LOOK) rest(LOOK);    /* it leaves the screen */
            rest(600);                  /* and the home screen comes to rest */
            guest = 0;
            if (front(0).what == NOTHING) open_home();
        }
        was = front(0).what;
    }
    lock(0);
    return 0;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize n, const void *arg) {
    (void)n; (void)arg;
    thread = sceKernelCreateThread("vitrina", watch, 0x10000100, 0x4000, 0, 0, NULL);
    if (thread >= 0) sceKernelStartThread(thread, 0, NULL);
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize n, const void *arg) {
    (void)n; (void)arg;
    stop = 1;
    if (thread >= 0) sceKernelWaitThreadEnd(thread, NULL, NULL);
    return SCE_KERNEL_STOP_SUCCESS;
}
