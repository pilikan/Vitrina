/* Updates, from the releases of our GitHub repository.
 *
 * Once a day, when there is a network anyway, the latest release is compared
 * with this version. The user starts the update: the package is downloaded
 * into memory, checked against the SHA-256 that GitHub gives for it, and
 * unpacked. An app cannot replace itself while it runs, so a small second one
 * (updater/) installs the folder and opens Vitrina again. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>
#include <openssl/sha.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/rtc.h>
#include <psp2/sysmodule.h>
#include <zlib.h>
#include "home.h"

#ifndef UPDATE_API                      /* a test build asks another server */
#define UPDATE_API "https://api.github.com/repos/" REPO "/releases/latest"
#define UPDATE_FILES "https://github.com/" REPO "/releases/download/"
#define PACKAGE "Vitrina.vpk"
#endif
#define SEEN DATA "/update.txt"         /* when we last asked, and the answer */
#define DIR DATA "/update"
#define DAY (24 * 3600)
#define NET_MEMORY (512 * 1024)
#define MAX_PACKAGE (8 * 1024 * 1024)

typedef struct { int version; char sha[65]; unsigned int size; } Release;       /* 1.2 is 102 */

static Release latest;
static volatile int offered;            /* latest.version, once the rest of `latest` is in place */
static volatile int wanted, unpacking, ready;
static SceUID wake;

/* ---------- what the main thread shows ---------- */

static char said[4][128];
static volatile int nsaid;
static int nheard;

static void tell(const char *f, ...) {
    va_list a;
    va_start(a, f);
    vsnprintf(said[(nsaid + 1) & 3], sizeof(said[0]), f, a);
    va_end(a);
    __sync_synchronize();
    ++nsaid;
}

const char *update_said(void) {
    int n = nsaid;
    if (n == nheard) return NULL;
    nheard = n;
    return said[n & 3];
}

const char *update_offer(void) {
    static char s[16];
    if (!offered) return NULL;
    snprintf(s, sizeof(s), "%d.%d", offered / 100, offered % 100);
    return s;
}

/* ---------- the network ---------- */

static int online(void) {
    static int up;
    if (!up) {
        void *memory = malloc(NET_MEMORY);
        SceNetInitParam p = {memory, NET_MEMORY, 0};
        if (!memory || sceSysmoduleLoadModule(SCE_SYSMODULE_NET) < 0 || sceNetInit(&p) < 0) { free(memory); up = -1; }
        else up = sceNetCtlInit() < 0 || curl_global_init(CURL_GLOBAL_ALL) ? -1 : 1;
    }
    int state = 0;
    return up > 0 && sceNetCtlInetGetState(&state) >= 0 && state == SCE_NETCTL_STATE_CONNECTED;
}

/* curl asks this whether a host is an address or a name. The SDK's own answers
 * with an error code for a name, which curl takes for "an address": it would
 * then look for that address in the server's certificate and refuse it. This
 * one takes the place of the SDK's. */
int inet_pton(int family, const char *s, void *out) {
    unsigned char a[4];
    if (family != AF_INET) return 0;
    for (int i = 0; i < 4; ++i) {
        int v = 0, n = 0;
        for (; *s >= '0' && *s <= '9' && n < 3; ++s, ++n) v = v * 10 + *s - '0';
        if (!n || v > 255 || *s++ != (i < 3 ? '.' : 0)) return 0;
        a[i] = v;
    }
    memcpy(out, a, 4);
    return 1;
}

typedef struct { unsigned char *data; size_t n, max; int percent; } Buffer;    /* percent: -1 if nobody is to know */

static size_t on_data(char *p, size_t size, size_t n, void *arg) {
    Buffer *b = arg;
    n *= size;
    if (n > b->max - b->n) return 0;
    memcpy(b->data + b->n, p, n);
    b->n += n;
    int percent = b->n * 100 / b->max;
    if (b->percent >= 0 && percent != b->percent) { b->percent = percent; tell("Скачиваю обновление: %d%%", percent); }
    sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
    return n;
}

static int fetch(const char *url, Buffer *b) {
    CURL *c = curl_easy_init();
    if (!c) return -1;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_CAINFO, "app0:assets/cacert.pem");
    curl_easy_setopt(c, CURLOPT_USERAGENT, "Vitrina");
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, b);
    CURLcode r = curl_easy_perform(c);
    curl_easy_cleanup(c);
    return r;
}

/* ---------- is there a newer one ---------- */

static unsigned long long now(void) { SceRtcTick t; sceRtcGetCurrentTickUtc(&t); return t.tick / 1000000; }

static int is_sha(const char *s) { return strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64; }

/* The value after "key": in the text, from `from` on. */
static const char *value(const char *from, const char *key) {
    char k[32];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char *p = from ? strstr(from, k) : NULL;
    return p ? p + strlen(k) + strspn(p + strlen(k), " :\"") : NULL;
}

static int parse(const char *json, Release *r) {
    int major, minor;
    const char *tag = value(json, "tag_name"), *file = value(json, "assets");
    while (file && (file = value(file, "name")) && strncmp(file, PACKAGE "\"", sizeof(PACKAGE))) {}
    const char *size = value(file, "size"), *sha = value(file, "digest");
    memset(r, 0, sizeof(*r));
    if (!tag || !size || !sha || sscanf(tag, "v%d.%d\"", &major, &minor) != 2 || minor > 99) return -1;
    if (strncmp(sha, "sha256:", 7)) return -1;
    memcpy(r->sha, sha + 7, 64);
    r->size = strtoul(size, NULL, 10);
    r->version = major * 100 + minor;
    return is_sha(r->sha) && r->size && r->size <= MAX_PACKAGE ? 0 : -1;
}

static void offer(const Release *r) {
    offered = 0;
    __sync_synchronize();
    latest = *r;
    __sync_synchronize();
    if (r->version > VERSION_NUMBER) offered = r->version;
}

static int check(void) {
    enum { MAX_JSON = 128 * 1024 };
    Buffer b = {malloc(MAX_JSON + 1), 0, MAX_JSON, -1};
    Release r;
    int e = b.data ? fetch(UPDATE_API, &b) : -1;
    if (!e) {
        b.data[b.n] = 0;
        e = parse((char *)b.data, &r);
    }
    free(b.data);
    if (e) return e;
    offer(&r);
    char line[128];
    write_file(SEEN, line, snprintf(line, sizeof(line), "%llu %d %u %s\n", now(), r.version, r.size, r.sha));
    return 0;
}

static unsigned long long last_check(void) {
    unsigned long long when = 0;
    Release r = {0};
    int n;
    recover_file(SEEN);
    char *s = read_file(SEEN, 256, &n), line[257] = "";
    if (s) memcpy(line, s, n);
    free(s);
    if (sscanf(line, "%llu %d %u %64s", &when, &r.version, &r.size, r.sha) != 4 || !is_sha(r.sha)) return 0;
    offer(&r);
    return when;
}

/* ---------- unpacking ---------- */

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

static int save(const char *dir, const char *name, const void *data, int n) {
    char p[256];
    if (snprintf(p, sizeof(p), "%s/%s", dir, name) >= (int)sizeof(p)) return -1;
    for (char *q = strchr(p + 5, '/'); q; q = strchr(q + 1, '/')) { *q = 0; sceIoMkdir(p, 0777); *q = '/'; }
    SceUID fd = sceIoOpen(p, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return fd;
    int ok = sceIoWrite(fd, data, n) == n;
    return sceIoClose(fd) >= 0 && ok ? 0 : -1;
}

static unsigned int le(const unsigned char *p, int n) { unsigned int v = 0; while (n--) v = v << 8 | p[n]; return v; }

static int unzip(const unsigned char *zip, unsigned int size, const char *dir) {
    if (size < 22) return -1;
    unsigned int end = size - 22;
    while (end && le(zip + end, 4) != 0x06054b50) --end;
    unsigned int count = le(zip + end + 10, 2), at = le(zip + end + 16, 4);
    if (!end || !count) return -1;
    for (; count--;) {
        if (at > size - 46 || le(zip + at, 4) != 0x02014b50) return -1;
        const unsigned char *h = zip + at;
        unsigned int method = le(h + 10, 2), packed = le(h + 20, 4), full = le(h + 24, 4), len = le(h + 28, 2), local = le(h + 42, 4);
        char name[128];
        if (len >= sizeof(name) || len > size - at - 46 || local > size - 30) return -1;
        memcpy(name, h + 46, len);
        name[len] = 0;
        at += 46 + len + le(h + 30, 2) + le(h + 32, 2);
        if (len && name[len - 1] == '/') continue;
        unsigned int from = local + 30 + le(zip + local + 26, 2) + le(zip + local + 28, 2);
        if (strstr(name, "..") || strchr(name, ':') || from > size || packed > size - from || full > MAX_PACKAGE) return -1;
        if (method == 0) {
            if (save(dir, name, zip + from, packed) < 0) return -1;
            continue;
        }
        unsigned char *out = malloc(full + 1);
        z_stream z = {.next_in = (unsigned char *)zip + from, .avail_in = packed, .next_out = out, .avail_out = full + 1};
        int ok = out && method == 8 && inflateInit2(&z, -MAX_WBITS) == Z_OK;
        if (ok) { ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == full; inflateEnd(&z); }
        ok = ok && save(dir, name, out, full) >= 0;
        free(out);
        if (!ok) return -1;
    }
    return 0;
}

/* Unpacked and with the header the system's installer wants. */
static int unpack(const unsigned char *zip, unsigned int size, const char *dir, const char *head) {
    int n;
    void *h = read_file(head, 4096, &n);
    remove_tree(dir);
    int r = h && unzip(zip, size, dir) == 0 ? save(dir, "sce_sys/package/head.bin", h, n) : -1;
    free(h);
    return r;
}

/* ---------- the update itself ---------- */

static void get(void) {
    char url[128];
    unsigned char sum[32];
    char hex[65];
    Buffer b = {malloc(latest.size), 0, latest.size, 0};
    snprintf(url, sizeof(url), UPDATE_FILES "v%d.%d/" PACKAGE, latest.version / 100, latest.version % 100);
    tell("Скачиваю обновление…");
    if (!b.data || fetch(url, &b) || b.n != b.max) { tell("Не удалось скачать обновление: проверьте Wi-Fi"); free(b.data); return; }
    SHA256(b.data, b.n, sum);
    for (int i = 0; i < 32; ++i) sprintf(hex + i * 2, "%02x", sum[i]);
    if (strcmp(hex, latest.sha)) { tell("Обновление скачалось с ошибкой, попробуйте ещё раз"); free(b.data); return; }

    while (system_deleting()) sceKernelDelayThread(200000);
    unpacking = 1;
    tell("Готовлю обновление…");
    int r = unpack(b.data, b.n, DIR "/new", "app0:assets/head.bin"), n = 0;
    free(b.data);
    void *helper = r < 0 ? NULL : read_file("app0:assets/updater.vpk", MAX_PACKAGE, &n);
    r = helper ? unpack(helper, n, DIR "/helper", "app0:assets/updater-head.bin") : -1;
    free(helper);
    if (r < 0) tell("Не удалось распаковать обновление: проверьте место на карте");
    else if ((r = system_install(DIR "/helper")) < 0) tell("Не удалось подготовить установку (%08X)", r);
    else if ((r = save(DIR, "go", "", 0)) < 0) tell("Не удалось сохранить: проверьте место на карте");
    if (r < 0) { remove_tree(DIR); unpacking = 0; }
    else ready = 1;
}

static int updates(SceSize n, void *arg) {
    (void)n; (void)arg;
    unsigned long long next = last_check();
    if (next) next += DAY;
    if (next > now() + DAY) next = 0;                                   /* the clock was wrong then */
    remove_tree(DIR);                                                   /* what an interrupted update left */
    for (;;) {
        SceUInt timeout = 60 * 1000000;
        sceKernelWaitSema(wake, 1, &timeout);
        int by_user = wanted, had = offered;
        if (!by_user && now() < next) continue;
        if (!online()) { if (by_user) tell("Нет сети: включите Wi-Fi"); wanted = 0; continue; }
        if (by_user && !had) tell("Проверяю обновления…");
        int e = check();
        next = now() + (e ? 3600 : DAY);
        if (e) { if (by_user) tell(e == CURLE_PEER_FAILED_VERIFICATION ? "Не удалось проверить: верны ли дата и время на Vita?" : "Не удалось проверить обновления (%d)", e); }
        else if (!offered) { if (by_user) tell("У вас последняя версия"); }
        else if (by_user && had) get();
        else tell("Вышла Vitrina %s. Обновить: START", update_offer());
        wanted = 0;
    }
    return 0;
}

void update_init(void) {
    wake = sceKernelCreateSema("vitrina_update", 0, 0, 1, NULL);
    SceUID t = sceKernelCreateThread("vitrina_update", updates, 0x10000110, 0x20000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

void update_press(void) {
    if (wanted) return;
    wanted = 1;
    sceKernelSignalSema(wake, 1);
}

int update_unpacking(void) { return unpacking; }

/* Main thread: hands over to the second app. Returns only if it cannot. */
void update_leave(void) {
    if (!ready) return;
    ready = 0;
    if (sceAppMgrLaunchAppByUri(0xFFFFF, "psgm:play?titleid=" UPDATER_ID) >= 0) {
        sceKernelDelayThread(1000);
        sceKernelExitProcess(0);
    }
    unpacking = 0;
    tell("Не удалось запустить установку");
}
