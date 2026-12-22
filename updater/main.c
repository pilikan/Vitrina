/* Installs the update that Vitrina has unpacked, and opens Vitrina again:
 * an app cannot replace itself while it runs. */
#include <stdio.h>
#include <string.h>
#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/promoterutil.h>
#include <psp2/shellutil.h>
#include <psp2/sysmodule.h>
#include <vita2d.h>

#define DIR "ux0:data/vitrina/update"

/* Ready-made pictures: no fonts to load. */
static void show(const char *path) {
    vita2d_texture *t = vita2d_load_PNG_file(path);
    for (int i = 0; i < 3; ++i) {
        vita2d_start_drawing();
        vita2d_clear_screen();
        if (t) vita2d_draw_texture(t, 0, 0);
        vita2d_end_drawing();
        vita2d_swap_buffers();
    }
}

static void remove_tree(const char *dir) {
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    SceIoDirent e;
    char p[256];
    while (memset(&e, 0, sizeof(e)), sceIoDread(d, &e) > 0) {
        if (snprintf(p, sizeof(p), "%s/%s", dir, e.d_name) >= (int)sizeof(p)) continue;
        if (SCE_S_ISDIR(e.d_stat.st_mode)) remove_tree(p); else sceIoRemove(p);
    }
    sceIoDclose(d);
    sceIoRmdir(dir);
}

static int install(void) {
    unsigned int paf[] = {0x180000, -1, -1, 1, -1, -1};
    int entry = -1, state = 1, result = 0;
    SceSysmoduleOpt opt = {sizeof(opt), &entry, {-1, -1}};
    int r = sceSysmoduleLoadModuleInternalWithArg(SCE_SYSMODULE_INTERNAL_PAF, sizeof(paf), paf, &opt);
    if (r < 0 && r != (int)0x805A1002) return r;
    if ((r = sceSysmoduleLoadModuleInternal(SCE_SYSMODULE_INTERNAL_PROMOTER_UTIL)) < 0) return r;
    if ((r = scePromoterUtilityInit()) < 0) return r;
    if ((r = scePromoterUtilityPromotePkgWithRif(DIR "/new", 1)) < 0) return r;
    for (int i = 0; i < 1800 && scePromoterUtilityGetState(&state) >= 0 && state; ++i) {        /* 3 minutes at most */
        sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        sceKernelDelayThread(100000);
    }
    if (state) return -1;
    r = scePromoterUtilityGetResult(&result);
    return r < 0 ? r : result;
}

int main(void) {
    SceIoStat s;
    if (sceIoGetstat(DIR "/go", &s) >= 0) {                             /* else: opened by hand, nothing to do */
        vita2d_init();
        vita2d_set_clear_color(0xFF000000);
        sceShellUtilInitEvents(0);
        sceShellUtilLock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN_2 | SCE_SHELL_UTIL_LOCK_TYPE_QUICK_MENU);
        show("app0:working.png");
        int r = install();
        remove_tree(DIR);
        if (r < 0) {
            char code[16];
            SceUID fd = sceIoOpen("ux0:data/vitrina/update.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (fd >= 0) { sceIoWrite(fd, code, snprintf(code, sizeof(code), "%08X\n", r)); sceIoClose(fd); }
            show("app0:failed.png");
            sceKernelDelayThread(6000000);
        }
        sceShellUtilUnlock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN_2 | SCE_SHELL_UTIL_LOCK_TYPE_QUICK_MENU);
    }
    sceAppMgrLaunchAppByUri(0xFFFFF, "psgm:play?titleid=" TITLE_ID);
    sceKernelDelayThread(1000);
    sceKernelExitProcess(0);
    return 0;
}
