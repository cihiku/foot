#pragma once

/*
 * Kitty drag-and-drop protocol (OSC-72)
 * https://sw.kovidgoyal.net/kitty/dnd-protocol/
 *
 * Not implemented: transferring files to/from remote machines, and
 * image (as opposed to text) drag icons.
 */

#include <stdbool.h>
#include <stdint.h>

#include <wayland-client.h>

struct seat;
struct terminal;

void dnd_osc(struct terminal *term, char *string);
void dnd_reset(struct terminal *term);
void dnd_destroy(struct terminal *term);
void dnd_seat_destroy(struct seat *seat);

/* Pointer events that may start a drag */
void dnd_button(struct terminal *term, struct seat *seat, uint32_t serial, bool pressed);
void dnd_motion(struct terminal *term, struct seat *seat);

/* Drops. enter/drop return false if the client hasn't asked for them */
bool dnd_drop_enter(struct terminal *term, struct seat *seat, uint32_t serial,
                    wl_fixed_t x, wl_fixed_t y);
void dnd_drop_motion(struct seat *seat, wl_fixed_t x, wl_fixed_t y);
void dnd_drop_leave(struct seat *seat);
bool dnd_drop(struct seat *seat);
