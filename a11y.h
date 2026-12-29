#pragma once

/*
 * Exposes the visible text of each window over AT-SPI. Inactive until
 * org.a11y.Status.IsEnabled is true.
 */

#include <stddef.h>

struct a11y;
struct a11y_window;
struct fdm;
struct wl_window;

#if defined(FOOT_A11Y_ENABLED) && FOOT_A11Y_ENABLED

struct a11y *a11y_init(struct fdm *fdm);
void a11y_destroy(struct a11y *a11y);

struct a11y_window *a11y_window_new(struct a11y *a11y, struct wl_window *win);
void a11y_window_destroy(struct a11y_window *win);

/* Call when a frame has been committed; emits events for what changed */
void a11y_window_rendered(struct a11y_window *win);
void a11y_window_focus_changed(struct a11y_window *win);
void a11y_window_title_changed(struct a11y_window *win);

#else

static inline struct a11y *a11y_init(struct fdm *fdm) { return NULL; }
static inline void a11y_destroy(struct a11y *a11y) {}
static inline struct a11y_window *a11y_window_new(
    struct a11y *a11y, struct wl_window *win) { return NULL; }
static inline void a11y_window_destroy(struct a11y_window *win) {}
static inline void a11y_window_rendered(struct a11y_window *win) {}
static inline void a11y_window_focus_changed(struct a11y_window *win) {}
static inline void a11y_window_title_changed(struct a11y_window *win) {}

#endif /* FOOT_A11Y_ENABLED */
