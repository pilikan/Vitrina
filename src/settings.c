/* Settings and folder names, and the plugin's line in taiHEN's config.
 *
 * The config belongs to the user's whole system, so: the original is kept
 * once as config.txt.before-vitrina, the new text is written beside it and
 * read back before it takes its place, and anything unusual is left alone. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include "home.h"

#define FILE_ DATA "/settings.bin"
#define PLUGIN "vitrina.suprx"
#define LINE "ur0:tai/" PLUGIN
#define MAX_CONFIG (64 * 1024)

Settings settings = {.magic = {'V', 'S', 'E', '1'}};

static int exists(const char *p) { SceIoStat s; return sceIoGetstat(p, &s) >= 0; }

/* Written beside, read back, and only then put in place. The names are ours
 * alone: people keep a config.txt.old of their own. */
int write_file(const char *path, const void *data, int len) {
    char tmp[80], old[80];
    snprintf(tmp, sizeof(tmp), "%s.vitrina-new", path);
    snprintf(old, sizeof(old), "%s.vitrina-old", path);
    SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return -1;
    int ok = sceIoWrite(fd, data, len) == len, n;
    sceIoClose(fd);
    void *back = ok ? read_file(tmp, len, &n) : NULL;
    ok = back && n == len && !memcmp(back, data, len);
    free(back);
    if (!ok) { sceIoRemove(tmp); return -1; }
    if (exists(path)) {
        sceIoRemove(old);
        if (sceIoRename(path, old) < 0) { sceIoRemove(tmp); return -1; }
    }
    if (sceIoRename(tmp, path) < 0) { sceIoRename(old, path); return -1; }
    sceIoRemove(old);
    return 0;
}

/* If the power went out in the middle of write_file: the old file is back. */
void recover_file(const char *path) {
    char old[80];
    snprintf(old, sizeof(old), "%s.vitrina-old", path);
    if (!exists(path) && exists(old)) sceIoRename(old, path);
}

static int plugin_new;

/* The file may be loaded right now: it is written only if it differs. */
static int plugin_copy(void) {
    int n, m;
    void *bin = read_file("app0:assets/" PLUGIN, 256 * 1024, &n), *have = read_file(LINE, 256 * 1024, &m);
    int same = bin && have && n == m && !memcmp(bin, have, n), ok = same || (bin && write_file(LINE, bin, n) == 0);
    plugin_new = ok && !same;
    free(have);
    free(bin);
    return ok;
}

int settings_load(void) {
    int n;
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA, 0777);
    recover_file("ux0:tai/config.txt");
    recover_file("ur0:tai/config.txt");
    recover_file(FILE_);
    Settings *s = read_file(FILE_, sizeof(settings), &n);
    if (s && n == sizeof(settings) && !memcmp(s->magic, "VSE1", 4)) settings = *s;
    for (int i = 0; i < FOLDERS; ++i) settings.folder[i][sizeof(settings.folder[i]) - 1] = 0;
    free(s);
    if (settings.at_boot || settings.after_game || settings.ps_button) plugin_copy();   /* a new version brings a new plugin */
    return plugin_new;
}

int settings_save(void) { return write_file(FILE_, &settings, sizeof(settings)); }

/* ---------- the plugin ---------- */

static int is_ours(const char *p, int n) {
    while (n && (*p == ' ' || *p == '\t')) { ++p; --n; }
    if (!n || *p == '#') return 0;
    for (int i = 0; i + (int)sizeof(PLUGIN) - 1 <= n; ++i) if (!memcmp(p + i, PLUGIN, sizeof(PLUGIN) - 1)) return 1;
    return 0;
}

static int is_main(const char *p, int n) {
    while (n && (*p == ' ' || *p == '\t')) { ++p; --n; }
    while (n && strchr(" \t\r\n", p[n - 1])) --n;
    return n == 5 && !memcmp(p, "*main", 5);
}

/* Every line of ours out, and one in under the first *main if `on`. */
static int edit_config(const char *in, int len, char *out, int on) {
    int o = 0;
    for (int at = 0; at < len;) {
        const char *e = memchr(in + at, '\n', len - at);
        int n = e ? (int)(e - in) - at + 1 : len - at;
        if (!is_ours(in + at, n)) {
            memcpy(out + o, in + at, n);
            o += n;
            if (on && is_main(in + at, n)) {
                o += sprintf(out + o, "%s" LINE "\n", e ? "" : "\n");
                on = 0;
            }
        }
        at += n;
    }
    if (on) o += sprintf(out + o, "%s*main\n" LINE "\n", o && out[o - 1] != '\n' ? "\n" : "");
    return o;
}

static const char *plugin_set(int on) {
    const char *path = exists("ux0:tai/config.txt") ? "ux0:tai/config.txt" : "ur0:tai/config.txt";   /* taiHEN's own order */
    int len;
    char *in = read_file(path, MAX_CONFIG, &len);
    if (!in) return on ? "Не найден tai/config.txt: нужен taiHEN (HENkaku или Ensō)" : NULL;
    if (memchr(in, 0, len)) { free(in); return "Необычный tai/config.txt, он не изменён"; }
    const char *error = NULL;
    if (on && !plugin_copy()) error = "Не удалось записать плагин в ur0:tai";
    char *out = error ? NULL : malloc(len + 64);
    if (out) {
        int o = edit_config(in, len, out, on);
        char keep[64];
        snprintf(keep, sizeof(keep), "%s.before-vitrina", path);
        if (o == len && !memcmp(in, out, o)) {}
        else if (!exists(keep) && write_file(keep, in, len) < 0) error = "Не удалось сохранить копию config.txt";
        else if (write_file(path, out, o) < 0) error = "Не удалось изменить config.txt";
    }
    free(out);
    free(in);
    return error;
}

/* NULL, or what went wrong. The plugin is there while any switch is on. */
const char *settings_auto(int boot, int back, int ps) {
    int was = settings.at_boot || settings.after_game || settings.ps_button, now = boot || back || ps;
    const char *error = was != now ? plugin_set(now) : NULL;
    if (error) return error;
    settings.at_boot = boot;
    settings.after_game = back;
    settings.ps_button = ps;
    return settings_save() < 0 ? "Не удалось сохранить настройки" : NULL;
}
