/* The installed apps. The list is kept in one small file, so the next start
 * shows it at once; the card is looked at again in the background, and only
 * apps not seen before have their param.sfo read. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include "home.h"

#define LIST DATA "/apps.bin"
#define MAGIC 0x31525456                /* "VTR1" */

App apps[MAX_APPS];
int napps;

static App fresh[MAX_APPS];
static int nfresh;
static volatile int changed, scanned;

void *read_file(const char *path, int max, int *size) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    int n = (int)sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    void *b = n > 0 && n <= max ? malloc(n) : NULL;
    if (b && sceIoRead(fd, b, n) != n) { free(b); b = NULL; }
    sceIoClose(fd);
    *size = n;
    return b;
}

int library_save(void) {                /* main thread only */
    static uint32_t b[2 + MAX_APPS * sizeof(App) / 4];
    b[0] = MAGIC;
    b[1] = napps;
    memcpy(b + 2, apps, napps * sizeof(App));
    return write_file(LIST, b, 8 + napps * sizeof(App));
}

/* The system's own apps worth a card. Everything else named NPXS or PCSI (the
 * PSM runtime) is a part of the system that is of no use when opened. */
static const struct { const char *tid, *title, *uri; } sys[] = {
    {"NPXS10015", "Настройки", "settings_dlg:"},
    {"NPXS10002", "PlayStation Store", "psns:browse?category=STORE-MSF73008-VITAGAMES:"},
    {"NPXS10008", "Трофеи", "pstc:"},
    {"NPXS10026", "Управление данными", NULL},
    {"NPXS10003", "Браузер", "wbapp0:"},
    {"NPXS10004", "Фотографии", "photo:"},
    {"NPXS10009", "Музыка", "music:"},
    {"NPXS10010", "Видео", NULL},
    {"NPXS10014", "Сообщения", "psnmsg:"},
    {"NPXS10072", "Почта", "email:"},
    {"NPXS10091", "Календарь", "scecalendar:"},
};
#define NSYS (int)(sizeof(sys) / sizeof(sys[0]))

int library_is_system(const App *a) { return !strncmp(a->tid, "NPXS", 4) || !strncmp(a->tid, "PCSI", 4); }

/* assets/kinds.txt: title IDs of known homebrew, sorted, each with one letter
 * (made from the VitaHomebrewDB catalogue). */
static char *kinds;
static int nkinds;

static int by_tid(const void *a, const void *b) { return memcmp(a, b, 9); }

char library_kind(const char *tid) {
    const char *k = kinds ? bsearch(tid, kinds, nkinds, 10, by_tid) : NULL;
    return k ? k[9] : 0;
}

static int load(const char *path) {
    int size;
    uint32_t *b = read_file(path, sizeof(apps) + 8, &size);
    if (!b) return 0;
    int ok = size >= 8 && b[0] == MAGIC && b[1] <= MAX_APPS && size == (int)(8 + b[1] * sizeof(App));
    if (ok) {
        napps = b[1];
        memcpy(apps, b + 2, napps * sizeof(App));
        for (int i = 0; i < napps; ++i) apps[i].tid[9] = apps[i].title[sizeof(apps[i].title) - 1] = 0;
    }
    free(b);
    return ok;
}

void library_load(void) {
    int n;
    kinds = read_file("app0:assets/kinds.txt", 256 * 1024, &n);
    nkinds = n / 10;
    recover_file(LIST);
    load(LIST);
}

static unsigned int le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

static void sfo_title(const char *root, App *a) {
    char path[64];
    int n;
    snprintf(path, sizeof(path), "%s/%s/sce_sys/param.sfo", root, a->tid);
    unsigned char *b = read_file(path, 64 * 1024, &n);
    if (!b) return;
    if (n >= 20 && !memcmp(b, "\0PSF", 4)) {
        unsigned int size = n, keys = le32(b + 8), data = le32(b + 12), count = le32(b + 16);
        for (unsigned int i = 0; i < count && 36 + i * 16 <= size; ++i) {
            const unsigned char *e = b + 20 + i * 16;
            unsigned int key = keys + (e[0] | e[1] << 8), len = le32(e + 4), val = data + le32(e + 12);
            if (key > size - 6 || memcmp(b + key, "TITLE", 6)) continue;
            if (val >= size || len > size - val) break;
            unsigned int m = 0;
            for (unsigned int k = 0; k < len && b[val + k] && m < sizeof(a->title) - 1; ++k)
                a->title[m++] = b[val + k] < ' ' ? ' ' : b[val + k];     /* some titles have a line break */
            if (m == sizeof(a->title) - 1)                               /* do not cut a UTF-8 letter in half */
                while (m && (a->title[m] & 0xC0) == 0x80) a->title[m--] = 0;
            a->title[m] = 0;
            break;
        }
    }
    free(b);
}

static const App *find(const App *a, int n, const char *tid) {
    for (int i = 0; i < n; ++i) if (!memcmp(a[i].tid, tid, 9)) return &a[i];
    return NULL;
}

static int by_title(const void *a, const void *b) { return strcasecmp(((const App *)a)->title, ((const App *)b)->title); }

static void scan_dir(const char *root) {
    SceUID d = sceIoDopen(root);
    if (d < 0) return;
    SceIoDirent e;
    while (nfresh < MAX_APPS) {
        memset(&e, 0, sizeof(e));
        if (sceIoDread(d, &e) <= 0) break;
        if (!SCE_S_ISDIR(e.d_stat.st_mode) || strlen(e.d_name) != 9 || !strcmp(e.d_name, TITLE_ID) || !strcmp(e.d_name, UPDATER_ID)) continue;
        if (!strncmp(e.d_name, "NPXS", 4) || !strncmp(e.d_name, "PCSI", 4) || find(fresh, nfresh, e.d_name)) continue;
        const App *known = find(apps, napps, e.d_name);
        App *a = &fresh[nfresh];
        if (known) { *a = *known; a->flags &= ~ABSENT; }
        else {
            memset(a, 0, sizeof(*a));
            memcpy(a->tid, e.d_name, 9);
            sfo_title(root, a);
        }
        if (strncmp(a->tid, "PCS", 3) && !library_kind(a->tid)) {        /* an Adrenaline bubble says what it boots */
            char path[64];
            SceIoStat s;
            snprintf(path, sizeof(path), "%s/%s/data/boot.bin", root, a->tid);
            a->flags = (a->flags & ~BUBBLE) | (sceIoGetstat(path, &s) >= 0 ? BUBBLE : 0);
        }
        if (a->title[0]) ++nfresh;      /* no title: a leftover folder */
    }
    sceIoDclose(d);
}

static void scan_system(void) {
    for (int i = 0; i < NSYS && nfresh < MAX_APPS; ++i) {
        char path[32];
        SceIoStat s;
        snprintf(path, sizeof(path), "vs0:app/%s", sys[i].tid);
        if (sceIoGetstat(path, &s) < 0) continue;
        const App *known = find(apps, napps, sys[i].tid);
        App *a = &fresh[nfresh++];
        if (known) *a = *known; else memset(a, 0, sizeof(*a));
        a->flags &= ~ABSENT;
        memcpy(a->tid, sys[i].tid, 10);
        strncpy(a->title, sys[i].title, sizeof(a->title) - 1);
    }
}

void library_scan(void) {
    nfresh = 0;
    scan_system();
    scan_dir("ux0:app");
    scan_dir("gro0:app");               /* the game card */
    for (int i = 0; i < napps && nfresh < MAX_APPS; ++i)                /* a card taken out: remember what the user chose */
        if ((apps[i].folder || apps[i].last || apps[i].flags & HIDDEN) && !find(fresh, nfresh, apps[i].tid)) {
            fresh[nfresh] = apps[i];
            fresh[nfresh++].flags |= ABSENT;
        }
    qsort(fresh, nfresh, sizeof(App), by_title);
    if (nfresh != napps || memcmp(fresh, apps, nfresh * sizeof(App))) {
        __sync_synchronize();
        changed = 1;
    }
    scanned = 1;
}

int library_scanned(void) { return scanned; }

int library_adopt(void) {
    if (!changed) return 0;
    __sync_synchronize();
    changed = 0;
    for (int i = 0; i < nfresh; ++i) {                                  /* what the user did while the card was read */
        const App *now = find(apps, napps, fresh[i].tid);
        if (!now) continue;
        fresh[i].folder = now->folder;
        fresh[i].last = now->last;
        fresh[i].flags = (fresh[i].flags & ~HIDDEN) | (now->flags & HIDDEN);
    }
    memcpy(apps, fresh, nfresh * sizeof(App));
    napps = nfresh;
    library_save();
    return 1;
}

int library_launch(int app) {
    uint32_t top = 0;
    char uri[48];
    for (int i = 0; i < napps; ++i) if (apps[i].last > top) top = apps[i].last;
    apps[app].last = top + 1;
    library_save();
    snprintf(uri, sizeof(uri), "psgm:play?titleid=%s", apps[app].tid);
    int r = -1;
    if (library_is_system(&apps[app])) {                                /* it opens over us; we stay behind it */
        system_away(1);
        for (int i = 0; i < NSYS; ++i)
            if (sys[i].uri && !strcmp(sys[i].tid, apps[app].tid)) r = sceAppMgrLaunchAppByUri(0x20000, sys[i].uri);
        if (r < 0) r = sceAppMgrLaunchAppByUri(0x40000, uri);
        if (r < 0) system_away(0);
        return r;
    }
    r = sceAppMgrLaunchAppByUri(0xFFFFF, uri);
    if (r < 0) return r;
    sceKernelDelayThread(1000);
    sceKernelExitProcess(0);            /* all of our memory goes to the game */
    return 0;
}

void library_forget(const char *tid) {
    const App *a = find(apps, napps, tid);
    if (!a) return;
    int i = a - apps;
    memmove(&apps[i], &apps[i + 1], (--napps - i) * sizeof(App));
    library_save();
}
