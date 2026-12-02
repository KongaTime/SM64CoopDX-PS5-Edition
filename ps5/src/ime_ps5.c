/* Text entry on the console: the system's on-screen keyboard (sceImeDialog) for the game's text fields (DJUI inputboxes:
 * chat, the join address, player name, ...).
 *
 * A field that gets the focus calls the window API's start_text_input; that opens the keyboard with the field's text.
 * The dialog runs in the system; a thread opens it and waits, and the main thread (ime_ps5_poll, from handle_events)
 * puts the result into the field: OK sets the text and presses the field's Enter (chat sends), cancel presses its
 * Escape. Either way the field then loses the focus, so the controller drives the menus again.
 *
 * Follows the FEFW PS5 port's keyboard (ps5/runtime/ime_ps5.cpp): the dialog's parameters are the PS4 SDK's
 * SceImeDialogParam (96 bytes); the module is loaded by path and its functions looked up (the title's own import of it
 * stayed unresolved there); the common dialog layer is initialized first (without it sceImeDialogInit never returned). */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pc/djui/djui.h"
#include "pc/djui/djui_inputbox.h"
#include "pc/djui/djui_interactable.h"
#ifndef SCANCODE_ESCAPE
#define SCANCODE_ESCAPE 1
#endif

struct ImeParam {                 /* SceImeDialogParam */
    int32_t user_id;
    int32_t type;                 /* 0: any text */
    uint64_t supported_languages; /* 0: the system's */
    int32_t enter_label;
    int32_t input_method;
    void *filter;
    uint32_t option;
    uint32_t max_text_length;
    uint16_t *input_text_buffer;
    float posx, posy;
    int32_t horizontal_alignment;
    int32_t vertical_alignment;
    const uint16_t *placeholder;
    const uint16_t *title;
    int8_t reserved[16];
};
_Static_assert(sizeof(struct ImeParam) == 96, "SceImeDialogParam layout");
struct ImeResult { int32_t end_status; int8_t reserved[12]; };   /* 0 OK, 1 cancelled, 2 aborted */

int sceKernelLoadStartModule(const char *path, size_t args, const void *argp, uint32_t flags, void *opt, int *result);
int sceKernelDlsym(int handle, const char *symbol, void **address);
const char *sceKernelGetFsSandboxRandomWord(void);
int sceUserServiceInitialize(const void *);
int sceUserServiceGetInitialUser(int32_t *user);
int sceKernelUsleep(unsigned int us);
/* the title's imports (libSceImeDialog from the SDK, libSceCommonDialog from ps5/stubs): they bind once the modules are
 * loaded, which is what works on the console -- looking the functions up by name finds nothing (FEFW found the same) */
int sceImeDialogInit(const struct ImeParam *param, const void *extended);
int sceImeDialogGetStatus(void);
int sceImeDialogGetResult(struct ImeResult *result);
int sceImeDialogTerm(void);
int sceCommonDialogInitialize(void);

static struct {
    int (*init)(const struct ImeParam *, const void *);
    int (*status)(void);          /* 0 none, 1 running, 2 finished */
    int (*result)(struct ImeResult *);
    int (*term)(void);
    int tried, ok;
} s_ime;

static int load_module(const char *name, int *handle) {
    const char *word = sceKernelGetFsSandboxRandomWord();
    char path[256];
    snprintf(path, sizeof path, "/%s/common/lib/%s", word ? word : "", name);
    int h = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    if (h < 0) {
        snprintf(path, sizeof path, "/system/common/lib/%s", name);
        h = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    }
    fprintf(stderr, "[ime] load %s -> 0x%08x\n", name, (unsigned)h);
    *handle = h;
    return h >= 0;
}

static int ime_load(void) {
    if (s_ime.tried) return s_ime.ok;
    s_ime.tried = 1;
    int cd = -1, h = -1;
    if (load_module("libSceCommonDialog.sprx", &cd)) {
        int (*cd_init)(void) = NULL;
        sceKernelDlsym(cd, "sceCommonDialogInitialize", (void **)&cd_init);
        if (!cd_init) cd_init = sceCommonDialogInitialize;
        fprintf(stderr, "[ime] sceCommonDialogInitialize -> 0x%08x\n", (unsigned)cd_init());
    }
    if (!load_module("libSceImeDialog.sprx", &h)) return 0;
    sceKernelDlsym(h, "sceImeDialogInit", (void **)&s_ime.init);
    sceKernelDlsym(h, "sceImeDialogGetStatus", (void **)&s_ime.status);
    sceKernelDlsym(h, "sceImeDialogGetResult", (void **)&s_ime.result);
    sceKernelDlsym(h, "sceImeDialogTerm", (void **)&s_ime.term);
    if (!(s_ime.init && s_ime.status && s_ime.result && s_ime.term)) {
        s_ime.init = sceImeDialogInit;
        s_ime.status = sceImeDialogGetStatus;
        s_ime.result = sceImeDialogGetResult;
        s_ime.term = sceImeDialogTerm;
        fprintf(stderr, "[ime] keyboard: using the title's imports\n");
    }
    s_ime.ok = 1;
    return s_ime.ok;
}

/* ---------------------------------------------------------------- UTF-8 <-> UTF-16 */
static size_t to_utf16(const char *s, uint16_t *out, size_t cap) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && n + 2 < cap) {
        uint32_t c = *p;
        int len = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (len > 1) c &= 0xff >> (len + 1);
        for (int k = 1; k < len && p[k]; k++) c = (c << 6) | (p[k] & 0x3f);
        p += len;
        if (c >= 0x10000) { c -= 0x10000; out[n++] = 0xd800 + (c >> 10); out[n++] = 0xdc00 + (c & 0x3ff); }
        else out[n++] = (uint16_t)c;
    }
    out[n] = 0;
    return n;
}

static void to_utf8(const uint16_t *s, char *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; s[i] && n + 5 < cap; i++) {
        uint32_t c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (s[++i] - 0xdc00);
        if (c < 0x80) out[n++] = (char)c;
        else if (c < 0x800) { out[n++] = 0xc0 | (c >> 6); out[n++] = 0x80 | (c & 0x3f); }
        else if (c < 0x10000) { out[n++] = 0xe0 | (c >> 12); out[n++] = 0x80 | ((c >> 6) & 0x3f); out[n++] = 0x80 | (c & 0x3f); }
        else { out[n++] = 0xf0 | (c >> 18); out[n++] = 0x80 | ((c >> 12) & 0x3f); out[n++] = 0x80 | ((c >> 6) & 0x3f); out[n++] = 0x80 | (c & 0x3f); }
    }
    out[n] = 0;
}

/* ---------------------------------------------------------------- the dialog */
#define IME_MAX 512
static struct {
    struct ImeParam p;
    uint16_t buf[IME_MAX + 1];
    struct DjuiInputbox *box;     /* the field it was opened for */
    volatile int busy;            /* a dialog thread is running */
    volatile int done;            /* its result waits for the main thread */
    int end_status;
    char text[IME_MAX * 4 + 1];
} s_open;

static void *ime_thread(void *arg) {
    (void)arg;
    int rc = s_ime.init(&s_open.p, NULL);
    if (rc < 0) { s_ime.term(); rc = s_ime.init(&s_open.p, NULL); }   /* one left up: end it, try once more */
    fprintf(stderr, "[ime] sceImeDialogInit -> 0x%08x\n", (unsigned)rc);
    int end = 2;
    if (rc >= 0) {
        int st;
        while ((st = s_ime.status()) == 1) sceKernelUsleep(30000);
        struct ImeResult res;
        memset(&res, 0, sizeof res);
        s_ime.result(&res);
        end = res.end_status;
        s_ime.term();
    }
    s_open.end_status = end;
    to_utf8(s_open.buf, s_open.text, sizeof s_open.text);
    fprintf(stderr, "[ime] keyboard closed: %s\n", end == 0 ? "OK" : end == 1 ? "cancelled" : "aborted");
    __atomic_store_n(&s_open.done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* The focused DJUI element, if it is an inputbox. Every inputbox keeps djui_inputbox's focus hooks; some replace its
 * text and key hooks (the chat box has its own, for completion and history), so those are not the test. */
static struct DjuiInputbox *focused_box(void) {
    struct DjuiBase *b = gInteractableFocus;
    if (!b || !b->interactable || b->interactable->on_focus_begin != djui_inputbox_on_focus_begin) return NULL;
    return (struct DjuiInputbox *)b;
}

/* A key press through the field's own key handler: its Enter/Escape (the chat box sends or closes there; a plain
 * inputbox calls its on_enter_press/on_escape_press). */
static void press(struct DjuiInputbox *box, int scancode) {
    struct DjuiInteractable *in = box->base.interactable;
    if (in && in->on_key_down) in->on_key_down(&box->base, scancode);
    if (in && in->on_key_up && gInteractableFocus == &box->base) in->on_key_up(&box->base, scancode);
}

void ime_ps5_start(void) {
    struct DjuiInputbox *box = focused_box();
    fprintf(stderr, "[ime] text field focused (%s%s)\n", box ? "inputbox" : "not an inputbox", s_open.busy ? ", keyboard already open" : "");
    if (s_open.busy || !box) return;
    if (!ime_load()) return;
    (void)sceUserServiceInitialize(NULL);
    int32_t user = 0;
    sceUserServiceGetInitialUser(&user);
    memset(&s_open.p, 0, sizeof s_open.p);
    uint32_t max = box->bufferSize > 1 ? box->bufferSize - 1 : 1;
    if (max > IME_MAX) max = IME_MAX;
    memset(s_open.buf, 0, sizeof s_open.buf);
    to_utf16(box->buffer ? box->buffer : "", s_open.buf, max + 1);
    s_open.p.user_id = user;
    s_open.p.max_text_length = max;
    s_open.p.input_text_buffer = s_open.buf;
    s_open.p.posx = 1920.0f / 2;
    s_open.p.posy = 1080.0f / 2;
    s_open.p.horizontal_alignment = 1;
    s_open.p.vertical_alignment = 1;
    s_open.box = box;
    s_open.done = 0;
    s_open.busy = 1;
    pthread_t t;
    if (pthread_create(&t, NULL, ime_thread, NULL) != 0) { s_open.busy = 0; return; }
    pthread_detach(t);
}

/* Main thread, every frame. */
void ime_ps5_poll(void) {
    if (!s_open.busy || !__atomic_load_n(&s_open.done, __ATOMIC_ACQUIRE)) return;
    s_open.busy = 0;
    struct DjuiInputbox *box = s_open.box;
    s_open.box = NULL;
    if (!box || focused_box() != box) return;   /* the field went away meanwhile */
    if (s_open.end_status == 0) {
        djui_inputbox_set_text(box, s_open.text);
        djui_inputbox_move_cursor_to_end(box);   /* also tells the field its value changed */
        press(box, SCANCODE_ENTER);
    } else {
        press(box, SCANCODE_ESCAPE);
    }
    if (gInteractableFocus == &box->base) djui_interactable_set_input_focus(NULL);
}

int ime_ps5_open(void) { return s_open.busy; }
