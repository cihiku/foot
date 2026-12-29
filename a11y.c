#include "a11y.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/epoll.h>
#include <sys/timerfd.h>

#include <systemd/sd-bus.h>
#include <tllist.h>

#define LOG_MODULE "a11y"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "char32.h"
#include "composed.h"
#include "config.h"
#include "fdm.h"
#include "grid.h"
#include "terminal.h"
#include "util.h"
#include "version.h"
#include "wayland.h"
#include "xmalloc.h"
#include "xsnprintf.h"

#define PATH_PREFIX "/org/a11y/atspi/accessible/"
#define PATH_NULL "/org/a11y/atspi/null"

/* Limits, to prevent D-Bus peers from starving foot, or exhausting memory */
#define MAX_MESSAGES 32       /* Processed before pausing for 1ms */
#define MAX_QUEUED_WRITES 256

/* Values from atspi-constants.h */
enum { ROLE_FRAME = 23, ROLE_TERMINAL = 60, ROLE_APPLICATION = 75 };
enum {
    STATE_ACTIVE = 1,
    STATE_ENABLED = 8,
    STATE_FOCUSABLE = 11,
    STATE_FOCUSED = 12,
    STATE_MULTI_LINE = 17,
    STATE_SENSITIVE = 24,
    STATE_SHOWING = 25,
    STATE_VISIBLE = 30,
};
enum { GRANULARITY_CHAR, GRANULARITY_WORD, GRANULARITY_SENTENCE, GRANULARITY_LINE };

struct node {
    enum { NODE_APPLICATION, NODE_FRAME, NODE_TERMINAL } type;
    struct a11y *a11y;
    struct a11y_window *win;  /* NULL for the application */
    char path[64];
    sd_bus_slot *slots[3];
};

struct char_pos {
    int row;
    int col;
    int width;  /* In cells. 0 for newlines */
};

/* What was visible in the last rendered frame */
struct text {
    char32_t *chars;       /* NUL terminated */
    struct char_pos *pos;  /* Also has an entry for the terminator */
    int len;
    int size;
    int caret;             /* -1 if scrolled out of view */
};

/* Everything, except the text, that affects on-screen coordinates */
struct layout {
    int x, y;  /* Terminal surface, relative to the window geometry */
    int margin_left, margin_top;
    int cell_width, cell_height;
    float scale;
};

struct a11y_window {
    struct a11y *a11y;
    struct wl_window *win;
    struct node frame;
    struct node terminal;
    struct text text;
    struct text next;  /* Scratch buffer */
    struct layout layout;
    bool focused;      /* Last state sent */
    bool stale;        /* Text events were skipped; bus not keeping up */
};

struct connection {
    sd_bus *bus;
    int fd;
    int events;  /* Registered with FDM */
    int budget;  /* Messages left to process before pausing */
};

struct a11y {
    struct fdm *fdm;
    struct connection session;
    struct connection atspi;
    int pause_fd;   /* Timer, ends the pause */
    bool enabled;   /* org.a11y.Status.IsEnabled */
    bool embedded;  /* Registered with the AT-SPI registry */
    bool stale;     /* At least one window is stale */
    struct node root;
    char *desktop_name;
    char *desktop_path;
    int id;         /* Assigned by the registry */
    unsigned window_count;
    tll(struct a11y_window *) windows;
};

/*
 * Text
 */

static void
text_push(struct text *text, char32_t c, int row, int col, int width)
{
    if (text->len == text->size) {
        text->size = max(1024, text->size * 2);
        text->chars = xreallocarray(
            text->chars, text->size, sizeof(text->chars[0]));
        text->pos = xreallocarray(text->pos, text->size, sizeof(text->pos[0]));
    }

    /* sd-bus rejects strings with surrogates or noncharacters */
    if ((c >= 0xd800 && c <= 0xdfff) || (c >= 0xfdd0 && c <= 0xfdef) ||
        (c & 0xfffe) == 0xfffe || c > 0x10ffff)
    {
        c = 0xfffd;
    }

    text->chars[text->len] = c;
    text->pos[text->len] = (struct char_pos){row, col, width};
    text->len++;
}

static void
text_update(struct text *text, const struct terminal *term)
{
    struct grid *grid = term->grid;
    const int rows = term->window->is_configured ? term->rows : 0;
    const int cursor_row =
        (grid->offset + grid->cursor.point.row - grid->view) & (grid->num_rows - 1);
    const int cursor_col = grid->cursor.point.col + grid->cursor.lcf;

    text->len = 0;
    text->caret = -1;

    int end = 0;

    for (int r = 0; r < rows; r++) {
        const struct row *row = grid_row_in_view(grid, r);

        for (end = term->cols; end > 0 && row->cells[end - 1].wc == 0; end--)
            ;

        for (int c = 0; c < end; c++) {
            const struct cell *cell = &row->cells[c];

            if (r == cursor_row && c >= cursor_col && text->caret < 0)
                text->caret = text->len;

            if (cell->wc >= CELL_SPACER)
                continue;

            int width = 1;
            while (c + width < end && row->cells[c + width].wc > CELL_SPACER)
                width++;

            if (cell->wc == 0 || cell->wc == U'\t' || cell->attrs.conceal)
                text_push(text, U' ', r, c, width);
            else if (cell->wc >= CELL_COMB_CHARS_LO) {
                const struct composed *composed = composed_lookup(
                    term->composed, cell->wc - CELL_COMB_CHARS_LO);

                for (size_t i = 0; i < composed->count; i++)
                    text_push(text, composed->chars[i], r, c, width);
            } else
                text_push(text, cell->wc, r, c, width);
        }

        if (r == cursor_row && text->caret < 0)
            text->caret = text->len;

        /* Same conditions as in extract_one() */
        if (r + 1 < rows &&
            (row->linebreak || end < term->cols ||
             grid_row_in_view(grid, r + 1)->cells[0].wc == 0))
        {
            text_push(text, U'\n', r, end, 0);
        }
    }

    text_push(text, U'\0', max(rows - 1, 0), end, 0);
    text->len--;
}

static void
text_free(struct text *text)
{
    free(text->chars);
    free(text->pos);
    *text = (struct text){0};
}

static char *
text_to_utf8(const struct text *text, int start, int end)
{
    char32_t *copy = xmalloc((end - start + 1) * sizeof(copy[0]));
    memcpy(copy, &text->chars[start], (end - start) * sizeof(copy[0]));
    copy[end - start] = U'\0';

    char *utf8 = ac32tombs(copy);
    free(copy);
    return utf8 != NULL ? utf8 : xstrdup("");
}

/* An 'end' of -1 means the end of the text */
static void
text_clamp(const struct text *text, int *start, int *end)
{
    if (*end < 0 || *end > text->len)
        *end = text->len;
    *start = min(max(*start, 0), *end);
}

static bool
text_unit_starts_at(const struct text *text, int i, unsigned granularity)
{
    if (i <= 0)
        return true;

    switch (granularity) {
    case GRANULARITY_CHAR:
        return true;

    case GRANULARITY_WORD:
        return isc32space(text->chars[i - 1]) && !isc32space(text->chars[i]);

    case GRANULARITY_LINE:
        return text->pos[i].row != text->pos[i - 1].row;

    default:
        return text->chars[i - 1] == U'\n';
    }
}

/*
 * Coordinates
 *
 * Everything is in surface local coordinates, relative to the window
 * geometry. That is, (0,0) is what the compositor considers to be the
 * window's top-left corner. Wayland clients don't know their position
 * on the screen, hence the requested coordinate type is ignored.
 */

struct box { int x, y, width, height; };

static struct layout
layout_get(const struct wl_window *win)
{
    const struct terminal *term = win->term;
    const struct config *conf = term->conf;

    const int border = wayl_win_csd_borders_visible(win)
        ? conf->csd.border_width_visible : 0;
    const int title = wayl_win_csd_titlebar_visible(win)
        ? conf->csd.title_height : 0;

    return (struct layout){
        .x = border,
        .y = border + title,
        .margin_left = term->margins.left,
        .margin_top = term->margins.top,
        .cell_width = term->cell_width,
        .cell_height = term->cell_height,
        .scale = term->scale,
    };
}

static struct box
node_box(const struct node *node)
{
    const struct terminal *term = node->win->win->term;
    const struct layout l = layout_get(node->win->win);
    const int width = roundf(term->width / l.scale);
    const int height = roundf(term->height / l.scale);

    return node->type == NODE_TERMINAL
        ? (struct box){l.x, l.y, width, height}
        : (struct box){0, 0, l.x + width + l.x, l.y + height + l.x};
}

/* Bounding box of the characters in [start, end) */
static struct box
text_box(const struct text *text, const struct layout *l, int start, int end)
{
    while (start + 1 < end && text->pos[start].width == 0)
        start++;

    struct char_pos first = text->pos[start];
    int last_row = first.row;
    int end_col = first.col + (start < end ? first.width : 0);

    for (int i = start + 1; i < end; i++) {
        const struct char_pos *pos = &text->pos[i];

        if (pos->width == 0)
            continue;

        first.col = min(first.col, pos->col);
        end_col = max(end_col, pos->col + pos->width);
        last_row = pos->row;
    }

    /* Round outwards, to always cover the glyphs */
    const int x1 = floorf((l->margin_left + first.col * l->cell_width) / l->scale);
    const int y1 = floorf((l->margin_top + first.row * l->cell_height) / l->scale);
    const int x2 = ceilf((l->margin_left + end_col * l->cell_width) / l->scale);
    const int y2 = ceilf((l->margin_top + (last_row + 1) * l->cell_height) / l->scale);

    return (struct box){l->x + x1, l->y + y1, x2 - x1, y2 - y1};
}

/*
 * Tree
 */

static const char *
window_title(const struct a11y_window *win)
{
    const char *title = win->win->term->window_title;
    return title != NULL ? title : "foot";
}

static struct node *
node_child(const struct node *node, int idx)
{
    if (node->type == NODE_FRAME && idx == 0)
        return &node->win->terminal;

    if (node->type == NODE_APPLICATION) {
        tll_foreach(node->a11y->windows, it) {
            if (idx-- == 0)
                return &it->item->frame;
        }
    }

    return NULL;
}

static int
node_child_count(const struct node *node)
{
    return node->type == NODE_APPLICATION
        ? tll_length(node->a11y->windows) : node->type == NODE_FRAME;
}

static int
node_index(const struct node *node)
{
    int idx = 0;

    if (node->type == NODE_FRAME) {
        tll_foreach(node->a11y->windows, it) {
            if (it->item == node->win)
                break;
            idx++;
        }
    }

    return idx;
}

static const char *
bus_name(sd_bus *bus)
{
    const char *name = NULL;
    return sd_bus_get_unique_name(bus, &name) >= 0 ? name : "";
}

/* Arguments for an "(so)" object reference. Node may be NULL */
#define NODE_REF(bus, node)                             \
    (node) != NULL ? bus_name(bus) : "",                \
    (node) != NULL ? (node)->path : PATH_NULL

/*
 * D-Bus interfaces
 */

#define METHOD(name, in, out, handler) \
    SD_BUS_METHOD(name, in, out, handler, SD_BUS_VTABLE_UNPRIVILEGED)
#define HANDLER(name) \
    static int name(sd_bus_message *m, void *userdata, sd_bus_error *error)
#define PROPERTY(name) \
    static int name(sd_bus *bus, const char *path, const char *interface, \
                    const char *property, sd_bus_message *reply, \
                    void *userdata, sd_bus_error *error)

PROPERTY(get_name)
{
    const struct node *node = userdata;
    return sd_bus_message_append(
        reply, "s", node->type == NODE_APPLICATION ? "foot" :
                    node->type == NODE_FRAME ? window_title(node->win) : "");
}

PROPERTY(get_accessible_id)
{
    const struct node *node = userdata;
    return sd_bus_message_append(
        reply, "s", node->type == NODE_FRAME ? node->win->win->tag : "");
}

PROPERTY(get_empty_string)
{
    return sd_bus_message_append(reply, "s", "");
}

PROPERTY(get_parent)
{
    const struct node *node = userdata;
    const struct a11y *a11y = node->a11y;

    if (node->type == NODE_APPLICATION) {
        return a11y->desktop_name != NULL
            ? sd_bus_message_append(
                reply, "(so)", a11y->desktop_name, a11y->desktop_path)
            : sd_bus_message_append(reply, "(so)", "", PATH_NULL);
    }

    const struct node *parent =
        node->type == NODE_FRAME ? &a11y->root : &node->win->frame;
    return sd_bus_message_append(reply, "(so)", NODE_REF(bus, parent));
}

PROPERTY(get_child_count)
{
    return sd_bus_message_append(reply, "i", node_child_count(userdata));
}

HANDLER(get_child_at_index)
{
    int idx;
    int r = sd_bus_message_read(m, "i", &idx);
    if (r < 0)
        return r;

    const struct node *child = idx >= 0 ? node_child(userdata, idx) : NULL;
    return sd_bus_reply_method_return(
        m, "(so)", NODE_REF(sd_bus_message_get_bus(m), child));
}

HANDLER(get_children)
{
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);

    if (r >= 0)
        r = sd_bus_message_open_container(reply, 'a', "(so)");

    const struct node *child;
    for (int i = 0; r >= 0 && (child = node_child(userdata, i)) != NULL; i++) {
        r = sd_bus_message_append(
            reply, "(so)", NODE_REF(sd_bus_message_get_bus(m), child));
    }

    if (r >= 0)
        r = sd_bus_message_close_container(reply);
    if (r >= 0)
        r = sd_bus_send(NULL, reply, NULL);

    sd_bus_message_unref(reply);
    return r;
}

HANDLER(get_index_in_parent)
{
    return sd_bus_reply_method_return(m, "i", node_index(userdata));
}

HANDLER(get_relation_set)
{
    return sd_bus_reply_method_return(m, "a(ua(so))", 0);
}

HANDLER(get_role)
{
    static const uint32_t roles[] = {
        [NODE_APPLICATION] = ROLE_APPLICATION,
        [NODE_FRAME] = ROLE_FRAME,
        [NODE_TERMINAL] = ROLE_TERMINAL,
    };
    const struct node *node = userdata;
    return sd_bus_reply_method_return(m, "u", roles[node->type]);
}

HANDLER(get_role_name)
{
    static const char *const names[] = {
        [NODE_APPLICATION] = "application",
        [NODE_FRAME] = "frame",
        [NODE_TERMINAL] = "terminal",
    };
    const struct node *node = userdata;
    return sd_bus_reply_method_return(m, "s", names[node->type]);
}

HANDLER(get_state)
{
    const struct node *node = userdata;
    uint32_t state =
        1u << STATE_ENABLED | 1u << STATE_SENSITIVE |
        1u << STATE_SHOWING | 1u << STATE_VISIBLE;

    if (node->type == NODE_TERMINAL)
        state |= 1u << STATE_FOCUSABLE | 1u << STATE_MULTI_LINE;

    if (node->type != NODE_APPLICATION && node->win->win->term->kbd_focus) {
        state |= 1u << (node->type == NODE_FRAME
                        ? STATE_ACTIVE : STATE_FOCUSED);
    }

    return sd_bus_reply_method_return(m, "au", 2, state, 0);
}

HANDLER(get_attributes)
{
    return sd_bus_reply_method_return(m, "a{ss}", 0);
}

HANDLER(get_application)
{
    const struct node *node = userdata;
    return sd_bus_reply_method_return(
        m, "(so)", NODE_REF(sd_bus_message_get_bus(m), &node->a11y->root));
}

HANDLER(get_interfaces)
{
    const struct node *node = userdata;
    const char *accessible = "org.a11y.atspi.Accessible";
    const char *component = "org.a11y.atspi.Component";

    switch (node->type) {
    case NODE_APPLICATION:
        return sd_bus_reply_method_return(
            m, "as", 2, accessible, "org.a11y.atspi.Application");

    case NODE_FRAME:
        return sd_bus_reply_method_return(m, "as", 2, accessible, component);

    case NODE_TERMINAL:
        break;
    }

    return sd_bus_reply_method_return(
        m, "as", 3, accessible, component, "org.a11y.atspi.Text");
}

static const sd_bus_vtable accessible_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Name", "s", get_name, 0, 0),
    SD_BUS_PROPERTY("Description", "s", get_empty_string, 0, 0),
    SD_BUS_PROPERTY("Parent", "(so)", get_parent, 0, 0),
    SD_BUS_PROPERTY("ChildCount", "i", get_child_count, 0, 0),
    SD_BUS_PROPERTY("Locale", "s", get_empty_string, 0, 0),
    SD_BUS_PROPERTY("AccessibleId", "s", get_accessible_id, 0, 0),
    SD_BUS_PROPERTY("HelpText", "s", get_empty_string, 0, 0),
    METHOD("GetChildAtIndex", "i", "(so)", get_child_at_index),
    METHOD("GetChildren", "", "a(so)", get_children),
    METHOD("GetIndexInParent", "", "i", get_index_in_parent),
    METHOD("GetRelationSet", "", "a(ua(so))", get_relation_set),
    METHOD("GetRole", "", "u", get_role),
    METHOD("GetRoleName", "", "s", get_role_name),
    METHOD("GetLocalizedRoleName", "", "s", get_role_name),
    METHOD("GetState", "", "au", get_state),
    METHOD("GetAttributes", "", "a{ss}", get_attributes),
    METHOD("GetApplication", "", "(so)", get_application),
    METHOD("GetInterfaces", "", "as", get_interfaces),
    SD_BUS_VTABLE_END,
};

PROPERTY(get_toolkit)
{
    return sd_bus_message_append(
        reply, "s", streq(property, "ToolkitName") ? "foot" :
                    streq(property, "AtspiVersion") ? "2.1" : FOOT_VERSION);
}

static const sd_bus_vtable application_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("ToolkitName", "s", get_toolkit, 0, 0),
    SD_BUS_PROPERTY("Version", "s", get_toolkit, 0, 0),
    SD_BUS_PROPERTY("ToolkitVersion", "s", get_toolkit, 0, 0),
    SD_BUS_PROPERTY("AtspiVersion", "s", get_toolkit, 0, 0),
    SD_BUS_WRITABLE_PROPERTY(
        "Id", "i", NULL, NULL, offsetof(struct a11y, id),
        SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

HANDLER(get_items)
{
    /* Clients fall back to querying the objects */
    return sd_bus_reply_method_return(m, "a((so)(so)(so)iiassusau)", 0);
}

static const sd_bus_vtable cache_vtable[] = {
    SD_BUS_VTABLE_START(0),
    METHOD("GetItems", "", "a((so)(so)(so)iiassusau)", get_items),
    SD_BUS_VTABLE_END,
};

HANDLER(get_extents)
{
    const struct box r = node_box(userdata);
    return sd_bus_reply_method_return(
        m, "(iiii)", r.x, r.y, r.width, r.height);
}

HANDLER(get_position)
{
    const struct box r = node_box(userdata);
    return sd_bus_reply_method_return(m, "ii", r.x, r.y);
}

HANDLER(get_size)
{
    const struct box r = node_box(userdata);
    return sd_bus_reply_method_return(m, "ii", r.width, r.height);
}

static bool
box_contains(struct box r, int x, int y)
{
    return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

HANDLER(contains)
{
    int x, y;
    int r = sd_bus_message_read(m, "iiu", &x, &y, NULL);
    if (r < 0)
        return r;

    return sd_bus_reply_method_return(
        m, "b", box_contains(node_box(userdata), x, y));
}

HANDLER(get_accessible_at_point)
{
    const struct node *node = userdata;
    int x, y;
    int r = sd_bus_message_read(m, "iiu", &x, &y, NULL);
    if (r < 0)
        return r;

    const struct node *hit =
        box_contains(node_box(&node->win->terminal), x, y)
            ? &node->win->terminal
            : box_contains(node_box(node), x, y) ? node : NULL;
    return sd_bus_reply_method_return(
        m, "(so)", NODE_REF(sd_bus_message_get_bus(m), hit));
}

static const sd_bus_vtable component_vtable[] = {
    SD_BUS_VTABLE_START(0),
    METHOD("GetExtents", "u", "(iiii)", get_extents),
    METHOD("GetPosition", "u", "ii", get_position),
    METHOD("GetSize", "", "ii", get_size),
    METHOD("Contains", "iiu", "b", contains),
    METHOD("GetAccessibleAtPoint", "iiu", "(so)", get_accessible_at_point),
    SD_BUS_VTABLE_END,
};

/* The last rendered frame, or the current grid if there's none yet */
static const struct text *
node_text(const struct node *node)
{
    struct a11y_window *win = node->win;

    if (win->text.chars == NULL) {
        text_update(&win->text, win->win->term);
        win->layout = layout_get(win->win);
    }

    return &win->text;
}

PROPERTY(get_character_count)
{
    return sd_bus_message_append(reply, "i", node_text(userdata)->len);
}

PROPERTY(get_caret_offset)
{
    return sd_bus_message_append(reply, "i", node_text(userdata)->caret);
}

HANDLER(get_text)
{
    const struct text *text = node_text(userdata);
    int start, end;
    int r = sd_bus_message_read(m, "ii", &start, &end);
    if (r < 0)
        return r;

    text_clamp(text, &start, &end);
    char *utf8 = text_to_utf8(text, start, end);
    r = sd_bus_reply_method_return(m, "s", utf8);
    free(utf8);
    return r;
}

HANDLER(get_string_at_offset)
{
    const struct text *text = node_text(userdata);
    int offset;
    uint32_t granularity;
    int r = sd_bus_message_read(m, "iu", &offset, &granularity);
    if (r < 0)
        return r;

    int start = min(max(offset, 0), text->len);
    int end = min(start + 1, text->len);

    while (!text_unit_starts_at(text, start, granularity))
        start--;
    while (end < text->len && !text_unit_starts_at(text, end, granularity))
        end++;

    char *utf8 = text_to_utf8(text, start, end);
    r = sd_bus_reply_method_return(m, "sii", utf8, start, end);
    free(utf8);
    return r;
}

HANDLER(get_character_at_offset)
{
    const struct text *text = node_text(userdata);
    int offset;
    int r = sd_bus_message_read(m, "i", &offset);
    if (r < 0)
        return r;

    return sd_bus_reply_method_return(
        m, "i", offset >= 0 && offset < text->len ? text->chars[offset] : 0);
}

HANDLER(get_character_extents)
{
    const struct node *node = userdata;
    const struct text *text = node_text(node);
    int start;
    int r = sd_bus_message_read(m, "iu", &start, NULL);
    if (r < 0)
        return r;

    int end = start < INT_MAX ? max(start, 0) + 1 : start;
    text_clamp(text, &start, &end);

    const struct box b = text_box(text, &node->win->layout, start, end);
    return sd_bus_reply_method_return(
        m, "iiii", b.x, b.y, b.width, b.height);
}

HANDLER(get_range_extents)
{
    const struct node *node = userdata;
    const struct text *text = node_text(node);
    int start, end;
    int r = sd_bus_message_read(m, "iiu", &start, &end, NULL);
    if (r < 0)
        return r;

    text_clamp(text, &start, &end);

    const struct box b = text_box(text, &node->win->layout, start, end);
    return sd_bus_reply_method_return(
        m, "iiii", b.x, b.y, b.width, b.height);
}

HANDLER(get_offset_at_point)
{
    const struct node *node = userdata;
    const struct text *text = node_text(node);
    int x, y;
    int r = sd_bus_message_read(m, "iiu", &x, &y, NULL);
    if (r < 0)
        return r;

    int offset = -1;
    for (int i = 0; i < text->len && offset < 0; i++) {
        if (box_contains(text_box(text, &node->win->layout, i, i + 1), x, y))
            offset = i;
    }

    return sd_bus_reply_method_return(m, "i", offset);
}

HANDLER(get_n_selections)
{
    return sd_bus_reply_method_return(m, "i", 0);
}

static const sd_bus_vtable text_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("CharacterCount", "i", get_character_count, 0, 0),
    SD_BUS_PROPERTY("CaretOffset", "i", get_caret_offset, 0, 0),
    METHOD("GetText", "ii", "s", get_text),
    METHOD("GetStringAtOffset", "iu", "sii", get_string_at_offset),
    METHOD("GetCharacterAtOffset", "i", "i", get_character_at_offset),
    METHOD("GetCharacterExtents", "iu", "iiii", get_character_extents),
    METHOD("GetRangeExtents", "iiu", "iiii", get_range_extents),
    METHOD("GetOffsetAtPoint", "iiu", "i", get_offset_at_point),
    METHOD("GetNSelections", "", "i", get_n_selections),
    SD_BUS_VTABLE_END,
};

/*
 * Events
 */

#define EMIT(node, class, member, detail, detail1, detail2, ...)        \
    sd_bus_emit_signal(                                                 \
        (node)->a11y->atspi.bus, (node)->path,                          \
        "org.a11y.atspi.Event." class, member, "siiva{sv}",             \
        detail, detail1, detail2, __VA_ARGS__, 0)

static bool
write_queue_is_full(sd_bus *bus)
{
    uint64_t queued = 0;
    return sd_bus_get_n_queued_write(bus, &queued) >= 0 &&
        queued >= MAX_QUEUED_WRITES;
}

static void
emit_text_changed(struct node *node, const char *detail,
                  const struct text *text, int start, int end)
{
    if (start == end)
        return;

    char *utf8 = text_to_utf8(text, start, end);
    EMIT(node, "Object", "TextChanged", detail, start, end - start, "s", utf8);
    free(utf8);
}

void
a11y_window_rendered(struct a11y_window *win)
{
    if (win == NULL || !win->a11y->embedded)
        return;

    /* If the bus isn't keeping up, fdm_hook() calls us again when it is */
    win->stale = write_queue_is_full(win->a11y->atspi.bus);
    if (win->stale) {
        win->a11y->stale = true;
        return;
    }

    text_update(&win->next, win->win->term);

    const struct text old = win->text;
    const struct text new = win->next;
    const struct layout old_layout = win->layout;

    win->text = new;
    win->next = old;
    win->layout = layout_get(win->win);

    const int shortest = min(old.len, new.len);
    int prefix = 0;
    int suffix = 0;

    while (prefix < shortest && old.chars[prefix] == new.chars[prefix])
        prefix++;
    while (suffix < shortest - prefix &&
           old.chars[old.len - 1 - suffix] == new.chars[new.len - 1 - suffix])
    {
        suffix++;
    }

    struct node *node = &win->terminal;
    emit_text_changed(node, "delete", &old, prefix, old.len - suffix);
    emit_text_changed(node, "insert", &new, prefix, new.len - suffix);

    if (prefix != old.len || prefix != new.len ||
        (new.len > 0 &&
         memcmp(old.pos, new.pos, new.len * sizeof(new.pos[0])) != 0) ||
        memcmp(&old_layout, &win->layout, sizeof(old_layout)) != 0)
    {
        EMIT(node, "Object", "VisibleDataChanged", "", 0, 0, "i", 0);
    }

    if (new.caret >= 0 && new.caret != old.caret)
        EMIT(node, "Object", "TextCaretMoved", "", new.caret, 0, "i", 0);
}

void
a11y_window_focus_changed(struct a11y_window *win)
{
    if (win == NULL || !win->a11y->embedded)
        return;

    const bool focused = win->win->term->kbd_focus;
    if (win->focused == focused)
        return;

    win->focused = focused;
    EMIT(&win->frame, "Window", focused ? "Activate" : "Deactivate",
         "", 0, 0, "s", window_title(win));
    EMIT(&win->frame, "Object", "StateChanged", "active", focused, 0, "i", 0);
    EMIT(&win->terminal, "Object", "StateChanged", "focused", focused, 0, "i", 0);
}

void
a11y_window_title_changed(struct a11y_window *win)
{
    if (win == NULL || !win->a11y->embedded)
        return;

    EMIT(&win->frame, "Object", "PropertyChange", "accessible-name", 0, 0,
         "s", window_title(win));
}

static void
emit_children_changed(struct a11y_window *win, const char *detail)
{
    if (!win->a11y->embedded)
        return;

    EMIT(&win->a11y->root, "Object", "ChildrenChanged", detail,
         node_index(&win->frame), 0,
         "(so)", NODE_REF(win->a11y->atspi.bus, &win->frame));
}

/*
 * Object registration
 */

static bool
node_add(struct node *node, size_t slot, const char *path,
         const char *interface, const sd_bus_vtable *vtable, void *userdata)
{
    int r = sd_bus_add_object_vtable(
        node->a11y->atspi.bus, &node->slots[slot], path, interface, vtable,
        userdata);

    if (r < 0)
        LOG_ERRNO_P(-r, "%s: failed to register %s", path, interface);
    return r >= 0;
}

static void
node_unregister(struct node *node)
{
    for (size_t i = 0; i < ALEN(node->slots); i++)
        node->slots[i] = sd_bus_slot_unref(node->slots[i]);
}

static bool
window_register(struct a11y_window *win)
{
    struct node *f = &win->frame;
    struct node *t = &win->terminal;

    return
        node_add(f, 0, f->path, "org.a11y.atspi.Accessible", accessible_vtable, f) &&
        node_add(f, 1, f->path, "org.a11y.atspi.Component", component_vtable, f) &&
        node_add(t, 0, t->path, "org.a11y.atspi.Accessible", accessible_vtable, t) &&
        node_add(t, 1, t->path, "org.a11y.atspi.Component", component_vtable, t) &&
        node_add(t, 2, t->path, "org.a11y.atspi.Text", text_vtable, t);
}

static void
window_unregister(struct a11y_window *win)
{
    node_unregister(&win->frame);
    node_unregister(&win->terminal);
    text_free(&win->text);
    text_free(&win->next);
    win->focused = false;
    win->stale = false;
}

struct a11y_window *
a11y_window_new(struct a11y *a11y, struct wl_window *wl_win)
{
    if (a11y == NULL)
        return NULL;

    struct a11y_window *win = xcalloc(1, sizeof(*win));
    const unsigned id = ++a11y->window_count;

    win->a11y = a11y;
    win->win = wl_win;
    win->frame = (struct node){.type = NODE_FRAME, .a11y = a11y, .win = win};
    win->terminal = (struct node){.type = NODE_TERMINAL, .a11y = a11y, .win = win};
    xsnprintf(win->frame.path, sizeof(win->frame.path), PATH_PREFIX "%u", id);
    xsnprintf(win->terminal.path, sizeof(win->terminal.path),
              PATH_PREFIX "%u/terminal", id);
    tll_push_back(a11y->windows, win);

    if (a11y->atspi.bus != NULL) {
        window_register(win);
        emit_children_changed(win, "add");
    }

    return win;
}

void
a11y_window_destroy(struct a11y_window *win)
{
    if (win == NULL)
        return;

    emit_children_changed(win, "remove");
    window_unregister(win);

    tll_foreach(win->a11y->windows, it) {
        if (it->item == win) {
            tll_remove(win->a11y->windows, it);
            break;
        }
    }

    free(win);
}

/*
 * Bus connections
 */

static bool
fdm_bus(struct fdm *fdm, int fd, int events, void *data)
{
    /* Handled by fdm_hook(), which runs before each poll */
    return true;
}

static bool
fdm_pause(struct fdm *fdm, int fd, int events, void *data)
{
    struct a11y *a11y = data;

    uint64_t unused;
    if (read(fd, &unused, sizeof(unused)) < 0)
        return errno == EAGAIN;

    a11y->session.budget = a11y->atspi.budget = MAX_MESSAGES;
    return true;
}

static bool
connection_add(struct a11y *a11y, struct connection *conn, sd_bus *bus)
{
    /* sd-bus closes its FD when disconnected; FDM needs one that's still open */
    const int fd = fcntl(sd_bus_get_fd(bus), F_DUPFD_CLOEXEC, 3);
    if (fd < 0)
        return false;

    if (!fdm_add(a11y->fdm, fd, EPOLLIN, &fdm_bus, a11y)) {
        close(fd);
        return false;
    }

    *conn = (struct connection){
        .bus = bus, .fd = fd, .events = EPOLLIN, .budget = MAX_MESSAGES};
    return true;
}

static void
connection_close(struct a11y *a11y, struct connection *conn)
{
    if (conn->bus == NULL)
        return;

    fdm_del(a11y->fdm, conn->fd);
    sd_bus_close(conn->bus);
    sd_bus_unref(conn->bus);
    *conn = (struct connection){.fd = -1};
}

static bool
connection_dispatch(struct a11y *a11y, struct connection *conn)
{
    if (conn->bus == NULL)
        return true;

    int r = 0;
    bool blocked = false;

    while (conn->budget > 0) {
        /* Don't accept more requests when the replies aren't being read */
        blocked =
            write_queue_is_full(conn->bus) &&
            poll(&(struct pollfd){.fd = conn->fd, .events = POLLOUT}, 1, 0) == 0;

        if (blocked || (r = sd_bus_process(conn->bus, NULL)) <= 0)
            break;

        /* FDM only sees signals (e.g. SIGCHLD) when no FD is ready; a
         * busy bus must not prevent that */
        if (--conn->budget == 0) {
            timerfd_settime(
                a11y->pause_fd, 0,
                &(struct itimerspec){.it_value = {.tv_nsec = 1000000}}, NULL);
        }
    }

    if (r < 0) {
        LOG_WARN("D-Bus connection lost: %s", strerror(-r));
        return false;
    }

    int events = 0;
    if (conn->budget > 0) {
        if (!blocked)
            events |= EPOLLIN;

        if (blocked || (a11y->stale && conn == &a11y->atspi) ||
            (sd_bus_get_events(conn->bus) & POLLOUT))
        {
            events |= EPOLLOUT;
        }
    }

    if (events != conn->events) {
        fdm_event_add(a11y->fdm, conn->fd, events);
        fdm_event_del(a11y->fdm, conn->fd, conn->events & ~events);
        conn->events = events;
    }

    return true;
}

static void
atspi_disconnect(struct a11y *a11y)
{
    a11y->embedded = false;
    a11y->stale = false;

    tll_foreach(a11y->windows, it)
        window_unregister(it->item);
    node_unregister(&a11y->root);

    connection_close(a11y, &a11y->atspi);

    free(a11y->desktop_name);
    free(a11y->desktop_path);
    a11y->desktop_name = a11y->desktop_path = NULL;
}

static void
fdm_hook(struct fdm *fdm, void *data)
{
    struct a11y *a11y = data;

    /* May connect to, or disconnect from, the AT-SPI bus */
    if (!connection_dispatch(a11y, &a11y->session)) {
        atspi_disconnect(a11y);
        connection_close(a11y, &a11y->session);
    }

    if (a11y->stale && !write_queue_is_full(a11y->atspi.bus)) {
        a11y->stale = false;

        tll_foreach(a11y->windows, it) {
            if (it->item->stale)
                a11y_window_rendered(it->item);
        }
    }

    if (!connection_dispatch(a11y, &a11y->atspi))
        atspi_disconnect(a11y);
}

HANDLER(on_embedded)
{
    struct a11y *a11y = userdata;
    const char *name, *path;

    if (sd_bus_message_is_method_error(m, NULL) ||
        sd_bus_message_read(m, "(so)", &name, &path) < 0)
    {
        LOG_WARN("failed to register with the AT-SPI registry");
        return 0;
    }

    free(a11y->desktop_name);
    free(a11y->desktop_path);
    a11y->desktop_name = xstrdup(name);
    a11y->desktop_path = xstrdup(path);
    a11y->embedded = true;

    tll_foreach(a11y->windows, it) {
        node_text(&it->item->terminal);  /* Baseline for text events */
        a11y_window_focus_changed(it->item);
    }

    return 0;
}

static int
embed(struct a11y *a11y)
{
    return sd_bus_call_method_async(
        a11y->atspi.bus, NULL, "org.a11y.atspi.Registry",
        "/org/a11y/atspi/accessible/root", "org.a11y.atspi.Socket", "Embed",
        &on_embedded, a11y, "(so)", NODE_REF(a11y->atspi.bus, &a11y->root));
}

HANDLER(on_registry_owner_changed)
{
    struct a11y *a11y = userdata;
    const char *new_owner;

    int r = sd_bus_message_read(m, "sss", NULL, NULL, &new_owner);
    if (r < 0)
        return r;

    /* A restarted registry doesn't know about us */
    return new_owner[0] != '\0' && a11y->embedded ? embed(a11y) : 0;
}

HANDLER(on_connected)
{
    struct a11y *a11y = userdata;

    int r = sd_bus_add_match_async(
        a11y->atspi.bus, NULL,
        "type='signal',sender='org.freedesktop.DBus',"
        "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
        "arg0='org.a11y.atspi.Registry'",
        &on_registry_owner_changed, NULL, a11y);

    return r < 0 ? r : embed(a11y);
}

static void
atspi_connect(struct a11y *a11y, const char *address)
{
    sd_bus *bus = NULL;
    int r = sd_bus_new(&bus);

    if (r >= 0)
        r = sd_bus_set_address(bus, address);
    if (r >= 0)
        r = sd_bus_set_bus_client(bus, true);
    if (r >= 0)
        r = sd_bus_set_connected_signal(bus, true);
    if (r >= 0) {
        r = sd_bus_match_signal_async(
            bus, NULL, "org.freedesktop.DBus.Local", NULL,
            "org.freedesktop.DBus.Local", "Connected",
            &on_connected, NULL, a11y);
    }
    if (r >= 0)
        r = sd_bus_start(bus);

    if (r < 0 || !connection_add(a11y, &a11y->atspi, bus)) {
        LOG_ERR("failed to connect to the AT-SPI bus: %s", address);
        sd_bus_unref(bus);
        return;
    }

    struct node *root = &a11y->root;
    bool success =
        node_add(root, 0, root->path, "org.a11y.atspi.Accessible",
                 accessible_vtable, root) &&
        node_add(root, 1, root->path, "org.a11y.atspi.Application",
                 application_vtable, a11y) &&
        node_add(root, 2, "/org/a11y/atspi/cache", "org.a11y.atspi.Cache",
                 cache_vtable, a11y);

    tll_foreach(a11y->windows, it)
        success = success && window_register(it->item);

    if (!success)
        atspi_disconnect(a11y);
}

HANDLER(on_address)
{
    struct a11y *a11y = userdata;
    const char *address;

    if (sd_bus_message_is_method_error(m, NULL) ||
        sd_bus_message_read(m, "s", &address) < 0)
    {
        LOG_WARN("failed to get the address of the AT-SPI bus");
        return 0;
    }

    /* May have been disabled while waiting for the reply */
    if (a11y->enabled && a11y->atspi.bus == NULL)
        atspi_connect(a11y, address);
    return 0;
}

HANDLER(on_status)
{
    struct a11y *a11y = userdata;
    int enabled = false;

    /* An error means there's no accessibility service running */
    if (!sd_bus_message_is_method_error(m, NULL) &&
        sd_bus_message_read(m, "v", "b", &enabled) < 0)
    {
        enabled = false;
    }

    a11y->enabled = enabled;

    if (!enabled) {
        atspi_disconnect(a11y);
        return 0;
    }

    if (a11y->atspi.bus != NULL)
        return 0;

    return sd_bus_call_method_async(
        a11y->session.bus, NULL, "org.a11y.Bus", "/org/a11y/bus",
        "org.a11y.Bus", "GetAddress", &on_address, a11y, "");
}

/* Called on startup, and when the status may have changed */
HANDLER(query_status)
{
    struct a11y *a11y = userdata;
    sd_bus_message *call = NULL;

    int r = sd_bus_message_new_method_call(
        a11y->session.bus, &call, "org.a11y.Bus", "/org/a11y/bus",
        "org.freedesktop.DBus.Properties", "Get");

    /* Don't start the accessibility service just to ask if it's enabled */
    if (r >= 0)
        r = sd_bus_message_set_auto_start(call, false);
    if (r >= 0)
        r = sd_bus_message_append(call, "ss", "org.a11y.Status", "IsEnabled");
    if (r >= 0) {
        r = sd_bus_call_async(
            a11y->session.bus, NULL, call, &on_status, a11y, 0);
    }

    sd_bus_message_unref(call);
    return r < 0 ? r : 0;
}

struct a11y *
a11y_init(struct fdm *fdm)
{
    struct a11y *a11y = xcalloc(1, sizeof(*a11y));
    a11y->fdm = fdm;
    a11y->session.fd = a11y->atspi.fd = a11y->pause_fd = -1;
    a11y->root = (struct node){.type = NODE_APPLICATION, .a11y = a11y};
    xsnprintf(a11y->root.path, sizeof(a11y->root.path), PATH_PREFIX "root");

    sd_bus *bus = NULL;
    int r = sd_bus_open_user(&bus);

    if (r < 0) {
        LOG_INFO("no session bus; accessibility disabled");
        free(a11y);
        return NULL;
    }

    if (!connection_add(a11y, &a11y->session, bus)) {
        sd_bus_unref(bus);
        free(a11y);
        return NULL;
    }

    /* The service may be started, or restarted, at any time */
    if (!fdm_hook_add(fdm, &fdm_hook, a11y, FDM_HOOK_PRIORITY_LOW) ||
        (a11y->pause_fd = timerfd_create(
            CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)) < 0 ||
        !fdm_add(fdm, a11y->pause_fd, EPOLLIN, &fdm_pause, a11y) ||
        sd_bus_match_signal_async(
            bus, NULL, "org.a11y.Bus", "/org/a11y/bus",
            "org.freedesktop.DBus.Properties", "PropertiesChanged",
            &query_status, NULL, a11y) < 0 ||
        sd_bus_add_match_async(
            bus, NULL,
            "type='signal',sender='org.freedesktop.DBus',"
            "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
            "arg0='org.a11y.Bus'",
            &query_status, NULL, a11y) < 0 ||
        query_status(NULL, a11y, NULL) < 0)
    {
        LOG_ERR("failed to watch the accessibility status");
        a11y_destroy(a11y);
        return NULL;
    }

    return a11y;
}

void
a11y_destroy(struct a11y *a11y)
{
    if (a11y == NULL)
        return;

    fdm_hook_del(a11y->fdm, &fdm_hook, FDM_HOOK_PRIORITY_LOW);
    atspi_disconnect(a11y);
    connection_close(a11y, &a11y->session);
    fdm_del(a11y->fdm, a11y->pause_fd);
    tll_free(a11y->windows);
    free(a11y);
}
