/* The list over the screen (settings, an app's menu): a dark rounded panel
 * with a white pill on the row in focus. And the system keyboard. */
#include <string.h>
#include <psp2/ime_dialog.h>
#include <psp2/sysmodule.h>
#include "home.h"

#define PW 460
#define ROW 38
#define HEAD 54
#define TEXT 0xFFF7F5F5
#define DIM RGBA8(235, 235, 245, 173)

typedef struct { int id; const char *label, *value; } Item;
static Item item[16];
static int n, sel, top, height, note_lines;
static char note[3][96];
static const char *heading;
int panel_open;

void panel_begin(const char *title, const char *about) {
    heading = title;
    n = sel = note_lines = 0;
    panel_open = 1;
    while (about && *about && note_lines < 3) {                         /* wrapped at spaces */
        char *line = note[note_lines];
        int fits = 0;
        for (int i = 0; i < (int)sizeof(note[0]) - 1; ++i) {
            if (!about[i] || about[i] == ' ') {
                memcpy(line, about, i);
                line[i] = 0;
                if (fits && text_width(REGULAR, 13, line) > PW - 48) break;
                fits = i;
                if (!about[i]) break;
            }
        }
        if (!fits) break;
        line[fits] = 0;
        ++note_lines;
        about += fits;
        while (*about == ' ') ++about;
    }
}

void panel_add(int id, const char *label, const char *value) {
    if (n == 16) return;
    item[n++] = (Item){id, label, value};
    height = HEAD + n * ROW + 14 + (note_lines ? note_lines * 18 + 10 : 0);
    top = (H - height) / 2;
}

void panel_select(int id) { for (int i = 0; i < n; ++i) if (item[i].id == id) sel = i; }
void panel_move(int d) { sel = (sel + d + n) % n; }
int  panel_chosen(void) { return item[sel].id; }

int panel_touch(int x, int y) {
    if (x < (W - PW) / 2 || x > (W + PW) / 2 || y < top || y > top + height) return -1;
    int i = (y - top - HEAD) / ROW;
    if (y < top + HEAD || i >= n) return 0;
    sel = i;
    return 1;
}

/* Nine pieces of the circle. */
static void box(float x, float y, float w, float h, float r, unsigned int color) {
    float xs[4] = {x, x + r, x + w - r, x + w}, ys[4] = {y, y + r, y + h - r, y + h}, t[4] = {0, .5f, .5f, 1};
    vita2d_texture_vertex *first = vita2d_pool_memalign(54 * sizeof(*first), 4), *v = first;
    if (!first) return;
    for (int j = 0; j < 3; ++j) for (int i = 0; i < 3; ++i, v += 6) {
        v[0] = (vita2d_texture_vertex){xs[i], ys[j], .5f, t[i], t[j]};
        v[1] = v[3] = (vita2d_texture_vertex){xs[i + 1], ys[j], .5f, t[i + 1], t[j]};
        v[2] = v[4] = (vita2d_texture_vertex){xs[i], ys[j + 1], .5f, t[i], t[j + 1]};
        v[5] = (vita2d_texture_vertex){xs[i + 1], ys[j + 1], .5f, t[i + 1], t[j + 1]};
    }
    vita2d_draw_array_textured(disc, SCE_GXM_PRIMITIVE_TRIANGLES, first, 54, color);
}

static unsigned int faded(unsigned int c, float a) { return (c & 0xFFFFFF) | (unsigned int)((c >> 24) * a) << 24; }

void panel_draw(float a) {
    float x = (W - PW) / 2, y = top + (1 - a) * 16;
    vita2d_draw_rectangle(0, 0, W, H, faded(0xA0000000, a));
    box(x, y, PW, height, 16, faded(0xF52C2828, a));
    text_draw(BOLD, 19, x + 24, y + 35, PW - 48, faded(TEXT, a), heading);
    for (int i = 0; i < n; ++i) {
        float ry = y + HEAD + i * ROW;
        unsigned int c = i == sel ? 0xFF000000 : TEXT;
        float vw = text_width(REGULAR, 16, item[i].value);
        if (i == sel) box(x + 10, ry, PW - 20, ROW, 12, faded(TEXT, a));
        text_draw(REGULAR, 16, x + 24, ry + 25, PW - 64 - vw, faded(c, a), item[i].label);
        text_draw(REGULAR, 16, x + PW - 24 - vw, ry + 25, 200, faded(i == sel ? c : DIM, a), item[i].value);
    }
    for (int i = 0; i < note_lines; ++i)
        text_draw(REGULAR, 13, x + 24, y + HEAD + n * ROW + 24 + i * 18, PW - 40, faded(DIM, a), note[i]);
}

/* ---------- typing ---------- */

static void widen(const char *s, SceWChar16 *out, int max) {            /* UTF-8 to UTF-16; names have no rarer letters */
    int k = 0;
    while (*s && k < max - 1) {
        unsigned char c = *s++;
        unsigned int u = c < 0x80 ? c : c < 0xE0 ? c & 31 : c & 15;
        for (int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : 2; more && *s; --more) u = u << 6 | (*s++ & 63);
        out[k++] = u;
    }
    out[k] = 0;
}

static void narrow(const SceWChar16 *s, char *out, int max) {
    int k = 0;
    for (; *s && k < max - 3; ++s) {
        if (*s < 0x80) out[k++] = *s;
        else if (*s < 0x800) { out[k++] = 0xC0 | *s >> 6; out[k++] = 0x80 | (*s & 63); }
        else if (*s < 0xD800 || *s > 0xDFFF) { out[k++] = 0xE0 | *s >> 12; out[k++] = 0x80 | (*s >> 6 & 63); out[k++] = 0x80 | (*s & 63); }
    }
    out[k] = 0;
}

int ask_text(const char *title, char *text, int max, void (*draw)(int dialog)) {
    enum { LENGTH = 24 };
    static SceWChar16 wtitle[64], first[LENGTH + 1], typed[LENGTH + 1];
    static int loaded;
    if (!loaded) { sceSysmoduleLoadModule(SCE_SYSMODULE_IME); loaded = 1; }
    widen(title, wtitle, 64);
    widen(text, first, LENGTH + 1);
    memset(typed, 0, sizeof(typed));
    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.supportedLanguages = 0x0001FFFF;
    p.languagesForced = SCE_TRUE;
    p.type = SCE_IME_TYPE_DEFAULT;
    p.dialogMode = SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL;
    p.textBoxMode = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    p.title = wtitle;
    p.maxTextLength = LENGTH;
    p.initialText = first;
    p.inputTextBuffer = typed;
    if (sceImeDialogInit(&p) < 0) return 0;
    while (sceImeDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) draw(1);
    SceImeDialogResult r;
    memset(&r, 0, sizeof(r));
    sceImeDialogGetResult(&r);
    sceImeDialogTerm();
    if (r.button != SCE_IME_DIALOG_BUTTON_ENTER || !typed[0]) return 0;
    narrow(typed, text, max);
    return 1;
}
