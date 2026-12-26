// Linux window file drop and drag-out for pkg/ui (Wayland wl_data_device + X11 XDND).
// Included from shell_linux.c after the Wayland and X11 backends.
#include "shell_linux.h"

#if UI_LINUX_HAS_SHELL

#define DROP_URI_MIME "text/uri-list"
#define DROP_MAX_BYTES (4u * 1024u * 1024u)
#define XDND_VERSION 5u

typedef struct DropBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
} DropBuf;

typedef struct X11DropState {
    const LinuxShell *owner;
    xcb_atom_t xdnd_aware;
    xcb_atom_t xdnd_enter;
    xcb_atom_t xdnd_position;
    xcb_atom_t xdnd_status;
    xcb_atom_t xdnd_leave;
    xcb_atom_t xdnd_drop;
    xcb_atom_t xdnd_finished;
    xcb_atom_t xdnd_selection;
    xcb_atom_t xdnd_action_copy;
    xcb_atom_t xdnd_type_list;
    xcb_atom_t uri_list;
    xcb_atom_t prop;
    xcb_window_t source;
    uint32_t version;
    bool uri_ok;
    bool dropping;
    uint8_t *drag_uris;
    size_t drag_len;
    bool dragging;
    xcb_window_t drag_target;
    uint32_t drag_version;
} X11DropState;

static pthread_mutex_t g_drop_mu = PTHREAD_MUTEX_INITIALIZER;
static X11DropState g_x11_drop[UI_MAX_WINDOWS];

static bool drop_buf_reserve(DropBuf *b, size_t need) {
    if (need <= b->cap) return true;
    size_t ncap = b->cap == 0u ? 256u : b->cap;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) return false;
        ncap *= 2u;
    }
    uint8_t *n = (uint8_t *)realloc(b->data, ncap);
    if (!n) return false;
    b->data = n;
    b->cap = ncap;
    return true;
}

static bool drop_buf_append(DropBuf *b, const void *src, size_t n) {
    if (n == 0u) return true;
    if (!src || b->len > SIZE_MAX - n) return false;
    if (!drop_buf_reserve(b, b->len + n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

static void drop_buf_free(DropBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

static int drop_hex(uint8_t b) {
    if (b >= '0' && b <= '9') return (int)(b - '0');
    if (b >= 'A' && b <= 'F') return (int)(b - 'A' + 10);
    if (b >= 'a' && b <= 'f') return (int)(b - 'a' + 10);
    return -1;
}

static bool drop_unreserved(uint8_t b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')
        || b == '-' || b == '.' || b == '_' || b == '~' || b == '/';
}

static bool drop_append_file_uri(DropBuf *out, const uint8_t *path, size_t len) {
    if (!path || len == 0u || path[0] != '/') return false;
    if (!drop_buf_append(out, "file://", 7u)) return false;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = path[i];
        if (drop_unreserved(b)) {
            if (!drop_buf_append(out, &b, 1u)) return false;
        } else {
            uint8_t enc[3] = { '%', (uint8_t)hex[b >> 4u], (uint8_t)hex[b & 0x0fu] };
            if (!drop_buf_append(out, enc, 3u)) return false;
        }
    }
    return drop_buf_append(out, "\r\n", 2u);
}

static bool drop_decode_file_uri(const uint8_t *uri, size_t len, DropBuf *path) {
    if (!uri || len < 8u || memcmp(uri, "file://", 7u) != 0) return false;
    size_t i = 7u;
    if (len >= 16u && memcmp(uri + 7u, "localhost", 9u) == 0 && (len == 16u || uri[16] == '/')) {
        i = 16u;
    }
    if (i >= len || uri[i] != '/') return false;
    path->len = 0u;
    while (i < len) {
        uint8_t b = uri[i];
        if (b == '%') {
            if (i + 2u >= len) return false;
            int hi = drop_hex(uri[i + 1u]);
            int lo = drop_hex(uri[i + 2u]);
            if (hi < 0 || lo < 0) return false;
            uint8_t dec = (uint8_t)((hi << 4) | lo);
            if (dec == 0u) return false;
            if (!drop_buf_append(path, &dec, 1u)) return false;
            i += 3u;
        } else {
            if (b == 0u) return false;
            if (!drop_buf_append(path, &b, 1u)) return false;
            i++;
        }
    }
    return path->len > 0u && path->data[0] == '/';
}

static bool drop_uri_list_to_nul(const uint8_t *list, size_t len, DropBuf *out) {
    size_t i = 0u;
    while (i < len) {
        while (i < len && (list[i] == '\n' || list[i] == '\r')) i++;
        if (i >= len) break;
        if (list[i] == '#') {
            while (i < len && list[i] != '\n') i++;
            continue;
        }
        size_t start = i;
        while (i < len && list[i] != '\n' && list[i] != '\r') i++;
        DropBuf path = { 0 };
        if (!drop_decode_file_uri(list + start, i - start, &path)) {
            drop_buf_free(&path);
            continue;
        }
        if (out->len > 0u && !drop_buf_append(out, "\0", 1u)) {
            drop_buf_free(&path);
            return false;
        }
        if (!drop_buf_append(out, path.data, path.len)) {
            drop_buf_free(&path);
            return false;
        }
        drop_buf_free(&path);
        if (out->len > DROP_MAX_BYTES) return false;
    }
    return out->len > 0u;
}

static bool drop_nul_to_uri_list(const uint8_t *paths, size_t len, DropBuf *out) {
    if (!paths || len == 0u || len > DROP_MAX_BYTES) return false;
    size_t start = 0u;
    while (start <= len) {
        const uint8_t *nul = (start < len) ? (const uint8_t *)memchr(paths + start, 0, len - start) : NULL;
        size_t end = nul ? (size_t)(nul - paths) : len;
        size_t seg = end - start;
        if (seg == 0u || paths[start] != '/') return false;
        if (!drop_append_file_uri(out, paths + start, seg)) return false;
        if (end == len) break;
        start = end + 1u;
    }
    return out->len > 0u;
}

UI_LINUX_INTERNAL void linux_drop_store(LinuxShell *s, const uint8_t *paths, size_t len) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    free(s->drop_paths);
    s->drop_paths = NULL;
    s->drop_paths_len = 0u;
    if (paths && len > 0u && len <= DROP_MAX_BYTES) {
        uint8_t *copy = (uint8_t *)malloc(len);
        if (copy) {
            memcpy(copy, paths, len);
            s->drop_paths = copy;
            s->drop_paths_len = len;
        }
    }
    pthread_mutex_unlock(&s->mu);
    if (s->drop_paths_len > 0u) {
        ui_linux_push(s, (HostEvent){ .kind = EV_FILE_DROP, .t_ns = mono_ns() });
    }
}

UI_LINUX_INTERNAL uint64_t linux_dropped_files(LinuxShell *s, uint8_t *out, uint64_t cap) {
    if (!s) return 0uLL;
    pthread_mutex_lock(&s->mu);
    uint64_t n = (uint64_t)s->drop_paths_len;
    if (n == 0uLL) {
        pthread_mutex_unlock(&s->mu);
        return 0uLL;
    }
    if (!out || cap == 0uLL) {
        pthread_mutex_unlock(&s->mu);
        return n;
    }
    if (cap < n) {
        pthread_mutex_unlock(&s->mu);
        return n;
    }
    memcpy(out, s->drop_paths, (size_t)n);
    free(s->drop_paths);
    s->drop_paths = NULL;
    s->drop_paths_len = 0u;
    pthread_mutex_unlock(&s->mu);
    return n;
}

UI_LINUX_INTERNAL void linux_drop_free(LinuxShell *s) {
    if (!s) return;
    free(s->drop_paths);
    s->drop_paths = NULL;
    s->drop_paths_len = 0u;
}

static bool drop_read_pipe(LinuxShell *s, int fd, uint8_t **out, size_t *out_len) {
    uint8_t *tmp = NULL;
    size_t got = 0u, cap = 0u;
    bool eof = false, failed = false;
    uint64_t deadline = mono_ns() + 500000000uLL;
    while (!eof && !failed) {
        uint64_t now = mono_ns();
        if (now >= deadline) break;
        if (s && s->kind == UI_SURFACE_WAYLAND && s->wl_dpy) {
            if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) { failed = true; break; }
            if (wl_display_dispatch_pending(s->wl_dpy) < 0) { failed = true; break; }
        }
        int rem = (int)((deadline - now + 999999uLL) / 1000000uLL);
        if (rem > 50) rem = 50;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) { failed = true; break; }
        if (pfd.revents & (POLLIN | POLLHUP)) {
            for (;;) {
                if (got == DROP_MAX_BYTES) {
                    uint8_t extra = 0u;
                    ssize_t er = read(fd, &extra, 1u);
                    if (er == 0) { eof = true; break; }
                    failed = true;
                    break;
                }
                if (cap - got < 4096u) {
                    size_t ncap = cap > 0u ? cap * 2u : 4096u;
                    if (ncap > DROP_MAX_BYTES) ncap = DROP_MAX_BYTES;
                    uint8_t *nbuf = (uint8_t *)realloc(tmp, ncap);
                    if (!nbuf) { failed = true; break; }
                    tmp = nbuf;
                    cap = ncap;
                }
                ssize_t rd = read(fd, tmp + got, cap - got);
                if (rd > 0) { got += (size_t)rd; continue; }
                if (rd == 0) { eof = true; break; }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                failed = true;
                break;
            }
        }
    }
    if (failed || !eof || !tmp || got == 0u) {
        free(tmp);
        return false;
    }
    *out = tmp;
    *out_len = got;
    return true;
}

UI_LINUX_INTERNAL bool linux_wayland_offer_is_uri(const char *mime) {
    return mime && strcmp(mime, DROP_URI_MIME) == 0;
}

UI_LINUX_INTERNAL void linux_wayland_accept_drop(struct wl_data_offer *offer, uint32_t serial, bool uri) {
    if (!offer) return;
    wl_data_offer_accept(offer, serial, uri ? DROP_URI_MIME : NULL);
}

UI_LINUX_INTERNAL void linux_wayland_finish_drop(LinuxShell *s, struct wl_data_offer *offer) {
    if (!s || !offer || !s->wl_dpy) return;
    int fds[2];
    if (pipe(fds) != 0) return;
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);
    for (int i = 0; i < 2; i++) {
        int fdfl = fcntl(fds[i], F_GETFD, 0);
        if (fdfl >= 0) (void)fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
    }
    wl_data_offer_receive(offer, DROP_URI_MIME, fds[1]);
    close(fds[1]);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) {
        close(fds[0]);
        return;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    bool ok = drop_read_pipe(s, fds[0], &raw, &raw_len);
    close(fds[0]);
    if (s->wl_seat_ver >= 3u) wl_data_offer_finish(offer);
    if (!ok) return;
    DropBuf paths = { 0 };
    if (drop_uri_list_to_nul(raw, raw_len, &paths)) {
        linux_drop_store(s, paths.data, paths.len);
    }
    drop_buf_free(&paths);
    free(raw);
}

static void drop_wl_send(void *d, struct wl_data_source *src, const char *mime, int32_t fd) {
    LinuxShell *s = (LinuxShell *)d;
    if (s && s->drop_drag_src == src && s->drop_drag_uris && s->drop_drag_len > 0u
        && mime && strcmp(mime, DROP_URI_MIME) == 0) {
        size_t off = 0u;
        while (off < s->drop_drag_len) {
            ssize_t wr = write(fd, s->drop_drag_uris + off, s->drop_drag_len - off);
            if (wr > 0) { off += (size_t)wr; continue; }
            if (wr < 0 && errno == EINTR) continue;
            break;
        }
    }
    if (fd >= 0) close(fd);
}
static void drop_wl_target(void *d, struct wl_data_source *src, const char *mime) {
    (void)d; (void)src; (void)mime;
}
static void drop_wl_cancelled(void *d, struct wl_data_source *src) {
    LinuxShell *s = (LinuxShell *)d;
    if (s && s->drop_drag_src == src) {
        s->drop_drag_src = NULL;
        free(s->drop_drag_uris);
        s->drop_drag_uris = NULL;
        s->drop_drag_len = 0u;
    }
    if (src) wl_data_source_destroy(src);
}
static void drop_wl_dnd_drop(void *d, struct wl_data_source *src) { (void)d; (void)src; }
static void drop_wl_dnd_fin(void *d, struct wl_data_source *src) {
    drop_wl_cancelled(d, src);
}
static void drop_wl_action(void *d, struct wl_data_source *src, uint32_t a) {
    (void)d; (void)src; (void)a;
}
static const struct wl_data_source_listener drop_wl_src_l = {
    .target = drop_wl_target,
    .send = drop_wl_send,
    .cancelled = drop_wl_cancelled,
    .dnd_drop_performed = drop_wl_dnd_drop,
    .dnd_finished = drop_wl_dnd_fin,
    .action = drop_wl_action,
};

UI_LINUX_INTERNAL uint64_t linux_wayland_drag_files(LinuxShell *s, const uint8_t *paths, size_t len) {
    if (!s || s->kind != UI_SURFACE_WAYLAND || !s->wl_seat || !s->wl_surf) return 0uLL;
    WlClipState *cs = wl_clip_find(s);
    if (!cs || !cs->mgr || !cs->dev || !cs->has_serial) return 0uLL;
    DropBuf uris = { 0 };
    if (!drop_nul_to_uri_list(paths, len, &uris)) {
        drop_buf_free(&uris);
        return 0uLL;
    }
    if (s->drop_drag_src) {
        wl_data_source_destroy(s->drop_drag_src);
        s->drop_drag_src = NULL;
    }
    free(s->drop_drag_uris);
    s->drop_drag_uris = uris.data;
    s->drop_drag_len = uris.len;
    uris.data = NULL;
    struct wl_data_source *src = wl_data_device_manager_create_data_source(cs->mgr);
    if (!src) {
        free(s->drop_drag_uris);
        s->drop_drag_uris = NULL;
        s->drop_drag_len = 0u;
        return 0uLL;
    }
    s->drop_drag_src = src;
    wl_data_source_add_listener(src, &drop_wl_src_l, s);
    wl_data_source_offer(src, DROP_URI_MIME);
    if (cs->mgr_ver >= 3u) {
        wl_data_source_set_actions(src, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    }
    wl_data_device_start_drag(cs->dev, src, s->wl_surf, NULL, cs->last_serial);
    if (wl_display_flush(s->wl_dpy) < 0 && errno != EAGAIN) return 0uLL;
    return 1uLL;
}

static X11DropState *x11_drop_find(const LinuxShell *s) {
    if (!s) return NULL;
    pthread_mutex_lock(&g_drop_mu);
    X11DropState *found = NULL;
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        if (g_x11_drop[i].owner == s) { found = &g_x11_drop[i]; break; }
    }
    pthread_mutex_unlock(&g_drop_mu);
    return found;
}

UI_LINUX_INTERNAL void linux_x11_drop_setup(LinuxShell *s) {
    if (!s || s->kind != UI_SURFACE_XCB || !s->xcb || !s->xwin) return;
    pthread_mutex_lock(&g_drop_mu);
    X11DropState *st = NULL;
    for (uint32_t i = 0u; i < UI_MAX_WINDOWS; i++) {
        if (!g_x11_drop[i].owner) { st = &g_x11_drop[i]; break; }
        if (g_x11_drop[i].owner == s) { st = &g_x11_drop[i]; break; }
    }
    if (st) {
        memset(st, 0, sizeof(*st));
        st->owner = s;
        st->xdnd_aware = intern(s->xcb, "XdndAware");
        st->xdnd_enter = intern(s->xcb, "XdndEnter");
        st->xdnd_position = intern(s->xcb, "XdndPosition");
        st->xdnd_status = intern(s->xcb, "XdndStatus");
        st->xdnd_leave = intern(s->xcb, "XdndLeave");
        st->xdnd_drop = intern(s->xcb, "XdndDrop");
        st->xdnd_finished = intern(s->xcb, "XdndFinished");
        st->xdnd_selection = intern(s->xcb, "XdndSelection");
        st->xdnd_action_copy = intern(s->xcb, "XdndActionCopy");
        st->xdnd_type_list = intern(s->xcb, "XdndTypeList");
        st->uri_list = intern(s->xcb, "text/uri-list");
        st->prop = intern(s->xcb, "BLOOD_UI_XDND");
        uint32_t ver = XDND_VERSION;
        if (st->xdnd_aware != XCB_ATOM_NONE) {
            xcb_change_property(s->xcb, XCB_PROP_MODE_REPLACE, s->xwin, st->xdnd_aware,
                                XCB_ATOM_ATOM, 32, 1, &ver);
            xcb_flush(s->xcb);
        }
    }
    pthread_mutex_unlock(&g_drop_mu);
}

UI_LINUX_INTERNAL void linux_x11_drop_teardown(LinuxShell *s) {
    X11DropState *st = x11_drop_find(s);
    if (!st) return;
    pthread_mutex_lock(&g_drop_mu);
    free(st->drag_uris);
    memset(st, 0, sizeof(*st));
    pthread_mutex_unlock(&g_drop_mu);
}

static void x11_drop_send(LinuxShell *s, xcb_window_t dest, xcb_atom_t type, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    xcb_client_message_event_t cm;
    memset(&cm, 0, sizeof(cm));
    cm.response_type = XCB_CLIENT_MESSAGE;
    cm.format = 32;
    cm.window = dest;
    cm.type = type;
    cm.data.data32[0] = a;
    cm.data.data32[1] = b;
    cm.data.data32[2] = c;
    cm.data.data32[3] = d;
    xcb_send_event(s->xcb, 0, dest, XCB_EVENT_MASK_NO_EVENT, (const char *)&cm);
}

static bool x11_window_aware(LinuxShell *s, X11DropState *st, xcb_window_t win, uint32_t *ver_out) {
    if (st->xdnd_aware == XCB_ATOM_NONE) return false;
    xcb_get_property_reply_t *r = xcb_get_property_reply(
        s->xcb, xcb_get_property(s->xcb, 0, win, st->xdnd_aware, XCB_ATOM_ANY, 0, 1), NULL);
    bool ok = false;
    if (r && r->format == 32 && xcb_get_property_value_length(r) >= 4) {
        uint32_t ver = *(const uint32_t *)xcb_get_property_value(r);
        if (ver >= 3u) {
            ok = true;
            if (ver_out) *ver_out = ver > XDND_VERSION ? XDND_VERSION : ver;
        }
    }
    free(r);
    return ok;
}

static xcb_window_t x11_drop_target_at(LinuxShell *s, X11DropState *st, int16_t root_x, int16_t root_y, uint32_t *ver_out) {
    xcb_window_t win = s->xroot;
    for (int depth = 0; depth < 16; depth++) {
        xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(
            s->xcb, xcb_translate_coordinates(s->xcb, s->xroot, win, root_x, root_y), NULL);
        if (!tr) break;
        xcb_window_t child = tr->child;
        free(tr);
        if (child == XCB_WINDOW_NONE) break;
        win = child;
    }
    xcb_window_t cur = win;
    for (int depth = 0; depth < 16 && cur != XCB_WINDOW_NONE && cur != s->xroot; depth++) {
        uint32_t ver = 0u;
        if (x11_window_aware(s, st, cur, &ver)) {
            if (ver_out) *ver_out = ver;
            return cur;
        }
        xcb_query_tree_reply_t *qt = xcb_query_tree_reply(s->xcb, xcb_query_tree(s->xcb, cur), NULL);
        if (!qt) break;
        cur = qt->parent;
        free(qt);
    }
    return XCB_WINDOW_NONE;
}

static void x11_drop_read_selection(LinuxShell *s, X11DropState *st) {
    if (!s || !st || st->xdnd_selection == XCB_ATOM_NONE || st->uri_list == XCB_ATOM_NONE) return;
    xcb_convert_selection(s->xcb, s->xwin, st->xdnd_selection, st->uri_list, st->prop, XCB_CURRENT_TIME);
    xcb_flush(s->xcb);
    st->dropping = true;
}

static void x11_drop_finish_read(LinuxShell *s, X11DropState *st, xcb_atom_t property) {
    if (!st->dropping) return;
    st->dropping = false;
    bool accepted = false;
    if (property != XCB_ATOM_NONE) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(
            s->xcb, xcb_get_property(s->xcb, 1, s->xwin, property, XCB_GET_PROPERTY_TYPE_ANY, 0, DROP_MAX_BYTES / 4u), NULL);
        if (r) {
            int n = xcb_get_property_value_length(r);
            const uint8_t *val = (const uint8_t *)xcb_get_property_value(r);
            DropBuf paths = { 0 };
            if (n > 0 && val && drop_uri_list_to_nul(val, (size_t)n, &paths)) {
                linux_drop_store(s, paths.data, paths.len);
                accepted = true;
            }
            drop_buf_free(&paths);
            free(r);
        }
    }
    if (st->source != XCB_WINDOW_NONE && st->version >= 2u) {
        x11_drop_send(s, st->source, st->xdnd_finished, s->xwin, accepted ? 1u : 0u,
                      accepted ? st->xdnd_action_copy : 0u, 0u);
        xcb_flush(s->xcb);
    }
    st->source = XCB_WINDOW_NONE;
    st->uri_ok = false;
}

UI_LINUX_INTERNAL bool linux_x11_drop_event(LinuxShell *s, const xcb_generic_event_t *ev) {
    if (!s || !ev) return false;
    X11DropState *st = x11_drop_find(s);
    if (!st) return false;
    uint8_t type = ev->response_type & 0x7Fu;
    if (type == XCB_CLIENT_MESSAGE) {
        const xcb_client_message_event_t *cm = (const xcb_client_message_event_t *)ev;
        if (cm->type == st->xdnd_enter) {
            st->source = cm->data.data32[0];
            st->version = (cm->data.data32[1] >> 24) & 0xffu;
            st->uri_ok = false;
            if ((cm->data.data32[1] & 1u) != 0u) {
                xcb_get_property_reply_t *r = xcb_get_property_reply(
                    s->xcb, xcb_get_property(s->xcb, 0, st->source, st->xdnd_type_list, XCB_ATOM_ATOM, 0, 64), NULL);
                if (r && r->format == 32) {
                    int n = xcb_get_property_value_length(r) / 4;
                    const xcb_atom_t *atoms = (const xcb_atom_t *)xcb_get_property_value(r);
                    for (int i = 0; i < n; i++) {
                        if (atoms[i] == st->uri_list) { st->uri_ok = true; break; }
                    }
                }
                free(r);
            } else {
                st->uri_ok = cm->data.data32[2] == st->uri_list
                    || cm->data.data32[3] == st->uri_list
                    || cm->data.data32[4] == st->uri_list;
            }
            return true;
        }
        if (cm->type == st->xdnd_position) {
            bool accept = st->uri_ok && st->source == cm->data.data32[0];
            xcb_client_message_event_t reply;
            memset(&reply, 0, sizeof(reply));
            reply.response_type = XCB_CLIENT_MESSAGE;
            reply.format = 32;
            reply.window = st->source;
            reply.type = st->xdnd_status;
            reply.data.data32[0] = s->xwin;
            reply.data.data32[1] = accept ? 1u : 0u;
            reply.data.data32[4] = accept ? st->xdnd_action_copy : 0u;
            xcb_send_event(s->xcb, 0, st->source, XCB_EVENT_MASK_NO_EVENT, (const char *)&reply);
            xcb_flush(s->xcb);
            return true;
        }
        if (cm->type == st->xdnd_leave) {
            st->source = XCB_WINDOW_NONE;
            st->uri_ok = false;
            return true;
        }
        if (cm->type == st->xdnd_drop) {
            if (st->uri_ok && st->source == cm->data.data32[0]) {
                x11_drop_read_selection(s, st);
            } else if (st->source != XCB_WINDOW_NONE && st->version >= 2u) {
                x11_drop_send(s, st->source, st->xdnd_finished, s->xwin, 0u, 0u, 0u);
                xcb_flush(s->xcb);
            }
            return true;
        }
        if (cm->type == st->xdnd_status && st->dragging) {
            return true;
        }
        if (cm->type == st->xdnd_finished && st->dragging) {
            st->dragging = false;
            st->drag_target = XCB_WINDOW_NONE;
            free(st->drag_uris);
            st->drag_uris = NULL;
            st->drag_len = 0u;
            (void)xcb_ungrab_pointer(s->xcb, XCB_CURRENT_TIME);
            xcb_flush(s->xcb);
            return true;
        }
        return false;
    }
    if (type == XCB_SELECTION_NOTIFY) {
        const xcb_selection_notify_event_t *sn = (const xcb_selection_notify_event_t *)ev;
        if (st->dropping && sn->selection == st->xdnd_selection && sn->requestor == s->xwin) {
            x11_drop_finish_read(s, st, sn->property);
            return true;
        }
        return false;
    }
    if (type == XCB_SELECTION_REQUEST) {
        const xcb_selection_request_event_t *sr = (const xcb_selection_request_event_t *)ev;
        if (!st->dragging || sr->selection != st->xdnd_selection) return false;
        xcb_selection_notify_event_t notify;
        memset(&notify, 0, sizeof(notify));
        notify.response_type = XCB_SELECTION_NOTIFY;
        notify.requestor = sr->requestor;
        notify.selection = sr->selection;
        notify.target = sr->target;
        notify.time = sr->time;
        notify.property = XCB_ATOM_NONE;
        xcb_atom_t prop = sr->property != XCB_ATOM_NONE ? sr->property : sr->target;
        xcb_atom_t targets = intern(s->xcb, "TARGETS");
        if (sr->target == targets) {
            xcb_atom_t list[2] = { targets, st->uri_list };
            xcb_change_property(s->xcb, XCB_PROP_MODE_REPLACE, sr->requestor, prop, XCB_ATOM_ATOM, 32, 2, list);
            notify.property = prop;
        } else if (sr->target == st->uri_list && st->drag_uris && st->drag_len > 0u) {
            xcb_change_property(s->xcb, XCB_PROP_MODE_REPLACE, sr->requestor, prop, st->uri_list, 8,
                                (uint32_t)st->drag_len, st->drag_uris);
            notify.property = prop;
        }
        xcb_send_event(s->xcb, 0, sr->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&notify);
        xcb_flush(s->xcb);
        return true;
    }
    if (st->dragging && type == XCB_MOTION_NOTIFY) {
        const xcb_motion_notify_event_t *mn = (const xcb_motion_notify_event_t *)ev;
        uint32_t ver = 0u;
        xcb_window_t target = x11_drop_target_at(s, st, mn->root_x, mn->root_y, &ver);
        if (target != st->drag_target) {
            if (st->drag_target != XCB_WINDOW_NONE) {
                x11_drop_send(s, st->drag_target, st->xdnd_leave, s->xwin, 0u, 0u, 0u);
            }
            st->drag_target = target;
            st->drag_version = ver;
            if (target != XCB_WINDOW_NONE) {
                x11_drop_send(s, target, st->xdnd_enter, s->xwin, (ver << 24), st->uri_list, 0u);
            }
        }
        if (target != XCB_WINDOW_NONE) {
            uint32_t packed = ((uint32_t)(uint16_t)mn->root_x << 16) | (uint16_t)mn->root_y;
            xcb_client_message_event_t pos;
            memset(&pos, 0, sizeof(pos));
            pos.response_type = XCB_CLIENT_MESSAGE;
            pos.format = 32;
            pos.window = target;
            pos.type = st->xdnd_position;
            pos.data.data32[0] = s->xwin;
            pos.data.data32[2] = packed;
            pos.data.data32[3] = XCB_CURRENT_TIME;
            pos.data.data32[4] = st->xdnd_action_copy;
            xcb_send_event(s->xcb, 0, target, XCB_EVENT_MASK_NO_EVENT, (const char *)&pos);
        }
        xcb_flush(s->xcb);
        return false;
    }
    if (st->dragging && type == XCB_BUTTON_RELEASE) {
        if (st->drag_target != XCB_WINDOW_NONE) {
            xcb_set_selection_owner(s->xcb, s->xwin, st->xdnd_selection, XCB_CURRENT_TIME);
            x11_drop_send(s, st->drag_target, st->xdnd_drop, s->xwin, 0u, XCB_CURRENT_TIME, 0u);
            xcb_flush(s->xcb);
        } else {
            st->dragging = false;
            free(st->drag_uris);
            st->drag_uris = NULL;
            st->drag_len = 0u;
            (void)xcb_ungrab_pointer(s->xcb, XCB_CURRENT_TIME);
            xcb_flush(s->xcb);
        }
        return false;
    }
    return false;
}

UI_LINUX_INTERNAL uint64_t linux_x11_drag_files(LinuxShell *s, const uint8_t *paths, size_t len) {
    X11DropState *st = x11_drop_find(s);
    if (!s || !st || s->kind != UI_SURFACE_XCB) return 0uLL;
    DropBuf uris = { 0 };
    if (!drop_nul_to_uri_list(paths, len, &uris)) {
        drop_buf_free(&uris);
        return 0uLL;
    }
    free(st->drag_uris);
    st->drag_uris = uris.data;
    st->drag_len = uris.len;
    uris.data = NULL;
    xcb_grab_pointer_cookie_t ck = xcb_grab_pointer(
        s->xcb, 0, s->xwin,
        XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
        XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_WINDOW_NONE, XCB_CURSOR_NONE, XCB_CURRENT_TIME);
    xcb_grab_pointer_reply_t *gr = xcb_grab_pointer_reply(s->xcb, ck, NULL);
    bool ok = gr && gr->status == XCB_GRAB_STATUS_SUCCESS;
    free(gr);
    if (!ok) {
        free(st->drag_uris);
        st->drag_uris = NULL;
        st->drag_len = 0u;
        return 0uLL;
    }
    st->dragging = true;
    st->drag_target = XCB_WINDOW_NONE;
    xcb_flush(s->xcb);
    return 1uLL;
}

#ifdef BLOOD_UI_DROP_TESTING
int blood_ui_drop_test_parse_uri_list(const char *list, char *out, size_t out_cap) {
    if (!list || !out || out_cap == 0u) return 0;
    DropBuf parsed = { 0 };
    if (!drop_uri_list_to_nul((const uint8_t *)list, strlen(list), &parsed) || parsed.len + 1u > out_cap) {
        drop_buf_free(&parsed);
        return 0;
    }
    memcpy(out, parsed.data, parsed.len);
    out[parsed.len] = '\0';
    int n = (int)parsed.len;
    drop_buf_free(&parsed);
    return n;
}
#endif

#else
typedef int ui_linux_drop_stub_t;
#endif
