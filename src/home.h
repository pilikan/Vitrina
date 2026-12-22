#pragma once
#include <stdint.h>
#include <vita2d.h>

#define W 960
#define H 544

/* ---- library.c: what is installed ---- */
#define MAX_APPS 800
#define DATA "ux0:data/vitrina"
enum { HIDDEN = 1, ABSENT = 2, BUBBLE = 4 };
/* ABSENT: gone for now (a game card), its folder is remembered. BUBBLE: starts a PSP or PS1 game. */
typedef struct {
    char tid[10];
    uint8_t folder;                     /* 0: none, else settings.folder[folder - 1] */
    uint8_t flags;
    char title[128];
    uint32_t last;                      /* launch counter: the highest is the most recent, 0 is never */
} App;

extern App apps[MAX_APPS];
extern int napps;
void library_load(void);                /* the list saved last time: instant */
void library_scan(void);                /* loader thread: looks at the card again */
int  library_adopt(void);               /* main thread: 1 if the scan found changes, now in apps[] */
int  library_scanned(void);
int  library_save(void);
int  library_is_system(const App *a);
char library_kind(const char *tid);     /* homebrew: 'g'ame, 'e'mulator, 'u'tility, 0 if not known */
void library_forget(const char *tid);   /* it was deleted */
int  library_launch(int app);           /* returns only for system apps, or on failure (< 0) */
void *read_file(const char *path, int max, int *size);

/* ---- settings.c ---- */
#define FOLDERS 6
typedef struct {                        /* the plugin reads the first 8 bytes */
    char magic[4];
    uint8_t at_boot, after_game, hide_system, ps_button;
    char folder[FOLDERS][64];           /* names; empty: free */
} Settings;
extern Settings settings;
int  settings_load(void);               /* 1 if it brought a new plugin: a restart will load it */
int  settings_save(void);
const char *settings_auto(int boot, int back, int ps);
int  write_file(const char *path, const void *data, int len);
void recover_file(const char *path);

/* ---- system.c ---- */
enum { POWER_SLEEP, POWER_RESTART, POWER_OFF };
void system_init(void);
int  system_ps(void);                   /* 1 once, when PS was pressed here */
int  system_plugin(void);               /* 1 if our plugin runs, in this version */
void system_away(int on);               /* a system app is about to cover us */
int  system_power(int what);
int  system_can_delete(const App *a);
int  system_delete(const App *a);       /* starts it */
int  system_deleting(void);
int  system_install(const char *dir);   /* an unpacked package; waits until it is done */
const char *system_deleted(int *result);    /* once, when finished: the title ID */

/* ---- update.c ---- */
void update_init(void);
void update_press(void);                /* looks for an update, or gets the one on offer */
const char *update_offer(void);         /* the newer version, or NULL */
const char *update_said(void);          /* news to show, once */
int  update_unpacking(void);            /* 1: do not leave now */
void update_leave(void);                /* exits to install, when it is time */

/* ---- art.c: every picture, in a fixed amount of memory ---- */
#define CARD_W 176                      /* baked at the focused size, so that the focused card is pixel for pixel */
#define CARD_H 99
#define CARD_R 11
#define GLOW 24                         /* how far the glow reaches out of the card */

extern vita2d_texture *cards, *glow, *disc, *hero[2];
extern volatile int art_dirty;          /* a picture arrived: draw a frame */
int  art_init(void);
#define DISC 32                         /* `disc` is a circle: the corners of every rounded box */
void art_frame(void);                   /* once per drawn frame */
int  art_card(const char *tid);         /* its cell in `cards`, asked for if missing (0: the placeholder) */
void art_cell(int cell, int *x, int *y);
int  art_hero_request(const char *tid, int into);   /* 1 if accepted */
int  art_hero_ready(void);              /* 1 once, when the requested one is in */

/* ---- text.c ---- */
enum { REGULAR, BOLD };
int   text_init(void);
void  text_frame(void);
float text_width(int font, int size, const char *s);
void  text_draw(int font, int size, float x, float y, float max_w, unsigned int color, const char *s);

/* ---- panel.c: the list that opens over the screen, and typing ---- */
extern int panel_open;
void panel_begin(const char *title, const char *note);
void panel_add(int id, const char *label, const char *value);
void panel_select(int id);
void panel_move(int d);
int  panel_chosen(void);                /* the id of the row in focus */
int  panel_touch(int x, int y);         /* 1: a row was tapped (now in focus), -1: outside */
void panel_draw(float shown);           /* 0..1 */
int  ask_text(const char *title, char *text, int max, void (*draw)(int dialog));   /* 1: text was typed */
