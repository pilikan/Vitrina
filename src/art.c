/* Every picture on the screen, in memory whose size never depends on how many
 * games there are: one texture with 40 finished cards, and two backdrops.
 *
 * One low-priority thread does all the slow work (reading, PNG, scaling,
 * rounding, shading), so what the GPU gets is ready: a card is one quad, the
 * backdrop with its shades is one quad. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <png.h>
#include <psp2/kernel/threadmgr.h>
#include "home.h"

#define COLS 5
#define CELLS 40                        /* cell 0 is the placeholder; about 21 are on screen at once */
#define CELL_W (CARD_W + 4)
#define CELL_H (CARD_H + 4)
#define ICON 76

enum { EMPTY, WANTED, BUSY, READY };
static struct { char tid[12]; volatile int state; unsigned int used; } cell[CELLS];

vita2d_texture *cards, *glow, *disc, *hero[2];
volatile int art_dirty;

static unsigned int frame = 8;
static SceUID wake;
static char hero_tid[12];
static int hero_into;
static volatile int hero_state;         /* EMPTY, WANTED or READY */

typedef uint32_t Px;
typedef struct { int w, h; Px *px; } Image;

/* ---------- pictures ---------- */

static Image png(const char *path) {
    Image im = {0, 0, NULL};
    int size;
    void *file = read_file(path, 4 * 1024 * 1024, &size);
    if (!file) return im;
    png_image p;
    memset(&p, 0, sizeof(p));
    p.version = PNG_IMAGE_VERSION;
    if (png_image_begin_read_from_memory(&p, file, size)) {
        p.format = PNG_FORMAT_RGBA;
        if (p.width <= 1024 && p.height <= 1024) im.px = malloc(p.width * p.height * 4);
        if (im.px && png_image_finish_read(&p, NULL, im.px, 0, NULL)) { im.w = p.width; im.h = p.height; }
        else { free(im.px); im.px = NULL; }
        png_image_free(&p);
    }
    free(file);
    return im;
}

/* The system keeps a readable copy of every bubble's pictures in ur0:appmeta
 * (those of bought games are encrypted in ux0:app). */
static Image app_png(const char *tid, const char *name) {
    char path[64];
    snprintf(path, sizeof(path), "ur0:appmeta/%s/%s", tid, name);
    Image im = png(path);
    if (im.px) return im;
    snprintf(path, sizeof(path), "%s:app/%s/sce_sys/%s", strncmp(tid, "NPXS", 4) ? "ux0" : "vs0", tid, name);
    return png(path);
}

static inline Px mix(Px a, Px b, int t) {                               /* t: 0..256, all four channels */
    Px rb = (((a & 0xFF00FF) * (256 - t) + (b & 0xFF00FF) * t) >> 8) & 0xFF00FF;
    Px ga = ((a >> 8 & 0xFF00FF) * (256 - t) + (b >> 8 & 0xFF00FF) * t) & 0xFF00FF00;
    return rb | ga;
}

static Px sample(const Image *im, int x, int y) {                       /* bilinear, 24.8 */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    int xi = x >> 8, yi = y >> 8;
    if (xi > im->w - 1) xi = im->w - 1;
    if (yi > im->h - 1) yi = im->h - 1;
    const Px *p = im->px + yi * im->w + xi;
    int dx = xi < im->w - 1, dy = yi < im->h - 1 ? im->w : 0;
    return mix(mix(p[0], p[dx], x & 255), mix(p[dy], p[dy + dx], x & 255), y & 255);
}

/* Four samples per pixel: smooth down to about a quarter of the size. */
static Px resized(const Image *im, int x, int y, int w, int h) {
    int sx = im->w * 256 / w, sy = im->h * 256 / h, x0 = x * sx + sx / 4 - 128, y0 = y * sy + sy / 4 - 128;
    return mix(mix(sample(im, x0, y0), sample(im, x0 + sx / 2, y0), 128),
               mix(sample(im, x0, y0 + sy / 2), sample(im, x0 + sx / 2, y0 + sy / 2), 128), 128);
}

/* The colours of a picture as a 4x3 image: stretched, it is a soft backdrop
 * that costs nothing to blur. */
#define SOFT_W 4
#define SOFT_H 3
static Image soften(const Image *im, Px *out) {
    for (int gy = 0; gy < SOFT_H; ++gy) for (int gx = 0; gx < SOFT_W; ++gx) {
        unsigned int r = 0, g = 0, b = 0, a = 1;
        for (int y = gy * im->h / SOFT_H; y < (gy + 1) * im->h / SOFT_H; y += 2)
            for (int x = gx * im->w / SOFT_W; x < (gx + 1) * im->w / SOFT_W; x += 2) {
                Px p = im->px[y * im->w + x];
                unsigned int pa = p >> 28;
                r += (p & 255) * pa; g += (p >> 8 & 255) * pa; b += (p >> 16 & 255) * pa; a += pa;
            }
        out[gy * SOFT_W + gx] = 0xFF000000 | b / a << 16 | g / a << 8 | r / a;
    }
    return (Image){SOFT_W, SOFT_H, out};
}

/* A pixel of it stretched to w x h, eased so that no creases show. */
static int eased(int t) { int f = t & 255; return (t & ~255) | (f * f * (768 - 2 * f) >> 16); }
static Px soft_at(const Image *im, int x, int y, int w, int h) {
    return sample(im, eased(x * (SOFT_W - 1) * 256 / w), eased(y * (SOFT_H - 1) * 256 / h));
}

/* How far outside a rounded rectangle a pixel is (negative: inside). */
static float outside(float x, float y, float w, float h, float r) {
    float dx = fabsf(x + 0.5f - w / 2) - w / 2 + r, dy = fabsf(y + 0.5f - h / 2) - h / 2 + r;
    if (dx <= 0 || dy <= 0) return (dx > dy ? dx : dy) - r;
    return sqrtf(dx * dx + dy * dy) - r;
}

static int cover(float d) { return d <= -0.5f ? 256 : d >= 0.5f ? 0 : (int)((0.5f - d) * 256); }

/* ---------- a card: the icon on its own colours ---------- */

void art_cell(int c, int *x, int *y) { *x = c % COLS * CELL_W + 2; *y = c / COLS * CELL_H + 2; }

static void bake_card(int c, const Image *icon) {
    int cx, cy;
    art_cell(c, &cx, &cy);
    int stride = vita2d_texture_get_stride(cards) / 4;
    Px *out = (Px *)vita2d_texture_get_datap(cards) + cy * stride + cx;
    Px small[SOFT_W * SOFT_H], row[CARD_W];
    Image soft = icon ? soften(icon, small) : (Image){0, 0, NULL};
    const int ix = (CARD_W - ICON) / 2, iy = (CARD_H - ICON) / 2;
    for (int y = 0; y < CARD_H; ++y) {
        for (int x = 0; x < CARD_W; ++x) {
            Px p = 0xFF1E1C1C;                                          /* the app's --card, #1c1c1e */
            if (icon) {
                p = mix(soft_at(&soft, x, y, CARD_W, CARD_H), 0xFF1E1C1C, 110);
                if (x >= ix && x < ix + ICON && y >= iy && y < iy + ICON) {
                    Px q = resized(icon, x - ix, y - iy, ICON, ICON);
                    int a = cover(outside(x - ix, y - iy, ICON, ICON, 16)) * ((q >> 24) + 1) >> 8;
                    p = mix(p, q, a);
                }
            }
            int a = cover(outside(x, y, CARD_W, CARD_H, CARD_R));
            row[x] = (p & 0xFFFFFF) | (Px)(a > 255 ? 255 : a) << 24;
        }
        memcpy(out + y * stride, row, sizeof(row));                     /* video memory is slow to touch pixel by pixel */
    }
}

/* ---------- the backdrop ---------- */

static float slope(float t, float to) {                                 /* 1 at 0, 0 from `to` on, no corners */
    t = t < to ? t / to : 1;
    return 1 - t * t * (3 - 2 * t);
}

static void bake_hero(vita2d_texture *t, const Image *im, int soft) {
    static unsigned short across[W];
    static Px row[W];
    Px *out = vita2d_texture_get_datap(t);
    int stride = vita2d_texture_get_stride(t) / 4;
    for (int x = 0; x < W; ++x) across[x] = 256 * (1 - .74f * slope(x / (float)W, .8f));
    for (int y = 0; y < H; ++y) {
        float up = 1 - y / (float)H, down = y / (float)H;
        int dark = 256 * (1 - .97f * slope(up, .9f)) * (1 - .5f * slope(down, .3f));
        for (int x = 0; x < W; ++x) {
            Px p = soft ? soft_at(im, x, y, W, H)
                 : im->w == W && im->h == H ? im->px[y * W + x]
                 : sample(im, x * im->w * 256 / W, y * im->h * 256 / H);
            row[x] = mix(0, p, dark * across[x] >> 8) | 0xFF000000;
        }
        memcpy(out + y * stride, row, sizeof(row));
    }
}

/* ---------- the loader thread ---------- */

static int load_card(void) {
    int best = -1;
    for (int i = 1; i < CELLS; ++i)                                     /* the one seen last: it is on screen now */
        if (cell[i].state == WANTED && (best < 0 || cell[i].used > cell[best].used)) best = i;
    if (best < 0) return 0;
    if (!__sync_bool_compare_and_swap(&cell[best].state, WANTED, BUSY)) return 1;
    Image icon = app_png(cell[best].tid, "icon0.png");
    bake_card(best, icon.px ? &icon : NULL);
    free(icon.px);
    __sync_synchronize();
    cell[best].state = READY;
    art_dirty = 1;
    return 1;
}

static int load_hero(void) {
    if (hero_state != WANTED) return 0;
    Px small[SOFT_W * SOFT_H];
    Image im = app_png(hero_tid, "pic0.png");
    int soft = !im.px;
    if (soft) im = app_png(hero_tid, "icon0.png");
    if (soft && im.px) {
        Image s = soften(&im, small);
        bake_hero(hero[hero_into], &s, 1);
    } else if (im.px) bake_hero(hero[hero_into], &im, 0);
    else {
        for (int i = 0; i < SOFT_W * SOFT_H; ++i) small[i] = 0xFF2E2C2C;
        bake_hero(hero[hero_into], &(Image){SOFT_W, SOFT_H, small}, 1);
    }
    free(im.px);
    __sync_synchronize();
    hero_state = READY;
    art_dirty = 1;
    return 1;
}

static int loader(SceSize n, void *arg) {
    (void)n; (void)arg;
    int scanned = 0;
    for (;;) {
        if (load_card() || load_hero()) continue;
        if (!scanned) { scanned = 1; library_scan(); art_dirty = 1; continue; }   /* once the first screen is in */
        sceKernelWaitSema(wake, 1, NULL);
    }
    return 0;
}

/* ---------- main thread ---------- */

static void bake_glow(void) {                                           /* the white ring and the light around it */
    const int gw = CARD_W + 2 * GLOW, gh = CARD_H + 2 * GLOW;
    unsigned char *px = vita2d_texture_get_datap(glow);
    int stride = vita2d_texture_get_stride(glow);
    for (int y = 0; y < gh; ++y) for (int x = 0; x < gw; ++x) {
        float d = outside(x - GLOW, y - GLOW, CARD_W, CARD_H, CARD_R);
        float light = d < 2 ? 1 : 1 - (d - 2) / (GLOW - 3);
        float a = light > 0 ? .30f * light * light : 0;
        float ring = cover(d - 3) / 256.0f;                             /* solid under the card, 3 pixels past its edge */
        px[y * stride + x] = 255 * (ring + (1 - ring) * a);
    }
    px = vita2d_texture_get_datap(disc);
    stride = vita2d_texture_get_stride(disc);
    for (int y = 0; y < DISC; ++y) for (int x = 0; x < DISC; ++x) {
        int a = cover(outside(x, y, DISC, DISC, DISC / 2));
        px[y * stride + x] = a > 255 ? 255 : a;
    }
}

int art_init(void) {
    cards = vita2d_create_empty_texture(COLS * CELL_W, CELLS / COLS * CELL_H);
    glow = vita2d_create_empty_texture_format(CARD_W + 2 * GLOW, CARD_H + 2 * GLOW, SCE_GXM_TEXTURE_FORMAT_U8_R111);
    disc = vita2d_create_empty_texture_format(DISC, DISC, SCE_GXM_TEXTURE_FORMAT_U8_R111);
    hero[0] = vita2d_create_empty_texture(W, H);
    hero[1] = vita2d_create_empty_texture(W, H);
    if (!cards || !glow || !disc || !hero[0] || !hero[1]) return -1;
    bake_card(0, NULL);
    bake_glow();
    wake = sceKernelCreateSema("vitrina_wake", 0, 0, 0x7FFFFFFF, NULL);
    /* below the main thread's priority: scrolling always comes first */
    SceUID t = sceKernelCreateThread("vitrina_loader", loader, 0x10000100 + 16, 64 * 1024, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
    return t < 0 ? t : sceKernelStartThread(t, 0, NULL);
}

void art_frame(void) { ++frame; }

int art_card(const char *tid) {
    int oldest = 0;
    for (int i = 1; i < CELLS; ++i) {
        if (cell[i].state != EMPTY && !memcmp(cell[i].tid, tid, 9)) {
            cell[i].used = frame;
            return cell[i].state == READY ? i : 0;
        }
        /* not one the GPU may still be drawing, nor the one being loaded */
        if (cell[i].state != BUSY && cell[i].used + 4 < frame && (!oldest || cell[i].used < cell[oldest].used)) oldest = i;
    }
    if (!oldest) return 0;
    int was = cell[oldest].state;
    if (was == BUSY || !__sync_bool_compare_and_swap(&cell[oldest].state, was, EMPTY)) return 0;
    memcpy(cell[oldest].tid, tid, 10);
    cell[oldest].used = frame;
    __sync_synchronize();
    cell[oldest].state = WANTED;
    sceKernelSignalSema(wake, 1);
    return 0;
}

int art_hero_request(const char *tid, int into) {
    if (hero_state != EMPTY) return 0;
    memcpy(hero_tid, tid, 10);
    hero_into = into;
    __sync_synchronize();
    hero_state = WANTED;
    sceKernelSignalSema(wake, 1);
    return 1;
}

int art_hero_ready(void) {
    if (hero_state != READY) return 0;
    __sync_synchronize();
    hero_state = EMPTY;
    return 1;
}
