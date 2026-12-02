/* The window manager API on the PS5: no window. The Vulkan renderer owns the display (VK_KHR_display on VideoOut);
 * this reports its size, the time, and has no keyboard or mouse. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "pc/gfx/gfx_window_manager_api.h"
#include "gfx_vulkan.h"

int sceKernelUsleep(unsigned int microseconds);
void ime_ps5_start(void);
void ime_ps5_poll(void);
void ps5_launcher_poll(void);

static char s_clip[WAPI_CLIPBOARD_BUFSIZ];

static void ps5_init(const char *title) { fprintf(stderr, "[ps5] window: %s\n", title); }
static void ps5_set_keyboard_callbacks(kb_callback_t d, kb_callback_t u, void (*all)(void), void (*text)(char *), void (*edit)(char *, int)) {
    (void)d; (void)u; (void)all; (void)text; (void)edit;
}
static void ps5_set_scroll_callback(void (*f)(float, float)) { (void)f; }
static void ps5_main_loop(void (*run_one_game_iter)(void)) { run_one_game_iter(); }
static void ps5_get_dimensions(uint32_t *w, uint32_t *h) {
    uint32_t ww, hh;
    gfx_vulkan_get_extent(&ww, &hh);
    if (w) *w = ww;
    if (h) *h = hh;
}
static void ps5_handle_events(void) { ime_ps5_poll(); ps5_launcher_poll(); }
static bool ps5_start_frame(void) { return true; }
static void ps5_swap_buffers_begin(void) {}
static void ps5_swap_buffers_end(void) {}
static double ps5_get_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void ps5_shutdown(void) {}
static void ps5_start_text_input(void) { ime_ps5_start(); }   /* the console keyboard: ime_ps5.c */
static void ps5_stop_text_input(void) {}
static char *ps5_get_clipboard_text(void) { return s_clip; }
static void ps5_set_clipboard_text(const char *t) { snprintf(s_clip, sizeof s_clip, "%s", t ? t : ""); }
static void ps5_set_cursor_visible(bool v) { (void)v; }
static void ps5_delay(unsigned int ms) { if (ms) sceKernelUsleep(ms * 1000u); }
static int ps5_get_max_msaa(void) { return 1; }
static void ps5_set_window_title(const char *t) { (void)t; }
static void ps5_reset_window_title(void) {}
static bool ps5_has_focus(void) { return true; }

struct GfxWindowManagerAPI gfx_ps5 = {
    ps5_init,
    ps5_set_keyboard_callbacks,
    ps5_set_scroll_callback,
    ps5_main_loop,
    ps5_get_dimensions,
    ps5_handle_events,
    ps5_start_frame,
    ps5_swap_buffers_begin,
    ps5_swap_buffers_end,
    ps5_get_time,
    ps5_shutdown,
    ps5_start_text_input,
    ps5_stop_text_input,
    ps5_get_clipboard_text,
    ps5_set_clipboard_text,
    ps5_set_cursor_visible,
    ps5_delay,
    ps5_get_max_msaa,
    ps5_set_window_title,
    ps5_reset_window_title,
    ps5_has_focus,
};
