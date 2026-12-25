/*
 * jd-tray - StatusNotifierItem/AppIndicator tray for the JDownloader2 AppImage
 *
 * Replaces JDownloader's broken Java AWT/XEmbed tray icon. Communicates with
 * JDownloader through its local "deprecated" HTTP API (127.0.0.1:3128 by
 * default) which JDownloader2.sh enables in RemoteAPIConfig.json.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <libayatana-appindicator/app-indicator.h>
#include <libdbusmenu-glib/menuitem.h>
#include <libdbusmenu-gtk/menuitem.h>
#include <libdbusmenu-gtk/parser.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int api_port = 3128;
static gchar *icon_path = NULL;
static gchar *java_bin = NULL;
static gchar *jar_path = NULL;
static gchar *data_dir = NULL;
static gchar *lock_path = NULL;
static gchar *tray_cfg_path = NULL;
static gchar *theme_images_dir = NULL;
static gchar *icons_override_dir = NULL;
static int lock_fd = -1;

static AppIndicator *indicator = NULL;
static GMainLoop *main_loop = NULL;
static GAsyncQueue *action_queue = NULL;
static volatile gint running = 1;

static GtkWidget *item_status = NULL;
static GtkWidget *item_show = NULL;
static GtkWidget *item_hide = NULL;
static GtkWidget *item_start = NULL;
static GtkWidget *item_stop = NULL;
static GtkWidget *item_pause = NULL;
static GtkWidget *item_update = NULL;
static GtkWidget *item_reconnect = NULL;
static GtkWidget *item_open_folder = NULL;
static GtkWidget *item_premium = NULL;
static GtkWidget *item_clipboard = NULL;
static GtkWidget *item_auto_reconnect = NULL;
static GtkWidget *item_speed_limit = NULL;
static GtkWidget *item_chunks = NULL;
static GtkWidget *item_parallel = NULL;
static GtkWidget *item_per_host = NULL;
static GtkWidget *item_speed_value = NULL;
static GtkWidget *item_settings = NULL;
static GtkWidget *item_exit = NULL;

static gboolean updating_ui = FALSE;
static gboolean menu_icons_ready = FALSE;
static gboolean ui_pause_state = FALSE;
static gchar *last_tooltip_body = NULL;
static gint64 last_cfg_read_ms = 0;

static gboolean apply_menu_icons(void);
static gboolean jd_theme_icons_present(void);

typedef struct {
    gboolean online;
    gboolean running;
    gboolean pause;
    gboolean limit;
    gboolean reconnect;
    gboolean clipboard;
    gboolean premium;
    gboolean stopafter;
    gint64 speed;
    gint64 limitspeed;
    gint64 download_current;
    gint64 download_complete;
    gchar state[64];
} ApiStatus;

static ApiStatus g_status = {0};
static GMutex g_status_lock;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

static gchar *read_file_alloc(const gchar *path, gsize *len_out) {
    gchar *contents = NULL;
    gsize len = 0;
    if (g_file_get_contents(path, &contents, &len, NULL)) {
        if (len_out) {
            *len_out = len;
        }
        return contents;
    }
    return NULL;
}

static const gchar *json_value_ptr(const gchar *json, const gchar *key) {
    if (!json || !key) {
        return NULL;
    }
    gchar *needle = g_strdup_printf("\"%s\"", key);
    const gchar *p = json;
    const gchar *ret = NULL;
    while ((p = strstr(p, needle)) != NULL) {
        const gchar *q = p + strlen(needle);
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                q++;
            }
            ret = q;
            break;
        }
        p = q;
    }
    g_free(needle);
    return ret;
}

static gboolean json_get_bool(const gchar *json, const gchar *key, gboolean def) {
    const gchar *p = json_value_ptr(json, key);
    if (!p) {
        return def;
    }
    if (g_str_has_prefix(p, "true")) {
        return TRUE;
    }
    if (g_str_has_prefix(p, "false")) {
        return FALSE;
    }
    return def;
}

static gint64 json_get_int64(const gchar *json, const gchar *key, gint64 def) {
    const gchar *p = json_value_ptr(json, key);
    if (!p) {
        return def;
    }
    if (!(g_ascii_isdigit(*p) || *p == '-' || *p == '+')) {
        return def;
    }
    gchar *end = NULL;
    gint64 v = g_ascii_strtoll(p, &end, 10);
    if (end == p) {
        return def;
    }
    return v;
}

static gchar *json_get_string_dup(const gchar *json, const gchar *key, const gchar *def) {
    const gchar *p = json_value_ptr(json, key);
    if (!p || *p != '"') {
        return def ? g_strdup(def) : NULL;
    }
    p++;
    GString *out = g_string_new(NULL);
    while (*p) {
        if (*p == '"') {
            break;
        }
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n':
                g_string_append_c(out, '\n');
                break;
            case 'r':
                g_string_append_c(out, '\r');
                break;
            case 't':
                g_string_append_c(out, '\t');
                break;
            case 'b':
                g_string_append_c(out, '\b');
                break;
            case 'f':
                g_string_append_c(out, '\f');
                break;
            case 'u': {
                if (g_ascii_isxdigit(p[1]) && g_ascii_isxdigit(p[2]) && g_ascii_isxdigit(p[3])
                        && g_ascii_isxdigit(p[4])) {
                    gunichar ch = (gunichar)g_ascii_strtoull(p + 1, NULL, 16);
                    p += 4;
                    g_string_append_unichar(out, ch);
                }
                break;
            }
            default:
                g_string_append_c(out, *p);
                break;
            }
            p++;
            continue;
        }
        g_string_append_c(out, *p);
        p++;
    }
    return g_string_free(out, FALSE);
}

static gchar *json_set_literal_flat(const gchar *json_in, const gchar *key, const gchar *literal) {
    const gchar *json = (json_in && *json_in) ? json_in : "{}";
    gchar *needle = g_strdup_printf("\"%s\"", key);
    const gchar *p = json;
    gboolean replaced = FALSE;
    GString *out = g_string_new(NULL);

    while ((p = strstr(p, needle)) != NULL) {
        const gchar *after_key = p + strlen(needle);
        const gchar *q = after_key;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }
        if (*q != ':') {
            p = after_key;
            continue;
        }
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
            q++;
        }
        const gchar *val_start = q;
        const gchar *val_end = q;
        if (*val_start == '"') {
            val_end = val_start + 1;
            while (*val_end) {
                if (*val_end == '\\' && val_end[1]) {
                    val_end += 2;
                    continue;
                }
                if (*val_end == '"') {
                    val_end++;
                    break;
                }
                val_end++;
            }
        } else if (*val_start == '{' || *val_start == '[') {
            gchar open = *val_start;
            gchar close = open == '{' ? '}' : ']';
            int depth = 0;
            gboolean in_str = FALSE;
            val_end = val_start;
            while (*val_end) {
                if (in_str) {
                    if (*val_end == '\\' && val_end[1]) {
                        val_end += 2;
                        continue;
                    }
                    if (*val_end == '"') {
                        in_str = FALSE;
                    }
                } else {
                    if (*val_end == '"') {
                        in_str = TRUE;
                    } else if (*val_end == open) {
                        depth++;
                    } else if (*val_end == close) {
                        depth--;
                        if (depth == 0) {
                            val_end++;
                            break;
                        }
                    }
                }
                val_end++;
            }
        } else {
            val_end = val_start;
            while (*val_end && *val_end != ',' && *val_end != '}' && *val_end != ']'
                    && *val_end != ' ' && *val_end != '\t' && *val_end != '\r' && *val_end != '\n') {
                val_end++;
            }
        }
        g_string_append_len(out, json, p - json);
        g_string_append_printf(out, "\"%s\":%s", key, literal);
        g_string_append(out, val_end);
        replaced = TRUE;
        break;
    }

    if (!replaced) {
        g_string_free(out, TRUE);
        const gchar *last = g_strrstr(json, "}");
        if (!last) {
            gchar *ret = g_strdup_printf("{\"%s\":%s}", key, literal);
            g_free(needle);
            return ret;
        }
        gboolean non_empty = FALSE;
        const gchar *first = NULL;
        for (const gchar *c = json; c < last; c++) {
            if (*c == '{' && !first) {
                first = c + 1;
                continue;
            }
        }
        if (first) {
            for (const gchar *c = first; c < last; c++) {
                if (*c != ' ' && *c != '\t' && *c != '\r' && *c != '\n') {
                    non_empty = TRUE;
                    break;
                }
            }
        }
        out = g_string_new_len(json, (gssize)(last - json));
        g_string_append_printf(out, "%s\"%s\":%s}", non_empty ? "," : "", key, literal);
        g_string_append(out, last + 1);
    }

    g_free(needle);
    return g_string_free(out, FALSE);
}

static gboolean json_flat_get_int(const gchar *json, const gchar *key, gint *out) {
    const gchar *p = json_value_ptr(json, key);
    if (!p) {
        return FALSE;
    }
    if (!(g_ascii_isdigit(*p) || *p == '-' || *p == '+')) {
        return FALSE;
    }
    gchar *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) {
        return FALSE;
    }
    *out = (gint)v;
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* JSON config preparation                                                    */
/* ------------------------------------------------------------------------- */

static int prepare_config(const gchar *cfg_dir) {
    if (g_mkdir_with_parents(cfg_dir, 0755) != 0) {
        g_printerr("jd-tray: cannot create %s: %s\n", cfg_dir, g_strerror(errno));
        return 1;
    }
    gchar *cfg_path = g_build_filename(cfg_dir, "org.jdownloader.api.RemoteAPIConfig.json", NULL);
    gchar *json = read_file_alloc(cfg_path, NULL);
    if (!json) {
        json = g_strdup("{}");
    }
    int port = 3128;

    if (!json_flat_get_int(json, "deprecatedapiport", &port) || port < 1 || port > 65535) {
        gchar *lit_port = g_strdup_printf("%d", 3128);
        gchar *tmp = json_set_literal_flat(json, "deprecatedapiport", lit_port);
        g_free(lit_port);
        g_free(json);
        json = tmp;
        port = 3128;
    }
    gchar *tmp = json_set_literal_flat(json, "deprecatedapienabled", "true");
    g_free(json);
    json = tmp;
    tmp = json_set_literal_flat(json, "deprecatedapilocalhostonly", "true");
    g_free(json);
    json = tmp;

    GString *final = g_string_new(json);
    if (final->len == 0 || final->str[final->len - 1] != '\n') {
        g_string_append_c(final, '\n');
    }
    if (!g_file_set_contents(cfg_path, final->str, (gssize)final->len, NULL)) {
        g_printerr("jd-tray: cannot write %s\n", cfg_path);
        g_string_free(final, TRUE);
        g_free(json);
        g_free(cfg_path);
        return 1;
    }
    g_print("%d\n", port);
    g_string_free(final, TRUE);
    g_free(json);
    g_free(cfg_path);

    // The native minimize-to-tray path is broken on Linux (the window cannot
    // be restored). Force the minimise action to the taskbar; the
    // corresponding setting is greyed out in JDownloader's settings panel.
    gchar *tray_cfg = g_build_filename(cfg_dir, "org.jdownloader.gui.jdtrayicon.TrayExtension.json", NULL);
    gchar *tray_json = read_file_alloc(tray_cfg, NULL);
    if (tray_json && strstr(tray_json, "\"onminimizeaction\"")) {
        gchar *updated = json_set_literal_flat(tray_json, "onminimizeaction", "\"TO_TASKBAR\"");
        if (updated) {
            g_file_set_contents(tray_cfg, updated, -1, NULL);
            g_free(updated);
        }
    }
    g_free(tray_json);
    g_free(tray_cfg);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Local HTTP API client                                                      */
/* ------------------------------------------------------------------------- */

static gboolean send_all(int fd, const gchar *data, gsize len) {
    gsize off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return FALSE;
        }
        if (n == 0) {
            return FALSE;
        }
        off += (gsize)n;
    }
    return TRUE;
}

static gchar *decode_chunked(const gchar *body) {
    GString *out = g_string_new(NULL);
    const gchar *p = body;
    while (*p) {
        gchar *end = NULL;
        unsigned long sz = strtoul(p, &end, 16);
        if (end == p) {
            break;
        }
        p = end;
        while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') {
            p++;
        }
        if (sz == 0) {
            break;
        }
        gsize remaining = (gsize)strlen(p);
        if (sz > remaining) {
            sz = remaining;
        }
        g_string_append_len(out, p, (gssize)sz);
        p += sz;
        while (*p == '\r' || *p == '\n') {
            p++;
        }
    }
    return g_string_free(out, FALSE);
}

static gboolean http_get_path(const gchar *path, gchar **response_out, int timeout_ms) {
    if (response_out) {
        *response_out = NULL;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return FALSE;
    }
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)api_port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return FALSE;
    }

    gchar *req = g_strdup_printf(
            "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUser-Agent: jd-tray\r\nConnection: close\r\n\r\n",
            path, api_port);
    gboolean sent = send_all(fd, req, strlen(req));
    g_free(req);
    if (!sent) {
        close(fd);
        return FALSE;
    }

    GString *raw = g_string_new(NULL);
    gchar buf[4096];
    gboolean read_error = FALSE;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            g_string_append_len(raw, buf, n);
            if (raw->len > 2 * 1024 * 1024) {
                break;
            }
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        read_error = TRUE;
        break;
    }
    close(fd);
    if (raw->len == 0 || (read_error && raw->len == 0)) {
        g_string_free(raw, TRUE);
        return FALSE;
    }

    gboolean ok = FALSE;
    int status = 0;
    if (sscanf(raw->str, "HTTP/%*s %d", &status) != 1 || status != 200) {
        g_string_free(raw, TRUE);
        return FALSE;
    }
    const gchar *header_end = strstr(raw->str, "\r\n\r\n");
    if (!header_end) {
        g_string_free(raw, TRUE);
        return FALSE;
    }
    gchar *headers = g_strndup(raw->str, (gsize)(header_end - raw->str));
    gboolean chunked = FALSE;
    gchar *lower = g_ascii_strdown(headers, -1);
    if (strstr(lower, "transfer-encoding:") && strstr(lower, "chunked")) {
        chunked = TRUE;
    }
    g_free(lower);
    g_free(headers);

    const gchar *body = header_end + 4;
    gchar *decoded = chunked ? decode_chunked(body) : g_strdup(body);
    if (response_out) {
        *response_out = decoded;
    } else {
        g_free(decoded);
    }
    ok = TRUE;
    g_string_free(raw, TRUE);
    return ok;
}

static gchar *url_escape(const gchar *s) {
    return g_uri_escape_string(s ? s : "", NULL, FALSE);
}

static gboolean config_get_raw(const gchar *key, gchar **resp_out, int timeout_ms) {
    gchar *ekey = url_escape(key);
    gchar *path = g_strdup_printf(
            "/config/get?interfaceName=org.jdownloader.settings.GeneralSettings&storage=null&key=%s",
            ekey);
    gboolean ok = http_get_path(path, resp_out, timeout_ms);
    g_free(path);
    g_free(ekey);
    return ok;
}

static gint64 config_get_int64(const gchar *key, gint64 def) {
    gchar *resp = NULL;
    gint64 v = def;
    if (config_get_raw(key, &resp, 2000)) {
        v = json_get_int64(resp, "data", def);
    }
    g_free(resp);
    return v;
}

static gboolean config_get_bool(const gchar *key, gboolean def) {
    gchar *resp = NULL;
    gboolean v = def;
    if (config_get_raw(key, &resp, 2000)) {
        v = json_get_bool(resp, "data", def);
    }
    g_free(resp);
    return v;
}

static gchar *config_get_string(const gchar *key, const gchar *def) {
    gchar *resp = NULL;
    gchar *v = NULL;
    if (config_get_raw(key, &resp, 2000)) {
        v = json_get_string_dup(resp, "data", NULL);
        if (v && strcmp(v, "null") == 0) {
            g_free(v);
            v = NULL;
        }
    }
    g_free(resp);
    return v ? v : (def ? g_strdup(def) : NULL);
}

static gboolean config_set_value(const gchar *key, const gchar *value) {
    gchar *ekey = url_escape(key);
    gchar *eval = url_escape(value);
    gchar *path = g_strdup_printf(
            "/config/set?interfaceName=org.jdownloader.settings.GeneralSettings&storage=null&key=%s&value=%s",
            ekey, eval);
    gboolean ok = http_get_path(path, NULL, 5000);
    g_free(path);
    g_free(eval);
    g_free(ekey);
    return ok;
}

static gboolean config_set_int(const gchar *key, gint64 value) {
    gchar *v = g_strdup_printf("%" G_GINT64_FORMAT, value);
    gboolean ok = config_set_value(key, v);
    g_free(v);
    return ok;
}

static gboolean config_set_bool(const gchar *key, gboolean value) {
    return config_set_value(key, value ? "true" : "false");
}

/* ------------------------------------------------------------------------- */
/* Actions                                                                    */
/* ------------------------------------------------------------------------- */

static void queue_api_action(const gchar *path) {
    if (action_queue && path) {
        g_async_queue_push(action_queue, g_strdup(path));
    }
}

static gpointer action_worker(gpointer user_data) {
    (void)user_data;
    for (;;) {
        gchar *path = g_async_queue_pop(action_queue);
        if (!path) {
            break;
        }
        gchar *resp = NULL;
        http_get_path(path, &resp, 10000);
        g_free(resp);
        g_free(path);
    }
    return NULL;
}

static void spawn_jd_command(const gchar *command) {
    if (!java_bin || !jar_path || !command) {
        return;
    }
    gchar *argv[] = { java_bin, "-jar", jar_path, (gchar *)command, NULL };
    GError *error = NULL;
    if (!g_spawn_async(NULL, argv, NULL,
            G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, &error)) {
        g_printerr("jd-tray: cannot run JDownloader command %s: %s\n", command,
                error ? error->message : "unknown error");
        if (error) {
            g_error_free(error);
        }
    }
}

static gboolean open_uri_idle(gpointer user_data) {
    gchar *uri = (gchar *)user_data;
    GError *error = NULL;
    if (!g_app_info_launch_default_for_uri(uri, NULL, &error)) {
        g_printerr("jd-tray: cannot open %s: %s\n", uri,
                error ? error->message : "unknown error");
        if (error) {
            g_error_free(error);
        }
    }
    g_free(uri);
    return G_SOURCE_REMOVE;
}

static gchar *expand_home_path(const gchar *path) {
    if (!path || !*path) {
        return NULL;
    }
    if (path[0] == '~' && (path[1] == '\0' || path[1] == '/')) {
        return g_build_filename(g_get_home_dir(), path[1] ? path + 2 : "", NULL);
    }
    return g_strdup(path);
}

/*
 * Find an existing directory to open. JDownloader's own "open download folder"
 * action walks up to the first existing parent; we first create the configured
 * folder if it is a plain path so clicking the entry opens the actual download
 * folder instead of silently failing when it does not exist yet.
 */
static gchar *resolve_open_folder(const gchar *configured) {
    gchar *path = expand_home_path(configured);
    if (!path || !*path) {
        g_free(path);
        return NULL;
    }
    if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
        return path;
    }
    if (!strchr(path, '<') && !strchr(path, '>') && !g_file_test(path, G_FILE_TEST_EXISTS)) {
        if (g_mkdir_with_parents(path, 0755) == 0) {
            return path;
        }
    }
    while (path && *path) {
        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            return path;
        }
        gchar *parent = g_path_get_dirname(path);
        if (g_strcmp0(parent, path) == 0) {
            g_free(parent);
            break;
        }
        g_free(path);
        path = parent;
    }
    g_free(path);
    return NULL;
}

static gpointer open_folder_thread(gpointer user_data) {
    (void)user_data;
    const gchar *dl = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    gchar *configured = config_get_string("defaultdownloadfolder", NULL);
    gchar *folder = resolve_open_folder(configured);
    if (!folder || !*folder) {
        g_free(folder);
        folder = resolve_open_folder(dl && *dl ? dl : NULL);
    }
    g_free(configured);
    if (!folder || !*folder) {
        g_free(folder);
        folder = resolve_open_folder(g_get_home_dir());
    }
    gchar *uri = folder ? g_filename_to_uri(folder, NULL, NULL) : NULL;
    if (uri) {
        g_idle_add(open_uri_idle, uri);
    }
    g_free(folder);
    return NULL;
}

static void on_start_downloads(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/toolbar/startDownloads");
}

static void on_stop_downloads(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/toolbar/stopDownloads");
}

static void on_pause_downloads(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/toolbar/togglePauseDownloads");
}

static void on_update(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/toolbar/triggerUpdate");
}

static void on_reconnect(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/reconnect/doReconnect");
}

static void on_open_folder(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    g_thread_unref(g_thread_new("jd-tray-open-folder", open_folder_thread, NULL));
}

static void on_toggle(GtkCheckMenuItem *item, gpointer data) {
    (void)item;
    if (updating_ui) {
        return;
    }
    const gchar *which = (const gchar *)data;
    if (!which) {
        return;
    }
    if (g_strcmp0(which, "premium") == 0) {
        queue_api_action("/toolbar/togglePremium");
    } else if (g_strcmp0(which, "clipboard") == 0) {
        queue_api_action("/toolbar/toggleClipboardMonitoring");
    } else if (g_strcmp0(which, "reconnect") == 0) {
        queue_api_action("/toolbar/toggleAutomaticReconnect");
    } else if (g_strcmp0(which, "speedlimit") == 0) {
        queue_api_action("/toolbar/toggleDownloadSpeedLimit");
    }
}

static void on_show_window(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    spawn_jd_command("--focus");
}

static void on_hide_window(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    spawn_jd_command("--minimize");
}

static void on_exit_click(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    queue_api_action("/system/exitJD");
}

static GtkWidget *add_item(GtkWidget *menu, const gchar *label, GCallback cb, gpointer data) {
    GtkWidget *item = gtk_menu_item_new_with_label(label);
    if (cb) {
        g_signal_connect(item, "activate", cb, data);
    }
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return item;
}

static GtkWidget *add_check_item(GtkWidget *menu, const gchar *label, const gchar *name) {
    GtkWidget *item = gtk_check_menu_item_new_with_label(label);
    g_signal_connect(item, "toggled", G_CALLBACK(on_toggle), (gpointer)name);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return item;
}

static GtkWidget *add_separator(GtkWidget *menu) {
    GtkWidget *sep = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), sep);
    return sep;
}

static GtkWidget *add_submenu(GtkWidget *menu, const gchar *label, GtkWidget **owner) {
    GtkWidget *item = gtk_menu_item_new_with_label(label);
    if (owner) {
        *owner = item;
    }
    GtkWidget *submenu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), submenu);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return submenu;
}

/* ------------------------------------------------------------------------- */
/* Menu icons (JDownloader theme PNGs, freedesktop icon names as fallback)    */
/* ------------------------------------------------------------------------- */

static GdkPixbuf *load_theme_icon(const gchar *relpath) {
    if (!relpath || !*relpath) {
        return NULL;
    }
    if (icons_override_dir && *icons_override_dir) {
        gchar *path = g_build_filename(icons_override_dir, relpath, NULL);
        GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
        if (pixbuf) {
            return pixbuf;
        }
    }
    if (!theme_images_dir) {
        return NULL;
    }
    gchar *path = g_build_filename(theme_images_dir, relpath, NULL);
    GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path, NULL);
    g_free(path);
    return pixbuf;
}

static gboolean jd_theme_icons_present(void) {
    if (icons_override_dir && *icons_override_dir) {
        GdkPixbuf *pixbuf = load_theme_icon("media-playback-start.png");
        if (pixbuf) {
            g_object_unref(pixbuf);
            return TRUE;
        }
    }
    if (!theme_images_dir) {
        return FALSE;
    }
    GdkPixbuf *pixbuf = load_theme_icon("media-playback-start.png");
    if (!pixbuf) {
        return FALSE;
    }
    g_object_unref(pixbuf);
    return TRUE;
}

static gboolean set_item_icon(GtkWidget *item, const gchar *jd_relpath,
        const gchar *fallback_icon_name) {
    if (!item) {
        return TRUE;
    }
    DbusmenuMenuitem *mi = dbusmenu_gtk_parse_get_cached_item(item);
    if (!mi) {
        return FALSE;
    }
    GdkPixbuf *pixbuf = load_theme_icon(jd_relpath);
    if (pixbuf) {
        dbusmenu_menuitem_property_remove(mi, "icon-name");
        dbusmenu_menuitem_property_set_image(mi, "icon-data", pixbuf);
        g_object_unref(pixbuf);
    } else if (fallback_icon_name && *fallback_icon_name) {
        dbusmenu_menuitem_property_remove(mi, "icon-data");
        dbusmenu_menuitem_property_set(mi, "icon-name", fallback_icon_name);
    }
    return TRUE;
}

static void update_pause_icon(void) {
    set_item_icon(item_pause,
            ui_pause_state ? "media-playback-start.png" : "media-playback-pause.png",
            ui_pause_state ? "media-playback-start-symbolic" : "media-playback-pause-symbolic");
}

static gboolean apply_menu_icons(void) {
    gboolean ok = TRUE;
    ok = set_item_icon(item_show, "logo/jd_logo_64_64.png", "view-restore-symbolic") && ok;
    ok = set_item_icon(item_hide, NULL, "window-minimize-symbolic") && ok;
    ok = set_item_icon(item_start, "media-playback-start.png", "media-playback-start-symbolic") && ok;
    ok = set_item_icon(item_stop, "media-playback-stop.png", "media-playback-stop-symbolic") && ok;
    ok = set_item_icon(item_pause,
            ui_pause_state ? "media-playback-start.png" : "media-playback-pause.png",
            ui_pause_state ? "media-playback-start-symbolic" : "media-playback-pause-symbolic") && ok;
    ok = set_item_icon(item_update, "update.png", "software-update-available-symbolic") && ok;
    ok = set_item_icon(item_reconnect, "reconnect.png", "view-refresh-symbolic") && ok;
    ok = set_item_icon(item_open_folder, "folder_open.png", "folder-open-symbolic") && ok;
    ok = set_item_icon(item_premium, "premium.png", "starred-symbolic") && ok;
    ok = set_item_icon(item_clipboard, "clipboard.png", "edit-paste-symbolic") && ok;
    ok = set_item_icon(item_auto_reconnect, "auto-reconnect.png", "view-refresh-symbolic") && ok;
    ok = set_item_icon(item_speed_limit, "speed.png", "preferences-system-time-symbolic") && ok;
    ok = set_item_icon(item_settings, "settings.png", "preferences-system-symbolic") && ok;
    ok = set_item_icon(item_chunks, "chunks.png", "network-transmit-receive-symbolic") && ok;
    ok = set_item_icon(item_parallel, "paralell.png", "view-grid-symbolic") && ok;
    ok = set_item_icon(item_per_host, "batch.png", "network-server-symbolic") && ok;
    ok = set_item_icon(item_speed_value, "speed.png", "preferences-system-time-symbolic") && ok;
    ok = set_item_icon(item_exit, "exit.png", "application-exit-symbolic") && ok;
    return ok;
}

static void on_chunks_dialog(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    gint64 cur = config_get_int64("maxchunksperfile", 1);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
            "JDownloader 2 — Connexions par fichier", NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "_Annuler", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new("Nombre maximum de connexions par fichier :");
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    GtkWidget *spin = gtk_spin_button_new_with_range(1, 20, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), cur > 0 ? (gdouble)cur : 1.0);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 4);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        gint64 v = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        config_set_int("maxchunksperfile", v);
    }
    gtk_widget_destroy(dialog);
}

static void on_parallel_dialog(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    gint64 cur = config_get_int64("maxsimultanedownloads", 3);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
            "JDownloader 2 — Téléchargements parallèles", NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "_Annuler", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new("Nombre maximum de téléchargements simultanés :");
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    GtkWidget *spin = gtk_spin_button_new_with_range(1, 20, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), cur > 0 ? (gdouble)cur : 3.0);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 4);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        gint64 v = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        config_set_int("maxsimultanedownloads", v);
    }
    gtk_widget_destroy(dialog);
}

static void on_per_host_dialog(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    gboolean enabled = config_get_bool("maxdownloadsperhostenabled", FALSE);
    gint64 cur = config_get_int64("maxsimultanedownloadsperhost", 1);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
            "JDownloader 2 — Téléchargements par hôte", NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "_Annuler", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *check = gtk_check_button_new_with_label("Activer la limite de téléchargements par hôte");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(check), enabled);
    GtkWidget *label = gtk_label_new("Nombre maximum de téléchargements par hôte :");
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    GtkWidget *spin = gtk_spin_button_new_with_range(1, 20, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), cur > 0 ? (gdouble)cur : 1.0);
    gtk_box_pack_start(GTK_BOX(box), check, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 4);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        gboolean new_enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(check));
        gint64 v = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        config_set_bool("maxdownloadsperhostenabled", new_enabled);
        config_set_int("maxsimultanedownloadsperhost", v);
    }
    gtk_widget_destroy(dialog);
}

static void on_speed_limit_dialog(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    gint64 bytes = config_get_int64("downloadspeedlimit", 51200);
    gint64 kib = bytes / 1024;
    if (kib < 1) {
        kib = 50;
    }
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
            "JDownloader 2 — Limite de vitesse", NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            "_Annuler", GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new("Limite de vitesse (Ko/s) :");
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    GtkWidget *spin = gtk_spin_button_new_with_range(1, 100000, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), (gdouble)kib);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), spin, FALSE, FALSE, 4);
    gtk_widget_show_all(dialog);
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_OK) {
        gint64 v = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
        config_set_int("downloadspeedlimit", v * 1024);
    }
    gtk_widget_destroy(dialog);
}

static void on_indicator_activate(AppIndicator *ind, gint x, gint y, gpointer data) {
    (void)ind;
    (void)x;
    (void)y;
    (void)data;
    spawn_jd_command("--focus");
}

/* ------------------------------------------------------------------------- */
/* Configuration TrayExtension (lecture seule)                                */
/* ------------------------------------------------------------------------- */

static void read_tray_config(gboolean *enabled, gboolean *tooltip_enabled) {
    *enabled = TRUE;
    *tooltip_enabled = TRUE;
    if (!tray_cfg_path) {
        return;
    }
    gchar *contents = read_file_alloc(tray_cfg_path, NULL);
    if (!contents) {
        return;
    }
    *enabled = json_get_bool(contents, "enabled", TRUE);
    *tooltip_enabled = json_get_bool(contents, "tooltipenabled", TRUE);
    g_free(contents);
}

/* ------------------------------------------------------------------------- */
/* Formatting / UI                                                            */
/* ------------------------------------------------------------------------- */

static void format_size(gint64 bytes, gchar *buf, gsize buflen) {
    if (bytes < 0) {
        bytes = 0;
    }
    if (bytes >= 1024LL * 1024 * 1024) {
        g_snprintf(buf, buflen, "%.2f Go", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024LL * 1024) {
        g_snprintf(buf, buflen, "%.2f Mo", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024LL) {
        g_snprintf(buf, buflen, "%.1f Ko", (double)bytes / 1024.0);
    } else {
        g_snprintf(buf, buflen, "%" G_GINT64_FORMAT " o", bytes);
    }
}

static gchar *make_status_text(const ApiStatus *s) {
    if (!s->online) {
        return g_strdup("JDownloader : en attente…");
    }
    GString *out = g_string_new(NULL);
    if (s->pause) {
        g_string_append(out, "En pause");
    } else if (s->running || s->speed > 0) {
        gchar sp[64];
        format_size(s->speed, sp, sizeof(sp));
        g_string_append_printf(out, "Téléchargement — %s/s", sp);
        if (s->download_complete > 0) {
            double pct = (double)s->download_current * 100.0 / (double)s->download_complete;
            if (pct < 0) {
                pct = 0;
            }
            if (pct > 100) {
                pct = 100;
            }
            g_string_append_printf(out, " — %.0f %%", pct);
        }
    } else {
        g_string_append(out, "Inactif");
    }
    if (s->limit) {
        gchar ls[64];
        format_size(s->limitspeed, ls, sizeof(ls));
        g_string_append_printf(out, " — limite %s/s", ls);
    }
    return g_string_free(out, FALSE);
}

static void set_check_active(GtkWidget *item, gboolean active) {
    if (!item) {
        return;
    }
    if (gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item)) == active) {
        return;
    }
    updating_ui = TRUE;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), active);
    updating_ui = FALSE;
}

static void set_item_visible(GtkWidget *item, gboolean visible) {
    if (!item) {
        return;
    }
    if (gtk_widget_get_visible(item) != visible) {
        gtk_widget_set_visible(item, visible);
    }
}

static gboolean ui_tick(gpointer data) {
    (void)data;
    ApiStatus st;
    g_mutex_lock(&g_status_lock);
    st = g_status;
    g_mutex_unlock(&g_status_lock);

    gchar *status_text = make_status_text(&st);
    if (item_status) {
        gtk_menu_item_set_label(GTK_MENU_ITEM(item_status), status_text);
    }

    if (st.online) {
        set_item_visible(item_start, !st.running);
        set_item_visible(item_stop, st.running);
        set_item_visible(item_pause, st.running || st.pause);
        if (item_pause) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(item_pause),
                    st.pause ? "Reprendre les téléchargements" : "Pause des téléchargements");
        }
        if (st.pause != ui_pause_state) {
            ui_pause_state = st.pause;
            update_pause_icon();
        }
        set_check_active(item_premium, st.premium);
        set_check_active(item_clipboard, st.clipboard);
        set_check_active(item_auto_reconnect, st.reconnect);
        set_check_active(item_speed_limit, st.limit);
        if (item_speed_limit) {
            gchar ls[64];
            format_size(st.limit ? st.limitspeed : 0, ls, sizeof(ls));
            gchar *label = st.limit
                    ? g_strdup_printf("Limite de vitesse (%s/s)", ls)
                    : g_strdup("Limite de vitesse");
            gtk_menu_item_set_label(GTK_MENU_ITEM(item_speed_limit), label);
            g_free(label);
        }
    } else {
        set_item_visible(item_start, TRUE);
        set_item_visible(item_stop, FALSE);
        set_item_visible(item_pause, FALSE);
    }

    gint64 now_ms = g_get_monotonic_time() / 1000;
    if (now_ms - last_cfg_read_ms > 2000) {
        last_cfg_read_ms = now_ms;
        if (jd_theme_icons_present() && apply_menu_icons()) {
            menu_icons_ready = TRUE;
        } else if (!menu_icons_ready) {
            menu_icons_ready = apply_menu_icons();
        }
        gboolean enabled = TRUE;
        gboolean tooltip_enabled = TRUE;
        read_tray_config(&enabled, &tooltip_enabled);
        if (indicator) {
            app_indicator_set_status(indicator,
                    enabled ? APP_INDICATOR_STATUS_ACTIVE : APP_INDICATOR_STATUS_PASSIVE);
        }
        gchar *tooltip_body = (tooltip_enabled && enabled) ? g_strdup(status_text) : g_strdup("");
        if (!last_tooltip_body || g_strcmp0(last_tooltip_body, tooltip_body) != 0) {
            g_free(last_tooltip_body);
            last_tooltip_body = tooltip_body;
            if (indicator) {
                app_indicator_set_tooltip_title(indicator, "JDownloader 2");
                app_indicator_set_tooltip_body(indicator, last_tooltip_body);
            }
        } else {
            g_free(tooltip_body);
        }
    } else if (indicator && (!last_tooltip_body || g_strcmp0(last_tooltip_body, status_text) != 0)) {
        gboolean enabled = TRUE;
        gboolean tooltip_enabled = TRUE;
        read_tray_config(&enabled, &tooltip_enabled);
        if (tooltip_enabled && enabled) {
            g_free(last_tooltip_body);
            last_tooltip_body = g_strdup(status_text);
            app_indicator_set_tooltip_title(indicator, "JDownloader 2");
            app_indicator_set_tooltip_body(indicator, last_tooltip_body);
        }
    }

    g_free(status_text);
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------------- */
/* Status polling                                                             */
/* ------------------------------------------------------------------------- */

static gboolean jd_pid_alive(void) {
    if (!data_dir) {
        return FALSE;
    }
    gchar *pid_path = g_build_filename(data_dir, "JDownloader.pid", NULL);
    gchar *contents = read_file_alloc(pid_path, NULL);
    g_free(pid_path);
    if (!contents) {
        return FALSE;
    }
    gchar *end = NULL;
    long pid = strtol(contents, &end, 10);
    g_free(contents);
    if (end == NULL || pid <= 1) {
        return FALSE;
    }
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}

static gboolean poll_status(ApiStatus *out) {
    gchar *resp = NULL;
    if (!http_get_path("/toolbar/getStatus", &resp, 1500)) {
        g_free(resp);
        return FALSE;
    }
    ApiStatus s;
    memset(&s, 0, sizeof(s));
    s.online = TRUE;
    gchar *state = json_get_string_dup(resp, "state", "");
    if (state) {
        g_strlcpy(s.state, state, sizeof(s.state));
        g_free(state);
    }
    s.running = json_get_bool(resp, "running", FALSE);
    s.pause = json_get_bool(resp, "pause", FALSE);
    s.limit = json_get_bool(resp, "limit", FALSE);
    s.reconnect = json_get_bool(resp, "reconnect", FALSE);
    s.clipboard = json_get_bool(resp, "clipboard", FALSE);
    s.premium = json_get_bool(resp, "premium", FALSE);
    s.stopafter = json_get_bool(resp, "stopafter", FALSE);
    s.speed = json_get_int64(resp, "speed", 0);
    s.limitspeed = json_get_int64(resp, "limitspeed", 0);
    s.download_current = json_get_int64(resp, "download_current", 0);
    s.download_complete = json_get_int64(resp, "download_complete", 0);
    g_free(resp);
    *out = s;
    return TRUE;
}

static gboolean quit_idle(gpointer data) {
    (void)data;
    g_atomic_int_set(&running, 0);
    if (main_loop) {
        g_main_loop_quit(main_loop);
    }
    return G_SOURCE_REMOVE;
}

static gpointer poll_thread(gpointer user_data) {
    (void)user_data;
    gboolean seen_api = FALSE;
    gint64 first_try_ms = g_get_monotonic_time() / 1000;
    int dead_count = 0;
    int fail_count = 0;
    while (g_atomic_int_get(&running)) {
        ApiStatus s;
        if (poll_status(&s)) {
            g_mutex_lock(&g_status_lock);
            g_status = s;
            g_mutex_unlock(&g_status_lock);
            seen_api = TRUE;
            dead_count = 0;
            fail_count = 0;
        } else {
            g_mutex_lock(&g_status_lock);
            g_status.online = FALSE;
            g_mutex_unlock(&g_status_lock);
            fail_count++;
            if (seen_api) {
                if (!jd_pid_alive()) {
                    dead_count++;
                    if (dead_count >= 3) {
                        g_idle_add(quit_idle, NULL);
                        break;
                    }
                } else {
                    dead_count = 0;
                }
                if (fail_count >= 60) {
                    g_idle_add(quit_idle, NULL);
                    break;
                }
            } else {
                gint64 now_ms = g_get_monotonic_time() / 1000;
                if (now_ms - first_try_ms > 600000) {
                    g_idle_add(quit_idle, NULL);
                    break;
                }
            }
        }
        gint64 slept = 0;
        while (slept < 1000 && g_atomic_int_get(&running)) {
            g_usleep(100 * 1000);
            slept += 100;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Menu / indicator setup                                                     */
/* ------------------------------------------------------------------------- */

static void build_menu(void) {
    GtkWidget *menu = gtk_menu_new();

    item_status = add_item(menu, "JDownloader : démarrage…", NULL, NULL);
    gtk_widget_set_sensitive(item_status, FALSE);
    add_separator(menu);

    item_show = add_item(menu, "Afficher JDownloader", G_CALLBACK(on_show_window), NULL);
    item_hide = add_item(menu, "Masquer dans la zone de notification", G_CALLBACK(on_hide_window), NULL);
    add_separator(menu);

    item_start = add_item(menu, "Démarrer les téléchargements", G_CALLBACK(on_start_downloads), NULL);
    item_stop = add_item(menu, "Arrêter les téléchargements", G_CALLBACK(on_stop_downloads), NULL);
    item_pause = add_item(menu, "Pause des téléchargements", G_CALLBACK(on_pause_downloads), NULL);
    item_update = add_item(menu, "Vérifier les mises à jour", G_CALLBACK(on_update), NULL);
    item_reconnect = add_item(menu, "Reconnecter maintenant", G_CALLBACK(on_reconnect), NULL);
    item_open_folder = add_item(menu, "Ouvrir le dossier de téléchargement",
            G_CALLBACK(on_open_folder), NULL);
    add_separator(menu);

    item_premium = add_check_item(menu, "Premium activé", "premium");
    item_clipboard = add_check_item(menu, "Surveillance du presse-papiers", "clipboard");
    item_auto_reconnect = add_check_item(menu, "Reconnexion automatique", "reconnect");
    item_speed_limit = add_check_item(menu, "Limite de vitesse", "speedlimit");
    add_separator(menu);

    GtkWidget *settings = add_submenu(menu, "Réglages", &item_settings);
    item_chunks = add_item(settings, "Connexions par fichier…",
            G_CALLBACK(on_chunks_dialog), NULL);
    item_parallel = add_item(settings, "Téléchargements simultanés…",
            G_CALLBACK(on_parallel_dialog), NULL);
    item_per_host = add_item(settings, "Téléchargements par hôte…",
            G_CALLBACK(on_per_host_dialog), NULL);
    item_speed_value = add_item(settings, "Limite de vitesse (Ko/s)…",
            G_CALLBACK(on_speed_limit_dialog), NULL);
    add_separator(menu);

    item_exit = add_item(menu, "Quitter JDownloader", G_CALLBACK(on_exit_click), NULL);

    gtk_widget_show_all(menu);
    app_indicator_set_menu(indicator, GTK_MENU(menu));
    menu_icons_ready = apply_menu_icons();
}

static gboolean acquire_lock(void) {
    if (!lock_path) {
        return FALSE;
    }
    lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        return FALSE;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        lock_fd = -1;
        return FALSE;
    }
    gchar *pid = g_strdup_printf("%ld\n", (long)getpid());
    if (ftruncate(lock_fd, 0) == 0) {
        ssize_t ignored = write(lock_fd, pid, strlen(pid));
        (void)ignored;
    }
    g_free(pid);
    return TRUE;
}

static gboolean on_quit_signal(gpointer data) {
    (void)data;
    g_atomic_int_set(&running, 0);
    if (main_loop) {
        g_main_loop_quit(main_loop);
    }
    return G_SOURCE_REMOVE;
}

static void usage(const gchar *prog) {
    g_printerr("Usage: %s --icon PATH --port PORT --java PATH --jar PATH --data-dir DIR [--icons-dir DIR]\n"
               "       %s --prepare-config CFGDIR\n", prog, prog);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    gchar *prepare_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "--prepare-config") == 0 && i + 1 < argc) {
            prepare_dir = argv[++i];
        } else if (g_strcmp0(argv[i], "--icon") == 0 && i + 1 < argc) {
            g_free(icon_path);
            icon_path = g_strdup(argv[++i]);
        } else if (g_strcmp0(argv[i], "--port") == 0 && i + 1 < argc) {
            api_port = atoi(argv[++i]);
        } else if (g_strcmp0(argv[i], "--java") == 0 && i + 1 < argc) {
            g_free(java_bin);
            java_bin = g_strdup(argv[++i]);
        } else if (g_strcmp0(argv[i], "--jar") == 0 && i + 1 < argc) {
            g_free(jar_path);
            jar_path = g_strdup(argv[++i]);
        } else if (g_strcmp0(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            g_free(data_dir);
            data_dir = g_strdup(argv[++i]);
        } else if (g_strcmp0(argv[i], "--icons-dir") == 0 && i + 1 < argc) {
            g_free(icons_override_dir);
            icons_override_dir = g_strdup(argv[++i]);
        } else if (g_strcmp0(argv[i], "--help") == 0 || g_strcmp0(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    if (prepare_dir) {
        return prepare_config(prepare_dir);
    }

    if (!icon_path || !data_dir || !java_bin || !jar_path || api_port < 1 || api_port > 65535) {
        usage(argv[0]);
        return 2;
    }

    lock_path = g_build_filename(data_dir, "jd-tray.lock", NULL);
    if (!acquire_lock()) {
        return 0;
    }

    tray_cfg_path = g_build_filename(data_dir, "cfg",
            "org.jdownloader.gui.jdtrayicon.TrayExtension.json", NULL);
    if (!theme_images_dir) {
        theme_images_dir = g_build_filename(data_dir, "themes", "standard",
                "org", "jdownloader", "images", NULL);
    }

    g_mutex_init(&g_status_lock);
    g_status.online = FALSE;

    if (!gtk_init_check(&argc, &argv)) {
        g_printerr("jd-tray: cannot initialize GTK display\n");
        return 1;
    }

    action_queue = g_async_queue_new();
    g_thread_unref(g_thread_new("jd-tray-actions", action_worker, NULL));

    indicator = app_indicator_new("jd-tray", "jd-tray", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
    if (!indicator) {
        g_printerr("jd-tray: cannot create AppIndicator\n");
        return 1;
    }
    app_indicator_set_title(indicator, "JDownloader 2");
    app_indicator_set_icon_full(indicator, icon_path, "JDownloader 2");
    app_indicator_set_tooltip_title(indicator, "JDownloader 2");
    app_indicator_set_tooltip_body(indicator, "JDownloader : démarrage…");
    app_indicator_set_status(indicator, APP_INDICATOR_STATUS_ACTIVE);
    build_menu();
    app_indicator_set_secondary_activate_target(indicator, item_show);
    g_signal_connect(indicator, "activate", G_CALLBACK(on_indicator_activate), NULL);

    main_loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGTERM, on_quit_signal, NULL);
    g_unix_signal_add(SIGINT, on_quit_signal, NULL);
    g_timeout_add(500, ui_tick, NULL);
    g_thread_unref(g_thread_new("jd-tray-poll", poll_thread, NULL));

    g_main_loop_run(main_loop);

    g_atomic_int_set(&running, 0);
    g_free(last_tooltip_body);
    g_free(tray_cfg_path);
    g_free(theme_images_dir);
    g_free(icons_override_dir);
    g_free(lock_path);
    g_free(icon_path);
    g_free(java_bin);
    g_free(jar_path);
    g_free(data_dir);
    return 0;
}
