// Native Linux desktop integration for `pkg/ui/desktop`:
// - Modal file dialogs via `kdialog`
// - File clipboard via `wl-copy --type text/uri-list` and `wl-paste`
// - Notifications via `notify-send`
// - URL open and file-manager reveal via `xdg-open`
// - Generation-checked, mutex-guarded 64-slot result token table
// Dock badges stay unsupported. Notification dismiss and click polling stay
// unsupported: `notify-send` posts a notification and does not own a click queue.
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../desktop_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define DESKTOP_SLOT_CAP 64u
#define DESKTOP_SPAWN_TIMEOUT_MS 120000
#define DESKTOP_URI_LIST_MIME "text/uri-list"
#define DESKTOP_PNG_MIME "image/png"

typedef struct {
    uint32_t gen;
    bool occupied;
    uint8_t *data;
    size_t len;
} desktop_slot_t;

static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static desktop_slot_t g_slots[DESKTOP_SLOT_CAP];

static void desktop_clear_out(uint64_t *out_token, uint64_t *out_len) {
    if (out_token != NULL) *out_token = 0u;
    if (out_len != NULL) *out_len = 0u;
}

static bool desktop_slot_store_owned(
    uint8_t *data,
    size_t len,
    uint64_t max_len,
    uint64_t *out_token,
    uint64_t *out_len
) {
    desktop_clear_out(out_token, out_len);
    if (len == 0u) {
        free(data);
        return true;
    }
    if (data == NULL || (uint64_t)len > max_len) {
        free(data);
        return false;
    }

    bool stored = false;
    uint64_t tok = 0u;
    pthread_mutex_lock(&g_slots_lock);
    for (uint32_t i = 0u; i < DESKTOP_SLOT_CAP; i++) {
        if (!g_slots[i].occupied) {
            if (g_slots[i].gen == 0u) g_slots[i].gen = 1u;
            uint32_t gen = g_slots[i].gen;
            g_slots[i].occupied = true;
            g_slots[i].data = data;
            g_slots[i].len = len;
            tok = ((uint64_t)gen << 32u) | (uint64_t)i;
            stored = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_slots_lock);
    if (!stored) {
        free(data);
        return false;
    }
    *out_token = tok;
    *out_len = (uint64_t)len;
    return true;
}

uint64_t blood_ui_desktop_result_copy(uint64_t token, uint8_t *out, uint64_t out_cap) {
    if (token == 0u || out == NULL || out_cap == 0u) return 0u;
    uint32_t idx = (uint32_t)(token & 0xffffffffu);
    uint32_t gen = (uint32_t)(token >> 32u);
    if (idx >= DESKTOP_SLOT_CAP || gen == 0u) return 0u;

    uint64_t written = 0u;
    pthread_mutex_lock(&g_slots_lock);
    const desktop_slot_t *slot = &g_slots[idx];
    if (slot->occupied && slot->gen == gen && slot->data != NULL && (uint64_t)slot->len <= out_cap) {
        memcpy(out, slot->data, slot->len);
        written = (uint64_t)slot->len;
    }
    pthread_mutex_unlock(&g_slots_lock);
    return written;
}

void blood_ui_desktop_result_free(uint64_t token) {
    if (token == 0u) return;
    uint32_t idx = (uint32_t)(token & 0xffffffffu);
    uint32_t gen = (uint32_t)(token >> 32u);
    if (idx >= DESKTOP_SLOT_CAP || gen == 0u) return;

    uint8_t *to_free = NULL;
    pthread_mutex_lock(&g_slots_lock);
    desktop_slot_t *slot = &g_slots[idx];
    if (slot->occupied && slot->gen == gen) {
        to_free = slot->data;
        slot->occupied = false;
        slot->data = NULL;
        slot->len = 0u;
        slot->gen += 1u;
        if (slot->gen == 0u) slot->gen = 1u;
    }
    pthread_mutex_unlock(&g_slots_lock);
    free(to_free);
}

static bool desktop_utf8_valid(const uint8_t *ptr, size_t len) {
    size_t i = 0u;
    while (i < len) {
        uint8_t b = ptr[i];
        if (b < 0x80u) {
            i++;
            continue;
        }
        size_t need = 0u;
        uint32_t cp = 0u;
        if ((b & 0xe0u) == 0xc0u) {
            need = 1u;
            cp = (uint32_t)(b & 0x1fu);
            if (cp < 2u) return false;
        } else if ((b & 0xf0u) == 0xe0u) {
            need = 2u;
            cp = (uint32_t)(b & 0x0fu);
        } else if ((b & 0xf8u) == 0xf0u) {
            need = 3u;
            cp = (uint32_t)(b & 0x07u);
        } else {
            return false;
        }
        if (i + need >= len) return false;
        for (size_t k = 1u; k <= need; k++) {
            uint8_t c = ptr[i + k];
            if ((c & 0xc0u) != 0x80u) return false;
            cp = (cp << 6u) | (uint32_t)(c & 0x3fu);
        }
        if (need == 2u && cp < 0x800u) return false;
        if (need == 3u && (cp < 0x10000u || cp > 0x10ffffu)) return false;
        if (cp >= 0xd800u && cp <= 0xdfffu) return false;
        i += need + 1u;
    }
    return true;
}

static bool desktop_validate_bytes(const uint8_t *ptr, uint64_t len, uint64_t max_len, bool allow_empty) {
    if (len == 0u) return allow_empty;
    if (ptr == NULL || len > max_len || len > (uint64_t)SIZE_MAX) return false;
    if (memchr(ptr, 0, (size_t)len) != NULL) return false;
    return desktop_utf8_valid(ptr, (size_t)len);
}

static char *desktop_dup_cstr(const uint8_t *ptr, uint64_t len, uint64_t max_len, bool allow_empty) {
    if (!desktop_validate_bytes(ptr, len, max_len, allow_empty)) return NULL;
    if (len == 0u) {
        char *empty = (char *)malloc(1u);
        if (empty != NULL) empty[0] = '\0';
        return empty;
    }
    char *out = (char *)malloc((size_t)len + 1u);
    if (out == NULL) return NULL;
    memcpy(out, ptr, (size_t)len);
    out[len] = '\0';
    return out;
}

static bool desktop_has_display(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x = getenv("DISPLAY");
    return (wl != NULL && wl[0] != '\0') || (x != NULL && x[0] != '\0');
}

static bool desktop_has_wayland(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    return wl != NULL && wl[0] != '\0';
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} desktop_buf_t;

static bool desktop_buf_reserve(desktop_buf_t *b, size_t need) {
    if (need <= b->cap) return true;
    size_t ncap = b->cap == 0u ? 256u : b->cap;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) return false;
        ncap *= 2u;
    }
    uint8_t *n = (uint8_t *)realloc(b->data, ncap);
    if (n == NULL) return false;
    b->data = n;
    b->cap = ncap;
    return true;
}

static bool desktop_buf_append(desktop_buf_t *b, const void *src, size_t n) {
    if (n == 0u) return true;
    if (src == NULL) return false;
    if (b->len > SIZE_MAX - n) return false;
    if (!desktop_buf_reserve(b, b->len + n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

static void desktop_buf_free(desktop_buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

static int32_t desktop_spawn(
    char *const argv[],
    const uint8_t *in, size_t in_len,
    desktop_buf_t *out,
    size_t out_max,
    int timeout_ms,
    int *exit_code
) {
    if (argv == NULL || argv[0] == NULL) return BLOOD_DESKTOP_ERR_FAILED;
    int in_pipe[2] = { -1, -1 };
    int out_pipe[2] = { -1, -1 };
    if (pipe(in_pipe) != 0) return BLOOD_DESKTOP_ERR_FAILED;
    if (out != NULL && pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return BLOOD_DESKTOP_ERR_FAILED;
    }

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        if (out_pipe[0] >= 0) close(out_pipe[0]);
        if (out_pipe[1] >= 0) close(out_pipe[1]);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&actions, in_pipe[0]);
    posix_spawn_file_actions_addclose(&actions, in_pipe[1]);
    if (out != NULL) {
        posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
        posix_spawn_file_actions_addclose(&actions, out_pipe[1]);
    }

    pid_t pid = 0;
    int spawn_rc = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(in_pipe[0]);
    if (out != NULL) close(out_pipe[1]);
    if (spawn_rc != 0) {
        close(in_pipe[1]);
        if (out != NULL) close(out_pipe[0]);
        return BLOOD_DESKTOP_ERR_FAILED;
    }

    size_t in_off = 0u;
    bool in_done = (in == NULL || in_len == 0u);
    if (in_done) close(in_pipe[1]);
    else {
        int fl = fcntl(in_pipe[1], F_GETFL, 0);
        if (fl >= 0) (void)fcntl(in_pipe[1], F_SETFL, fl | O_NONBLOCK);
    }
    if (out != NULL) {
        int fl = fcntl(out_pipe[0], F_GETFL, 0);
        if (fl >= 0) (void)fcntl(out_pipe[0], F_SETFL, fl | O_NONBLOCK);
    }

    int waited = 0;
    bool child_done = false;
    int status = 0;
    while (!child_done || (out != NULL && out_pipe[0] >= 0) || !in_done) {
        if (!in_done) {
            ssize_t wr = write(in_pipe[1], in + in_off, in_len - in_off);
            if (wr > 0) {
                in_off += (size_t)wr;
                if (in_off >= in_len) {
                    close(in_pipe[1]);
                    in_pipe[1] = -1;
                    in_done = true;
                }
            } else if (wr < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(in_pipe[1]);
                in_pipe[1] = -1;
                in_done = true;
            }
        }
        if (out != NULL && out_pipe[0] >= 0) {
            uint8_t tmp[4096];
            ssize_t rd = read(out_pipe[0], tmp, sizeof(tmp));
            if (rd > 0) {
                if (out->len + (size_t)rd > out_max) {
                    close(out_pipe[0]);
                    out_pipe[0] = -1;
                    kill(pid, SIGTERM);
                } else if (!desktop_buf_append(out, tmp, (size_t)rd)) {
                    close(out_pipe[0]);
                    out_pipe[0] = -1;
                    kill(pid, SIGTERM);
                }
            } else if (rd == 0) {
                close(out_pipe[0]);
                out_pipe[0] = -1;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(out_pipe[0]);
                out_pipe[0] = -1;
            }
        }
        if (!child_done) {
            pid_t got = waitpid(pid, &status, WNOHANG);
            if (got == pid) child_done = true;
            else if (got < 0 && errno != EINTR) {
                child_done = true;
                status = -1;
            }
        }
        if (child_done && in_done && (out == NULL || out_pipe[0] < 0)) break;
        if (timeout_ms >= 0 && waited >= timeout_ms) {
            kill(pid, SIGTERM);
            (void)waitpid(pid, &status, 0);
            if (in_pipe[1] >= 0) close(in_pipe[1]);
            if (out != NULL && out_pipe[0] >= 0) close(out_pipe[0]);
            return BLOOD_DESKTOP_ERR_FAILED;
        }
        struct pollfd pfds[2];
        nfds_t nfd = 0;
        if (!in_done && in_pipe[1] >= 0) {
            pfds[nfd++] = (struct pollfd){ .fd = in_pipe[1], .events = POLLOUT };
        }
        if (out != NULL && out_pipe[0] >= 0) {
            pfds[nfd++] = (struct pollfd){ .fd = out_pipe[0], .events = POLLIN };
        }
        if (nfd > 0) (void)poll(pfds, nfd, 20);
        else {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        waited += 20;
    }
    if (in_pipe[1] >= 0) close(in_pipe[1]);
    if (out != NULL && out_pipe[0] >= 0) close(out_pipe[0]);
    if (exit_code != NULL) {
        *exit_code = (status >= 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
    }
    return BLOOD_DESKTOP_OK;
}

static int32_t desktop_spawn_wait(char *const argv[]) {
    int code = -1;
    int32_t rc = desktop_spawn(argv, NULL, 0u, NULL, 0u, DESKTOP_SPAWN_TIMEOUT_MS, &code);
    if (rc != BLOOD_DESKTOP_OK) return rc;
    return code == 0 ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_FAILED;
}

static void desktop_trim_trailing_newlines(desktop_buf_t *b) {
    while (b->len > 0u && (b->data[b->len - 1u] == '\n' || b->data[b->len - 1u] == '\r')) {
        b->len--;
    }
}

static bool desktop_exts_valid(const uint8_t *exts, uint64_t len) {
    if (len == 0u) return true;
    if (!desktop_validate_bytes(exts, len, BLOOD_DESKTOP_MAX_INPUT_BYTES, false)) return false;
    if (exts[0] == '\n' || exts[len - 1u] == '\n') return false;
    for (uint64_t i = 0u; i < len; i++) {
        uint8_t b = exts[i];
        if (b == '\n') {
            if (i + 1u < len && exts[i + 1u] == '\n') return false;
            continue;
        }
        if (b == '.' || b <= ' ' || b == 127u || b == '/' || b == '\\') return false;
    }
    return true;
}

static char *desktop_build_filter(const uint8_t *exts, uint64_t len) {
    if (len == 0u) {
        char *any = (char *)malloc(2u);
        if (any != NULL) {
            any[0] = '*';
            any[1] = '\0';
        }
        return any;
    }
    size_t cap = (size_t)len * 3u + 16u;
    char *out = (char *)malloc(cap);
    if (out == NULL) return NULL;
    size_t n = 0u;
    uint64_t i = 0u;
    while (i < len) {
        uint64_t start = i;
        while (i < len && exts[i] != '\n') i++;
        if (n > 0u) out[n++] = ' ';
        out[n++] = '*';
        out[n++] = '.';
        memcpy(out + n, exts + start, (size_t)(i - start));
        n += (size_t)(i - start);
        if (i < len && exts[i] == '\n') i++;
    }
    out[n] = '\0';
    return out;
}

static char *desktop_join_dir_name(const char *dir, const char *name) {
    if (name == NULL || name[0] == '\0') {
        if (dir == NULL || dir[0] == '\0') return desktop_dup_cstr((const uint8_t *)".", 1u, 1u, false);
        return desktop_dup_cstr((const uint8_t *)dir, strlen(dir), BLOOD_DESKTOP_MAX_INPUT_BYTES, false);
    }
    if (name[0] == '/') {
        return desktop_dup_cstr((const uint8_t *)name, strlen(name), BLOOD_DESKTOP_MAX_INPUT_BYTES, false);
    }
    const char *base = (dir != NULL && dir[0] != '\0') ? dir : ".";
    size_t bl = strlen(base);
    size_t nl = strlen(name);
    bool slash = bl > 0u && base[bl - 1u] != '/';
    if (bl + (slash ? 1u : 0u) + nl > (size_t)BLOOD_DESKTOP_MAX_INPUT_BYTES) return NULL;
    char *out = (char *)malloc(bl + (slash ? 1u : 0u) + nl + 1u);
    if (out == NULL) return NULL;
    memcpy(out, base, bl);
    size_t n = bl;
    if (slash) out[n++] = '/';
    memcpy(out + n, name, nl);
    out[n + nl] = '\0';
    return out;
}

static int32_t desktop_lines_to_nul_paths(desktop_buf_t *lines, desktop_buf_t *out) {
    desktop_trim_trailing_newlines(lines);
    if (lines->len == 0u) return BLOOD_DESKTOP_OK;
    size_t i = 0u;
    while (i < lines->len) {
        size_t start = i;
        while (i < lines->len && lines->data[i] != '\n') i++;
        size_t end = i;
        if (end > start && lines->data[end - 1u] == '\r') end--;
        if (end == start) return BLOOD_DESKTOP_ERR_FAILED;
        if ((uint64_t)(end - start) > BLOOD_DESKTOP_MAX_INPUT_BYTES) return BLOOD_DESKTOP_ERR_FAILED;
        if (!desktop_utf8_valid(lines->data + start, end - start)) return BLOOD_DESKTOP_ERR_FAILED;
        if (out->len > 0u && !desktop_buf_append(out, "\0", 1u)) return BLOOD_DESKTOP_ERR_FAILED;
        if (!desktop_buf_append(out, lines->data + start, end - start)) return BLOOD_DESKTOP_ERR_FAILED;
        if ((uint64_t)out->len > BLOOD_DESKTOP_MAX_RESULT_BYTES) return BLOOD_DESKTOP_ERR_FAILED;
        if (i < lines->len && lines->data[i] == '\n') i++;
    }
    return BLOOD_DESKTOP_OK;
}

static bool desktop_unreserved(uint8_t b) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')
        || b == '-' || b == '.' || b == '_' || b == '~' || b == '/';
}

static bool desktop_append_file_uri(desktop_buf_t *out, const uint8_t *path, size_t len) {
    if (path == NULL || len == 0u || path[0] != '/') return false;
    if (!desktop_buf_append(out, "file://", 7u)) return false;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = path[i];
        if (desktop_unreserved(b)) {
            if (!desktop_buf_append(out, &b, 1u)) return false;
        } else {
            uint8_t enc[3] = { '%', (uint8_t)hex[b >> 4u], (uint8_t)hex[b & 0x0fu] };
            if (!desktop_buf_append(out, enc, 3u)) return false;
        }
    }
    return desktop_buf_append(out, "\r\n", 2u);
}

static int desktop_hex_val(uint8_t b) {
    if (b >= '0' && b <= '9') return (int)(b - '0');
    if (b >= 'A' && b <= 'F') return (int)(b - 'A' + 10);
    if (b >= 'a' && b <= 'f') return (int)(b - 'a' + 10);
    return -1;
}

static bool desktop_decode_file_uri(const uint8_t *uri, size_t len, desktop_buf_t *path) {
    if (uri == NULL || len < 8u) return false;
    if (memcmp(uri, "file://", 7u) != 0) return false;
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
            int hi = desktop_hex_val(uri[i + 1u]);
            int lo = desktop_hex_val(uri[i + 2u]);
            if (hi < 0 || lo < 0) return false;
            uint8_t dec = (uint8_t)((hi << 4) | lo);
            if (dec == 0u) return false;
            if (!desktop_buf_append(path, &dec, 1u)) return false;
            i += 3u;
        } else {
            if (b == 0u) return false;
            if (!desktop_buf_append(path, &b, 1u)) return false;
            i++;
        }
    }
    return path->len > 0u && path->data[0] == '/' && desktop_utf8_valid(path->data, path->len);
}

#ifdef BLOOD_UI_DESKTOP_TESTING
int blood_ui_desktop_test_uri_roundtrip(const char *path, char *out, size_t out_cap);
int blood_ui_desktop_test_parse_uri_list(const char *list, char *out, size_t out_cap);
#endif

static int32_t desktop_uri_list_to_nul_paths(const uint8_t *list, size_t len, desktop_buf_t *out) {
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
        desktop_buf_t path = { 0 };
        if (!desktop_decode_file_uri(list + start, i - start, &path)) {
            desktop_buf_free(&path);
            continue;
        }
        if ((uint64_t)path.len > BLOOD_DESKTOP_MAX_INPUT_BYTES) {
            desktop_buf_free(&path);
            return BLOOD_DESKTOP_ERR_FAILED;
        }
        if (out->len > 0u && !desktop_buf_append(out, "\0", 1u)) {
            desktop_buf_free(&path);
            return BLOOD_DESKTOP_ERR_FAILED;
        }
        if (!desktop_buf_append(out, path.data, path.len)) {
            desktop_buf_free(&path);
            return BLOOD_DESKTOP_ERR_FAILED;
        }
        desktop_buf_free(&path);
        if ((uint64_t)out->len > BLOOD_DESKTOP_MAX_RESULT_BYTES) return BLOOD_DESKTOP_ERR_FAILED;
    }
    return BLOOD_DESKTOP_OK;
}

static int32_t desktop_nul_paths_to_uri_list(const uint8_t *paths, uint64_t len, desktop_buf_t *out) {
    if (paths == NULL || len == 0u || len > BLOOD_DESKTOP_MAX_RESULT_BYTES) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    size_t n = (size_t)len;
    size_t start = 0u;
    while (start <= n) {
        const uint8_t *nul = (start < n) ? (const uint8_t *)memchr(paths + start, 0, n - start) : NULL;
        size_t end = (nul != NULL) ? (size_t)(nul - paths) : n;
        size_t seg = end - start;
        if (seg == 0u || (uint64_t)seg > BLOOD_DESKTOP_MAX_INPUT_BYTES) {
            return BLOOD_DESKTOP_ERR_INVALID_ARG;
        }
        if (!desktop_validate_bytes(paths + start, (uint64_t)seg, BLOOD_DESKTOP_MAX_INPUT_BYTES, false)) {
            return BLOOD_DESKTOP_ERR_INVALID_ARG;
        }
        if (paths[start] != '/') return BLOOD_DESKTOP_ERR_INVALID_ARG;
        if (!desktop_append_file_uri(out, paths + start, seg)) return BLOOD_DESKTOP_ERR_FAILED;
        if (end == n) break;
        start = end + 1u;
    }
    return out->len > 0u ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_INVALID_ARG;
}

int32_t blood_ui_desktop_open_files(
    const uint8_t *title, uint64_t title_len,
    const uint8_t *prompt, uint64_t prompt_len,
    const uint8_t *dir, uint64_t dir_len,
    const uint8_t *exts_nl, uint64_t exts_nl_len,
    uint32_t flags,
    uint64_t *out_token,
    uint64_t *out_len
) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    desktop_clear_out(out_token, out_len);
    if ((flags & (BLOOD_DESKTOP_OPEN_FILES | BLOOD_DESKTOP_OPEN_DIRS)) == 0u) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (!desktop_validate_bytes(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(prompt, prompt_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(dir, dir_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_exts_valid(exts_nl, exts_nl_len)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (!desktop_has_display()) return BLOOD_DESKTOP_ERR_FAILED;

    char *title_s = desktop_dup_cstr(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *prompt_s = desktop_dup_cstr(prompt, prompt_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *dir_s = desktop_dup_cstr(dir, dir_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *filter = desktop_build_filter(exts_nl, exts_nl_len);
    if (title_s == NULL || prompt_s == NULL || dir_s == NULL || filter == NULL) {
        free(title_s); free(prompt_s); free(dir_s); free(filter);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    const char *start = dir_s[0] != '\0' ? dir_s : ".";
    bool dirs_only = (flags & BLOOD_DESKTOP_OPEN_DIRS) != 0u && (flags & BLOOD_DESKTOP_OPEN_FILES) == 0u;
    bool multi = (flags & BLOOD_DESKTOP_OPEN_MULTI) != 0u;

    char *argv[16];
    int argc = 0;
    argv[argc++] = "kdialog";
    if (title_s[0] != '\0') {
        argv[argc++] = "--title";
        argv[argc++] = title_s;
    }
    if (prompt_s[0] != '\0') {
        argv[argc++] = "--ok-label";
        argv[argc++] = prompt_s;
    }
    if (dirs_only) {
        argv[argc++] = "--getexistingdirectory";
        argv[argc++] = (char *)start;
    } else {
        if (multi) {
            argv[argc++] = "--multiple";
            argv[argc++] = "--separate-output";
        }
        argv[argc++] = "--getopenfilename";
        argv[argc++] = (char *)start;
        argv[argc++] = filter;
    }
    argv[argc] = NULL;

    desktop_buf_t captured = { 0 };
    int code = -1;
    int32_t rc = desktop_spawn(argv, NULL, 0u, &captured, (size_t)BLOOD_DESKTOP_MAX_RESULT_BYTES,
                               DESKTOP_SPAWN_TIMEOUT_MS, &code);
    free(title_s); free(prompt_s); free(dir_s); free(filter);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&captured);
        return rc;
    }
    if (code != 0) {
        desktop_buf_free(&captured);
        return BLOOD_DESKTOP_CANCELLED;
    }
    desktop_buf_t paths = { 0 };
    rc = desktop_lines_to_nul_paths(&captured, &paths);
    desktop_buf_free(&captured);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&paths);
        return rc;
    }
    if (paths.len == 0u) {
        desktop_buf_free(&paths);
        return BLOOD_DESKTOP_CANCELLED;
    }
    uint8_t *owned = paths.data;
    size_t owned_len = paths.len;
    paths.data = NULL;
    if (!desktop_slot_store_owned(owned, owned_len, BLOOD_DESKTOP_MAX_RESULT_BYTES, out_token, out_len)) {
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_save_file(
    const uint8_t *title, uint64_t title_len,
    const uint8_t *prompt, uint64_t prompt_len,
    const uint8_t *dir, uint64_t dir_len,
    const uint8_t *default_name, uint64_t default_name_len,
    const uint8_t *exts_nl, uint64_t exts_nl_len,
    uint64_t *out_token,
    uint64_t *out_len
) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    desktop_clear_out(out_token, out_len);
    if (!desktop_validate_bytes(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(prompt, prompt_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(dir, dir_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(default_name, default_name_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_exts_valid(exts_nl, exts_nl_len)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (!desktop_has_display()) return BLOOD_DESKTOP_ERR_FAILED;

    char *title_s = desktop_dup_cstr(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *prompt_s = desktop_dup_cstr(prompt, prompt_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *dir_s = desktop_dup_cstr(dir, dir_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *name_s = desktop_dup_cstr(default_name, default_name_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *filter = desktop_build_filter(exts_nl, exts_nl_len);
    char *start = desktop_join_dir_name(dir_s, name_s);
    if (title_s == NULL || prompt_s == NULL || dir_s == NULL || name_s == NULL || filter == NULL || start == NULL) {
        free(title_s); free(prompt_s); free(dir_s); free(name_s); free(filter); free(start);
        return BLOOD_DESKTOP_ERR_FAILED;
    }

    char *argv[14];
    int argc = 0;
    argv[argc++] = "kdialog";
    if (title_s[0] != '\0') {
        argv[argc++] = "--title";
        argv[argc++] = title_s;
    }
    if (prompt_s[0] != '\0') {
        argv[argc++] = "--ok-label";
        argv[argc++] = prompt_s;
    }
    argv[argc++] = "--getsavefilename";
    argv[argc++] = start;
    argv[argc++] = filter;
    argv[argc] = NULL;

    desktop_buf_t captured = { 0 };
    int code = -1;
    int32_t rc = desktop_spawn(argv, NULL, 0u, &captured, (size_t)BLOOD_DESKTOP_MAX_RESULT_BYTES,
                               DESKTOP_SPAWN_TIMEOUT_MS, &code);
    free(title_s); free(prompt_s); free(dir_s); free(name_s); free(filter); free(start);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&captured);
        return rc;
    }
    if (code != 0) {
        desktop_buf_free(&captured);
        return BLOOD_DESKTOP_CANCELLED;
    }
    desktop_trim_trailing_newlines(&captured);
    if (captured.len == 0u || captured.data[0] != '/'
        || !desktop_utf8_valid(captured.data, captured.len)
        || memchr(captured.data, 0, captured.len) != NULL) {
        desktop_buf_free(&captured);
        return captured.len == 0u ? BLOOD_DESKTOP_CANCELLED : BLOOD_DESKTOP_ERR_FAILED;
    }
    uint8_t *owned = captured.data;
    size_t owned_len = captured.len;
    captured.data = NULL;
    if (!desktop_slot_store_owned(owned, owned_len, BLOOD_DESKTOP_MAX_RESULT_BYTES, out_token, out_len)) {
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_set_dock_badge(uint32_t has_label, const uint8_t *label, uint64_t label_len) {
    (void)has_label;
    (void)label;
    (void)label_len;
    return BLOOD_DESKTOP_ERR_UNSUPPORTED;
}

int32_t blood_ui_desktop_open_url(const uint8_t *url, uint64_t url_len) {
    char *url_s = desktop_dup_cstr(url, url_len, BLOOD_DESKTOP_MAX_URL_BYTES, false);
    if (url_s == NULL) return BLOOD_DESKTOP_ERR_INVALID_URL;
    char *argv[] = { "xdg-open", url_s, NULL };
    int32_t rc = desktop_spawn_wait(argv);
    free(url_s);
    return rc;
}

static char *desktop_parent_dir(const char *path) {
    size_t n = strlen(path);
    while (n > 1u && path[n - 1u] == '/') n--;
    if (n == 1u && path[0] == '/') {
        return desktop_dup_cstr((const uint8_t *)"/", 1u, 1u, false);
    }
    size_t slash = n;
    while (slash > 0u && path[slash - 1u] != '/') slash--;
    if (slash == 0u) return desktop_dup_cstr((const uint8_t *)".", 1u, 1u, false);
    if (slash == 1u) return desktop_dup_cstr((const uint8_t *)"/", 1u, 1u, false);
    return desktop_dup_cstr((const uint8_t *)path, (uint64_t)(slash - 1u), BLOOD_DESKTOP_MAX_INPUT_BYTES, false);
}

int32_t blood_ui_desktop_reveal_file(const uint8_t *path, uint64_t path_len) {
    char *path_s = desktop_dup_cstr(path, path_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, false);
    if (path_s == NULL || path_s[0] != '/') {
        free(path_s);
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    struct stat st;
    if (stat(path_s, &st) != 0) {
        free(path_s);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    char *target = S_ISDIR(st.st_mode) ? path_s : desktop_parent_dir(path_s);
    if (target == NULL) {
        free(path_s);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    char *argv[] = { "xdg-open", target, NULL };
    int32_t rc = desktop_spawn_wait(argv);
    if (target != path_s) free(target);
    free(path_s);
    return rc;
}

int32_t blood_ui_desktop_notify(
    const uint8_t *title, uint64_t title_len,
    const uint8_t *body, uint64_t body_len,
    uint32_t has_subtitle, const uint8_t *subtitle, uint64_t subtitle_len,
    uint32_t has_identifier, const uint8_t *identifier, uint64_t identifier_len
) {
    if (!desktop_validate_bytes(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        || !desktop_validate_bytes(body, body_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (has_subtitle != 0u && !desktop_validate_bytes(subtitle, subtitle_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (has_identifier != 0u && !desktop_validate_bytes(identifier, identifier_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, false)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    char *title_s = desktop_dup_cstr(title, title_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *body_s = desktop_dup_cstr(body, body_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true);
    char *sub_s = has_subtitle != 0u
        ? desktop_dup_cstr(subtitle, subtitle_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, true)
        : desktop_dup_cstr((const uint8_t *)"", 0u, 0u, true);
    if (title_s == NULL || body_s == NULL || sub_s == NULL) {
        free(title_s); free(body_s); free(sub_s);
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    char *composed = body_s;
    if (sub_s[0] != '\0') {
        size_t sl = strlen(sub_s);
        size_t bl = strlen(body_s);
        composed = (char *)malloc(sl + 1u + bl + 1u);
        if (composed == NULL) {
            free(title_s); free(body_s); free(sub_s);
            return BLOOD_DESKTOP_ERR_FAILED;
        }
        memcpy(composed, sub_s, sl);
        composed[sl] = '\n';
        memcpy(composed + sl + 1u, body_s, bl + 1u);
    }
    char *argv[] = { "notify-send", "--", title_s, composed, NULL };
    int32_t rc = desktop_spawn_wait(argv);
    if (composed != body_s) free(composed);
    free(title_s); free(body_s); free(sub_s);
    return rc;
}

int32_t blood_ui_desktop_dismiss_notification(const uint8_t *identifier, uint64_t identifier_len) {
    if (!desktop_validate_bytes(identifier, identifier_len, BLOOD_DESKTOP_MAX_INPUT_BYTES, false)) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    return BLOOD_DESKTOP_ERR_UNSUPPORTED;
}

int32_t blood_ui_desktop_poll_notification_click(uint64_t *out_token, uint64_t *out_len) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    desktop_clear_out(out_token, out_len);
    return BLOOD_DESKTOP_ERR_UNSUPPORTED;
}

int32_t blood_ui_desktop_clipboard_read_files(uint64_t *out_token, uint64_t *out_len) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    desktop_clear_out(out_token, out_len);
    if (!desktop_has_wayland()) return BLOOD_DESKTOP_ERR_FAILED;

    char *argv[] = { "wl-paste", "--type", DESKTOP_URI_LIST_MIME, "--no-newline", NULL };
    desktop_buf_t captured = { 0 };
    int code = -1;
    int32_t rc = desktop_spawn(argv, NULL, 0u, &captured, (size_t)BLOOD_DESKTOP_MAX_RESULT_BYTES,
                               5000, &code);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&captured);
        return rc;
    }
    if (code != 0 || captured.len == 0u) {
        desktop_buf_free(&captured);
        return BLOOD_DESKTOP_OK;
    }
    desktop_buf_t paths = { 0 };
    rc = desktop_uri_list_to_nul_paths(captured.data, captured.len, &paths);
    desktop_buf_free(&captured);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&paths);
        return rc;
    }
    if (paths.len == 0u) {
        desktop_buf_free(&paths);
        return BLOOD_DESKTOP_OK;
    }
    uint8_t *owned = paths.data;
    size_t owned_len = paths.len;
    paths.data = NULL;
    if (!desktop_slot_store_owned(owned, owned_len, BLOOD_DESKTOP_MAX_RESULT_BYTES, out_token, out_len)) {
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_clipboard_write_files(const uint8_t *paths_nul, uint64_t paths_nul_len) {
    if (!desktop_has_wayland()) return BLOOD_DESKTOP_ERR_FAILED;
    desktop_buf_t uris = { 0 };
    int32_t rc = desktop_nul_paths_to_uri_list(paths_nul, paths_nul_len, &uris);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&uris);
        return rc;
    }
    char *argv[] = { "wl-copy", "--type", DESKTOP_URI_LIST_MIME, NULL };
    int code = -1;
    rc = desktop_spawn(argv, uris.data, uris.len, NULL, 0u, 5000, &code);
    desktop_buf_free(&uris);
    if (rc != BLOOD_DESKTOP_OK) return rc;
    return code == 0 ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_FAILED;
}

int32_t blood_ui_desktop_clipboard_read_png(uint64_t *out_token, uint64_t *out_len) {
    if (out_token == NULL || out_len == NULL || out_token == out_len) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    desktop_clear_out(out_token, out_len);
    if (!desktop_has_wayland()) return BLOOD_DESKTOP_ERR_FAILED;

    char *argv[] = { "wl-paste", "--type", DESKTOP_PNG_MIME, "--no-newline", NULL };
    desktop_buf_t captured = { 0 };
    int code = -1;
    int32_t rc = desktop_spawn(argv, NULL, 0u, &captured, (size_t)BLOOD_DESKTOP_MAX_CLIPBOARD_PNG_BYTES,
                               5000, &code);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&captured);
        return rc;
    }
    if (code != 0 || captured.len == 0u) {
        desktop_buf_free(&captured);
        return BLOOD_DESKTOP_OK;
    }
    uint8_t *owned = captured.data;
    size_t owned_len = captured.len;
    captured.data = NULL;
    if (!desktop_slot_store_owned(owned, owned_len, BLOOD_DESKTOP_MAX_CLIPBOARD_PNG_BYTES, out_token, out_len)) {
        return BLOOD_DESKTOP_ERR_FAILED;
    }
    return BLOOD_DESKTOP_OK;
}

int32_t blood_ui_desktop_clipboard_write_png(const uint8_t *png, uint64_t png_len) {
    if (png == NULL || png_len == 0u || png_len > BLOOD_DESKTOP_MAX_CLIPBOARD_PNG_BYTES) {
        return BLOOD_DESKTOP_ERR_INVALID_ARG;
    }
    if (!desktop_has_wayland()) return BLOOD_DESKTOP_ERR_FAILED;
    char *argv[] = { "wl-copy", "--type", DESKTOP_PNG_MIME, NULL };
    int code = -1;
    int32_t rc = desktop_spawn(argv, png, (size_t)png_len, NULL, 0u, 5000, &code);
    if (rc != BLOOD_DESKTOP_OK) return rc;
    return code == 0 ? BLOOD_DESKTOP_OK : BLOOD_DESKTOP_ERR_FAILED;
}

#ifdef BLOOD_UI_DESKTOP_TESTING
int blood_ui_desktop_test_uri_roundtrip(const char *path, char *out, size_t out_cap) {
    if (path == NULL || out == NULL || out_cap == 0u) return 0;
    desktop_buf_t uris = { 0 };
    size_t plen = strlen(path);
    desktop_buf_t nul = { 0 };
    if (!desktop_buf_append(&nul, path, plen)) return 0;
    int32_t rc = desktop_nul_paths_to_uri_list(nul.data, (uint64_t)nul.len, &uris);
    desktop_buf_free(&nul);
    if (rc != BLOOD_DESKTOP_OK) {
        desktop_buf_free(&uris);
        return 0;
    }
    desktop_buf_t parsed = { 0 };
    rc = desktop_uri_list_to_nul_paths(uris.data, uris.len, &parsed);
    desktop_buf_free(&uris);
    if (rc != BLOOD_DESKTOP_OK || parsed.len + 1u > out_cap) {
        desktop_buf_free(&parsed);
        return 0;
    }
    memcpy(out, parsed.data, parsed.len);
    out[parsed.len] = '\0';
    desktop_buf_free(&parsed);
    return 1;
}

int blood_ui_desktop_test_parse_uri_list(const char *list, char *out, size_t out_cap) {
    if (list == NULL || out == NULL || out_cap == 0u) return 0;
    desktop_buf_t parsed = { 0 };
    int32_t rc = desktop_uri_list_to_nul_paths((const uint8_t *)list, strlen(list), &parsed);
    if (rc != BLOOD_DESKTOP_OK || parsed.len + 1u > out_cap) {
        desktop_buf_free(&parsed);
        return 0;
    }
    memcpy(out, parsed.data, parsed.len);
    out[parsed.len] = '\0';
    size_t n = parsed.len;
    desktop_buf_free(&parsed);
    return (int)n;
}
#endif
