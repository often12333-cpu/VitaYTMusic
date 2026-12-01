/*
 * YT Music Vita - standalone client (no companion server)
 *   TLS:      libcurl + mbedTLS, CA bundle shipped as app0:cacert.pem
 *   Search:   YouTube Music InnerTube (WEB_REMIX)
 *   Playback: InnerTube player (configurable client) -> itag 251 Opus/WebM -> libopus -> sceAudioOut
 *   Sign-in:  Google OAuth 2.0 device flow (your own client id/secret in config.txt)
 *             -> YouTube Data API v3 (liked videos + your playlists)
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/audioout.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/ime_dialog.h>
#include <psp2/common_dialog.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vita2d.h>
#include <curl/curl.h>
#include <opus/opus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>

unsigned int _newlib_heap_size_user = 64u * 1024 * 1024;

#define SCR_W 960
#define SCR_H 544
#define ROW_H 40
#define LIST_Y 72
#define VISIBLE_ROWS 9
#define MAX_ITEMS 60
#define GRAIN 1024
#define CHUNK_BYTES (GRAIN * 4)
#define RING_SZ (1 << 21)
#define PREBUF (192 * 1024)
#define RANGE_CHUNK (512 * 1024)
#define MAX_RESP (3 * 1024 * 1024)

#define DATA_DIR  "ux0:data/YTMVita"
#define CFG_FILE  DATA_DIR "/config.txt"
#define TOK_FILE  DATA_DIR "/token.txt"
#define CA_FILE   "app0:cacert.pem"

#define C_BG    RGBA8(15, 15, 15, 255)
#define C_PANEL RGBA8(30, 30, 30, 255)
#define C_SEL   RGBA8(60, 20, 20, 255)
#define C_RED   RGBA8(255, 48, 48, 255)
#define C_WHITE RGBA8(240, 240, 240, 255)
#define C_GREY  RGBA8(160, 160, 160, 255)
#define C_AMBER RGBA8(255, 200, 80, 255)
#define C_GREEN RGBA8(80, 220, 120, 255)

static const char *WEB_UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:128.0) Gecko/20100101 Firefox/128.0";

/* ------------------------------------------------------------------ config */
static char cfg_client_id[256], cfg_client_secret[128];
static char cfg_web_version[32] = "1.20250101.01.00";
static char cfg_player_cname[8] = "28";
static char cfg_player_cver[32] = "1.60.19";
static char cfg_player_ua[256] =
    "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";
static char cfg_player_json[512] =
    "{\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.60.19\",\"deviceMake\":\"Oculus\","
    "\"deviceModel\":\"Quest 3\",\"osName\":\"Android\",\"osVersion\":\"12L\",\"androidSdkVersion\":32,"
    "\"hl\":\"en\",\"gl\":\"US\"}";

static void cfg_set(const char *k, const char *v) {
    if (!strcmp(k, "client_id")) snprintf(cfg_client_id, sizeof cfg_client_id, "%s", v);
    else if (!strcmp(k, "client_secret")) snprintf(cfg_client_secret, sizeof cfg_client_secret, "%s", v);
    else if (!strcmp(k, "web_client_version")) snprintf(cfg_web_version, sizeof cfg_web_version, "%s", v);
    else if (!strcmp(k, "player_client_id")) snprintf(cfg_player_cname, sizeof cfg_player_cname, "%s", v);
    else if (!strcmp(k, "player_client_version")) snprintf(cfg_player_cver, sizeof cfg_player_cver, "%s", v);
    else if (!strcmp(k, "player_user_agent")) snprintf(cfg_player_ua, sizeof cfg_player_ua, "%s", v);
    else if (!strcmp(k, "player_client_json")) snprintf(cfg_player_json, sizeof cfg_player_json, "%s", v);
}

static void load_config(void) {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    FILE *f = fopen(CFG_FILE, "r");
    if (!f) {
        f = fopen(CFG_FILE, "w");
        if (f) {
            fputs("# YT Music Vita config (edit on a PC, or over FTP)\n"
                  "# Optional - only needed for Google sign-in / your playlists:\n"
                  "client_id=\nclient_secret=\n"
                  "# Advanced - YouTube changes these now and then. Override here if playback breaks:\n"
                  "#web_client_version=1.20250101.01.00\n"
                  "#player_client_id=28\n#player_client_version=1.60.19\n"
                  "#player_user_agent=...\n#player_client_json={...}\n", f);
            fclose(f);
        }
        return;
    }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        if (eq[1]) cfg_set(line, eq + 1);
    }
    fclose(f);
}

/* ------------------------------------------------------------------- utils */
static void tr(const char *s, char *d, size_t max) {
    size_t n = strlen(s);
    if (n < max) { memcpy(d, s, n + 1); return; }
    size_t k = max - 4;
    while (k > 0 && ((uint8_t)s[k] & 0xC0) == 0x80) k--;
    memcpy(d, s, k);
    strcpy(d + k, "...");
}

static void urlenc(const char *s, char *d, size_t max) {
    static const char *hex = "0123456789ABCDEF";
    size_t i = 0;
    for (; *s && i + 4 < max; s++) {
        uint8_t c = (uint8_t)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') d[i++] = c;
        else { d[i++] = '%'; d[i++] = hex[c >> 4]; d[i++] = hex[c & 15]; }
    }
    d[i] = 0;
}

static void json_escape(const char *s, char *d, size_t max) {
    size_t i = 0;
    for (; *s && i + 3 < max; s++) {
        uint8_t c = (uint8_t)*s;
        if (c == '"' || c == '\\') { d[i++] = '\\'; d[i++] = c; }
        else if (c < 0x20) d[i++] = ' ';
        else d[i++] = c;
    }
    d[i] = 0;
}

static void utf8_to_utf16(const char *s, uint16_t *d, int max) {
    int i = 0;
    while (*s && i < max - 1) {
        uint8_t c = (uint8_t)*s;
        if (c < 0x80) { d[i++] = c; s++; }
        else if ((c & 0xE0) == 0xC0 && s[1]) { d[i++] = ((c & 0x1F) << 6) | (s[1] & 0x3F); s += 2; }
        else if ((c & 0xF0) == 0xE0 && s[1] && s[2]) { d[i++] = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); s += 3; }
        else s++;
    }
    d[i] = 0;
}

static void utf16_to_utf8(const uint16_t *s, char *d, int max) {
    int i = 0;
    while (*s && i < max - 4) {
        uint16_t c = *s++;
        if (c < 0x80) d[i++] = (char)c;
        else if (c < 0x800) { d[i++] = 0xC0 | (c >> 6); d[i++] = 0x80 | (c & 0x3F); }
        else { d[i++] = 0xE0 | (c >> 12); d[i++] = 0x80 | ((c >> 6) & 0x3F); d[i++] = 0x80 | (c & 0x3F); }
    }
    d[i] = 0;
}

/* ------------------------------------------------------- tiny JSON parser */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct JNode {
    uint8_t t;
    struct JNode *next, *child;
    char *key, *str;
    long num;
} JNode;
typedef struct Chunk { struct Chunk *prev; size_t used, cap; uint32_t pad; } Chunk;
typedef struct { Chunk *head; } Arena;
typedef struct { char *p; Arena *a; int bad; } JP;

static void *arena_alloc(Arena *a, size_t sz) {
    sz = (sz + 7) & ~(size_t)7;
    if (!a->head || a->head->used + sz > a->head->cap) {
        size_t cap = sz > 65536 ? sz : 65536;
        Chunk *c = malloc(sizeof(Chunk) + cap);
        if (!c) return NULL;
        c->prev = a->head; c->used = 0; c->cap = cap; a->head = c;
    }
    void *p = (char *)(a->head + 1) + a->head->used;
    a->head->used += sz;
    return p;
}
static void arena_free(Arena *a) {
    while (a->head) { Chunk *p = a->head->prev; free(a->head); a->head = p; }
}
static void jws(JP *j) { while (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t') j->p++; }
static int hex4(const char *s) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i]; v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}
static char *jstring(JP *j) {
    char *r = ++j->p, *w = r;
    while (*j->p && *j->p != '"') {
        if (*j->p == '\\') {
            j->p++;
            char c = *j->p;
            if (c == 'n') { *w++ = '\n'; j->p++; }
            else if (c == 't') { *w++ = '\t'; j->p++; }
            else if (c == 'r') { *w++ = '\r'; j->p++; }
            else if (c == 'b') { *w++ = '\b'; j->p++; }
            else if (c == 'f') { *w++ = '\f'; j->p++; }
            else if (c == 'u') {
                int u = hex4(j->p + 1);
                if (u < 0) { j->bad = 1; return NULL; }
                j->p += 5;
                if (u >= 0xD800 && u < 0xDC00 && j->p[0] == '\\' && j->p[1] == 'u') {
                    int lo = hex4(j->p + 2);
                    if (lo >= 0xDC00 && lo < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00); j->p += 6; }
                }
                if (u < 0x80) *w++ = (char)u;
                else if (u < 0x800) { *w++ = 0xC0 | (u >> 6); *w++ = 0x80 | (u & 63); }
                else if (u < 0x10000) { *w++ = 0xE0 | (u >> 12); *w++ = 0x80 | ((u >> 6) & 63); *w++ = 0x80 | (u & 63); }
                else { *w++ = 0xF0 | (u >> 18); *w++ = 0x80 | ((u >> 12) & 63); *w++ = 0x80 | ((u >> 6) & 63); *w++ = 0x80 | (u & 63); }
            } else if (c) { *w++ = c; j->p++; }
        } else *w++ = *j->p++;
    }
    if (*j->p != '"') { j->bad = 1; return NULL; }
    j->p++;
    *w = 0;
    return r;
}
static JNode *jnew(JP *j, int t) {
    JNode *n = arena_alloc(j->a, sizeof(JNode));
    if (!n) { j->bad = 1; return NULL; }
    memset(n, 0, sizeof *n);
    n->t = (uint8_t)t;
    return n;
}
static JNode *jvalue(JP *j, int depth) {
    jws(j);
    if (j->bad || depth > 64) { j->bad = 1; return NULL; }
    char c = *j->p;
    JNode *n;
    if (c == '{' || c == '[') {
        int obj = (c == '{');
        n = jnew(j, obj ? J_OBJ : J_ARR);
        if (!n) return NULL;
        j->p++; jws(j);
        JNode **tail = &n->child;
        char close = obj ? '}' : ']';
        if (*j->p == close) { j->p++; return n; }
        for (;;) {
            jws(j);
            char *k = NULL;
            if (obj) {
                if (*j->p != '"') { j->bad = 1; return NULL; }
                k = jstring(j);
                if (!k) return NULL;
                jws(j);
                if (*j->p != ':') { j->bad = 1; return NULL; }
                j->p++;
            }
            JNode *v = jvalue(j, depth + 1);
            if (!v) return NULL;
            v->key = k;
            *tail = v; tail = &v->next;
            jws(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == close) { j->p++; return n; }
            j->bad = 1; return NULL;
        }
    }
    if (c == '"') {
        n = jnew(j, J_STR);
        if (!n) return NULL;
        n->str = jstring(j);
        return n->str ? n : NULL;
    }
    if (!strncmp(j->p, "true", 4))  { n = jnew(j, J_BOOL); if (n) n->num = 1; j->p += 4; return n; }
    if (!strncmp(j->p, "false", 5)) { n = jnew(j, J_BOOL); j->p += 5; return n; }
    if (!strncmp(j->p, "null", 4))  { n = jnew(j, J_NULL); j->p += 4; return n; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        n = jnew(j, J_NUM);
        if (!n) return NULL;
        n->num = strtol(j->p, NULL, 10);
        while (*j->p && strchr("0123456789+-.eE", *j->p)) j->p++;
        return n;
    }
    j->bad = 1;
    return NULL;
}
/* Parses in place (buf is modified). Returns NULL on error. */
static JNode *json_parse(char *buf, Arena *a) {
    JP j = { buf, a, 0 };
    JNode *r = jvalue(&j, 0);
    return j.bad ? NULL : r;
}
static JNode *jget(JNode *o, const char *k) {
    if (!o || o->t != J_OBJ) return NULL;
    for (JNode *c = o->child; c; c = c->next) if (c->key && !strcmp(c->key, k)) return c;
    return NULL;
}
static JNode *jat(JNode *a, int i) {
    if (!a || a->t != J_ARR) return NULL;
    JNode *c = a->child;
    while (c && i-- > 0) c = c->next;
    return c;
}
static JNode *jpath(JNode *n, const char *path) {
    char tmp[200], *sv = NULL;
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *t = strtok_r(tmp, ".", &sv); t && n; t = strtok_r(NULL, ".", &sv))
        n = isdigit((unsigned char)t[0]) ? jat(n, atoi(t)) : jget(n, t);
    return n;
}
static const char *jstr(JNode *n) { return (n && n->t == J_STR) ? n->str : NULL; }
static JNode *jfind(JNode *n, const char *key) {
    if (!n) return NULL;
    for (JNode *c = n->child; c; c = c->next) {
        if (n->t == J_OBJ && c->key && !strcmp(c->key, key)) return c;
        JNode *r = jfind(c, key);
        if (r) return r;
    }
    return NULL;
}

/* -------------------------------------------------------------------- HTTP */
typedef struct { char *d; size_t n, cap; } Buf;

static size_t buf_cb(void *p, size_t s, size_t m, void *u) {
    Buf *b = u;
    size_t n = s * m;
    if (b->n + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 65536;
        while (nc < b->n + n + 1) nc *= 2;
        if (nc > MAX_RESP) return 0;
        char *t = realloc(b->d, nc);
        if (!t) return 0;
        b->d = t; b->cap = nc;
    }
    memcpy(b->d + b->n, p, n);
    b->n += n;
    b->d[b->n] = 0;
    return n;
}

static void curl_common(CURL *h, const char *url, const char *ua) {
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_CAINFO, CA_FILE);
    curl_easy_setopt(h, CURLOPT_USERAGENT, ua);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
}

/* Returns HTTP status, or -1 with err filled in. err must hold 160 bytes. */
static long http(CURL *h, const char *url, const char *post, struct curl_slist *hd,
                 const char *ua, Buf *b, char *err) {
    curl_easy_reset(h);
    curl_common(h, url, ua);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 40L);
    if (hd) curl_easy_setopt(h, CURLOPT_HTTPHEADER, hd);
    if (post) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, post);
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(post));
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, buf_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, b);
    CURLcode rc = curl_easy_perform(h);
    if (rc != CURLE_OK) {
        snprintf(err, 160, "Network: %s", curl_easy_strerror(rc));
        return -1;
    }
    long code = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    return code;
}

/* ------------------------------------------------------------------- state */
typedef struct { char id[40]; char title[96]; char artist[64]; int secs; int is_list; } Item;

static Item g_res[MAX_ITEMS];          /* written by API thread */
static int g_res_n;
static char g_res_title[96];
static Item g_items[MAX_ITEMS];        /* shown by UI */
static int g_n, g_sel, g_scroll;
static char g_title[96] = "Press Triangle to search";
static char g_status[160] = "";
static char g_err[160];
static char g_stream_msg[160];

static Item g_queue[MAX_ITEMS];
static int g_qn, g_qpos;
static Item g_now;
static int g_has_now;

static char g_refresh[256], g_access[2048];
static uint64_t g_access_t;
static volatile int g_signed_in;

/* API job system */
enum { JOB_NONE, JOB_SEARCH, JOB_LIBRARY, JOB_PLAYLIST, JOB_LOGIN };
static volatile int g_job, g_job_busy, g_job_done, g_job_ok, g_cancel;
static char g_job_arg[128];
static char g_job_title[96];
static volatile int g_login_active;
static char g_login_code[40], g_login_url[100];

/* player / audio shared state */
static volatile int g_quit, g_req_gen, g_cur_gen, g_paused;
static volatile int g_flush, g_buffering, g_net_done, g_track_ended, g_stream_error;
static volatile uint32_t g_rpos, g_wpos;
static volatile uint64_t g_played;
static char g_req_id[16];
static int g_vol = 80;
static uint8_t ring[RING_SZ];

/* ------------------------------------------------------------ token store */
static void load_token(void) {
    FILE *f = fopen(TOK_FILE, "r");
    if (!f) return;
    if (fgets(g_refresh, sizeof g_refresh, f)) {
        size_t n = strlen(g_refresh);
        while (n && (g_refresh[n - 1] == '\n' || g_refresh[n - 1] == '\r')) g_refresh[--n] = 0;
    }
    fclose(f);
    g_signed_in = g_refresh[0] != 0;
}
static void save_token(void) {
    FILE *f = fopen(TOK_FILE, "w");
    if (f) { fputs(g_refresh, f); fclose(f); }
}
static void sign_out(void) {
    sceIoRemove(TOK_FILE);
    g_refresh[0] = 0; g_access[0] = 0; g_signed_in = 0;
}

/* ------------------------------------------------------------------ OAuth */
static int token_post(CURL *h, const char *url, const char *form, Buf *b) {
    long code = http(h, url, form, NULL, WEB_UA, b, g_err);
    if (code < 0) return 0;
    return 1;
}

static int refresh_access(CURL *h) {
    if (!g_refresh[0]) { snprintf(g_err, sizeof g_err, "Not signed in"); return 0; }
    if (g_access[0] && (sceKernelGetProcessTimeWide() - g_access_t) < 3000ULL * 1000000ULL) return 1;
    char id[300], sec[200], rt[400], form[1100];
    urlenc(cfg_client_id, id, sizeof id);
    urlenc(cfg_client_secret, sec, sizeof sec);
    urlenc(g_refresh, rt, sizeof rt);
    snprintf(form, sizeof form, "client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token", id, sec, rt);
    Buf b = {0};
    if (!token_post(h, "https://oauth2.googleapis.com/token", form, &b)) { free(b.d); return 0; }
    Arena a = {0};
    JNode *root = b.d ? json_parse(b.d, &a) : NULL;
    int ok = 0;
    const char *at = jstr(jget(root, "access_token"));
    if (at) {
        snprintf(g_access, sizeof g_access, "%s", at);
        g_access_t = sceKernelGetProcessTimeWide();
        ok = 1;
    } else {
        const char *e = jstr(jget(root, "error"));
        snprintf(g_err, sizeof g_err, "Sign-in expired (%s). Press Start.", e ? e : "?");
        if (e && !strcmp(e, "invalid_grant")) sign_out();
    }
    arena_free(&a); free(b.d);
    return ok;
}

static int job_login(CURL *h) {
    if (!cfg_client_id[0] || !cfg_client_secret[0]) {
        snprintf(g_err, sizeof g_err, "Add client_id/client_secret to config.txt");
        return 0;
    }
    char id[300], sec[200], form[900];
    urlenc(cfg_client_id, id, sizeof id);
    urlenc(cfg_client_secret, sec, sizeof sec);
    snprintf(form, sizeof form, "client_id=%s&scope=https%%3A%%2F%%2Fwww.googleapis.com%%2Fauth%%2Fyoutube.readonly", id);
    Buf b = {0};
    if (!token_post(h, "https://oauth2.googleapis.com/device/code", form, &b)) { free(b.d); return 0; }
    Arena a = {0};
    JNode *root = b.d ? json_parse(b.d, &a) : NULL;
    const char *dc = jstr(jget(root, "device_code")), *uc = jstr(jget(root, "user_code"));
    const char *vu = jstr(jget(root, "verification_url"));
    if (!dc || !uc) {
        const char *e = jstr(jget(root, "error"));
        snprintf(g_err, sizeof g_err, "Device code failed: %s", e ? e : "bad response");
        arena_free(&a); free(b.d);
        return 0;
    }
    char device[256];
    snprintf(device, sizeof device, "%s", dc);
    snprintf(g_login_code, sizeof g_login_code, "%s", uc);
    snprintf(g_login_url, sizeof g_login_url, "%s", vu ? vu : "https://www.google.com/device");
    JNode *ex = jget(root, "expires_in"), *iv = jget(root, "interval");
    long expires = ex ? ex->num : 600, interval = iv ? iv->num : 5;
    arena_free(&a); free(b.d);

    g_cancel = 0;
    g_login_active = 1;
    char dev_enc[300];
    urlenc(device, dev_enc, sizeof dev_enc);
    uint64_t start = sceKernelGetProcessTimeWide();
    int ok = 0;
    while (!g_quit && !g_cancel && (long)((sceKernelGetProcessTimeWide() - start) / 1000000ULL) < expires) {
        for (long i = 0; i < interval * 10 && !g_cancel && !g_quit; i++) sceKernelDelayThread(100000);
        if (g_cancel || g_quit) break;
        snprintf(form, sizeof form,
                 "client_id=%s&client_secret=%s&device_code=%s&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code",
                 id, sec, dev_enc);
        Buf pb = {0};
        if (!token_post(h, "https://oauth2.googleapis.com/token", form, &pb)) { free(pb.d); break; }
        Arena pa = {0};
        JNode *pr = pb.d ? json_parse(pb.d, &pa) : NULL;
        const char *rt = jstr(jget(pr, "refresh_token")), *at = jstr(jget(pr, "access_token"));
        const char *er = jstr(jget(pr, "error"));
        if (rt && at) {
            snprintf(g_refresh, sizeof g_refresh, "%s", rt);
            snprintf(g_access, sizeof g_access, "%s", at);
            g_access_t = sceKernelGetProcessTimeWide();
            save_token();
            g_signed_in = 1;
            ok = 1;
        } else if (er && !strcmp(er, "slow_down")) interval += 5;
        else if (er && strcmp(er, "authorization_pending")) snprintf(g_err, sizeof g_err, "Sign-in failed: %s", er);
        arena_free(&pa); free(pb.d);
        if (ok || (er && strcmp(er, "authorization_pending") && strcmp(er, "slow_down"))) break;
    }
    g_login_active = 0;
    if (!ok && !g_err[0]) snprintf(g_err, sizeof g_err, g_cancel ? "Sign-in cancelled" : "Sign-in timed out");
    return ok;
}

/* ---------------------------------------------------- search / library API */
static int parse_duration(const char *s) {
    if (!*s) return -1;
    int total = 0, cur = 0, colons = 0;
    for (; *s; s++) {
        if (*s == ':') { total = total * 60 + cur; cur = 0; colons++; }
        else if (*s >= '0' && *s <= '9') cur = cur * 10 + (*s - '0');
        else return -1;
    }
    return colons ? total * 60 + cur : -1;
}

static void search_item(JNode *r) {
    if (g_res_n >= MAX_ITEMS) return;
    const char *vid = jstr(jpath(r, "playlistItemData.videoId"));
    if (!vid) vid = jstr(jfind(r, "videoId"));
    if (!vid || strlen(vid) != 11) return;
    const char *title = jstr(jpath(r, "flexColumns.0.musicResponsiveListItemFlexColumnRenderer.text.runs.0.text"));
    if (!title) return;
    const char *rt[16], *last = "";
    int n = 0;
    JNode *runs = jpath(r, "flexColumns.1.musicResponsiveListItemFlexColumnRenderer.text.runs");
    if (runs) for (JNode *c = runs->child; c; c = c->next) {
        const char *t = jstr(jget(c, "text"));
        if (!t) t = "";
        if (n < 16) rt[n++] = t;
        last = t;
    }
    const char *artist = "";
    int secs = 0;
    if (n > 0) {
        if (!strcmp(rt[0], "Song") || !strcmp(rt[0], "Video")) { if (n > 2) artist = rt[2]; }
        else if (!strcmp(rt[0], "Album") || !strcmp(rt[0], "Single") || !strcmp(rt[0], "EP") ||
                 !strcmp(rt[0], "Playlist") || !strcmp(rt[0], "Artist") || !strcmp(rt[0], "Profile") ||
                 !strcmp(rt[0], "Podcast") || !strcmp(rt[0], "Episode")) return;
        else artist = rt[0];
        int d = parse_duration(last);
        if (d > 0) secs = d;
    }
    Item *it = &g_res[g_res_n++];
    memset(it, 0, sizeof *it);
    snprintf(it->id, sizeof it->id, "%s", vid);
    snprintf(it->title, sizeof it->title, "%s", title);
    snprintf(it->artist, sizeof it->artist, "%s", artist);
    it->secs = secs;
}

static void collect_items(JNode *n, int depth) {
    if (!n || depth > 40) return;
    for (JNode *c = n->child; c; c = c->next) {
        if (n->t == J_OBJ && c->key && !strcmp(c->key, "musicResponsiveListItemRenderer")) search_item(c);
        else collect_items(c, depth + 1);
    }
}

static int job_search(CURL *h, const char *q) {
    char esc[200], body[640];
    json_escape(q, esc, sizeof esc);
    snprintf(body, sizeof body,
             "{\"context\":{\"client\":{\"clientName\":\"WEB_REMIX\",\"clientVersion\":\"%s\",\"hl\":\"en\",\"gl\":\"US\"}},\"query\":\"%s\"}",
             cfg_web_version, esc);
    struct curl_slist *hd = NULL;
    hd = curl_slist_append(hd, "Content-Type: application/json");
    hd = curl_slist_append(hd, "Origin: https://music.youtube.com");
    hd = curl_slist_append(hd, "Referer: https://music.youtube.com/");
    Buf b = {0};
    long code = http(h, "https://music.youtube.com/youtubei/v1/search?prettyPrint=false", body, hd, WEB_UA, &b, g_err);
    curl_slist_free_all(hd);
    if (code != 200) {
        if (code > 0) snprintf(g_err, sizeof g_err, "Search failed: HTTP %ld", code);
        free(b.d);
        return 0;
    }
    Arena a = {0};
    JNode *root = json_parse(b.d, &a);
    g_res_n = 0;
    if (root) collect_items(root, 0);
    arena_free(&a); free(b.d);
    if (!root) { snprintf(g_err, sizeof g_err, "Unreadable response"); return 0; }
    if (!g_res_n) { snprintf(g_err, sizeof g_err, "No playable results"); return 0; }
    snprintf(g_res_title, sizeof g_res_title, "Search: %s", q);
    return 1;
}

static long api_get(CURL *h, const char *url, Buf *b) {
    char auth[2100];
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", g_access);
    struct curl_slist *hd = curl_slist_append(NULL, auth);
    long code = http(h, url, NULL, hd, WEB_UA, b, g_err);
    curl_slist_free_all(hd);
    return code;
}

static int job_library(CURL *h) {
    if (!refresh_access(h)) return 0;
    Buf b = {0};
    long code = api_get(h, "https://www.googleapis.com/youtube/v3/playlists?part=snippet&mine=true&maxResults=50", &b);
    if (code != 200) {
        if (code > 0) snprintf(g_err, sizeof g_err, "Library failed: HTTP %ld", code);
        free(b.d);
        return 0;
    }
    g_res_n = 0;
    Item *it = &g_res[g_res_n++];
    memset(it, 0, sizeof *it);
    snprintf(it->id, sizeof it->id, "LL");
    snprintf(it->title, sizeof it->title, "Liked videos");
    it->is_list = 1;
    Arena a = {0};
    JNode *root = json_parse(b.d, &a);
    JNode *items = jget(root, "items");
    for (JNode *c = items ? items->child : NULL; c && g_res_n < MAX_ITEMS; c = c->next) {
        const char *id = jstr(jget(c, "id")), *t = jstr(jpath(c, "snippet.title"));
        if (!id || !t) continue;
        it = &g_res[g_res_n++];
        memset(it, 0, sizeof *it);
        snprintf(it->id, sizeof it->id, "%s", id);
        snprintf(it->title, sizeof it->title, "%s", t);
        it->is_list = 1;
    }
    arena_free(&a); free(b.d);
    snprintf(g_res_title, sizeof g_res_title, "Your library");
    return 1;
}

static int job_playlist(CURL *h, const char *pid, const char *title) {
    for (const char *p = pid; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') { snprintf(g_err, sizeof g_err, "Bad playlist id"); return 0; }
    if (!refresh_access(h)) return 0;
    char url[300];
    snprintf(url, sizeof url, "https://www.googleapis.com/youtube/v3/playlistItems?part=snippet&maxResults=50&playlistId=%s", pid);
    Buf b = {0};
    long code = api_get(h, url, &b);
    if (code != 200) {
        if (code > 0) snprintf(g_err, sizeof g_err, "Playlist failed: HTTP %ld", code);
        free(b.d);
        return 0;
    }
    g_res_n = 0;
    Arena a = {0};
    JNode *root = json_parse(b.d, &a);
    JNode *items = jget(root, "items");
    for (JNode *c = items ? items->child : NULL; c && g_res_n < MAX_ITEMS; c = c->next) {
        const char *vid = jstr(jpath(c, "snippet.resourceId.videoId"));
        const char *t = jstr(jpath(c, "snippet.title"));
        const char *ch = jstr(jpath(c, "snippet.videoOwnerChannelTitle"));
        if (!vid || !t || strlen(vid) != 11) continue;
        if (!strcmp(t, "Deleted video") || !strcmp(t, "Private video")) continue;
        Item *it = &g_res[g_res_n++];
        memset(it, 0, sizeof *it);
        snprintf(it->id, sizeof it->id, "%s", vid);
        snprintf(it->title, sizeof it->title, "%s", t);
        if (ch) {
            snprintf(it->artist, sizeof it->artist, "%s", ch);
            size_t n = strlen(it->artist);
            if (n > 8 && !strcmp(it->artist + n - 8, " - Topic")) it->artist[n - 8] = 0;
        }
    }
    arena_free(&a); free(b.d);
    if (!g_res_n) { snprintf(g_err, sizeof g_err, "Playlist is empty"); return 0; }
    snprintf(g_res_title, sizeof g_res_title, "%s", title);
    return 1;
}

static int api_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    CURL *h = curl_easy_init();
    while (!g_quit) {
        int j = g_job;
        if (j == JOB_NONE) { sceKernelDelayThread(30000); continue; }
        g_job_busy = 1; g_err[0] = 0;
        int ok = 0;
        if (j == JOB_SEARCH) ok = job_search(h, g_job_arg);
        else if (j == JOB_LIBRARY) ok = job_library(h);
        else if (j == JOB_PLAYLIST) ok = job_playlist(h, g_job_arg, g_job_title);
        else if (j == JOB_LOGIN) ok = job_login(h);
        g_job_ok = ok;
        g_job_done = j;
        g_job_busy = 0;
        g_job = JOB_NONE;
    }
    curl_easy_cleanup(h);
    return 0;
}

/* ---------------------------------------------- WebM demux + Opus decoder */
static OpusDecoder *g_dec;
static uint8_t wb[1 << 17];
static size_t wlen;
static uint64_t wskip;
static opus_int16 g_pcm[5760 * 2];

static int ring_push(const uint8_t *d, uint32_t n) {
    while (RING_SZ - (g_wpos - g_rpos) < n) {
        if (g_req_gen != g_cur_gen || g_quit) return -1;
        sceKernelDelayThread(10000);
    }
    uint32_t w = g_wpos;
    for (uint32_t i = 0; i < n; i++) ring[(w + i) & (RING_SZ - 1)] = d[i];
    __sync_synchronize();
    g_wpos = w + n;
    return 0;
}

static int vint_len(uint8_t b) {
    for (int i = 0; i < 8; i++) if (b & (0x80 >> i)) return i + 1;
    return 0;
}

static int webm_block(const uint8_t *b, size_t n) {
    int hl = vint_len(b[0]);
    if (!hl || n < (size_t)hl + 4) return 0;
    if (b[hl + 2] & 0x06) return 0;                 /* laced: not used for YouTube audio */
    const uint8_t *frame = b + hl + 3;
    int flen = (int)(n - hl - 3);
    int ns = opus_decode(g_dec, frame, flen, g_pcm, 5760, 0);
    if (ns > 0) return ring_push((const uint8_t *)g_pcm, (uint32_t)ns * 4);
    return 0;
}

static int webm_parse(void) {
    size_t p = 0;
    for (;;) {
        size_t avail = wlen - p;
        if (avail < 2) break;
        int il = vint_len(wb[p]);
        if (il == 0 || il > 4) { p++; continue; }
        if (avail < (size_t)il + 1) break;
        int sl = vint_len(wb[p + il]);
        if (sl == 0) { p++; continue; }
        if (avail < (size_t)(il + sl)) break;
        uint32_t id = 0;
        for (int i = 0; i < il; i++) id = (id << 8) | wb[p + i];
        uint64_t size = wb[p + il] & (0xFF >> sl);
        for (int i = 1; i < sl; i++) size = (size << 8) | wb[p + il + i];
        int unknown = (size == ((1ULL << (7 * sl)) - 1));
        size_t hl = (size_t)(il + sl);
        if (id == 0x18538067 || id == 0x1F43B675 || id == 0xA0 || unknown) { p += hl; continue; }
        if ((id == 0xA3 || id == 0xA1) && size <= sizeof wb - hl) {
            if (avail < hl + size) break;
            if (webm_block(wb + p + hl, (size_t)size) < 0) return -1;
            p += hl + (size_t)size;
            continue;
        }
        p += hl;                                    /* skip any other element */
        size_t have = wlen - p;
        if (size <= have) { p += (size_t)size; continue; }
        wskip = size - have;
        p = wlen;
        break;
    }
    if (p > 0) { memmove(wb, wb + p, wlen - p); wlen -= p; }
    return 0;
}

static int webm_feed(const uint8_t *d, size_t n) {
    while (n) {
        if (wskip) {
            size_t k = n < wskip ? n : (size_t)wskip;
            d += k; n -= k; wskip -= k;
            continue;
        }
        size_t sp = sizeof wb - wlen, k = n < sp ? n : sp;
        memcpy(wb + wlen, d, k);
        wlen += k; d += k; n -= k;
        if (webm_parse() < 0) return -1;
        if (k == 0) wlen = 0;                       /* safety: never spin */
    }
    return 0;
}

/* ----------------------------------------------------------- stream thread */
static volatile long long g_chunk_rx;

static size_t stream_cb(void *p, size_t s, size_t m, void *u) {
    (void)u;
    size_t n = s * m;
    g_chunk_rx += (long long)n;
    if (g_req_gen != g_cur_gen) return 0;
    if (webm_feed((const uint8_t *)p, n) < 0) return 0;
    return n;
}

static void stream_fail(const char *msg) {
    if (!g_stream_msg[0]) snprintf(g_stream_msg, sizeof g_stream_msg, "%s", msg);
    g_stream_error = 1;
    g_buffering = 0;
}

static int resolve_stream(CURL *h, const char *vid, char *url, size_t usz, long long *len) {
    char body[900], h1[64], h2[64];
    snprintf(body, sizeof body,
             "{\"context\":{\"client\":%s},\"videoId\":\"%s\",\"contentCheckOk\":true,\"racyCheckOk\":true}",
             cfg_player_json, vid);
    snprintf(h1, sizeof h1, "X-YouTube-Client-Name: %s", cfg_player_cname);
    snprintf(h2, sizeof h2, "X-YouTube-Client-Version: %s", cfg_player_cver);
    struct curl_slist *hd = NULL;
    hd = curl_slist_append(hd, "Content-Type: application/json");
    hd = curl_slist_append(hd, h1);
    hd = curl_slist_append(hd, h2);
    hd = curl_slist_append(hd, "Origin: https://www.youtube.com");
    Buf b = {0};
    long code = http(h, "https://www.youtube.com/youtubei/v1/player?prettyPrint=false", body, hd, cfg_player_ua, &b, g_stream_msg);
    curl_slist_free_all(hd);
    if (code != 200) {
        if (code > 0) snprintf(g_stream_msg, sizeof g_stream_msg, "Player API: HTTP %ld", code);
        free(b.d);
        return 0;
    }
    Arena a = {0};
    JNode *root = json_parse(b.d, &a);
    int ok = 0;
    if (root) {
        const char *st = jstr(jpath(root, "playabilityStatus.status"));
        if (st && strcmp(st, "OK")) {
            const char *rs = jstr(jpath(root, "playabilityStatus.reason"));
            snprintf(g_stream_msg, sizeof g_stream_msg, "Unplayable: %s", rs ? rs : st);
        } else {
            JNode *fm = jpath(root, "streamingData.adaptiveFormats");
            int best = 0;
            for (JNode *f = fm ? fm->child : NULL; f; f = f->next) {
                JNode *it = jget(f, "itag");
                long tag = it ? it->num : 0;
                int score = tag == 251 ? 3 : tag == 250 ? 2 : tag == 249 ? 1 : 0;
                if (score <= best) continue;
                const char *u = jstr(jget(f, "url")), *cl = jstr(jget(f, "contentLength"));
                if (!u || !cl) continue;
                best = score;
                snprintf(url, usz, "%s", u);
                *len = atoll(cl);
                ok = 1;
            }
            if (!ok) snprintf(g_stream_msg, sizeof g_stream_msg, "No direct audio URL (update player client in config)");
        }
    } else snprintf(g_stream_msg, sizeof g_stream_msg, "Unreadable player response");
    arena_free(&a); free(b.d);
    return ok && *len > 0;
}

static void stream_track(CURL *h, const char *id) {
    static char url[4096];
    long long len = 0;
    if (!resolve_stream(h, id, url, sizeof url, &len)) { stream_fail("Could not resolve stream"); return; }
    if (g_req_gen != g_cur_gen) return;
    int err = 0;
    g_dec = opus_decoder_create(48000, 2, &err);
    if (!g_dec || err != OPUS_OK) { stream_fail("Opus init failed"); return; }
    wlen = 0; wskip = 0;
    long long off = 0;
    int ok = 1;
    while (off < len && g_req_gen == g_cur_gen && !g_quit) {
        long long end = off + RANGE_CHUNK - 1;
        if (end >= len) end = len - 1;
        char range[48];
        snprintf(range, sizeof range, "%lld-%lld", off, end);
        curl_easy_reset(h);
        curl_common(h, url, cfg_player_ua);
        curl_easy_setopt(h, CURLOPT_RANGE, range);
        curl_easy_setopt(h, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 200L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, stream_cb);
        g_chunk_rx = 0;
        CURLcode rc = curl_easy_perform(h);
        if (g_req_gen != g_cur_gen) break;
        if (rc != CURLE_OK) {
            char m[160];
            snprintf(m, sizeof m, "Stream: %s", curl_easy_strerror(rc));
            stream_fail(m);
            ok = 0;
            break;
        }
        if (g_chunk_rx <= 0) { stream_fail("Empty stream response"); ok = 0; break; }
        off += g_chunk_rx;
    }
    if (ok && g_req_gen == g_cur_gen && off >= len) g_net_done = 1;
    opus_decoder_destroy(g_dec);
    g_dec = NULL;
}

static int stream_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    CURL *h = curl_easy_init();
    int my_gen = 0;
    while (!g_quit) {
        if (g_req_gen == my_gen) { sceKernelDelayThread(30000); continue; }
        my_gen = g_req_gen;
        g_cur_gen = my_gen;
        char id[16];
        snprintf(id, sizeof id, "%s", g_req_id);
        g_net_done = 0; g_stream_error = 0; g_stream_msg[0] = 0;
        g_flush = 1;
        while (g_flush && !g_quit) sceKernelDelayThread(1000);
        g_played = 0; g_track_ended = 0; g_buffering = 1;
        if (!id[0]) { g_buffering = 0; continue; }
        stream_track(h, id);
    }
    curl_easy_cleanup(h);
    return 0;
}

/* ------------------------------------------------------------ audio thread */
static int audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, GRAIN, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    static int16_t out[GRAIN * 2];
    while (!g_quit) {
        if (g_flush) { g_rpos = g_wpos; g_flush = 0; }
        uint32_t avail = g_wpos - g_rpos;
        int have = 0;
        if (g_buffering && (avail >= PREBUF || g_net_done)) g_buffering = 0;
        if (!g_buffering && !g_paused && avail >= CHUNK_BYTES) {
            uint32_t r = g_rpos;
            __sync_synchronize();
            uint8_t *o = (uint8_t *)out;
            for (int i = 0; i < CHUNK_BYTES; i++) o[i] = ring[(r + i) & (RING_SZ - 1)];
            g_rpos = r + CHUNK_BYTES;
            for (int i = 0; i < GRAIN * 2; i++) out[i] = (int16_t)((out[i] * g_vol) / 100);
            g_played += CHUNK_BYTES;
            have = 1;
        } else if (!g_buffering && !g_paused && g_net_done && avail < CHUNK_BYTES) {
            g_track_ended = 1;
            g_net_done = 0;
        }
        if (!have) memset(out, 0, sizeof out);
        sceAudioOutOutput(port, out);
    }
    sceAudioOutReleasePort(port);
    return 0;
}

/* ---------------------------------------------------------------------- UI */
static vita2d_pgf *pgf;

static void txt(int x, int y, unsigned c, float s, const char *t) { vita2d_pgf_draw_text(pgf, x, y, c, s, t); }
static void fmt_time(int s, char *o) { snprintf(o, 16, "%d:%02d", s / 60, s % 60); }

static int ime_prompt(const char *title, char *out, size_t outsz) {
    static uint16_t t16[64], init16[2], in16[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
    utf8_to_utf16(title, t16, 64);
    init16[0] = 0;
    memset(in16, 0, sizeof in16);
    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.supportedLanguages = 0x0001FFFF;
    p.languagesForced = 0;
    p.type = SCE_IME_TYPE_DEFAULT;
    p.option = 0;
    p.textBoxMode = SCE_IME_DIALOG_TEXTBOX_MODE_WITH_CLEAR;
    p.maxTextLength = 64;
    p.title = t16;
    p.initialText = init16;
    p.inputTextBuffer = in16;
    if (sceImeDialogInit(&p) < 0) return 0;
    while (sceImeDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        vita2d_start_drawing(); vita2d_clear_screen(); vita2d_end_drawing();
        vita2d_common_dialog_update();
        vita2d_swap_buffers();
    }
    SceImeDialogResult r;
    memset(&r, 0, sizeof r);
    sceImeDialogGetResult(&r);
    int ok = (r.button == SCE_IME_DIALOG_BUTTON_ENTER);
    if (ok) utf16_to_utf8(in16, out, (int)outsz);
    sceImeDialogTerm();
    return ok && out[0];
}

static void draw_ui(void) {
    char buf[160], tm[16], tm2[32];
    int loading = g_job != JOB_NONE || g_job_busy;
    vita2d_start_drawing();
    vita2d_clear_screen();
    vita2d_draw_rectangle(0, 0, SCR_W, SCR_H, C_BG);
    vita2d_draw_rectangle(0, 0, SCR_W, 60, C_PANEL);
    vita2d_draw_fill_circle(36, 30, 14, C_RED);
    txt(60, 40, C_WHITE, 1.3f, "YT Music");
    tr(g_title, buf, 36);
    txt(230, 38, C_GREY, 1.0f, buf);
    tr(loading ? "Loading..." : g_status, buf, 36);
    txt(590, 38, C_AMBER, 0.9f, buf);
    if (g_signed_in) vita2d_draw_fill_circle(936, 30, 7, C_GREEN);

    if (!g_n) txt(24, LIST_Y + 50, C_GREY, 1.0f, "Triangle: search   Square: library   Start: Google sign-in");
    for (int i = 0; i < VISIBLE_ROWS; i++) {
        int idx = g_scroll + i;
        if (idx >= g_n) break;
        int y = LIST_Y + i * ROW_H;
        Item *it = &g_items[idx];
        if (idx == g_sel) vita2d_draw_rectangle(0, y, SCR_W, ROW_H, C_SEL);
        int playing = g_has_now && !it->is_list && !strcmp(g_now.id, it->id);
        if (playing) vita2d_draw_rectangle(0, y, 5, ROW_H, C_RED);
        tr(it->title, buf, 52);
        txt(20, y + 27, playing ? C_RED : C_WHITE, 1.0f, buf);
        if (it->is_list) txt(600, y + 27, C_GREY, 0.9f, "Playlist");
        else { tr(it->artist, buf, 30); txt(600, y + 27, C_GREY, 0.9f, buf); }
        if (it->secs > 0) { fmt_time(it->secs, tm); txt(880, y + 27, C_GREY, 0.9f, tm); }
    }

    /* now playing panel */
    vita2d_draw_rectangle(0, 440, SCR_W, 104, C_PANEL);
    if (g_has_now) {
        tr(g_now.title, buf, 60);
        txt(24, 468, C_WHITE, 1.2f, buf);
        const char *st = g_stream_error ? g_stream_msg : g_buffering ? "Buffering..." : g_paused ? "Paused" : "";
        tr(g_now.artist, buf, 40);
        txt(24, 492, C_GREY, 0.9f, buf);
        if (*st) { tr(st, buf, 60); txt(400, 492, g_stream_error ? C_RED : C_AMBER, 0.9f, buf); }
        int pos = (int)(g_played / (48000ULL * 4));
        fmt_time(pos, tm);
        if (g_now.secs > 0) { fmt_time(g_now.secs, tm2); snprintf(buf, sizeof buf, "%s / %s", tm, tm2); }
        else snprintf(buf, sizeof buf, "%s", tm);
        txt(820, 492, C_GREY, 0.9f, buf);
        vita2d_draw_rectangle(24, 502, SCR_W - 48, 6, RGBA8(70, 70, 70, 255));
        if (g_now.secs > 0) {
            int w = (int)((SCR_W - 48) * (pos > g_now.secs ? g_now.secs : pos) / g_now.secs);
            vita2d_draw_rectangle(24, 502, w, 6, C_RED);
        }
    } else txt(24, 478, C_GREY, 1.0f, "Nothing playing");
    char hint[160];
    snprintf(hint, sizeof hint, "X play  O pause  Tri search  Sq library  L/R prev/next  </> vol %d%%  Start sign-%s  Sel stop",
             g_vol, g_signed_in ? "out" : "in");
    txt(24, 532, RGBA8(120, 120, 120, 255), 0.7f, hint);

    if (g_login_active) {
        vita2d_draw_rectangle(120, 130, 720, 280, RGBA8(25, 25, 25, 250));
        vita2d_draw_rectangle(120, 130, 720, 4, C_RED);
        txt(150, 180, C_WHITE, 1.2f, "Sign in with Google");
        txt(150, 230, C_GREY, 1.0f, "On your phone or PC, open:");
        txt(150, 262, C_AMBER, 1.2f, g_login_url);
        txt(150, 306, C_GREY, 1.0f, "and enter this code:");
        txt(150, 360, C_WHITE, 1.8f, g_login_code);
        txt(560, 392, C_GREY, 0.8f, "O: cancel");
    }
    vita2d_end_drawing();
    vita2d_swap_buffers();
}

static void start_job(int type, const char *arg, const char *title) {
    if (g_job != JOB_NONE || g_job_busy) return;
    snprintf(g_job_arg, sizeof g_job_arg, "%s", arg ? arg : "");
    snprintf(g_job_title, sizeof g_job_title, "%s", title ? title : "");
    g_status[0] = 0;
    g_job = type;
}

static void play_now(const Item *it) {
    g_now = *it;
    g_has_now = 1;
    g_paused = 0;
    snprintf(g_req_id, sizeof g_req_id, "%s", it->id);
    __sync_synchronize();
    g_req_gen++;
}
static void stop_play(void) {
    g_req_id[0] = 0;
    __sync_synchronize();
    g_req_gen++;
    g_has_now = 0;
    g_paused = 0;
}
static void play_index(int idx) {
    memcpy(g_queue, g_items, sizeof g_items);
    g_qn = g_n;
    g_qpos = idx;
    play_now(&g_queue[idx]);
}
static void step_queue(int dir) {
    for (int i = g_qpos + dir; i >= 0 && i < g_qn; i += dir)
        if (!g_queue[i].is_list) { g_qpos = i; play_now(&g_queue[i]); return; }
    if (dir > 0) stop_play();
}

static void spawn(const char *name, SceKernelThreadEntry fn, int prio, int stack) {
    SceUID t = sceKernelCreateThread(name, fn, prio, stack, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

int main(void) {
    vita2d_init();
    vita2d_set_clear_color(C_BG);
    pgf = vita2d_load_default_pgf();

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    static char netmem[1024 * 1024];
    SceNetInitParam np = { netmem, sizeof netmem, 0 };
    sceNetInit(&np);
    sceNetCtlInit();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    load_config();
    load_token();

    spawn("audio", audio_thread, 0x40, 0x10000);
    spawn("stream", stream_thread, 0x60, 0x80000);
    spawn("api", api_thread, 0x60, 0x80000);

    SceCtrlData pad, old;
    memset(&old, 0, sizeof old);
    int hold_u = 0, hold_d = 0;

    while (!g_quit) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        unsigned pressed = pad.buttons & ~old.buttons;
        old = pad;

        if (g_job_done) {
            int t = g_job_done;
            g_job_done = 0;
            if (g_job_ok && t != JOB_LOGIN) {
                memcpy(g_items, g_res, sizeof(Item) * (size_t)g_res_n);
                g_n = g_res_n; g_sel = 0; g_scroll = 0;
                snprintf(g_title, sizeof g_title, "%s", g_res_title);
            } else if (g_job_ok && t == JOB_LOGIN) snprintf(g_status, sizeof g_status, "Signed in");
            else snprintf(g_status, sizeof g_status, "%s", g_err);
        }
        if (g_track_ended) { g_track_ended = 0; step_queue(+1); }

        if (g_login_active) {
            if (pressed & SCE_CTRL_CIRCLE) g_cancel = 1;
        } else {
            int mv = 0;
            if (pad.buttons & SCE_CTRL_DOWN) { if (hold_d == 0 || (hold_d > 15 && hold_d % 4 == 0)) mv = 1; hold_d++; } else hold_d = 0;
            if (pad.buttons & SCE_CTRL_UP) { if (hold_u == 0 || (hold_u > 15 && hold_u % 4 == 0)) mv = -1; hold_u++; } else hold_u = 0;
            if (mv && g_n) {
                g_sel += mv;
                if (g_sel < 0) g_sel = 0;
                if (g_sel >= g_n) g_sel = g_n - 1;
                if (g_sel < g_scroll) g_scroll = g_sel;
                if (g_sel >= g_scroll + VISIBLE_ROWS) g_scroll = g_sel - VISIBLE_ROWS + 1;
            }
            if (pressed & SCE_CTRL_CROSS && g_n) {
                Item *it = &g_items[g_sel];
                if (it->is_list) start_job(JOB_PLAYLIST, it->id, it->title);
                else play_index(g_sel);
            }
            if ((pressed & SCE_CTRL_CIRCLE) && g_has_now) g_paused = !g_paused;
            if (pressed & SCE_CTRL_RTRIGGER) step_queue(+1);
            if (pressed & SCE_CTRL_LTRIGGER) step_queue(-1);
            if ((pressed & SCE_CTRL_LEFT) && g_vol > 0) g_vol -= 5;
            if ((pressed & SCE_CTRL_RIGHT) && g_vol < 100) g_vol += 5;
            if (pressed & SCE_CTRL_SELECT) stop_play();
            if (pressed & SCE_CTRL_TRIANGLE) {
                char q[200];
                if (ime_prompt("Search YouTube Music", q, sizeof q)) start_job(JOB_SEARCH, q, "");
            }
            if (pressed & SCE_CTRL_SQUARE) {
                if (!g_signed_in) snprintf(g_status, sizeof g_status, "Press Start to sign in first");
                else start_job(JOB_LIBRARY, "", "");
            }
            if (pressed & SCE_CTRL_START) {
                if (g_signed_in) { sign_out(); snprintf(g_status, sizeof g_status, "Signed out"); }
                else start_job(JOB_LOGIN, "", "");
            }
        }
        draw_ui();
    }
    sceKernelExitProcess(0);
    return 0;
}
