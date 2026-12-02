/* The PS5 launcher: the first screen (the "PS5 Edition" art with PLAY / MODS / EXIT), and a mod browser for
 * mods.sm64coopdx.com that downloads a mod and installs it the way the PC game's drag-and-drop does (mod_import_file:
 * Lua mods to user/mods, DynOS packs to user/dynos/packs, palettes to user/palettes).
 *
 * Everything on screen is DJUI, so the controller works as in the rest of the menus. The launcher is a full-screen
 * panel at the bottom of the panel stack: PLAY pushes the game's main menu on top of it (Back returns here), MODS
 * pushes the browser. The art is a separate full-screen image behind both, shown while either is up.
 *
 * Network work (the mod list, icons, downloads) runs on one worker thread (https_ps5.c); results come back to the
 * main thread through ps5_launcher_poll (every frame, from the window API's handle_events), which is the only place
 * that touches DJUI. Installed mods are remembered in user/ps5_mods_installed.txt (site id, version, name). */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <stb/stb_image.h>

#include "pc/configfile.h"
#include "pc/djui/djui.h"
#include "pc/djui/djui_panel.h"
#include "pc/djui/djui_cursor.h"
#include "pc/djui/djui_panel_main.h"
#include "pc/djui/djui_panel_menu.h"
#include "pc/djui/djui_paginated.h"
#include "pc/djui/djui_popup.h"
#include "pc/fs/fs.h"
#include "pc/mods/mod_import.h"
#include "pc/pc_main.h"
#include "https_ps5.h"

#define SITE "https://mods.sm64coopdx.com"
#define BG_FILE "/app0/ps5/launcher_bg.png"
#define INSTALLED_FILE "ps5_mods_installed.txt"
#define ICON_SIZE 64
#define MAX_DOWNLOAD (256u << 20)

void ps5_launcher_create(void);

/* ================================================================ mods, as the site lists them */
enum ModState { MOD_NEW, MOD_INSTALLED, MOD_UPDATE, MOD_DOWNLOADING, MOD_FAILED };

struct SiteMod {
    int id;
    char slug[96];
    char title[96];
    char version[32];
    char author[48];
    char category[48];
    char tagline[220];
    char downloads[20];
    char rating[12];
    char icon_url[160];
    u8 *icon;                     /* ICON_SIZE^2 RGBA32 once fetched (kept for the run: the renderer caches by address) */
    int icon_requested;
    enum ModState state;
    char installed_version[32];
    struct DjuiBase *entry;       /* its row while the browser is open */
    struct DjuiText *status_text;
    struct DjuiImage *icon_image;
};

static struct SiteMod **s_mods;   /* every mod seen this run, by first appearance */
static int s_mod_count, s_mod_cap;

static struct SiteMod *mod_by_id(int id) {
    for (int i = 0; i < s_mod_count; i++) if (s_mods[i]->id == id) return s_mods[i];
    return NULL;
}

/* ---------------------------------------------------------------- installed list */
struct Installed { int id; char version[32]; };
static struct Installed *s_installed;
static int s_installed_count;

static void installed_path(char *out, size_t n) { snprintf(out, n, "%s", fs_get_write_path(INSTALLED_FILE)); }

static void installed_load(void) {
    free(s_installed);
    s_installed = NULL;
    s_installed_count = 0;
    char path[512];
    installed_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        int id;
        char ver[32];
        if (sscanf(line, "%d %31s", &id, ver) != 2) continue;
        s_installed = realloc(s_installed, sizeof *s_installed * (s_installed_count + 1));
        s_installed[s_installed_count].id = id;
        snprintf(s_installed[s_installed_count].version, sizeof s_installed[0].version, "%s", ver);
        s_installed_count++;
    }
    fclose(f);
}

static void installed_save(void) {
    char path[512];
    installed_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < s_installed_count; i++) {
        struct SiteMod *m = mod_by_id(s_installed[i].id);
        fprintf(f, "%d %s %s\n", s_installed[i].id, s_installed[i].version, m ? m->title : "");
    }
    fclose(f);
}

static const char *installed_version(int id) {
    for (int i = 0; i < s_installed_count; i++) if (s_installed[i].id == id) return s_installed[i].version;
    return NULL;
}

static void installed_set(int id, const char *version) {
    for (int i = 0; i < s_installed_count; i++)
        if (s_installed[i].id == id) { snprintf(s_installed[i].version, sizeof s_installed[i].version, "%s", version); installed_save(); return; }
    s_installed = realloc(s_installed, sizeof *s_installed * (s_installed_count + 1));
    s_installed[s_installed_count].id = id;
    snprintf(s_installed[s_installed_count].version, sizeof s_installed[0].version, "%s", version);
    s_installed_count++;
    installed_save();
}

static void mod_refresh_state(struct SiteMod *m) {
    if (m->state == MOD_DOWNLOADING) return;
    const char *v = installed_version(m->id);
    if (!v) { m->state = MOD_NEW; m->installed_version[0] = 0; return; }
    snprintf(m->installed_version, sizeof m->installed_version, "%s", v);
    m->state = (m->version[0] && strcmp(v, m->version) != 0) ? MOD_UPDATE : MOD_INSTALLED;
}

/* ---------------------------------------------------------------- the site's HTML */
static void html_text(char *out, size_t n, const char *s, size_t len) {
    size_t w = 0;
    for (size_t i = 0; i < len && w + 1 < n; ) {
        if (s[i] == '<') { while (i < len && s[i] != '>') i++; i++; continue; }
        if (s[i] == '&') {
            static const struct { const char *e; char c; } ents[] = {
                { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&#039;", '\'' }, { "&#39;", '\'' }, { "&nbsp;", ' ' } };
            int hit = 0;
            for (size_t k = 0; k < sizeof ents / sizeof ents[0]; k++) {
                size_t el = strlen(ents[k].e);
                if (i + el <= len && strncmp(s + i, ents[k].e, el) == 0) { out[w++] = ents[k].c; i += el; hit = 1; break; }
            }
            if (hit) continue;
        }
        char c = s[i++];
        if (c == '\\') continue;              /* DJUI's color escapes */
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        if (c == ' ' && (w == 0 || out[w - 1] == ' ')) continue;
        out[w++] = c;
    }
    while (w && out[w - 1] == ' ') w--;
    out[w] = 0;
}

/* the text between the first `after` (searched from p, before limit) and the next `until` */
static int grab(const char *p, const char *limit, const char *after, const char *until, char *out, size_t n) {
    const char *a = strstr(p, after);
    if (!a || a >= limit) return 0;
    a += strlen(after);
    const char *b = strstr(a, until);
    if (!b || b > limit) return 0;
    html_text(out, n, a, (size_t)(b - a));
    return 1;
}

struct ListResult { struct SiteMod **mods; int count; int max_page; };

static void parse_list(const char *html, struct ListResult *r) {
    const char *marker = "structItem structItem--resource";
    const char *p = strstr(html, marker);
    while (p) {
        const char *next = strstr(p + 10, marker);
        const char *end = next ? next : p + strlen(p);
        struct SiteMod *m = calloc(1, sizeof *m);
        char href[160] = "";
        grab(p, end, "data-author=\"", "\"", m->author, sizeof m->author);
        {
            const char *t = strstr(p, "structItem-title\">");
            if (t && t < end) {
                const char *a = strstr(t, "<a href=\"/mods/");
                if (a && a < end) {
                    a += 15;
                    const char *q = strchr(a, '"');
                    if (q && q < end) {
                        size_t l = (size_t)(q - a);
                        if (l < sizeof href) { memcpy(href, a, l); href[l] = 0; }
                    }
                    const char *gt = strchr(a, '>');
                    const char *close = gt ? strstr(gt, "</a>") : NULL;
                    if (gt && close && close < end) html_text(m->title, sizeof m->title, gt + 1, (size_t)(close - gt - 1));
                }
                grab(t, end, "<span class=\"u-muted\">", "</span>", m->version, sizeof m->version);
            }
        }
        /* href = "environment-tint.499/" */
        char *slash = strchr(href, '/');
        if (slash) *slash = 0;
        char *dot = strrchr(href, '.');
        if (dot) { m->id = atoi(dot + 1); *dot = 0; snprintf(m->slug, sizeof m->slug, "%s", href); }
        {   /* <li><a href="/mods/categories/graphics-ui.7/">Graphics / UI</a></li> */
            const char *c = strstr(p, "<li><a href=\"/mods/categories/");
            if (c && c < end) { const char *gt = strchr(c, '>'); const char *cl = gt ? strstr(gt, "</a>") : NULL;
                if (gt && cl && cl < end) html_text(m->category, sizeof m->category, gt + 1, (size_t)(cl - gt - 1)); }
        }
        grab(p, end, "structItem-resourceTagLine\">", "</div>", m->tagline, sizeof m->tagline);
        {
            const char *d = strstr(p, "structItem-metaItem--downloads");
            if (d && d < end) grab(d, end, "<dd>", "</dd>", m->downloads, sizeof m->downloads);
        }
        {
            const char *s = strstr(p, "ratingStars ratingStars--larger\" title=\"");
            if (s && s < end) grab(s, end, "title=\"", " star", m->rating, sizeof m->rating);
        }
        {
            const char *ic = strstr(p, "<img src=\"/data/resource_icons/");
            if (ic && ic < end) {
                ic += 10;
                const char *q = strchr(ic, '"');
                if (q && q < end && (size_t)(q - ic) + sizeof SITE < sizeof m->icon_url)
                    snprintf(m->icon_url, sizeof m->icon_url, SITE "%.*s", (int)(q - ic), ic);
            }
        }
        if (m->id > 0 && m->title[0]) {
            r->mods = realloc(r->mods, sizeof *r->mods * (r->count + 1));
            r->mods[r->count++] = m;
        } else {
            free(m);
        }
        p = next;
    }
    /* the page count: the highest "page=N" link */
    r->max_page = 1;
    for (const char *q = strstr(html, "page="); q; q = strstr(q + 5, "page=")) {
        int n = atoi(q + 5);
        if (n > r->max_page && n < 100000) r->max_page = n;
    }
}

/* ================================================================ the worker */
enum JobType { JOB_LIST, JOB_ICON, JOB_DOWNLOAD };
struct Job {
    enum JobType type;
    int id;                       /* mod id (icon, download) */
    int page, order, generation;  /* list */
    char url[256];
    char version[32];
    char slug[96];
    struct Job *next;
};
struct Result {
    enum JobType type;
    int id, page, generation, ok;
    struct ListResult list;
    u8 *icon;
    char path[512];
    char version[32];
    char error[160];
    struct Result *next;
};

static pthread_mutex_t s_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_qcond = PTHREAD_COND_INITIALIZER;
static struct Job *s_jobs, *s_jobs_tail;
static struct Result *s_results, *s_results_tail;
static int s_worker_started;
static atomic_size_t s_dl_got, s_dl_total;
static atomic_int s_dl_id;

static void job_push(struct Job *j, int front) {
    pthread_mutex_lock(&s_qlock);
    if (front) { j->next = s_jobs; s_jobs = j; if (!s_jobs_tail) s_jobs_tail = j; }
    else { j->next = NULL; if (s_jobs_tail) s_jobs_tail->next = j; else s_jobs = j; s_jobs_tail = j; }
    pthread_cond_signal(&s_qcond);
    pthread_mutex_unlock(&s_qlock);
}

static void result_push(struct Result *r) {
    pthread_mutex_lock(&s_qlock);
    r->next = NULL;
    if (s_results_tail) s_results_tail->next = r; else s_results = r;
    s_results_tail = r;
    pthread_mutex_unlock(&s_qlock);
}

static int dl_progress(void *user, size_t got, size_t total) {
    (void)user;
    atomic_store(&s_dl_got, got);
    atomic_store(&s_dl_total, total);
    return 0;
}

static u8 *decode_icon(const unsigned char *data, size_t size) {
    int w, h, n;
    unsigned char *px = stbi_load_from_memory(data, (int)size, &w, &h, &n, 4);
    if (!px || w <= 0 || h <= 0) { if (px) stbi_image_free(px); return NULL; }
    u8 *out = malloc(ICON_SIZE * ICON_SIZE * 4);
    if (out) {
        /* box filter down (or nearest up) to ICON_SIZE, cropped to a centered square */
        int side = w < h ? w : h, ox = (w - side) / 2, oy = (h - side) / 2;
        for (int y = 0; y < ICON_SIZE; y++)
            for (int x = 0; x < ICON_SIZE; x++) {
                int x0 = ox + x * side / ICON_SIZE, x1 = ox + (x + 1) * side / ICON_SIZE;
                int y0 = oy + y * side / ICON_SIZE, y1 = oy + (y + 1) * side / ICON_SIZE;
                if (x1 <= x0) x1 = x0 + 1;
                if (y1 <= y0) y1 = y0 + 1;
                unsigned sum[4] = { 0 }, cnt = 0;
                for (int yy = y0; yy < y1 && yy < h; yy++)
                    for (int xx = x0; xx < x1 && xx < w; xx++) {
                        const unsigned char *s = px + (yy * w + xx) * 4;
                        for (int c = 0; c < 4; c++) sum[c] += s[c];
                        cnt++;
                    }
                for (int c = 0; c < 4; c++) out[(y * ICON_SIZE + x) * 4 + c] = (u8)(cnt ? sum[c] / cnt : 0);
            }
    }
    stbi_image_free(px);
    return out;
}

static int looks_like_mod(const struct HttpsResult *h) {
    if (h->size >= 4 && memcmp(h->data, "PK\x03\x04", 4) == 0) return 1;   /* a zip */
    const char *n = h->filename;
    size_t l = strlen(n);
    if (l > 4 && strcasecmp(n + l - 4, ".lua") == 0 && h->size && !memchr(h->data, 0, h->size)) return 1;
    return 0;
}

/* GitHub release page -> the release's first .zip (else .lua) asset, through the API */
static int github_asset(const char *page, char *out, size_t n, char *err, size_t errlen) {
    char owner[100], repo[100], rest[200] = "";
    if (sscanf(page, "https://github.com/%99[^/]/%99[^/]/releases%199s", owner, repo, rest) < 2) return -1;
    char api[400];
    if (strncmp(rest, "/tag/", 5) == 0) snprintf(api, sizeof api, "https://api.github.com/repos/%s/%s/releases/tags/%s", owner, repo, rest + 5);
    else snprintf(api, sizeof api, "https://api.github.com/repos/%s/%s/releases/latest", owner, repo);
    struct HttpsResult r;
    if (https_get(api, 4u << 20, NULL, NULL, &r)) { snprintf(err, errlen, "GitHub: %s", r.error); return -1; }
    int found = -1;
    for (int pass = 0; pass < 2 && found < 0; pass++) {
        const char *want = pass == 0 ? ".zip\"" : ".lua\"";
        for (const char *p = strstr((char *)r.data, "\"browser_download_url\""); p; p = strstr(p + 1, "\"browser_download_url\"")) {
            const char *q = strchr(p + 22, '"');
            const char *e = q ? strchr(q + 1, '"') : NULL;
            if (!q || !e) break;
            if ((size_t)(e - q) > 5 && strncmp(e - 4, want, 4) == 0 && (size_t)(e - q - 1) < n) {
                snprintf(out, n, "%.*s", (int)(e - q - 1), q + 1);
                found = 0;
                break;
            }
        }
    }
    free(r.data);
    if (found) snprintf(err, errlen, "its GitHub release has no .zip to install");
    return found;
}

static int download_mod(struct Job *j, struct HttpsResult *h) {
    if (https_get(j->url, MAX_DOWNLOAD, dl_progress, NULL, h)) return -1;
    if (looks_like_mod(h)) return 0;
    char page[512];
    snprintf(page, sizeof page, "%s", h->final_url);
    free(h->data);
    h->data = NULL;
    char asset[1024], err[160] = "";
    if (strncmp(page, "https://github.com/", 19) == 0 && github_asset(page, asset, sizeof asset, err, sizeof err) == 0) {
        fprintf(stderr, "[mods] %s is on GitHub: %s\n", j->url, asset);
        if (https_get(asset, MAX_DOWNLOAD, dl_progress, NULL, h)) return -1;
        if (looks_like_mod(h)) return 0;
        free(h->data);
        h->data = NULL;
        snprintf(h->error, sizeof h->error, "the GitHub download wasn't a mod file");
        return -1;
    }
    char host[128] = "another site";
    sscanf(page, "https://%127[^/]", host);
    if (err[0]) snprintf(h->error, sizeof h->error, "%s", err);
    else snprintf(h->error, sizeof h->error, "this mod is hosted on %s; it can't be installed from here", host);
    fprintf(stderr, "[mods] %s led to %s, not a mod file\n", j->url, page);
    return -1;
}

static const char *s_orders[] = { "last_update", "rating_weighted", "download_count", "resource_date" };

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_qlock);
        while (!s_jobs) pthread_cond_wait(&s_qcond, &s_qlock);
        struct Job *j = s_jobs;
        s_jobs = j->next;
        if (!s_jobs) s_jobs_tail = NULL;
        pthread_mutex_unlock(&s_qlock);

        struct Result *r = calloc(1, sizeof *r);
        r->type = j->type;
        r->id = j->id;
        r->page = j->page;
        r->generation = j->generation;
        struct HttpsResult h;
        if (j->type == JOB_LIST) {
            char url[256];
            snprintf(url, sizeof url, SITE "/mods/?page=%d&order=%s", j->page, s_orders[j->order]);
            if (https_get(url, 8u << 20, NULL, NULL, &h) == 0) {
                parse_list((const char *)h.data, &r->list);
                r->ok = 1;
                fprintf(stderr, "[mods] page %d (%s): %d mods, %d pages\n", j->page, s_orders[j->order], r->list.count, r->list.max_page);
                if (r->list.count) {
                    struct SiteMod *m = r->list.mods[0];
                    fprintf(stderr, "[mods]   first: id %d slug '%s' title '%s' %s by '%s' [%s] %s stars, %s downloads, icon %s\n",
                            m->id, m->slug, m->title, m->version, m->author, m->category, m->rating, m->downloads, m->icon_url);
                }
            } else {
                snprintf(r->error, sizeof r->error, "%s", h.error);
            }
            free(h.data);
        } else if (j->type == JOB_ICON) {
            if (https_get(j->url, 1u << 20, NULL, NULL, &h) == 0) {
                r->icon = decode_icon(h.data, h.size);
                r->ok = r->icon != NULL;
            }
            free(h.data);
        } else {
            atomic_store(&s_dl_id, j->id);
            atomic_store(&s_dl_got, 0);
            atomic_store(&s_dl_total, 0);
            snprintf(r->version, sizeof r->version, "%s", j->version);
            if (download_mod(j, &h) == 0) {
                char fallback[128];
                snprintf(fallback, sizeof fallback, "%s.zip", j->slug[0] ? j->slug : "mod");
                const char *name = h.filename[0] ? h.filename : fallback;
                if (strstr(name, "/") || strstr(name, "..")) name = "mod.zip";
                char dir[512];
                snprintf(dir, sizeof dir, "%s", fs_get_write_path("downloads"));
                mkdir(dir, 0777);
                snprintf(r->path, sizeof r->path, "%s/%s", dir, name);
                FILE *f = fopen(r->path, "wb");
                if (f && fwrite(h.data, 1, h.size, f) == h.size) r->ok = 1;
                else snprintf(r->error, sizeof r->error, "couldn't save %s", name);
                if (f) fclose(f);
                fprintf(stderr, "[mods] downloaded %s (%zu bytes) -> %s\n", j->url, h.size, r->ok ? r->path : r->error);
            } else {
                snprintf(r->error, sizeof r->error, "%s", h.error);
            }
            free(h.data);
            atomic_store(&s_dl_id, 0);
        }
        result_push(r);
        free(j);
    }
    return NULL;
}

static void worker_start(void) {
    if (s_worker_started) return;
    s_worker_started = 1;
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 * 1024);
    pthread_create(&t, &a, worker, NULL);
    pthread_attr_destroy(&a);
    pthread_detach(t);
}

/* ================================================================ the art behind the launcher and the browser */
static u8 *s_bg_pixels;
static struct DjuiImage *s_bg;
static struct DjuiBase *s_launcher;
static int s_browser_open;

static void bg_create(void) {
    if (s_bg) return;
    if (!s_bg_pixels) {
        int w, h, n;
        s_bg_pixels = stbi_load(BG_FILE, &w, &h, &n, 4);
        if (s_bg_pixels && (w != 2048 || h != 1024)) {
            fprintf(stderr, "[launcher] %s is %dx%d, needs 2048x1024\n", BG_FILE, w, h);
            stbi_image_free(s_bg_pixels);
            s_bg_pixels = NULL;
        }
        if (!s_bg_pixels) fprintf(stderr, "[launcher] no background (%s)\n", BG_FILE);
    }
    if (!s_bg_pixels) return;
    s_bg = djui_image_create(&gDjuiRoot->base, s_bg_pixels, 2048, 1024, G_IM_FMT_RGBA, G_IM_SIZ_32b);
    djui_base_set_size_type(&s_bg->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&s_bg->base, 1.0f, 1.0f);
    djui_base_set_location(&s_bg->base, 0, 0);
    djui_base_set_color(&s_bg->base, 255, 255, 255, 255);
}

/* ================================================================ the launcher menu */
static const struct DjuiFont *font_normal(void) { return gDjuiFonts[0]; }

struct MenuItem { struct DjuiBase *base; struct DjuiText *text, *arrow; const char *label; };
static struct MenuItem s_items[3];

static void menu_item_style(struct DjuiBase *base) {
    for (int i = 0; i < 3; i++) {
        if (s_items[i].base != base) continue;
        bool hot = gDjuiHovered == base || gDjuiCursorDownOn == base;
        char msg[96];
        snprintf(msg, sizeof msg, hot ? "\\#ffffff\\%s" : "\\#e4ecf8\\%s", s_items[i].label);
        djui_text_set_text(s_items[i].text, msg);
        djui_base_set_visible(&s_items[i].arrow->base, hot);
        djui_base_set_color(base, 8, 16, 40, hot ? 150 : 0);
        f32 push = gDjuiCursorDownOn == base ? 3.0f : 0.0f;
        djui_base_set_location(&s_items[i].text->base, 118 + push, 0);
    }
}

static struct DjuiText *menu_text(struct DjuiBase *parent, f32 scale) {
    struct DjuiText *t = djui_text_create(parent, "");
    djui_text_set_font(t, font_normal());
    djui_text_set_font_scale(t, font_normal()->defaultFontScale * scale);
    djui_text_set_drop_shadow(t, 0, 0, 0, 180);
    djui_text_set_alignment(t, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    djui_base_set_size_type(&t->base, DJUI_SVT_ABSOLUTE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&t->base, 480, 1.0f);
    return t;
}

static struct DjuiBase *menu_item(struct DjuiBase *parent, int index, const char *label, f32 y, void (*on_click)(struct DjuiBase *)) {
    struct DjuiRect *rect = djui_rect_create(parent);
    struct DjuiBase *base = &rect->base;
    djui_base_set_size_type(base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(base, 0.30f, 0.068f);
    djui_base_set_location_type(base, DJUI_SVT_ABSOLUTE, DJUI_SVT_RELATIVE);
    djui_base_set_location(base, 0, y);
    djui_base_set_color(base, 8, 16, 40, 0);
    djui_interactable_create(base, menu_item_style);
    djui_interactable_hook_click(base, on_click);

    struct DjuiText *arrow = menu_text(base, 2.1f);
    djui_text_set_text(arrow, "\\#ffd75a\\>");
    djui_base_set_location(&arrow->base, 64, 0);
    struct DjuiText *text = menu_text(base, 2.1f);

    s_items[index] = (struct MenuItem){ base, text, arrow, label };
    menu_item_style(base);
    return base;
}

static void launcher_play(struct DjuiBase *caller) { djui_panel_main_create(caller); }
static void launcher_exit(UNUSED struct DjuiBase *caller) { game_exit(); }
static void mods_browser_create(struct DjuiBase *caller);

static void launcher_destroyed(UNUSED struct DjuiBase *caller) {
    s_launcher = NULL;
    memset(s_items, 0, sizeof s_items);
    if (s_bg) { djui_base_destroy(&s_bg->base); s_bg = NULL; }
}

void ps5_launcher_create(void) {
    installed_load();
    bg_create();

    struct DjuiThreePanel *panel = djui_three_panel_create(&gDjuiRoot->base, 0, 0, 0);
    struct DjuiBase *base = &panel->base;
    djui_base_set_size_type(base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(base, 1.0f, 1.0f);
    djui_base_set_color(base, 0, 0, 0, 0);
    djui_base_set_border_width(base, 0);
    djui_base_set_padding(base, 0, 0, 0, 0);
    /* a three-panel's first three children are its header, body (a flow layout) and footer: empty ones here */
    {
        struct DjuiRect *header = djui_rect_create(base);
        djui_base_set_size(&header->base, 0, 0);
        djui_base_set_color(&header->base, 0, 0, 0, 0);
        struct DjuiFlowLayout *body = djui_flow_layout_create(base);
        djui_base_set_size(&body->base, 0, 0);
        djui_base_set_color(&body->base, 0, 0, 0, 0);
        struct DjuiRect *footer = djui_rect_create(base);
        djui_base_set_size(&footer->base, 0, 0);
        djui_base_set_color(&footer->base, 0, 0, 0, 0);
    }

    struct DjuiBase *play = menu_item(base, 0, "PLAY", 0.452f, launcher_play);
    menu_item(base, 1, "MODS", 0.527f, mods_browser_create);
    menu_item(base, 2, "EXIT", 0.602f, launcher_exit);

    struct DjuiText *hint = djui_text_create(base, "\\#dce6f5\\Cross: select");
    djui_text_set_drop_shadow(hint, 0, 0, 0, 160);
    djui_base_set_size_type(&hint->base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
    djui_base_set_size(&hint->base, 0.98f, 40);
    djui_base_set_alignment(&hint->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_BOTTOM);
    djui_text_set_alignment(hint, DJUI_HALIGN_RIGHT, DJUI_VALIGN_BOTTOM);
    djui_base_set_visible(&hint->base, false);

    s_launcher = base;
    struct DjuiPanel *p = djui_panel_add(NULL, panel, play);
    if (p) p->on_panel_destroy = launcher_destroyed;
    gInteractableOverridePad = true;
    gDjuiInMainMenu = true;
}

/* ================================================================ the mod browser */
static struct DjuiPaginated *s_paginated;
static struct DjuiFlowLayout *s_layout;
static struct DjuiButton *s_more;
static struct DjuiText *s_desc;
static struct DjuiThreePanel *s_desc_panel;
static unsigned int s_order;
static int s_generation, s_page_loaded, s_page_max, s_loading;
static u8 s_blank_icon[ICON_SIZE * ICON_SIZE * 4];

static void list_request(int page) {
    struct Job *j = calloc(1, sizeof *j);
    j->type = JOB_LIST;
    j->page = page;
    j->order = (int)s_order;
    j->generation = s_generation;
    s_loading = 1;
    if (s_more) { djui_text_set_text(s_more->text, "Loading..."); djui_base_set_enabled(&s_more->base, false); }
    job_push(j, 1);
}

static void status_line(struct SiteMod *m, char *out, size_t n) {
    switch (m->state) {
        case MOD_INSTALLED: snprintf(out, n, "\\#80ff80\\Installed"); break;
        case MOD_UPDATE: snprintf(out, n, "\\#ffd060\\Update"); break;
        case MOD_FAILED: snprintf(out, n, "\\#ff8080\\Failed"); break;
        case MOD_DOWNLOADING: {
            size_t got = atomic_load(&s_dl_got), total = atomic_load(&s_dl_total);
            if (atomic_load(&s_dl_id) != m->id) snprintf(out, n, "\\#c0c0ff\\Waiting");
            else if (total) snprintf(out, n, "\\#c0c0ff\\%d%%", (int)(got * 100 / total));
            else snprintf(out, n, "\\#c0c0ff\\%zu KB", got / 1024);
            break;
        }
        default: snprintf(out, n, "\\#c8c8c8\\Get"); break;
    }
}

static void desc_show(struct SiteMod *m) {
    if (!s_desc) return;
    if (!m) { djui_text_set_text(s_desc, ""); return; }
    char what[200];
    switch (m->state) {
        case MOD_INSTALLED: snprintf(what, sizeof what, "\\#80ff80\\Installed (%s).\\#dcdcdc\\ Turn it on in Host > Mods.", m->installed_version); break;
        case MOD_UPDATE: snprintf(what, sizeof what, "\\#ffd060\\Installed %s; %s is out.\\#dcdcdc\\ Press Cross to update.", m->installed_version, m->version); break;
        case MOD_DOWNLOADING: snprintf(what, sizeof what, "\\#c0c0ff\\Downloading..."); break;
        case MOD_FAILED: snprintf(what, sizeof what, "\\#ff8080\\The last try failed.\\#dcdcdc\\ Press Cross to try again."); break;
        default: snprintf(what, sizeof what, "\\#dcdcdc\\Press Cross to download and install."); break;
    }
    char msg[1200];
    snprintf(msg, sizeof msg,
             "\\#ffffff\\%s\n\\#a0c8ff\\%s\\#a0a0a0\\  by %s\n\\#a0a0a0\\%s%s%s%s%s downloads\n\n\\#dcdcdc\\%s\n\n%s",
             m->title, m->version, m->author[0] ? m->author : "?",
             m->category, m->category[0] ? "  -  " : "",
             m->rating[0] ? m->rating : "", m->rating[0] ? " stars  -  " : "",
             m->downloads[0] ? m->downloads : "0",
             m->tagline, what);
    djui_text_set_text(s_desc, msg);
}

static void entry_refresh(struct SiteMod *m) {
    if (!m->status_text) return;
    char st[64];
    status_line(m, st, sizeof st);
    djui_text_set_text(m->status_text, st);
}

static void entry_style(struct DjuiBase *base) {
    struct DjuiTheme *theme = gDjuiThemes[configDjuiTheme];
    struct DjuiColor bc, rc;
    if (gDjuiCursorDownOn == base) { bc = theme->interactables.cursorDownBorderColor; rc = theme->interactables.cursorDownRectColor; }
    else if (gDjuiHovered == base) { bc = theme->interactables.hoveredBorderColor; rc = theme->interactables.hoveredRectColor; }
    else { bc = theme->interactables.defaultBorderColor; rc = theme->interactables.defaultRectColor; }
    djui_base_set_border_color(base, bc.r, bc.g, bc.b, bc.a);
    djui_base_set_color(base, rc.r, rc.g, rc.b, rc.a);
}

static void entry_hover(struct DjuiBase *base) { desc_show(mod_by_id((int)base->tag)); }
static void entry_hover_end(UNUSED struct DjuiBase *base) { }

static void entry_click(struct DjuiBase *base) {
    struct SiteMod *m = mod_by_id((int)base->tag);
    if (!m) return;
    if (m->state == MOD_DOWNLOADING) return;
    if (m->state == MOD_INSTALLED) {
        djui_popup_create("Already installed. Turn it on in Host > Mods.", 1);
        return;
    }
    struct Job *j = calloc(1, sizeof *j);
    j->type = JOB_DOWNLOAD;
    j->id = m->id;
    snprintf(j->url, sizeof j->url, SITE "/mods/%s.%d/download", m->slug, m->id);
    snprintf(j->version, sizeof j->version, "%s", m->version);
    snprintf(j->slug, sizeof j->slug, "%s", m->slug);
    m->state = MOD_DOWNLOADING;
    job_push(j, 0);
    entry_refresh(m);
    desc_show(m);
}

static void icon_request(struct SiteMod *m) {
    if (m->icon || m->icon_requested || !m->icon_url[0]) return;
    m->icon_requested = 1;
    struct Job *j = calloc(1, sizeof *j);
    j->type = JOB_ICON;
    j->id = m->id;
    snprintf(j->url, sizeof j->url, "%s", m->icon_url);
    job_push(j, 0);
}

static void entry_create(struct SiteMod *m) {
    struct DjuiRect *rect = djui_rect_create(&s_layout->base);
    struct DjuiBase *base = &rect->base;
    djui_base_set_size_type(base, DJUI_SVT_RELATIVE, DJUI_SVT_ABSOLUTE);
    djui_base_set_size(base, 1.0f, 56);
    djui_base_set_border_width(base, 2);
    djui_base_set_border_width_type(base, DJUI_SVT_ABSOLUTE);
    djui_interactable_create(base, entry_style);
    djui_interactable_hook_click(base, entry_click);
    djui_interactable_hook_hover(base, entry_hover, entry_hover_end);
    base->tag = m->id;

    struct DjuiImage *icon = djui_image_create(base, m->icon ? m->icon : s_blank_icon, ICON_SIZE, ICON_SIZE, G_IM_FMT_RGBA, G_IM_SIZ_32b);
    djui_base_set_size(&icon->base, 44, 44);
    djui_base_set_location(&icon->base, 4, 4);

    char title[200];
    snprintf(title, sizeof title, "\\#ffffff\\%s \\#9ab4d8\\%s", m->title, m->version);
    struct DjuiText *t = djui_text_create(base, title);
    djui_base_set_size_type(&t->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&t->base, 0.74f, 1.0f);
    djui_base_set_location(&t->base, 58, 0);
    djui_text_set_alignment(t, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    djui_text_set_drop_shadow(t, 64, 64, 64, 100);

    struct DjuiText *st = djui_text_create(base, "");
    djui_base_set_size_type(&st->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&st->base, 0.2f, 1.0f);
    djui_base_set_alignment(&st->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_CENTER);
    djui_base_set_location(&st->base, 10, 0);
    djui_text_set_alignment(st, DJUI_HALIGN_RIGHT, DJUI_VALIGN_CENTER);
    djui_text_set_drop_shadow(st, 64, 64, 64, 100);

    m->entry = base;
    m->status_text = st;
    m->icon_image = icon;
    entry_style(base);
    entry_refresh(m);
    icon_request(m);
}

static void browser_more(UNUSED struct DjuiBase *caller) {
    if (s_loading || s_page_loaded >= s_page_max) return;
    list_request(s_page_loaded + 1);
}

static void browser_clear_rows(void) {
    for (int i = 0; i < s_mod_count; i++) { s_mods[i]->entry = NULL; s_mods[i]->status_text = NULL; s_mods[i]->icon_image = NULL; }
}

static void browser_order_changed(UNUSED struct DjuiBase *caller) {
    if (!s_layout) return;
    browser_clear_rows();
    djui_base_destroy_children(&s_layout->base);
    djui_paginated_update_page_buttons(s_paginated);
    s_generation++;
    s_page_loaded = 0;
    s_page_max = 1;
    desc_show(NULL);
    list_request(1);
}

static void browser_destroyed(UNUSED struct DjuiBase *caller) {
    browser_clear_rows();
    s_paginated = NULL;
    s_layout = NULL;
    s_more = NULL;
    s_desc = NULL;
    s_browser_open = 0;
    s_generation++;
    if (s_desc_panel) { djui_base_destroy(&s_desc_panel->base); s_desc_panel = NULL; }
}

static void desc_panel_create(void) {
    struct DjuiThreePanel *panel = djui_three_panel_create(&gDjuiRoot->base, 64, 600, 0);
    struct DjuiThreePanelTheme theme = gDjuiThemes[configDjuiTheme]->threePanels;
    djui_base_set_alignment(&panel->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_CENTER);
    djui_base_set_size_type(&panel->base, DJUI_SVT_ABSOLUTE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&panel->base, 520, 1.0f);
    djui_base_set_color(&panel->base, theme.rectColor.r, theme.rectColor.g, theme.rectColor.b, theme.rectColor.a);
    djui_base_set_border_color(&panel->base, theme.borderColor.r, theme.borderColor.g, theme.borderColor.b, theme.borderColor.a);
    djui_base_set_border_width(&panel->base, 8);
    djui_base_set_padding(&panel->base, 24, 24, 24, 24);
    /* as the lobby browser's description panel: a flow layout first (the three-panel's first child), then the text */
    struct DjuiFlowLayout *fl = djui_flow_layout_create(&panel->base);
    djui_base_set_size_type(&fl->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&fl->base, 1.0f, 1.0f);
    djui_base_set_color(&fl->base, 0, 0, 0, 0);
    struct DjuiText *t = djui_text_create(&panel->base, "");
    djui_base_set_size_type(&t->base, DJUI_SVT_RELATIVE, DJUI_SVT_RELATIVE);
    djui_base_set_size(&t->base, 1.0f, 1.0f);
    djui_text_set_alignment(t, DJUI_HALIGN_LEFT, DJUI_VALIGN_CENTER);
    s_desc = t;
    s_desc_panel = panel;
}

static void mods_browser_create(struct DjuiBase *caller) {
    worker_start();
    installed_load();
    for (int i = 0; i < s_mod_count; i++) mod_refresh_state(s_mods[i]);
    desc_panel_create();

    struct DjuiThreePanel *panel = djui_panel_menu_create("MODS", true);
    struct DjuiBase *body = djui_three_panel_get_body(panel);
    struct DjuiBase *def = NULL;
    {
        static char *orders[] = { "Recently updated", "Top rated", "Most downloaded", "Newest" };
        djui_selectionbox_create(body, "Sort", orders, 4, &s_order, browser_order_changed);

        s_paginated = djui_paginated_create(body, 6);   /* 6 rows of 56 fit its fixed 416-unit area with the page buttons */
        s_layout = s_paginated->layout;
        djui_flow_layout_set_margin(s_layout, 4);

        struct DjuiRect *row = djui_rect_container_create(body, 64);
        {
            struct DjuiButton *back = djui_button_create(&row->base, DLANG(MENU, BACK), DJUI_BUTTON_STYLE_BACK, djui_panel_menu_back);
            djui_base_set_size(&back->base, 0.485f, 64);
            djui_base_set_alignment(&back->base, DJUI_HALIGN_LEFT, DJUI_VALIGN_TOP);
            s_more = djui_button_create(&row->base, "More mods", DJUI_BUTTON_STYLE_NORMAL, browser_more);
            djui_base_set_size(&s_more->base, 0.485f, 64);
            djui_base_set_alignment(&s_more->base, DJUI_HALIGN_RIGHT, DJUI_VALIGN_TOP);
            def = &s_more->base;
        }
    }
    s_browser_open = 1;
    struct DjuiPanel *p = djui_panel_add(caller, panel, def);
    if (p) p->on_panel_destroy = browser_destroyed;

    /* show what this run already fetched, then (re)load page 1 */
    s_generation++;
    s_page_loaded = 0;
    s_page_max = 1;
    desc_show(NULL);
    djui_text_set_text(s_desc, "\\#dcdcdc\\Mods from mods.sm64coopdx.com.\n\nPick one and press Cross: it downloads and installs into the game, the same as dropping it on the PC version. Then turn it on in Host > Mods.");
    list_request(1);
}

/* ================================================================ main thread, every frame */
static void apply_result(struct Result *r) {
    if (r->type == JOB_LIST) {
        if (r->generation != s_generation) goto drop_list;
        s_loading = 0;
        if (!r->ok) {
            if (s_more) { djui_text_set_text(s_more->text, "Retry"); djui_base_set_enabled(&s_more->base, true); }
            char msg[256];
            snprintf(msg, sizeof msg, "Couldn't load the mod list: %s", r->error);
            djui_popup_create(msg, 2);
            goto drop_list;
        }
        s_page_loaded = r->page;
        s_page_max = r->list.max_page;
        if (s_layout && r->page == 1) { browser_clear_rows(); djui_base_destroy_children(&s_layout->base); }
        for (int i = 0; i < r->list.count; i++) {
            struct SiteMod *n = r->list.mods[i];
            struct SiteMod *m = mod_by_id(n->id);
            if (m) {   /* known: refresh what the site says, keep the icon */
                u8 *icon = m->icon; int req = m->icon_requested; enum ModState st = m->state;
                struct DjuiBase *e = m->entry; struct DjuiText *t = m->status_text; struct DjuiImage *im = m->icon_image;
                *m = *n;
                m->icon = icon; m->icon_requested = req; m->state = st; m->entry = e; m->status_text = t; m->icon_image = im;
                free(n);
            } else {
                if (s_mod_count == s_mod_cap) { s_mod_cap = s_mod_cap ? s_mod_cap * 2 : 64; s_mods = realloc(s_mods, sizeof *s_mods * s_mod_cap); }
                s_mods[s_mod_count++] = m = n;
            }
            r->list.mods[i] = NULL;
            mod_refresh_state(m);
            if (s_layout && !m->entry) entry_create(m);
        }
        if (s_paginated) djui_paginated_update_page_buttons(s_paginated);
        if (s_more) {
            int more = s_page_loaded < s_page_max;
            char label[64];
            snprintf(label, sizeof label, more ? "More mods (%d/%d)" : "All loaded", s_page_loaded, s_page_max);
            djui_text_set_text(s_more->text, label);
            djui_base_set_enabled(&s_more->base, more);
        }
    drop_list:
        for (int i = 0; i < r->list.count; i++) free(r->list.mods[i]);
        free(r->list.mods);
    } else if (r->type == JOB_ICON) {
        struct SiteMod *m = mod_by_id(r->id);
        if (m && r->ok && !m->icon) {
            m->icon = r->icon;
            r->icon = NULL;
            if (m->icon_image) m->icon_image->textureInfo.texture = m->icon;
        }
        free(r->icon);
    } else {
        struct SiteMod *m = mod_by_id(r->id);
        if (r->ok) {
            bool ok = mod_import_file(r->path);   /* shows its own "installed" / "failed" popup */
            remove(r->path);
            if (ok) installed_set(r->id, r->version);
            if (m) { m->state = MOD_NEW; mod_refresh_state(m); if (!ok) m->state = MOD_FAILED; }
        } else {
            if (m) m->state = MOD_FAILED;
            char msg[256];
            snprintf(msg, sizeof msg, "Download failed: %s", r->error);
            djui_popup_create(msg, 2);
        }
        if (m) { entry_refresh(m); if (m->entry && gDjuiHovered == m->entry) desc_show(m); }
    }
    free(r);
}

void ps5_launcher_poll(void) {
    /* the art: behind the launcher and the browser, not behind the game's menus */
    if (s_bg) {
        djui_base_set_visible(&s_bg->base, (s_launcher && s_launcher->visible) || s_browser_open);
        u8 c = s_browser_open ? 80 : 255;   /* dimmed behind the browser's panels */
        djui_base_set_color(&s_bg->base, c, c, c, 255);
    }

    /* the pointer hand stays hidden on the launcher; debug: SM64_OPEN_MODS=1 (sm64-env.txt) opens the browser at start */
    if (s_launcher && s_launcher->visible && !s_browser_open) djui_cursor_set_visible(false);
    static int s_auto_mods = -1;
    if (s_auto_mods < 0) { const char *e = getenv("SM64_OPEN_MODS"); s_auto_mods = e && e[0] == '1'; }
    if (s_auto_mods == 1 && s_launcher && s_launcher->enabled) { s_auto_mods = 0; mods_browser_create(s_items[1].base); }

    static unsigned s_tick;
    static int s_debug = -1;   /* SM64_LAUNCHER_DEBUG=1: log the menu state every 3 s */
    if (s_debug < 0) { const char *e = getenv("SM64_LAUNCHER_DEBUG"); s_debug = e && e[0] == '1'; }
    if (s_debug && ++s_tick % 180 == 0 && s_launcher) {
        fprintf(stderr, "[launcher] visible %d enabled %d bg %d hovered %p panel %d", s_launcher->visible, s_launcher->enabled,
                s_bg ? s_bg->base.visible : -1, (void *)gDjuiHovered, djui_panel_is_active());
        for (int i = 0; i < 3; i++)
            if (s_items[i].base)
                fprintf(stderr, " | %s %.0f,%.0f %.0fx%.0f vis %d en %d", s_items[i].label, s_items[i].base->elem.x, s_items[i].base->elem.y,
                        s_items[i].base->elem.width, s_items[i].base->elem.height, s_items[i].base->visible, s_items[i].base->enabled);
        fprintf(stderr, "\n");
    }

    for (;;) {
        pthread_mutex_lock(&s_qlock);
        struct Result *r = s_results;
        if (r) { s_results = r->next; if (!s_results) s_results_tail = NULL; }
        pthread_mutex_unlock(&s_qlock);
        if (!r) break;
        apply_result(r);
    }

    /* the running download's percentage */
    int id = atomic_load(&s_dl_id);
    if (id) { struct SiteMod *m = mod_by_id(id); if (m) entry_refresh(m); }
}
