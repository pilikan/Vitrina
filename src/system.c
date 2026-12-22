/* The PS button, sleep and power, and deleting an app.
 *
 * PS is held by our plugin while we are in front; it leaves a note, ps.tap,
 * for each press. ps.on says that the plugin runs, and which version. */
#include <stdio.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/promoterutil.h>
#include <psp2/sysmodule.h>
#include "home.h"

#define TAP DATA "/ps.tap"
#define ON DATA "/ps.on"
#define AWAY DATA "/away"

static volatile int tapped;

static int take(const char *path) { SceIoStat s; return sceIoGetstat(path, &s) >= 0 && sceIoRemove(path) >= 0; }

static int watch(SceSize n, void *arg) {
    (void)n; (void)arg;
    for (;;) {
        sceKernelDelayThread(200000);
        if (settings.ps_button && take(TAP)) tapped = 1;
    }
    return 0;
}

void system_init(void) {
    take(ON);
    take(TAP);
    take(AWAY);
    SceUID t = sceKernelCreateThread("vitrina_system", watch, 0x10000100, 0x4000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

int system_ps(void) { int t = tapped; tapped = 0; return t; }

int system_plugin(void) {
    char s[8];
    SceUID fd = sceIoOpen(ON, SCE_O_RDONLY, 0);
    int n = fd < 0 ? 0 : sceIoRead(fd, s, sizeof(s));
    if (fd >= 0) sceIoClose(fd);
    return n == sizeof(PLUGIN_VERSION) - 1 && !memcmp(s, PLUGIN_VERSION, n);
}

void system_away(int on) {
    if (!on) { take(AWAY); return; }
    SceUID fd = sceIoOpen(AWAY, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) sceIoClose(fd);
}

int system_power(int what) {
    return what == POWER_SLEEP ? scePowerRequestSuspend() : what == POWER_RESTART ? scePowerRequestColdReset() : scePowerRequestStandby();
}

/* ---------- deleting, by the system's own package manager ---------- */

static char tid[10];
static volatile int state, result;      /* state: 0 nothing, 1 at work, 2 done */

static int promoter(void) {
    static int ready;
    if (ready) return 0;
    unsigned int paf[] = {0x180000, -1, -1, 1, -1, -1};
    int entry = -1;
    SceSysmoduleOpt opt = {sizeof(opt), &entry, {-1, -1}};
    int r = sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(paf), paf, &opt);
    if (r < 0 && r != (int)0x805A1002) return r;                        /* that one: it is there already */
    if ((r = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL)) < 0) return r;
    if ((r = scePromoterUtilityInit()) < 0) return r;
    ready = 1;
    return 0;
}

static int deleter(SceSize n, void *arg) {
    (void)n; (void)arg;
    int r = promoter();
    if (r >= 0) r = scePromoterUtilityDeletePkg(tid);
    char path[32];
    SceIoStat s;
    snprintf(path, sizeof(path), "ux0:app/%s", tid);
    if (r >= 0 && sceIoGetstat(path, &s) >= 0) r = -1;                  /* it says so, but the app is still there */
    result = r;
    __sync_synchronize();
    state = 2;
    return sceKernelExitDeleteThread(0);
}

int system_install(const char *dir) {
    int r = promoter(), busy = 1, end = 0;
    if (r >= 0) r = scePromoterUtilityPromotePkgWithRif(dir, 1);
    if (r < 0) return r;
    while (scePromoterUtilityGetState(&busy) >= 0 && busy) sceKernelDelayThread(100000);
    r = scePromoterUtilityGetResult(&end);
    return r < 0 ? r : end;
}

/* Only what lies on the memory card and is not part of the system. */
int system_can_delete(const App *a) {
    char path[32];
    SceIoStat s;
    snprintf(path, sizeof(path), "ux0:app/%s", a->tid);
    return strlen(a->tid) == 9 && !library_is_system(a) && strcmp(a->tid, TITLE_ID) && sceIoGetstat(path, &s) >= 0;
}

int system_delete(const App *a) {
    if (state || !system_can_delete(a)) return -1;
    memcpy(tid, a->tid, sizeof(tid));
    state = 1;
    SceUID t = sceKernelCreateThread("vitrina_delete", deleter, 0x10000100, 0x8000, 0, 0, NULL);
    if (t < 0 || sceKernelStartThread(t, 0, NULL) < 0) { state = 0; return -1; }
    return 0;
}

int system_deleting(void) { return state == 1; }

const char *system_deleted(int *r) {
    if (state != 2) return NULL;
    __sync_synchronize();
    *r = result;
    state = 0;
    return tid;
}
