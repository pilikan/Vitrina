/* Text: every letter is rasterised once into one 512x512, 8-bit texture, and
 * a line of text is a single draw call. */
#include <math.h>
#include <string.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include "home.h"

#define ATLAS 512
#define SLOTS 1024                      /* a power of two */

typedef struct { uint32_t key; short x, y, w, h, left, top; float adv; } Glyph;

static FT_Library ft;
static FT_Face face[3];                 /* regular, bold, and Japanese, opened when first needed */
static int japanese_tried;
static vita2d_texture *atlas;
static Glyph table[SLOTS];
static int used, pen_x, pen_y, line_h, full;

int text_init(void) {
    if (FT_Init_FreeType(&ft)) return -1;
    if (FT_New_Face(ft, "app0:assets/Inter-Regular.ttf", 0, &face[REGULAR])) return -1;
    if (FT_New_Face(ft, "app0:assets/Inter-Bold.ttf", 0, &face[BOLD])) return -1;
    atlas = vita2d_create_empty_texture_format(ATLAS, ATLAS, SCE_GXM_TEXTURE_FORMAT_U8_R111);
    return atlas ? 0 : -1;
}

/* A full atlas starts again between two frames, never under the GPU's hands. */
void text_frame(void) {
    if (!full) return;
    vita2d_wait_rendering_done();
    memset(table, 0, sizeof(table));
    used = pen_x = pen_y = line_h = full = 0;
}

static const Glyph *glyph(int font, int size, uint32_t cp) {
    uint32_t key = cp | (uint32_t)size << 21 | (uint32_t)(font + 1) << 28;
    unsigned int i = (key * 2654435761u) >> 22;
    while (table[i].key && table[i].key != key) i = (i + 1) & (SLOTS - 1);
    if (table[i].key) return &table[i];
    if (full || used > SLOTS * 3 / 4) { full = 1; return NULL; }

    FT_Face f = face[font];
    unsigned int index = FT_Get_Char_Index(f, cp);
    if (!index) {
        if (!japanese_tried) {
            japanese_tried = 1;
            if (FT_New_Face(ft, "app0:assets/NotoSansJP-Subset.otf", 0, &face[2])) face[2] = NULL;
        }
        unsigned int j = face[2] ? FT_Get_Char_Index(face[2], cp) : 0;
        if (j) { f = face[2]; index = j; }
    }
    FT_Set_Pixel_Sizes(f, 0, size);
    if (FT_Load_Glyph(f, index, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) return NULL;
    FT_GlyphSlot s = f->glyph;
    int w = s->bitmap.width, h = s->bitmap.rows;
    if (pen_x + w + 1 > ATLAS) { pen_x = 0; pen_y += line_h; line_h = 0; }
    if (pen_y + h + 1 > ATLAS) { full = 1; return NULL; }
    unsigned char *px = vita2d_texture_get_datap(atlas);
    int stride = vita2d_texture_get_stride(atlas);
    /* with an empty column and row after it, so that neighbours never bleed in */
    for (int y = 0; y <= h; ++y) {
        unsigned char *d = px + (pen_y + y) * stride + pen_x;
        if (y < h) memcpy(d, s->bitmap.buffer + y * s->bitmap.pitch, w); else memset(d, 0, w);
        d[w] = 0;
    }
    table[i] = (Glyph){key, pen_x, pen_y, w, h, s->bitmap_left, s->bitmap_top, s->advance.x / 64.0f};
    pen_x += w + 1;
    if (h + 1 > line_h) line_h = h + 1;
    ++used;
    return &table[i];
}

static uint32_t next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (more) c &= 0x3F >> more;
    while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
    *s = (const char *)p;
    return c & 0x1FFFFF;
}

float text_width(int font, int size, const char *s) {
    float w = 0;
    while (*s) { const Glyph *g = glyph(font, size, next(&s)); if (g) w += g->adv; }
    return w;
}

static vita2d_texture_vertex *quad(vita2d_texture_vertex *v, const Glyph *g, float x, float y) {
    float x0 = floorf(x + 0.5f) + g->left, y0 = y - g->top, x1 = x0 + g->w, y1 = y0 + g->h;
    float u0 = g->x / (float)ATLAS, v0 = g->y / (float)ATLAS, u1 = (g->x + g->w) / (float)ATLAS, v1 = (g->y + g->h) / (float)ATLAS;
    v[0] = (vita2d_texture_vertex){x0, y0, 0.5f, u0, v0};
    v[1] = v[3] = (vita2d_texture_vertex){x1, y0, 0.5f, u1, v0};
    v[2] = v[4] = (vita2d_texture_vertex){x0, y1, 0.5f, u0, v1};
    v[5] = (vita2d_texture_vertex){x1, y1, 0.5f, u1, v1};
    return v + 6;
}

/* y is the baseline. Longer than max_w ends in an ellipsis. */
void text_draw(int font, int size, float x, float y, float max_w, unsigned int color, const char *s) {
    int len = strlen(s);
    if (!len || !(color >> 24)) return;
    const Glyph *dots = NULL;
    if (text_width(font, size, s) > max_w && (dots = glyph(font, size, 0x2026))) max_w -= dots->adv;
    vita2d_texture_vertex *first = vita2d_pool_memalign((len + 1) * 6 * sizeof(*first), 4), *v = first;
    if (!first) return;
    float at = x;
    y = floorf(y + 0.5f);
    while (*s) {
        const Glyph *g = glyph(font, size, next(&s));
        if (!g) continue;
        if (dots && at + g->adv > x + max_w) break;
        if (g->w) v = quad(v, g, at, y);
        at += g->adv;
    }
    if (dots) v = quad(v, dots, at, y);
    if (v > first) vita2d_draw_array_textured(atlas, SCE_GXM_PRIMITIVE_TRIANGLES, first, v - first, color);
}
