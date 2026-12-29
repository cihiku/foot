#include "dnd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

#define LOG_MODULE "dnd"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "base64.h"
#include "fdm.h"
#include "macros.h"
#include "render.h"
#include "selection.h"
#include "terminal.h"
#include "util.h"
#include "wayland.h"
#include "xmalloc.h"

/* The protocol requires at least 64MB for data; the others are ours */
static const size_t max_data = 64 * 1024 * 1024;
static const size_t max_text = 1024 * 1024;
static const size_t max_mimes = 256;
static const size_t max_requests = 16;

struct metadata {
    char t;
    int m, i, o, x, y, X, Y;
};

struct data {
    uint8_t *bytes;
    size_t len;
    size_t size;
};

struct mime {
    char *type;
    struct data data;
    bool have_data;
    tll(int) fds;  /* Waiting for the client to provide the data */
};

struct request {
    struct terminal *term;
    int idx;
    int fd;
    struct data data;
};

struct icon {
    struct data text;
    int opacity;
};

struct dnd {
    /* Escape sequence being received, possibly in several chunks */
    struct {
        bool more;
        struct metadata meta;
        struct data text;
        uint32_t bits;  /* Undecoded base64 */
        int bit_count;
    } rx;

    struct {
        bool enabled;
        int id;
        struct seat *seat;  /* Non-NULL while hovering, and after a drop */
        struct wl_data_offer *offer;  /* Non-NULL after a drop */
        uint32_t serial;
        char *mimes;
        int x, y;
        tll(struct request *) requests;
    } drop;

    struct {
        bool enabled;
        int id;
        enum {
            DRAG_NONE,
            DRAG_PRESSED,  /* Button pressed, but not (yet) moved */
            DRAG_GESTURE,  /* Client has been told about the drag gesture */
            DRAG_OFFERED,  /* Client is sending us data and icons */
            DRAG_STARTED,
        } state;
        struct seat *seat;
        uint32_t serial;
        int x, y;
        int ops;
        struct mime *mimes;
        size_t mime_count;
        struct icon icons[8];
        struct wl_data_source *source;
        struct wayl_sub_surface surf;
    } drag;
};

static bool
data_append(struct data *data, const void *bytes, size_t len, size_t max)
{
    if (len > max - data->len)
        return false;

    /* Always NUL terminated */
    if (data->len + len + 1 > data->size) {
        data->size = 2 * (data->len + len + 1);
        data->bytes = xrealloc(data->bytes, data->size);
    }

    memcpy(&data->bytes[data->len], bytes, len);
    data->len += len;
    data->bytes[data->len] = '\0';
    return true;
}

static void
data_free(struct data *data)
{
    free(data->bytes);
    *data = (struct data){0};
}

static void PRINTF(4)
reply(struct terminal *term, int id, const char *payload, const char *fmt, ...)
{
    char meta[128];
    va_list va;
    va_start(va, fmt);
    size_t n = vsnprintf(meta, sizeof(meta), fmt, va);
    va_end(va);

    xassert(n < sizeof(meta));

    if (id != 0)
        snprintf(&meta[n], sizeof(meta) - n, ":i=%d", id);

    size_t left = strlen(payload);
    do {
        const size_t len = min(left, 4096);
        left -= len;

        char *s = xasprintf(
            "\033]72;%s%s;%.*s\033\\", meta, left > 0 ? ":m=1" : "",
            (int)len, payload);
        term_to_slave(term, s, strlen(s));
        free(s);

        payload += len;
    } while (left > 0);
}

/*
 * Drops
 */

static void
drop_reset(struct terminal *term)
{
    struct dnd *dnd = term->dnd;

    tll_foreach(dnd->drop.requests, it) {
        fdm_del(term->fdm, it->item->fd);
        data_free(&it->item->data);
        free(it->item);
        tll_remove(dnd->drop.requests, it);
    }

    if (dnd->drop.offer != NULL)
        wl_data_offer_destroy(dnd->drop.offer);
    free(dnd->drop.mimes);

    dnd->drop.offer = NULL;
    dnd->drop.mimes = NULL;
    dnd->drop.seat = NULL;
}

static void
drop_error(struct terminal *term, int idx, const char *error)
{
    reply(term, term->dnd->drop.id, error, "t=R:x=%d", idx);
    drop_reset(term);
}

static void
drop_event(struct terminal *term, char type)
{
    const struct dnd *dnd = term->dnd;
    const int ops = dnd->drop.seat->clipboard.source_actions &
        (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
         WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);

    /*
     * The protocol only requires the MIME list in the first move
     * event, but kitty includes it in all of them, and clients
     * (e.g. yazi) depend on it.
     */
    reply(term, dnd->drop.id, dnd->drop.mimes, "t=%c:x=%d:y=%d:X=%d:Y=%d:o=%d",
          type,
          min(dnd->drop.x / term->cell_width, term->cols - 1),
          min(dnd->drop.y / term->cell_height, term->rows - 1),
          dnd->drop.x, dnd->drop.y, ops);
}

/* Returns the terminal 'seat' is currently dragging something over */
static struct terminal *
drop_hovered(const struct seat *seat)
{
    tll_foreach(seat->wayl->terms, it) {
        const struct dnd *dnd = it->item->dnd;
        if (dnd != NULL && dnd->drop.seat == seat && dnd->drop.offer == NULL)
            return it->item;
    }
    return NULL;
}

bool
dnd_drop_enter(struct terminal *term, struct seat *seat, uint32_t serial,
               wl_fixed_t x, wl_fixed_t y)
{
    struct dnd *dnd = term->dnd;
    if (dnd == NULL || !dnd->drop.enabled || seat->clipboard.mimes == NULL)
        return false;

    /* The client may not have finished the last drop */
    drop_reset(term);

    dnd->drop.seat = seat;
    dnd->drop.serial = serial;
    dnd->drop.mimes = xstrdup(seat->clipboard.mimes);

    /* Rejected until the client says otherwise */
    wl_data_offer_accept(seat->clipboard.data_offer, serial, NULL);
    wl_data_offer_set_actions(
        seat->clipboard.data_offer,
        WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
        WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);

    dnd_drop_motion(seat, x, y);
    return true;
}

void
dnd_drop_motion(struct seat *seat, wl_fixed_t x, wl_fixed_t y)
{
    struct terminal *term = drop_hovered(seat);
    if (term == NULL)
        return;

    struct dnd *dnd = term->dnd;
    dnd->drop.x = max(0, (int)(wl_fixed_to_double(x) * term->scale) - term->margins.left);
    dnd->drop.y = max(0, (int)(wl_fixed_to_double(y) * term->scale) - term->margins.top);

    /* Skip events the client is too slow to read */
    if (tll_length(term->ptmx_buffers) == 0)
        drop_event(term, 'm');
}

void
dnd_drop_leave(struct seat *seat)
{
    struct terminal *term = drop_hovered(seat);
    if (term == NULL)
        return;

    reply(term, term->dnd->drop.id, "", "t=m:x=-1:y=-1");
    drop_reset(term);
}

bool
dnd_drop(struct seat *seat)
{
    struct terminal *term = drop_hovered(seat);
    if (term == NULL)
        return false;

    drop_event(term, 'M');

    /* Ours, until the client is done with it */
    term->dnd->drop.offer = seat->clipboard.data_offer;
    seat->clipboard.data_offer = NULL;
    return true;
}

/* Client accepts, or rejects, what is currently being dragged over it */
static void
drop_accept(struct terminal *term, int op, char *mimes)
{
    const struct dnd *dnd = term->dnd;
    if (dnd->drop.seat == NULL || dnd->drop.offer != NULL)
        return;

    struct wl_data_offer *offer = dnd->drop.seat->clipboard.data_offer;
    char *list = xstrdup(mimes[0] != '\0' ? mimes : dnd->drop.mimes);
    const char *wanted = strtok(list, " ");

    if (op < 1 || op > 3 || wanted == NULL) {
        op = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        wanted = NULL;
    }

    wl_data_offer_accept(offer, dnd->drop.serial, wanted);
    wl_data_offer_set_actions(
        offer, op, op == 3 ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : op);
    free(list);
}

static bool
fdm_drop_receive(struct fdm *fdm, int fd, int events, void *data)
{
    struct request *req = data;
    struct terminal *term = req->term;
    struct dnd *dnd = term->dnd;

    uint8_t buf[32768];
    ssize_t count = read(fd, buf, sizeof(buf));

    if (count < 0) {
        if (errno != EAGAIN && errno != EINTR)
            drop_error(term, req->idx, "EIO");
        return true;
    }

    if (count > 0) {
        if (!data_append(&req->data, buf, count, max_data))
            drop_error(term, req->idx, "EFBIG");
        return true;
    }

    for (size_t ofs = 0; ofs < req->data.len; ofs += 3072) {
        const size_t len = min(req->data.len - ofs, 3072);
        const size_t tail = len % 3;

        char last[5] = {0};
        if (tail > 0)
            base64_encode_final(&req->data.bytes[ofs + len - tail], tail, last);

        char *encoded = base64_encode(&req->data.bytes[ofs], len - tail);
        char *payload = xstrjoin(encoded, last);
        reply(term, dnd->drop.id, payload, "t=r:x=%d:m=1", req->idx);
        free(payload);
        free(encoded);
    }
    reply(term, dnd->drop.id, "", "t=r:x=%d:m=0", req->idx);

    fdm_del(fdm, fd);
    tll_foreach(dnd->drop.requests, it) {
        if (it->item == req) {
            tll_remove(dnd->drop.requests, it);
            break;
        }
    }
    data_free(&req->data);
    free(req);
    return true;
}

/* Client wants data, or is done */
static void
drop_request(struct terminal *term, const struct metadata *meta)
{
    struct dnd *dnd = term->dnd;
    const int idx = meta->x;

    if (dnd->drop.offer == NULL) {
        if (idx != 0)
            reply(term, dnd->drop.id, "EPERM", "t=R:x=%d", idx);
        return;
    }

    if (idx == 0) {
        if (meta->o != 0)
            wl_data_offer_finish(dnd->drop.offer);
        drop_reset(term);
        return;
    }

    if (meta->y != 0 || meta->Y != 0) {
        /* Remote files */
        drop_error(term, idx, "EINVAL");
        return;
    }

    if (tll_length(dnd->drop.requests) >= max_requests) {
        drop_error(term, idx, "EMFILE");
        return;
    }

    char *mimes = xstrdup(dnd->drop.mimes);
    const char *mime = strtok(mimes, " ");
    for (int i = 1; i < idx && mime != NULL; i++)
        mime = strtok(NULL, " ");

    int fds[2];
    if (idx < 0 || mime == NULL)
        drop_error(term, idx, "ENOENT");
    else if (pipe2(fds, O_CLOEXEC) < 0) {
        LOG_ERRNO("failed to create pipe");
        drop_error(term, idx, "EIO");
    } else {
        struct request *req = xmalloc(sizeof(*req));
        *req = (struct request){.term = term, .idx = idx, .fd = fds[0]};
        tll_push_back(dnd->drop.requests, req);

        wl_data_offer_receive(dnd->drop.offer, mime, fds[1]);
        close(fds[1]);

        if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0 ||
            !fdm_add(term->fdm, fds[0], EPOLLIN, &fdm_drop_receive, req))
        {
            drop_error(term, idx, "EIO");
        }
    }

    free(mimes);
}

/*
 * Drags
 */

static void
drag_reset(struct terminal *term)
{
    struct dnd *dnd = term->dnd;

    if (dnd->drag.source != NULL)
        wl_data_source_destroy(dnd->drag.source);
    dnd->drag.source = NULL;

    wayl_win_subsurface_destroy(&dnd->drag.surf);

    for (size_t i = 0; i < dnd->drag.mime_count; i++) {
        struct mime *mime = &dnd->drag.mimes[i];
        tll_foreach(mime->fds, it) {
            close(it->item);
            tll_remove(mime->fds, it);
        }
        data_free(&mime->data);
        free(mime->type);
    }
    free(dnd->drag.mimes);
    dnd->drag.mimes = NULL;
    dnd->drag.mime_count = 0;

    for (size_t i = 0; i < ALEN(dnd->drag.icons); i++)
        data_free(&dnd->drag.icons[i].text);

    dnd->drag.seat = NULL;
    dnd->drag.state = DRAG_NONE;
}

static void
drag_error(struct terminal *term, const char *error)
{
    reply(term, term->dnd->drag.id, error, "t=E");
    drag_reset(term);
}

static void
drag_end(struct terminal *term, bool canceled)
{
    reply(term, term->dnd->drag.id, "", "t=e:x=4:y=%d", canceled);
    drag_reset(term);
}

void
dnd_button(struct terminal *term, struct seat *seat, uint32_t serial, bool pressed)
{
    struct dnd *dnd = term->dnd;
    if (dnd == NULL || !dnd->drag.enabled ||
        (dnd->drag.seat != NULL && dnd->drag.seat != seat))
    {
        return;
    }

    if (dnd->drag.state == DRAG_STARTED) {
        /* The compositor owns the pointer during a drag, and thus we
         * only get a press event if it never started the drag */
        if (!pressed)
            return;
        drag_end(term, true);
    }

    drag_reset(term);

    if (pressed) {
        dnd->drag.state = DRAG_PRESSED;
        dnd->drag.seat = seat;
        dnd->drag.serial = serial;
        dnd->drag.x = seat->mouse.x;
        dnd->drag.y = seat->mouse.y;
    }
}

void
dnd_motion(struct terminal *term, struct seat *seat)
{
    struct dnd *dnd = term->dnd;
    if (dnd == NULL || dnd->drag.state != DRAG_PRESSED || dnd->drag.seat != seat)
        return;

    const int threshold = 8 * term->scale;
    if (abs(seat->mouse.x - dnd->drag.x) < threshold &&
        abs(seat->mouse.y - dnd->drag.y) < threshold)
    {
        return;
    }

    if (term->selection.ongoing)
        selection_cancel(term);

    const int x = max(0, dnd->drag.x - term->margins.left);
    const int y = max(0, dnd->drag.y - term->margins.top);

    dnd->drag.state = DRAG_GESTURE;
    reply(term, dnd->drag.id, "", "t=o:x=%d:y=%d:X=%d:Y=%d",
          min(x / term->cell_width, term->cols - 1),
          min(y / term->cell_height, term->rows - 1), x, y);
}

static struct mime *
drag_mime(struct dnd *dnd, int idx)
{
    return idx >= 0 && (size_t)idx < dnd->drag.mime_count
        ? &dnd->drag.mimes[idx] : NULL;
}

static void
source_target(void *data, struct wl_data_source *source, const char *mime_type)
{
    struct terminal *term = data;
    struct dnd *dnd = term->dnd;

    for (size_t i = 0; mime_type != NULL && i < dnd->drag.mime_count; i++) {
        if (streq(dnd->drag.mimes[i].type, mime_type)) {
            reply(term, dnd->drag.id, "", "t=e:x=1:y=%zu", i);
            break;
        }
    }
}

static void
source_send(void *data, struct wl_data_source *source, const char *mime_type, int fd)
{
    struct terminal *term = data;
    struct dnd *dnd = term->dnd;

    for (size_t i = 0; i < dnd->drag.mime_count; i++) {
        struct mime *mime = &dnd->drag.mimes[i];
        if (!streq(mime->type, mime_type))
            continue;

        if (mime->have_data) {
            selection_send(
                term->fdm, fd, (const char *)mime->data.bytes, mime->data.len,
                "drag-and-drop");
        } else {
            if (tll_length(mime->fds) == 0)
                reply(term, dnd->drag.id, "", "t=e:x=5:y=%zu", i);
            tll_push_back(mime->fds, fd);
        }
        return;
    }

    close(fd);
}

static void
source_cancelled(void *data, struct wl_data_source *source)
{
    drag_end(data, true);
}

static void
source_dropped(void *data, struct wl_data_source *source)
{
    struct terminal *term = data;
    reply(term, term->dnd->drag.id, "", "t=e:x=3");
}

static void
source_finished(void *data, struct wl_data_source *source)
{
    drag_end(data, false);
}

static void
source_action(void *data, struct wl_data_source *source, uint32_t action)
{
    struct terminal *term = data;
    reply(term, term->dnd->drag.id, "", "t=e:x=2:o=%u", action);
}

static const struct wl_data_source_listener source_listener = {
    .target = &source_target,
    .send = &source_send,
    .cancelled = &source_cancelled,
    .dnd_drop_performed = &source_dropped,
    .dnd_finished = &source_finished,
    .action = &source_action,
};

static void
drag_offer(struct terminal *term, int ops, char *mimes)
{
    struct dnd *dnd = term->dnd;

    if (dnd->drag.state != DRAG_GESTURE) {
        /* Typically, the button has already been released */
        reply(term, dnd->drag.id, "EPERM", "t=E");
        return;
    }

    for (const char *type = strtok(mimes, " "); type != NULL; type = strtok(NULL, " ")) {
        if (dnd->drag.mime_count >= max_mimes) {
            drag_error(term, "EFBIG");
            return;
        }

        dnd->drag.mimes = xreallocarray(
            dnd->drag.mimes, dnd->drag.mime_count + 1, sizeof(dnd->drag.mimes[0]));
        dnd->drag.mimes[dnd->drag.mime_count++] = (struct mime){
            .type = xstrdup(type), .fds = tll_init()};
    }

    if (dnd->drag.mime_count == 0 || ops < 1 || ops > 3) {
        drag_error(term, "EINVAL");
        return;
    }

    dnd->drag.ops = ops;
    dnd->drag.state = DRAG_OFFERED;
}

static void
drag_set_icon(struct terminal *term, int idx)
{
    struct dnd *dnd = term->dnd;
    if (dnd->drag.state != DRAG_STARTED)
        return;

    if (idx < 0 || idx >= (int)ALEN(dnd->drag.icons) ||
        dnd->drag.icons[idx].text.len == 0)
    {
        wl_surface_attach(dnd->drag.surf.surface.surf, NULL, 0, 0);
        wl_surface_commit(dnd->drag.surf.surface.surf);
        return;
    }

    const struct icon *icon = &dnd->drag.icons[idx];
    render_drag_icon(
        term, &dnd->drag.surf, (const char *)icon->text.bytes,
        max(0, min(icon->opacity, 1024)) * 255 / 1024);
}

static void
drag_start(struct terminal *term)
{
    struct dnd *dnd = term->dnd;
    struct wayland *wayl = term->wl;

    if (dnd->drag.state != DRAG_OFFERED) {
        reply(term, dnd->drag.id, "EPERM", "t=E");
        return;
    }

    dnd->drag.source =
        wl_data_device_manager_create_data_source(wayl->data_device_manager);
    dnd->drag.surf.surface.surf = wl_compositor_create_surface(wayl->compositor);

    if (dnd->drag.source == NULL || dnd->drag.surf.surface.surf == NULL) {
        drag_error(term, "EIO");
        return;
    }

    if (wayl->viewporter != NULL) {
        dnd->drag.surf.surface.viewport = wp_viewporter_get_viewport(
            wayl->viewporter, dnd->drag.surf.surface.surf);
    }

    for (size_t i = 0; i < dnd->drag.mime_count; i++)
        wl_data_source_offer(dnd->drag.source, dnd->drag.mimes[i].type);

    wl_data_source_set_actions(dnd->drag.source, dnd->drag.ops);
    wl_data_source_add_listener(dnd->drag.source, &source_listener, term);
    wl_data_device_start_drag(
        dnd->drag.seat->data_device, dnd->drag.source,
        term->window->surface.surf, dnd->drag.surf.surface.surf,
        dnd->drag.serial);

    dnd->drag.state = DRAG_STARTED;
    reply(term, dnd->drag.id, "OK", "t=E");
    drag_set_icon(term, 0);
}

/* Client-side error, or cancellation */
static void
drag_client_error(struct terminal *term, int idx)
{
    struct dnd *dnd = term->dnd;

    if (idx == -1) {
        drag_reset(term);
        return;
    }

    struct mime *mime = drag_mime(dnd, idx);
    if (mime == NULL)
        return;

    tll_foreach(mime->fds, it) {
        close(it->item);
        tll_remove(mime->fds, it);
    }
}

/*
 * Escape sequences
 */

static struct metadata
parse_metadata(char *string)
{
    struct metadata meta = {.t = 'a'};

    for (char *key = strtok(string, ":"); key != NULL; key = strtok(NULL, ":")) {
        if (key[0] == '\0' || key[1] != '=')
            continue;

        const char *value = &key[2];
        const int num = strtol(value, NULL, 10);

        switch (key[0]) {
        case 't': meta.t = value[0]; break;
        case 'm': meta.m = num; break;
        case 'i': meta.i = num; break;
        case 'o': meta.o = num; break;
        case 'x': meta.x = num; break;
        case 'y': meta.y = num; break;
        case 'X': meta.X = num; break;
        case 'Y': meta.Y = num; break;
        }
    }

    return meta;
}

/* Decodes a chunk; both padding, and chunk alignment is optional */
static bool
decode_base64(struct dnd *dnd, struct data *out, const char *in)
{
    for (; *in != '\0'; in++) {
        uint32_t v;

        if (*in >= 'A' && *in <= 'Z')
            v = *in - 'A';
        else if (*in >= 'a' && *in <= 'z')
            v = *in - 'a' + 26;
        else if (*in >= '0' && *in <= '9')
            v = *in - '0' + 52;
        else if (*in == '+')
            v = 62;
        else if (*in == '/')
            v = 63;
        else {
            dnd->rx.bit_count = 0;
            continue;
        }

        dnd->rx.bits = dnd->rx.bits << 6 | v;
        dnd->rx.bit_count += 6;

        if (dnd->rx.bit_count >= 8) {
            dnd->rx.bit_count -= 8;
            const uint8_t byte = dnd->rx.bits >> dnd->rx.bit_count;
            if (!data_append(out, &byte, 1, max_data))
                return false;
        }
    }

    return true;
}

/* Data sent ahead of the drag being started; for a MIME type, or an icon */
static void
drag_present(struct terminal *term, const struct metadata *meta, const char *payload)
{
    struct dnd *dnd = term->dnd;
    if (dnd->drag.state != DRAG_OFFERED)
        return;

    struct data *out = NULL;

    if (meta->x >= 0) {
        struct mime *mime = drag_mime(dnd, meta->x);
        if (mime != NULL) {
            mime->have_data = true;
            out = &mime->data;
        }
    } else if (meta->x >= -(int)ALEN(dnd->drag.icons) && meta->y == 0) {
        struct icon *icon = &dnd->drag.icons[-meta->x - 1];
        icon->opacity = meta->o;
        out = &icon->text;
    }

    if (out != NULL && !decode_base64(dnd, out, payload))
        drag_error(term, "EFBIG");
}

/* Data requested by the drop target, that wasn't sent ahead of time */
static void
drag_data(struct terminal *term, const struct metadata *meta, const char *payload)
{
    struct dnd *dnd = term->dnd;

    if (dnd->drag.state != DRAG_STARTED) {
        if (dnd->drag.state == DRAG_GESTURE || dnd->drag.state == DRAG_OFFERED)
            drag_error(term, "EINVAL");
        return;
    }

    struct mime *mime = drag_mime(dnd, meta->y);
    if (mime == NULL || mime->have_data)
        return;

    if (!decode_base64(dnd, &mime->data, payload)) {
        drag_error(term, "EFBIG");
        return;
    }

    if (dnd->rx.more || payload[0] != '\0')
        return;

    mime->have_data = true;
    tll_foreach(mime->fds, it) {
        selection_send(
            term->fdm, it->item, (const char *)mime->data.bytes, mime->data.len,
            "drag-and-drop");
        tll_remove(mime->fds, it);
    }
}

void
dnd_osc(struct terminal *term, char *string)
{
    if (term->dnd == NULL)
        term->dnd = xcalloc(1, sizeof(*term->dnd));

    struct dnd *dnd = term->dnd;
    char *payload = strchr(string, ';');
    if (payload != NULL)
        *payload++ = '\0';
    else
        payload = &string[strlen(string)];

    struct metadata meta = parse_metadata(string);

    if (meta.t == 'q') {
        reply(term, meta.i, "", "t=q");
        return;
    }

    /* Metadata from the first chunk applies to all of them */
    const bool more = meta.m == 1;
    if (dnd->rx.more)
        meta = dnd->rx.meta;
    else
        dnd->rx.bit_count = 0;
    dnd->rx.meta = meta;
    dnd->rx.more = more;

    switch (meta.t) {
    case 'p': drag_present(term, &meta, payload); return;
    case 'e': drag_data(term, &meta, payload); return;
    }

    if (!data_append(&dnd->rx.text, payload, strlen(payload), max_text)) {
        LOG_WARN("OSC-72: too much data, ignoring");
        data_free(&dnd->rx.text);
        dnd->rx.more = false;
        return;
    }

    if (more)
        return;

    char *text = (char *)dnd->rx.text.bytes;

    switch (meta.t) {
    case 'a':
        dnd->drop.enabled = true;
        dnd->drop.id = meta.i;
        break;

    case 'A':
        dnd->drop.enabled = false;
        drop_accept(term, 0, text);
        drop_reset(term);
        break;

    case 'm': drop_accept(term, meta.o, text); break;
    case 'r': drop_request(term, &meta); break;

    case 'o':
        if (meta.x == 1) {
            dnd->drag.enabled = true;
            dnd->drag.id = meta.i;
        } else if (meta.x == 2) {
            dnd->drag.enabled = false;
            drag_reset(term);
        } else
            drag_offer(term, meta.o, text);
        break;

    case 'P':
        if (meta.x == -1)
            drag_start(term);
        else
            drag_set_icon(term, meta.x);
        break;

    case 'E': drag_client_error(term, meta.y); break;
    }

    data_free(&dnd->rx.text);
}

void
dnd_reset(struct terminal *term)
{
    if (term->dnd == NULL)
        return;

    drop_reset(term);
    drag_reset(term);
    data_free(&term->dnd->rx.text);
    *term->dnd = (struct dnd){0};
}

void
dnd_destroy(struct terminal *term)
{
    dnd_reset(term);
    free(term->dnd);
    term->dnd = NULL;
}

void
dnd_seat_destroy(struct seat *seat)
{
    tll_foreach(seat->wayl->terms, it) {
        struct terminal *term = it->item;
        if (term->dnd == NULL)
            continue;
        if (term->dnd->drop.seat == seat)
            drop_reset(term);
        if (term->dnd->drag.seat == seat)
            drag_reset(term);
    }
}
