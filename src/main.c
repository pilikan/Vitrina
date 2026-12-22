/* Vitrina: a home screen for the PS Vita that looks like Apple TV.
 *
 * The focused game's art fills the screen, its name stands over it, and the
 * shelves (recent, games, homebrew) glide underneath. A frame is drawn only
 * when something moves or changes: standing still, the GPU sleeps. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/rtc.h>
#include <psp2/touch.h>
#include "home.h"

/* The C library would take 128 MB for its heap; the largest picture needs 2. */
int _newlib_heap_size_user = 16 * 1024 * 1024;

/* TorrTV's 1920x1080 layout at half size */
#define PAD 40
#define SMALL_W 166.0f                  /* a card out of focus; CARD_W is 1.06 of it */
#define SMALL_H (SMALL_W * CARD_H / CARD_W)
#define STEP 178.0f                     /* card and gap */
#define SHELF 136.0f                    /* one shelf to the next */
#define CARDS_Y 350.0f                  /* the focused shelf's cards */
#define TITLE_Y 296

#define WHITE 0xFFF7F5F5
#define MUTED RGBA8(235, 235, 245, 173)
#define FADE 0.35f                      /* seconds from one backdrop to the next */
#define SETTLE 200000                   /* the art follows when the focus rests this long (microseconds) */
#define RECENT 10
#define POOL (512 * 1024)               /* vertices of about twenty frames */
#define POOL_FRAME (64 * 1024)          /* more than one frame ever takes (22 KB measured) */

enum { R_RECENT, R_FOLDER, R_GAMES = R_FOLDER + FOLDERS, R_PSP, R_HOMEBREW, R_EMULATORS, R_TOOLS, R_OTHER, R_SYSTEM, ROWS };
typedef struct { const char *title; int n, sel; float pos; short app[MAX_APPS]; } Row;
static Row rows[ROWS] = {[R_RECENT] = {.title = "Недавние"}, [R_GAMES] = {.title = "Игры"},
                         [R_PSP] = {.title = "PSP и PS1"}, [R_HOMEBREW] = {.title = "Homebrew-игры"},
                         [R_EMULATORS] = {.title = "Эмуляторы"}, [R_TOOLS] = {.title = "Утилиты"},
                         [R_OTHER] = {.title = "Другое"}, [R_SYSTEM] = {.title = "Система"}};
static Row *shelf[ROWS];                /* the ones that are not empty */
static int nshelves, cur;
static float shelf_pos;

static const char *notice;
static SceUInt64 notice_until;
static int redraw;                      /* something changed without moving */

static void say(const char *what) { notice = what; notice_until = sceKernelGetSystemTimeWide() + 4000000; redraw = 1; }

/* ---------- the shelves ---------- */

static int row_of(const App *a) {
    if (a->folder && a->folder <= FOLDERS && settings.folder[a->folder - 1][0]) return R_FOLDER + a->folder - 1;
    if (library_is_system(a)) return settings.hide_system || a->tid[0] != 'N' ? -1 : R_SYSTEM;
    if (!strncmp(a->tid, "PCS", 3) && a->tid[3] >= 'A' && a->tid[3] <= 'H') return R_GAMES;   /* sold for the Vita */
    if (a->flags & BUBBLE) return R_PSP;
    char kind = library_kind(a->tid);
    return kind == 'g' ? R_HOMEBREW : kind == 'e' ? R_EMULATORS : kind == 'u' ? R_TOOLS : R_OTHER;
}

static void build_rows(void) {
    static char keep[ROWS][12];
    int row_now = nshelves ? (int)(shelf[cur] - rows) : 0;
    for (int r = 0; r < ROWS; ++r) {
        keep[r][0] = 0;
        if (rows[r].n) memcpy(keep[r], apps[rows[r].app[rows[r].sel]].tid, 10);
        rows[r].n = 0;
    }
    library_adopt();
    for (int i = 0; i < napps; ++i) {
        int r = row_of(&apps[i]);
        if (r < 0 || apps[i].flags & (HIDDEN | ABSENT)) continue;                           /* hidden, or not here now */
        rows[r].app[rows[r].n++] = i;
        if (!apps[i].last) continue;
        Row *q = &rows[R_RECENT];                                       /* insertion sort, the latest first */
        int at = q->n;
        while (at && apps[q->app[at - 1]].last < apps[i].last) --at;
        if (at >= RECENT) continue;
        if (q->n < RECENT) ++q->n;
        memmove(&q->app[at + 1], &q->app[at], (q->n - 1 - at) * sizeof(q->app[0]));
        q->app[at] = i;
    }
    nshelves = cur = 0;
    for (int r = 0; r < ROWS; ++r) {
        Row *w = &rows[r];
        if (r >= R_FOLDER && r < R_GAMES) w->title = settings.folder[r - R_FOLDER];
        if (!w->n) { w->sel = w->pos = 0; continue; }
        int sel = w->sel < w->n ? w->sel : w->n - 1;                    /* the focused one left: its neighbour */
        for (int i = 0; i < w->n && keep[r][0]; ++i) if (!memcmp(apps[w->app[i]].tid, keep[r], 9)) sel = i;
        w->pos += sel - w->sel;                                         /* the same card stays where it is */
        w->sel = sel;
        if (r <= row_now) cur = nshelves;
        shelf[nshelves++] = w;
    }
    shelf_pos = cur;
}

static const App *focused(void) { return nshelves ? &apps[shelf[cur]->app[shelf[cur]->sel]] : NULL; }

static void open_focused(void) {
    if (system_deleting()) { say("Подождите: приложение удаляется"); return; }
    if (update_unpacking()) { say("Подождите: ставлю обновление"); return; }
    if (library_launch(shelf[cur]->app[shelf[cur]->sel]) < 0) say("Не удалось открыть");
}

/* The row scrolls so that the focused card is in the middle, except at the ends. */
static float scroll_of(const Row *r) {
    float s = r->pos - 2, max = r->n - 5;
    return s < 0 || max < 0 ? 0 : s > max ? max : s;
}

/* ---------- the menus ---------- */

enum { FOLDER_1 = 1, NEW_FOLDER = 20, HIDE, RENAME, DELETE, AT_BOOT, AFTER_GAME, PS_BUTTON, SYSTEM, UNHIDE,
       POWER, SLEEP, RESTART, OFF, LEAVE, REMOVE, REMOVE_YES, CANCEL, UPDATE };
static int menu_app;                    /* whose menu is open; -1: the settings */
static void draw_frame(int dialog);

static int hidden_apps(void) {
    int n = 0;
    for (int i = 0; i < napps; ++i) n += (apps[i].flags & (HIDDEN | ABSENT)) == HIDDEN;
    return n;
}

static void open_settings(void) {
    static char hidden[8], update[40];
    snprintf(hidden, sizeof(hidden), "%d", hidden_apps());
    menu_app = -1;
    panel_begin("Настройки", !settings.at_boot && !settings.after_game && !settings.ps_button
                ? "Первые три пункта заработают после перезагрузки. Если Vita не загружается, держите L при включении."
                : system_plugin() ? "Плагин работает." : "Плагин ещё не загружен: перезагрузите Vita. Если она не загружается, держите L при включении.");
    panel_add(AT_BOOT, "Запускать при включении", settings.at_boot ? "Вкл" : "Выкл");
    panel_add(AFTER_GAME, "Возвращаться из игр и настроек", settings.after_game ? "Вкл" : "Выкл");
    panel_add(PS_BUTTON, "Кнопка PS открывает Vitrina", settings.ps_button ? "Вкл" : "Выкл");
    panel_add(SYSTEM, "Системные приложения", settings.hide_system ? "Скрыты" : "Показаны");
    if (hidden_apps()) panel_add(UNHIDE, "Вернуть скрытые приложения", hidden);
    if (update_offer()) snprintf(update, sizeof(update), "Обновить до %s", update_offer());
    panel_add(UPDATE, update_offer() ? update : "Проверить обновления", VERSION);
    panel_add(POWER, "Питание", "›");
}

static void open_power(void) {
    panel_begin("Питание", NULL);
    panel_add(SLEEP, "Режим сна", "");
    panel_add(RESTART, "Перезагрузить", "");
    panel_add(OFF, "Выключить", "");
    panel_add(LEAVE, "Системный экран Vita", "");
}

static void open_remove(void) {
    static char title[160];
    snprintf(title, sizeof(title), "Удалить «%s»?", apps[menu_app].title);
    panel_begin(title, "Приложение удалится с карты памяти навсегда. Вместе с ним могут пропасть и его сохранения.");
    panel_add(CANCEL, "Отмена", "");
    panel_add(REMOVE_YES, "Удалить", "");
}

static void open_menu(void) {
    menu_app = shelf[cur]->app[shelf[cur]->sel];
    const App *a = &apps[menu_app];
    int free_slot = 0, r = shelf[cur] - rows;
    panel_begin(a->title, NULL);
    for (int i = 0; i < FOLDERS; ++i) {
        if (settings.folder[i][0]) panel_add(FOLDER_1 + i, settings.folder[i], a->folder == i + 1 ? "✓" : "");
        else free_slot = 1;
    }
    if (free_slot) panel_add(NEW_FOLDER, "Новая папка…", "");
    if (r >= R_FOLDER && r < R_GAMES) {
        panel_add(RENAME, "Переименовать папку", "");
        panel_add(DELETE, "Удалить папку", "");
    }
    panel_add(HIDE, "Скрыть приложение", "");
    if (library_scanned() && system_can_delete(a)) panel_add(REMOVE, "Удалить приложение…", "");
}

/* Folders nobody is in any more go away. */
static void tidy_folders(void) {
    for (int i = 0; i < FOLDERS; ++i) {
        int n = 0;
        for (int k = 0; k < napps; ++k) n += apps[k].folder == i + 1;
        if (!n) settings.folder[i][0] = 0;
    }
}

static void choose(int id) {
    App *a = menu_app >= 0 ? &apps[menu_app] : NULL;
    int folder = shelf[0] && nshelves ? (int)(shelf[cur] - rows) - R_FOLDER : -1;
    if (id == AT_BOOT || id == AFTER_GAME || id == PS_BUTTON) {
        const char *error = settings_auto(settings.at_boot ^ (id == AT_BOOT), settings.after_game ^ (id == AFTER_GAME),
                                          settings.ps_button ^ (id == PS_BUTTON));
        if (error) say(error);
        open_settings();
        panel_select(id);
        return;
    }
    if (id == POWER) { open_power(); return; }
    if (id == REMOVE) { open_remove(); return; }
    panel_open = 0;
    if (id == CANCEL) return;
    if (id == UPDATE) { update_press(); return; }
    if (id == SLEEP || id == RESTART || id == OFF || id == LEAVE) {
        if (system_deleting() || update_unpacking()) { say("Подождите: идёт установка или удаление"); return; }
        if (id == LEAVE) sceKernelExitProcess(0);
        if (system_power(id == SLEEP ? POWER_SLEEP : id == RESTART ? POWER_RESTART : POWER_OFF) < 0) say("Не получилось");
        return;
    }
    if (id == REMOVE_YES) {
        say(update_unpacking() || system_delete(a) < 0 ? "Не удалось удалить" : "Удаляю…");
        return;
    }
    if (id == SYSTEM) settings.hide_system ^= 1;
    else if (id == UNHIDE) { for (int i = 0; i < napps; ++i) apps[i].flags &= ~HIDDEN; }
    else if (id == HIDE) { a->flags |= HIDDEN; say("Скрыто. Вернуть можно в настройках"); }
    else if (id == DELETE) { for (int i = 0; i < napps; ++i) if (apps[i].folder == folder + 1) apps[i].folder = 0; }
    else if (id == RENAME) ask_text("Название папки", settings.folder[folder], sizeof(settings.folder[0]), draw_frame);
    else if (id == NEW_FOLDER) {
        char name[sizeof(settings.folder[0])] = "";
        int i = 0;
        while (i < FOLDERS && settings.folder[i][0]) ++i;
        if (i == FOLDERS || !ask_text("Название папки", name, sizeof(name), draw_frame)) return;
        memcpy(settings.folder[i], name, sizeof(name));
        a->folder = i + 1;
    } else a->folder = a->folder == id ? 0 : id;                        /* in, or back out */
    tidy_folders();
    if (settings_save() < 0 || library_save() < 0) say("Не удалось сохранить: проверьте место на карте");
    build_rows();
}

/* ---------- input ---------- */

static void move_card(int d) {
    Row *r = shelf[cur];
    r->sel = r->sel + d < 0 ? 0 : r->sel + d >= r->n ? r->n - 1 : r->sel + d;
}
static void move_shelf(int d) { if (cur + d >= 0 && cur + d < nshelves) cur += d; }

static void read_buttons(SceUInt64 now) {
    static unsigned int was;
    static SceUInt64 again;
    SceCtrlData c;
    if (sceCtrlPeekBufferPositive(0, &c, 1) < 1) return;
    unsigned int b = c.buttons;
    if (c.lx < 64) b |= SCE_CTRL_LEFT;
    if (c.lx > 192) b |= SCE_CTRL_RIGHT;
    if (c.ly < 64) b |= SCE_CTRL_UP;
    if (c.ly > 192) b |= SCE_CTRL_DOWN;
    unsigned int go = b & ~was, hold = b & ((panel_open ? SCE_CTRL_UP | SCE_CTRL_DOWN : 0) | SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER);
    if (go) again = now + 350000;
    else if (hold && now >= again) { go = hold; again = now + 90000; }
    was = b;
    if (go) redraw = 1;
    if (panel_open) {
        if (go & SCE_CTRL_UP) panel_move(-1);
        if (go & SCE_CTRL_DOWN) panel_move(1);
        if (go & SCE_CTRL_CROSS) choose(panel_chosen());
        if (go & (SCE_CTRL_CIRCLE | SCE_CTRL_START | SCE_CTRL_TRIANGLE)) panel_open = 0;
        return;
    }
    if (go & SCE_CTRL_START) { open_settings(); return; }
    if (!nshelves) return;
    if (go & SCE_CTRL_TRIANGLE) { open_menu(); return; }
    if (go & SCE_CTRL_LEFT) move_card(-1);
    if (go & SCE_CTRL_RIGHT) move_card(1);
    if (go & SCE_CTRL_LTRIGGER) move_card(-5);
    if (go & SCE_CTRL_RTRIGGER) move_card(5);
    if (go & SCE_CTRL_UP) move_shelf(-1);
    if (go & SCE_CTRL_DOWN) move_shelf(1);
    if (go & SCE_CTRL_CROSS) open_focused();
}

/* The card under a finger takes the focus: 0 if there is none, 2 if it had it. */
static int touch_card(int x, int y) {
    int s = cur + (int)floorf((y - CARDS_Y) / SHELF);
    if (y < CARDS_Y || s >= nshelves) return 0;
    int i = (int)floorf((x - PAD) / STEP + scroll_of(shelf[s]));
    if (i < 0 || i >= shelf[s]->n) return 0;
    int had = s == cur && i == shelf[s]->sel;
    cur = s;
    shelf[s]->sel = i;
    return 1 + had;
}

static void read_touch(SceUInt64 now) {
    enum { STILL, SIDEWAYS, DONE };
    static int down, moved, x0, y0, sel0;
    static SceUInt64 since;
    SceTouchData t;
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &t, 1) < 1) return;
    if (t.reportNum) {
        int x = t.report[0].x / 2, y = t.report[0].y / 2;
        if (!down) { down = 1; moved = STILL; x0 = x; y0 = y; since = now; sel0 = nshelves ? shelf[cur]->sel : 0; return; }
        if (panel_open || !nshelves) return;
        int dx = x - x0, dy = y - y0;
        if (moved == STILL) {
            if (dx > 16 || dx < -16) moved = SIDEWAYS;
            else if (dy > 40 || dy < -40) { moved = DONE; move_shelf(dy < 0 ? 1 : -1); }
            else if (now - since > 500000) { moved = DONE; if (touch_card(x0, y0)) open_menu(); }   /* a long press */
        }
        if (moved == SIDEWAYS) { shelf[cur]->sel = sel0; move_card(-(int)lroundf(dx / (STEP * 0.6f))); }
    } else if (down) {
        down = 0;
        redraw = 1;
        if (moved != STILL) return;                                     /* what is left is a tap */
        if (panel_open) {
            int hit = panel_touch(x0, y0);
            if (hit > 0) choose(panel_chosen());
            else if (hit < 0) panel_open = 0;
        } else if (y0 < 60 && x0 < 170) open_settings();
        else if (y0 < 60 && x0 < 270 && nshelves) open_menu();
        else if (touch_card(x0, y0) == 2) open_focused();
    }
}

/* ---------- drawing ---------- */

static vita2d_texture_vertex *card_quad(vita2d_texture_vertex *v, int cell, float x, float y, float scale) {
    float tw = vita2d_texture_get_width(cards), th = vita2d_texture_get_height(cards);
    float w = CARD_W * scale, h = CARD_H * scale, x0 = x - w / 2, y0 = y - h / 2, x1 = x0 + w, y1 = y0 + h;
    int cx, cy;
    art_cell(cell, &cx, &cy);
    float u0 = cx / tw, v0 = cy / th, u1 = (cx + CARD_W) / tw, v1 = (cy + CARD_H) / th;
    v[0] = (vita2d_texture_vertex){x0, y0, 0.5f, u0, v0};
    v[1] = v[3] = (vita2d_texture_vertex){x1, y0, 0.5f, u1, v0};
    v[2] = v[4] = (vita2d_texture_vertex){x0, y1, 0.5f, u0, v1};
    v[5] = (vita2d_texture_vertex){x1, y1, 0.5f, u1, v1};
    return v + 6;
}

static unsigned int faded(unsigned int color, float a) { return (color & 0xFFFFFF) | (unsigned int)((color >> 24) * a) << 24; }

static void draw_shelf(int s) {
    Row *r = shelf[s];
    float y = CARDS_Y + (s - shelf_pos) * SHELF, up = CARDS_Y - y;
    if (y > H + 20) return;
    /* a shelf leaving upwards is gone before it reaches the game's name:
     * its title stands 16 pixels below the name, its cards 40 */
    float a = up > 0 ? 1 - up / 40 : 1, title = up > 0 ? 1 - up / 16 : 1;
    if (a <= 0) return;
    if (title > 0) text_draw(BOLD, 15, PAD, y - 16, 400, faded(s == cur ? WHITE : MUTED, title), r->title);

    float scroll = scroll_of(r), focus = 1 - fabsf(s - shelf_pos);
    int first = (int)floorf(scroll) - 1, last = first + 8, near = (int)lroundf(r->pos);
    if (first < 0) first = 0;
    if (last > r->n - 1) last = r->n - 1;
    vita2d_texture_vertex *start = vita2d_pool_memalign(10 * 6 * sizeof(*start), 4), *v = start, *top = NULL;
    if (!start) return;
    float ring = 0, rx = 0, rs = 1;
    for (int pass = 0; pass < 2; ++pass)                                /* the focused card last: over its neighbours */
        for (int i = first; i <= last; ++i) {
            if ((i == near) != pass) continue;
            float lift = 1 - fabsf(i - r->pos);
            lift = lift > 0 && focus > 0 ? lift * focus : 0;
            float scale = (SMALL_W + (CARD_W - SMALL_W) * lift) / CARD_W, x = PAD + SMALL_W / 2 + (i - scroll) * STEP;
            if (pass) { top = v; ring = lift; rx = x; rs = scale; }
            v = card_quad(v, art_card(apps[r->app[i]].tid), x, y + SMALL_H / 2, scale);
        }
    if (!top) top = v;
    if (top > start) vita2d_draw_array_textured(cards, SCE_GXM_PRIMITIVE_TRIANGLES, start, top - start, faded(0xFFFFFFFF, a));
    if (v == top) return;
    if (ring > 0.02f)
        vita2d_draw_texture_tint_scale(glow, rx - (CARD_W / 2 + GLOW) * rs, y + SMALL_H / 2 - (CARD_H / 2.0f + GLOW) * rs, rs, rs,
                                       faded(0xFFFFFFFF, ring * a));
    vita2d_draw_array_textured(cards, SCE_GXM_PRIMITIVE_TRIANGLES, top, v - top, faded(0xFFFFFFFF, a));
}

static void draw_status(void) {
    SceDateTime t;
    char s[16];
    sceRtcGetCurrentClockLocalTime(&t);
    snprintf(s, sizeof(s), "%d:%02d", t.hour, t.minute);
    float x = W - PAD - text_width(BOLD, 17, s);
    text_draw(BOLD, 17, x, 40, 100, WHITE, s);
    int pct = scePowerGetBatteryLifePercent();
    if (pct < 0 || pct > 100) return;                                   /* a PS TV has no battery */
    x -= 42;
    unsigned int c = scePowerIsBatteryCharging() ? RGBA8(48, 209, 88, 255) : pct <= 20 ? RGBA8(255, 105, 97, 255) : WHITE;
    vita2d_draw_rectangle(x, 28, 24, 1, MUTED);
    vita2d_draw_rectangle(x, 39, 24, 1, MUTED);
    vita2d_draw_rectangle(x, 29, 1, 10, MUTED);
    vita2d_draw_rectangle(x + 23, 29, 1, 10, MUTED);
    vita2d_draw_rectangle(x + 25, 32, 2, 4, MUTED);
    vita2d_draw_rectangle(x + 2, 30, 20 * pct / 100.0f, 8, c);
    snprintf(s, sizeof(s), "%d%%", pct);
    text_draw(REGULAR, 15, x - 8 - text_width(REGULAR, 15, s), 39, 60, MUTED, s);
}

/* vita2d_start_drawing() goes back to the start of the vertex pool on every
 * frame, while the GPU may still be reading the last ones from there: cards
 * would jump about the screen. So each frame takes the next part of the pool,
 * and it starts over only when the GPU has finished with all of it. */
static void begin_frame(void) {
    if (vita2d_pool_free_space() < POOL_FRAME) {
        vita2d_wait_rendering_done();
        vita2d_pool_reset();
    }
    vita2d_start_drawing_advanced(NULL, 0);
}

static int front, have, fading;         /* the backdrop: which one, is there any, is the other one coming */
static float fade = 1, panel_shown;

static void draw_frame(int dialog) {
    const App *f = focused();
    art_frame();
    text_frame();
    begin_frame();
    if (have) vita2d_draw_texture(hero[front], 0, 0);
    else vita2d_clear_screen();
    if (fading) vita2d_draw_texture_tint(hero[front ^ 1], 0, 0, faded(0xFFFFFFFF, fade));
    for (int s = 0; s < nshelves; ++s) draw_shelf(s);
    if (f) {
        int size = text_width(BOLD, 38, f->title) > W - 2 * PAD ? 28 : 38;
        text_draw(BOLD, size, PAD, TITLE_Y, W - 2 * PAD, WHITE, f->title);
    } else text_draw(REGULAR, 17, PAD, TITLE_Y, 600, MUTED, library_scanned() ? "Нет установленных приложений" : "Ищу игры…");
    draw_status();
    if (panel_shown > 0) panel_draw(panel_shown);
    if (notice) text_draw(REGULAR, 17, PAD, 40, 640, WHITE, notice);
    else if (panel_shown <= 0) text_draw(REGULAR, 13, PAD, 39, 400, MUTED, update_offer() ? "START Обновить     △ Меню" : "START Настройки     △ Меню");
    vita2d_end_drawing();
    if (dialog) vita2d_common_dialog_update();
    vita2d_swap_buffers();
}

int main(void) {
    vita2d_init_advanced(POOL);
    vita2d_set_clear_color(0xFF000000);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    SceAppUtilInitParam init = {0};                                     /* the keyboard needs both */
    SceAppUtilBootParam boot = {0};
    sceAppUtilInit(&init, &boot);
    SceCommonDialogConfigParam dialogs;
    sceCommonDialogConfigParamInit(&dialogs);
    sceCommonDialogSetConfigParam(&dialogs);
    if (settings_load()) say("Плагин обновился: перезагрузите Vita");
    library_load();
    if (text_init() < 0 || art_init() < 0) sceKernelExitProcess(1);
    build_rows();
    system_init();
    update_init();

    char shown[12] = "", asked[12] = "", was[12] = "";
    int adopted = 0;
    SceUInt64 last = sceKernelGetSystemTimeWide(), drawn = 0, rested = 0;

    for (;;) {
        SceUInt64 now = sceKernelGetSystemTimeWide();
        float dt = (now - last) / 1000000.0f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;
        read_buttons(now);
        read_touch(now);
        if (system_ps()) {                                              /* PS: back to the very beginning */
            panel_open = cur = 0;
            if (nshelves) shelf[0]->sel = 0;
        }
        int gone;
        const char *deleted = system_deleted(&gone);
        if (deleted) {
            say(gone < 0 ? "Не удалось удалить" : "Удалено");
            if (gone >= 0) { panel_open = 0; library_forget(deleted); tidy_folders(); settings_save(); build_rows(); }
        }
        const char *news = update_said();
        if (news) say(news);
        update_leave();
        int draw = redraw;
        redraw = 0;

        if (art_dirty) { art_dirty = 0; draw = 1; }
        if (!adopted && !panel_open && library_scanned()) { adopted = draw = 1; build_rows(); }

        /* what moves: the shelves, the row in focus, the panel */
        float ease = 1 - expf(-dt * 14);
        float *moving[ROWS + 2] = {&shelf_pos, &panel_shown}, goal[ROWS + 2] = {cur, panel_open};
        int n = 2;
        for (int s = 0; s < nshelves; ++s) { moving[n] = &shelf[s]->pos; goal[n++] = shelf[s]->sel; }
        for (int i = 0; i < n; ++i) {
            float d = goal[i] - *moving[i];
            if (d == 0) continue;
            *moving[i] = fabsf(d) < 0.002f ? goal[i] : *moving[i] + d * ease;
            draw = 1;
        }

        /* the backdrop follows once the focus rests */
        const App *f = focused();
        const char *tid = f ? f->tid : "";
        if (strcmp(tid, was)) { strcpy(was, tid); rested = now; draw = 1; }
        if (fading) {
            fade += dt / FADE;
            draw = 1;
            if (fade >= 1) { fade = 1; fading = 0; front ^= 1; have = 1; vita2d_wait_rendering_done(); }
        } else if (art_hero_ready()) {
            memcpy(shown, asked, sizeof(shown));
            fading = draw = 1;
            fade = 0;
        } else if (f && now - rested > SETTLE && memcmp(tid, shown, 9) && art_hero_request(tid, front ^ 1))
            memcpy(asked, tid, 10);

        if (notice && now > notice_until) { notice = NULL; draw = 1; }
        if (!draw && now - drawn < 1000000) {                           /* nothing new (the clock gets its second) */
            sceDisplayWaitVblankStart();
            continue;
        }
        drawn = now;
        draw_frame(0);
    }
}
