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
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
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

#include "jd-tray-i18n.h"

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
static GtkWidget *item_silent = NULL;
static GtkWidget *item_chunks = NULL;
static GtkWidget *item_parallel = NULL;
static GtkWidget *item_per_host = NULL;
static GtkWidget *item_speed_value = NULL;
static GtkWidget *item_settings = NULL;
static GtkWidget *item_exit = NULL;

static gboolean updating_ui = FALSE;
static gboolean menu_icons_ready = FALSE;
static gboolean ui_pause_state = FALSE;
static gboolean silent_mode_state = FALSE;
static gchar *last_tooltip_body = NULL;
static gint64 last_cfg_read_ms = 0;
static gint64 last_vis_check_ms = 0;
static gboolean cached_window_visible = FALSE;
static int last_icon_variant = -1;
static gchar *generated_icon_path = NULL;

typedef struct {
    gboolean enabled;
    gboolean tooltip_enabled;
    gboolean grey_icon;
    gboolean clipboard_indicator;
    gboolean hide_when_window_visible;
} TrayConfigValues;

static TrayConfigValues tray_cfg = { TRUE, TRUE, FALSE, FALSE, FALSE };

static gboolean apply_menu_icons(void);
static gboolean jd_theme_icons_present(void);
static void build_menu(void);
static void spawn_jd_command(const gchar *command);
static gboolean jd_window_visible(void);

typedef struct {
    gboolean online;
    gboolean running;
    gboolean pause;
    gboolean limit;
    gboolean reconnect;
    gboolean clipboard;
    gboolean premium;
    gboolean stopafter;
    gboolean update_available;
    gboolean silent;
    gint64 speed;
    gint64 limitspeed;
    gint64 download_current;
    gint64 download_complete;
    gchar state[64];
} ApiStatus;

static ApiStatus g_status = {0};
static GMutex g_status_lock;

static void update_tray_icon(const ApiStatus *st);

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

static const TrayI18nEntry *current_i18n = NULL;
static const gchar *current_lang_code = "en";

static const TrayI18nEntry *tray_i18n_lookup(const gchar *code) {
    if (!code || !*code) {
        return NULL;
    }
    for (guint i = 0; i < G_N_ELEMENTS(tray_i18n_entries); i++) {
        if (g_ascii_strcasecmp(tray_i18n_entries[i].code, code) == 0) {
            return &tray_i18n_entries[i];
        }
    }
    return NULL;
}

static const TrayI18nEntry *tray_i18n_find_code(const gchar *code) {
    if (!code || !*code) {
        return NULL;
    }
    gchar *norm = g_ascii_strdown(code, -1);
    for (gchar *p = norm; *p; p++) {
        if (*p == '.' || *p == '@') {
            *p = '\0';
            break;
        }
        if (*p == '-') {
            *p = '_';
        }
    }
    const TrayI18nEntry *found = NULL;
    if (g_str_has_prefix(norm, "zh")) {
        if (strstr(norm, "hant") || strstr(norm, "tw") ||
            strstr(norm, "hk") || strstr(norm, "mo")) {
            found = tray_i18n_lookup("zh_tw");
        } else {
            found = tray_i18n_lookup("zh_cn");
        }
    } else if (g_str_has_prefix(norm, "sr")) {
        if (strstr(norm, "latin") || strstr(norm, "latn")) {
            found = tray_i18n_lookup("sr_latn");
        } else {
            found = tray_i18n_lookup("sr");
        }
    } else if (g_str_has_prefix(norm, "pt")) {
        if (strstr(norm, "br")) {
            found = tray_i18n_lookup("pt_br");
        } else {
            found = tray_i18n_lookup("pt");
        }
    }
    if (!found) {
        found = tray_i18n_lookup(norm);
    }
    if (!found) {
        gchar *base = g_strdup(norm);
        gchar *cut = strchr(base, '_');
        if (cut) {
            *cut = '\0';
        }
        found = tray_i18n_lookup(base);
        g_free(base);
    }
    g_free(norm);
    return found;
}

static gchar *read_desired_language(void) {
    if (!data_dir) {
        return NULL;
    }
    gchar *path = g_build_filename(data_dir, "cfg", "language.json", NULL);
    gchar *contents = read_file_alloc(path, NULL);
    g_free(path);
    if (!contents) {
        return NULL;
    }
    gchar *p = contents;
    while (*p && g_ascii_isspace(*p)) {
        p++;
    }
    gchar *res = NULL;
    if (*p == '"') {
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
                default:
                    g_string_append_c(out, *p);
                    break;
                }
                p++;
                continue;
            }
            g_string_append_c(out, *p++);
        }
        res = g_string_free(out, FALSE);
    } else if (*p == '{') {
        res = json_get_string_dup(p, "value", NULL);
        if (!res) {
            res = json_get_string_dup(p, "language", NULL);
        }
        if (!res) {
            res = json_get_string_dup(p, "lang", NULL);
        }
    } else {
        const gchar *start = p;
        while (*p && !g_ascii_isspace(*p) && *p != ',' && *p != '}') {
            p++;
        }
        if (p > start) {
            res = g_strndup(start, (gsize)(p - start));
        }
    }
    g_free(contents);
    return res;
}

static void i18n_init(void) {
    current_i18n = NULL;
    current_lang_code = "en";
    gchar *desired = read_desired_language();
    if (desired && *desired) {
        const TrayI18nEntry *e = tray_i18n_find_code(desired);
        if (e) {
            current_i18n = e;
            current_lang_code = e->code;
        }
    }
    g_free(desired);
    if (!current_i18n) {
        const gchar * const *names = g_get_language_names();
        for (int i = 0; names && names[i]; i++) {
            const TrayI18nEntry *e = tray_i18n_find_code(names[i]);
            if (e) {
                current_i18n = e;
                current_lang_code = e->code;
                break;
            }
        }
    }
    if (!current_i18n) {
        current_i18n = tray_i18n_lookup("en");
        current_lang_code = "en";
    }
}

static gboolean i18n_refresh(void) {
    const TrayI18nEntry *old_table = current_i18n;
    const gchar *old_code = current_lang_code;
    i18n_init();
    return old_table != current_i18n || g_strcmp0(old_code, current_lang_code) != 0;
}

static const gchar *tr(TrayStringId id) {
    if ((int)id < 0 || id >= TR_COUNT) {
        return "";
    }
    if (current_i18n && current_i18n->strings[id]) {
        return current_i18n->strings[id];
    }
    return tray_i18n_en[id];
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

static gboolean config_get_raw_iface(const gchar *iface, const gchar *key,
        gchar **resp_out, int timeout_ms) {
    gchar *ekey = url_escape(key);
    gchar *path = g_strdup_printf(
            "/config/get?interfaceName=%s&storage=null&key=%s",
            iface, ekey);
    gboolean ok = http_get_path(path, resp_out, timeout_ms);
    g_free(path);
    g_free(ekey);
    return ok;
}

static gboolean config_get_raw(const gchar *key, gchar **resp_out, int timeout_ms) {
    return config_get_raw_iface("org.jdownloader.settings.GeneralSettings",
            key, resp_out, timeout_ms);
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

static gboolean config_set_value_iface(const gchar *iface, const gchar *key,
        const gchar *value) {
    gchar *ekey = url_escape(key);
    gchar *eval = url_escape(value);
    gchar *path = g_strdup_printf(
            "/config/set?interfaceName=%s&storage=null&key=%s&value=%s",
            iface, ekey, eval);
    gboolean ok = http_get_path(path, NULL, 5000);
    g_free(path);
    g_free(eval);
    g_free(ekey);
    return ok;
}

static gboolean config_set_value(const gchar *key, const gchar *value) {
    return config_set_value_iface("org.jdownloader.settings.GeneralSettings",
            key, value);
}

static gboolean config_set_int(const gchar *key, gint64 value) {
    gchar *v = g_strdup_printf("%" G_GINT64_FORMAT, value);
    gboolean ok = config_set_value(key, v);
    g_free(v);
    return ok;
}

static gboolean config_get_bool_iface(const gchar *iface, const gchar *key, gboolean def) {
    gchar *resp = NULL;
    gboolean v = def;
    if (config_get_raw_iface(iface, key, &resp, 2000)) {
        v = json_get_bool(resp, "data", def);
    }
    g_free(resp);
    return v;
}

static gboolean config_set_bool(const gchar *key, gboolean value) {
    return config_set_value(key, value ? "true" : "false");
}

static gboolean prompt_tray_password(void) {
    const gchar *iface = "org.jdownloader.settings.GraphicalUserInterfaceSettings";
    if (!config_get_bool_iface(iface, "passwordprotectionenabled", FALSE)) {
        return TRUE;
    }
    gchar *resp = NULL;
    gchar *password = NULL;
    if (config_get_raw_iface(iface, "password", &resp, 2000)) {
        password = json_get_string_dup(resp, "data", NULL);
    }
    g_free(resp);
    if (!password || !*password) {
        g_free(password);
        return TRUE;
    }
    GtkWidget *dialog = gtk_dialog_new_with_buttons(
            tr(TR_PASSWORD_TITLE), NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            tr(TR_CANCEL), GTK_RESPONSE_CANCEL, tr(TR_OK), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new(tr(TR_PASSWORD_LABEL));
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_OK);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 4);
    gtk_widget_show_all(dialog);
    gboolean ok = FALSE;
    for (;;) {
        if (gtk_dialog_run(GTK_DIALOG(dialog)) != GTK_RESPONSE_OK) {
            break;
        }
        if (g_strcmp0(gtk_entry_get_text(GTK_ENTRY(entry)), password) == 0) {
            ok = TRUE;
            break;
        }
        GtkWidget *msg = gtk_message_dialog_new(GTK_WINDOW(dialog),
                GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                GTK_MESSAGE_ERROR, GTK_BUTTONS_OK,
                "%s", tr(TR_PASSWORD_WRONG));
        gtk_dialog_run(GTK_DIALOG(msg));
        gtk_widget_destroy(msg);
        gtk_entry_set_text(GTK_ENTRY(entry), "");
        gtk_widget_grab_focus(entry);
    }
    gtk_widget_destroy(dialog);
    g_free(password);
    return ok;
}

static Window find_window_pid_here(Display *dpy, Window win, Atom atom_wm_pid, long jd_pid) {
    Atom type;
    int format;
    unsigned long n;
    unsigned long after;
    unsigned char *prop = NULL;
    long win_pid = -1;
    if (XGetWindowProperty(dpy, win, atom_wm_pid, 0, 1, False, XA_CARDINAL,
            &type, &format, &n, &after, &prop) == Success && prop) {
        if (n >= 1 && format == 32) {
            win_pid = (long)*(unsigned long *)prop;
        }
        XFree(prop);
    }
    return win_pid == jd_pid ? win : None;
}

static Window find_window_pid_tree(Display *dpy, Window win, Atom atom_wm_pid, long jd_pid, int depth) {
    Window found = find_window_pid_here(dpy, win, atom_wm_pid, jd_pid);
    if (found != None || depth <= 0) {
        return found;
    }
    Window root_ret;
    Window parent_ret;
    Window *children = NULL;
    unsigned int nchildren = 0;
    if (XQueryTree(dpy, win, &root_ret, &parent_ret, &children, &nchildren)) {
        for (unsigned int i = 0; i < nchildren && found == None; i++) {
            found = find_window_pid_tree(dpy, children[i], atom_wm_pid, jd_pid, depth - 1);
        }
        if (children) {
            XFree(children);
        }
    }
    return found;
}

static Window find_jd_window(Display *dpy, Window root, long jd_pid) {
    Window found = None;
    Atom atom_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", True);
    Atom atom_wm_pid = XInternAtom(dpy, "_NET_WM_PID", True);
    if (atom_wm_pid == None) {
        return None;
    }
    if (atom_client_list != None) {
        Atom actual_type;
        int actual_format;
        unsigned long nitems;
        unsigned long bytes_after;
        unsigned char *data = NULL;
        if (XGetWindowProperty(dpy, root, atom_client_list, 0, 4096, False, XA_WINDOW,
                &actual_type, &actual_format, &nitems, &bytes_after, &data) == Success && data) {
            Window *windows = (Window *)data;
            for (unsigned long i = 0; i < nitems && found == None; i++) {
                found = find_window_pid_here(dpy, windows[i], atom_wm_pid, jd_pid);
            }
            XFree(data);
        }
    }
    if (found == None) {
        /* Withdrawn windows are removed from _NET_CLIENT_LIST; scan the tree. */
        found = find_window_pid_tree(dpy, root, atom_wm_pid, jd_pid, 2);
    }
    return found;
}

/* EWMH restore used when JDownloader's own --focus does not map the frame
 * back (the frame stays Withdrawn/Iconic after OnMinimizeAction=TO_TRAY). */
static void x11_restore_jd_window(void) {
    if (!data_dir) {
        return;
    }
    gchar *pid_path = g_build_filename(data_dir, "JDownloader.pid", NULL);
    gchar *contents = read_file_alloc(pid_path, NULL);
    g_free(pid_path);
    if (!contents) {
        return;
    }
    gchar *end = NULL;
    long jd_pid = strtol(contents, &end, 10);
    gboolean valid_pid = end != contents && jd_pid > 1;
    g_free(contents);
    if (!valid_pid) {
        return;
    }
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        return;
    }
    Window root = DefaultRootWindow(dpy);
    Window win = find_jd_window(dpy, root, jd_pid);
    if (win != None) {
        XWindowAttributes attr;
        if (XGetWindowAttributes(dpy, win, &attr)) {
            if (attr.map_state != IsViewable) {
                XMapRaised(dpy, win);
            }
        }
        XEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.xclient.type = ClientMessage;
        ev.xclient.window = win;
        ev.xclient.message_type = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 2; /* pager / source indication */
        ev.xclient.data.l[1] = CurrentTime;
        ev.xclient.data.l[2] = 0;
        XSendEvent(dpy, root, False,
                SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        Atom atom_state = XInternAtom(dpy, "_NET_WM_STATE", False);
        Atom atom_hidden = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", False);
        if (atom_state != None && atom_hidden != None) {
            memset(&ev, 0, sizeof(ev));
            ev.xclient.type = ClientMessage;
            ev.xclient.window = win;
            ev.xclient.message_type = atom_state;
            ev.xclient.format = 32;
            ev.xclient.data.l[0] = 0; /* _NET_WM_STATE_REMOVE */
            ev.xclient.data.l[1] = atom_hidden;
            ev.xclient.data.l[2] = 0;
            XSendEvent(dpy, root, False,
                    SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        }
        XFlush(dpy);
    }
    XCloseDisplay(dpy);
}

static gboolean focus_fallback_tick(gpointer data) {
    (void)data;
    if (!jd_window_visible()) {
        x11_restore_jd_window();
    }
    return G_SOURCE_REMOVE;
}

static void show_jd_window(void) {
    if (prompt_tray_password()) {
        spawn_jd_command("--focus");
        g_timeout_add(1500, focus_fallback_tick, NULL);
    }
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

static gpointer open_folder_thread(gpointer user_data) {
    (void)user_data;
    gchar *folder = config_get_string("defaultdownloadfolder", NULL);
    if (!folder || !*folder) {
        g_free(folder);
        const gchar *dl = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
        folder = g_strdup(dl && *dl ? dl : NULL);
    }
    if (!folder || !*folder) {
        g_free(folder);
        folder = g_build_filename(g_get_home_dir(), "Downloads", NULL);
    }
    /* Like JDownloader's OpenDefaultDownloadFolderAction: if the configured
     * folder does not exist, open the nearest existing parent. Never create
     * any directory. */
    gchar *existing = g_strdup(folder);
    while (existing && *existing) {
        if (g_file_test(existing, G_FILE_TEST_IS_DIR)) {
            break;
        }
        gchar *parent = g_path_get_dirname(existing);
        if (g_strcmp0(parent, existing) == 0) {
            g_free(parent);
            g_free(existing);
            existing = NULL;
            break;
        }
        g_free(existing);
        existing = parent;
    }
    gchar *uri = existing ? g_filename_to_uri(existing, NULL, NULL) : NULL;
    if (uri) {
        g_idle_add(open_uri_idle, uri);
    }
    g_free(existing);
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
    gboolean pending = FALSE;
    g_mutex_lock(&g_status_lock);
    pending = g_status.update_available;
    g_mutex_unlock(&g_status_lock);
    queue_api_action(pending ? "/update/restartAndUpdate" : "/toolbar/triggerUpdate");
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
    } else if (g_strcmp0(which, "silent") == 0) {
        gboolean active = gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item));
        silent_mode_state = active;
        gchar *path = g_strdup_printf(
                "/config/set?interfaceName=org.jdownloader.settings.SilentModeSettings"
                "&storage=null&key=manualenabled&value=%s",
                active ? "true" : "false");
        queue_api_action(path);
        g_free(path);
    }
}

static void on_show_window(GtkMenuItem *item, gpointer data) {
    (void)item;
    (void)data;
    show_jd_window();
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

static GdkPixbuf *trim_pixbuf_transparent(GdkPixbuf *src) {
    if (!src || !gdk_pixbuf_get_has_alpha(src)) {
        return NULL;
    }
    int w = gdk_pixbuf_get_width(src);
    int h = gdk_pixbuf_get_height(src);
    int stride = gdk_pixbuf_get_rowstride(src);
    int channels = gdk_pixbuf_get_n_channels(src);
    const guchar *pixels = gdk_pixbuf_get_pixels(src);
    int min_x = w, min_y = h, max_x = -1, max_y = -1;
    for (int y = 0; y < h; y++) {
        const guchar *row = pixels + (gsize)y * (gsize)stride;
        for (int x = 0; x < w; x++) {
            guchar a = row[(gsize)x * (gsize)channels + 3];
            if (a > 8) {
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }
    if (max_x < min_x || max_y < min_y) {
        return NULL;
    }
    if (min_x == 0 && min_y == 0 && max_x == w - 1 && max_y == h - 1) {
        return NULL;
    }
    int bw = max_x - min_x + 1;
    int bh = max_y - min_y + 1;
    /* Keep a tiny transparent border so the glyph does not touch the edges. */
    int pad = 1;
    int x0 = MAX(0, min_x - pad);
    int y0 = MAX(0, min_y - pad);
    int x1 = MIN(w - 1, max_x + pad);
    int y1 = MIN(h - 1, max_y + pad);
    (void)bw;
    (void)bh;
    return gdk_pixbuf_new_subpixbuf(src, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
}

/* Theme PNGs often have a lot of transparent padding (32x32 canvas with a
 * ~20px glyph). Trim that padding and upscale the glyph so it fills the menu
 * icon box and appears larger in panels that enforce a small fixed icon size
 * (GNOME's AppIndicator extension uses icon-size: 1.091em). */
static GdkPixbuf *load_theme_icon(const gchar *relpath) {
    if (!relpath || !*relpath) {
        return NULL;
    }
    GdkPixbuf *pixbuf = NULL;
    if (icons_override_dir && *icons_override_dir) {
        gchar *path = g_build_filename(icons_override_dir, relpath, NULL);
        pixbuf = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
    }
    if (!pixbuf && theme_images_dir) {
        gchar *path = g_build_filename(theme_images_dir, relpath, NULL);
        pixbuf = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
    }
    if (!pixbuf) {
        return NULL;
    }
    GdkPixbuf *trimmed = trim_pixbuf_transparent(pixbuf);
    if (!trimmed) {
        return pixbuf;
    }
    int w = gdk_pixbuf_get_width(trimmed);
    int h = gdk_pixbuf_get_height(trimmed);
    int max_dim = w > h ? w : h;
    int target = 32;
    if (max_dim >= target) {
        g_object_unref(pixbuf);
        return trimmed;
    }
    double scale = (double)target / (double)max_dim;
    int nw = (int)(w * scale + 0.5);
    int nh = (int)(h * scale + 0.5);
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(trimmed, nw, nh, GDK_INTERP_BILINEAR);
    g_object_unref(trimmed);
    g_object_unref(pixbuf);
    return scaled;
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
    ok = set_item_icon(item_silent, "silentmode.png", "notifications-disabled-symbolic") && ok;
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
            tr(TR_CHUNKS_TITLE), NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            tr(TR_CANCEL), GTK_RESPONSE_CANCEL, tr(TR_OK), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new(tr(TR_CHUNKS_LABEL));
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
            tr(TR_PARALLEL_TITLE), NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            tr(TR_CANCEL), GTK_RESPONSE_CANCEL, tr(TR_OK), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new(tr(TR_PARALLEL_LABEL));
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
            tr(TR_PER_HOST_TITLE), NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            tr(TR_CANCEL), GTK_RESPONSE_CANCEL, tr(TR_OK), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *check = gtk_check_button_new_with_label(tr(TR_PER_HOST_CHECK));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(check), enabled);
    GtkWidget *label = gtk_label_new(tr(TR_PER_HOST_LABEL));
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
            tr(TR_SPEED_TITLE), NULL,
            GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
            tr(TR_CANCEL), GTK_RESPONSE_CANCEL, tr(TR_OK), GTK_RESPONSE_OK, NULL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    GtkWidget *label = gtk_label_new(tr(TR_SPEED_LABEL));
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

static gboolean jd_window_visible(void) {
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
    long jd_pid = strtol(contents, &end, 10);
    gboolean valid_pid = end != contents && jd_pid > 1;
    g_free(contents);
    if (!valid_pid) {
        return FALSE;
    }

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        return FALSE;
    }
    gboolean visible = FALSE;
    Window root = DefaultRootWindow(dpy);
    Atom atom_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", True);
    Atom atom_wm_pid = XInternAtom(dpy, "_NET_WM_PID", True);
    Atom atom_wm_state = XInternAtom(dpy, "WM_STATE", True);
    Atom atom_net_wm_state = XInternAtom(dpy, "_NET_WM_STATE", True);
    Atom atom_hidden = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", True);

    Atom actual_type;
    int actual_format;
    unsigned long nitems;
    unsigned long bytes_after;
    unsigned char *data = NULL;
    if (atom_client_list != None &&
        XGetWindowProperty(dpy, root, atom_client_list, 0, 4096, False, XA_WINDOW,
                &actual_type, &actual_format, &nitems, &bytes_after, &data) == Success &&
        data) {
        Window *windows = (Window *)data;
        for (unsigned long i = 0; i < nitems && !visible; i++) {
            Window win = windows[i];
            Atom type;
            int format;
            unsigned long n;
            unsigned long after;
            unsigned char *prop = NULL;
            long win_pid = -1;
            if (atom_wm_pid != None &&
                XGetWindowProperty(dpy, win, atom_wm_pid, 0, 1, False, XA_CARDINAL,
                        &type, &format, &n, &after, &prop) == Success && prop) {
                if (n >= 1 && format == 32) {
                    win_pid = (long)*(unsigned long *)prop;
                }
                XFree(prop);
                prop = NULL;
            }
            if (win_pid != jd_pid) {
                continue;
            }
            XWindowAttributes attr;
            if (!XGetWindowAttributes(dpy, win, &attr) || attr.map_state != IsViewable) {
                continue;
            }
            gboolean hidden = FALSE;
            if (atom_wm_state != None &&
                XGetWindowProperty(dpy, win, atom_wm_state, 0, 2, False, AnyPropertyType,
                        &type, &format, &n, &after, &prop) == Success && prop) {
                if (n >= 1 && format == 32) {
                    long state = (long)*(unsigned long *)prop;
                    if (state != NormalState) {
                        hidden = TRUE;
                    }
                }
                XFree(prop);
                prop = NULL;
            }
            if (!hidden && atom_net_wm_state != None && atom_hidden != None &&
                XGetWindowProperty(dpy, win, atom_net_wm_state, 0, 64, False, XA_ATOM,
                        &type, &format, &n, &after, &prop) == Success && prop) {
                if (format == 32) {
                    Atom *atoms = (Atom *)prop;
                    for (unsigned long j = 0; j < n; j++) {
                        if (atoms[j] == atom_hidden) {
                            hidden = TRUE;
                            break;
                        }
                    }
                }
                XFree(prop);
            }
            if (!hidden) {
                visible = TRUE;
            }
        }
        XFree(data);
    }
    XCloseDisplay(dpy);
    return visible;
}

static gboolean tray_single_click_enabled(void) {
    if (!tray_cfg_path) {
        return FALSE;
    }
    gchar *contents = read_file_alloc(tray_cfg_path, NULL);
    if (!contents) {
        return FALSE;
    }
    gboolean enabled = json_get_bool(contents, "tooglewindowstatuswithsingleclickenabled", FALSE);
    g_free(contents);
    return enabled;
}

static void on_indicator_activate(AppIndicator *ind, gint x, gint y, gpointer data) {
    (void)ind;
    (void)x;
    (void)y;
    (void)data;
    if (tray_single_click_enabled()) {
        if (jd_window_visible()) {
            spawn_jd_command("--minimize");
        } else {
            show_jd_window();
        }
    } else {
        show_jd_window();
    }
}

/* ------------------------------------------------------------------------- */
/* Configuration TrayExtension (lecture seule)                                */
/* ------------------------------------------------------------------------- */

static void read_tray_config(TrayConfigValues *cfg) {
    cfg->enabled = TRUE;
    cfg->tooltip_enabled = TRUE;
    cfg->grey_icon = FALSE;
    cfg->clipboard_indicator = FALSE;
    cfg->hide_when_window_visible = FALSE;
    if (!tray_cfg_path) {
        return;
    }
    gchar *contents = read_file_alloc(tray_cfg_path, NULL);
    if (!contents) {
        return;
    }
    cfg->enabled = json_get_bool(contents, "enabled", TRUE);
    cfg->tooltip_enabled = json_get_bool(contents, "tooltipenabled", TRUE);
    cfg->grey_icon = json_get_bool(contents, "greyiconenabled", FALSE);
    cfg->clipboard_indicator = json_get_bool(contents, "trayiconclipboardindicatorenabled", FALSE);
    cfg->hide_when_window_visible = json_get_bool(contents,
            "trayonlyvisibleifwindowishiddenenabled", FALSE);
    g_free(contents);
}

static GdkPixbuf *pixbuf_to_grey(GdkPixbuf *src) {
    if (!src) {
        return NULL;
    }
    int w = gdk_pixbuf_get_width(src);
    int h = gdk_pixbuf_get_height(src);
    gboolean alpha = gdk_pixbuf_get_has_alpha(src);
    GdkPixbuf *dst = gdk_pixbuf_new(GDK_COLORSPACE_RGB, alpha, 8, w, h);
    if (!dst) {
        return NULL;
    }
    int ss = gdk_pixbuf_get_rowstride(src);
    int ds = gdk_pixbuf_get_rowstride(dst);
    int sc = gdk_pixbuf_get_n_channels(src);
    int dc = gdk_pixbuf_get_n_channels(dst);
    const guchar *sp = gdk_pixbuf_get_pixels(src);
    guchar *dp = gdk_pixbuf_get_pixels(dst);
    for (int y = 0; y < h; y++) {
        const guchar *sr = sp + (gsize)y * (gsize)ss;
        guchar *dr = dp + (gsize)y * (gsize)ds;
        for (int x = 0; x < w; x++) {
            guchar r = sr[(gsize)x * (gsize)sc];
            guchar g = sr[(gsize)x * (gsize)sc + 1];
            guchar b = sr[(gsize)x * (gsize)sc + 2];
            guchar l = (guchar)((r * 299 + g * 587 + b * 114) / 1000);
            dr[(gsize)x * (gsize)dc] = l;
            dr[(gsize)x * (gsize)dc + 1] = l;
            dr[(gsize)x * (gsize)dc + 2] = l;
            if (alpha && dc > 3) {
                dr[(gsize)x * (gsize)dc + 3] = sr[(gsize)x * (gsize)sc + 3];
            }
        }
    }
    return dst;
}

static GdkPixbuf *pixbuf_add_clipboard_badge(GdkPixbuf *base) {
    if (!base) {
        return NULL;
    }
    GdkPixbuf *badge = NULL;
    if (theme_images_dir) {
        gchar *path = g_build_filename(theme_images_dir, "clipboard.png", NULL);
        badge = gdk_pixbuf_new_from_file(path, NULL);
        g_free(path);
    }
    if (!badge) {
        return NULL;
    }
    int bw = gdk_pixbuf_get_width(base);
    int bh = gdk_pixbuf_get_height(base);
    int size = bw / 2;
    if (size < 12) {
        size = 12;
    }
    GdkPixbuf *small = gdk_pixbuf_scale_simple(badge, size, size, GDK_INTERP_BILINEAR);
    g_object_unref(badge);
    if (!small) {
        return NULL;
    }
    GdkPixbuf *out = gdk_pixbuf_copy(base);
    if (!out) {
        g_object_unref(small);
        return NULL;
    }
    int x = bw - size;
    int y = bh - size;
    gdk_pixbuf_composite(small, out, x, y, size, size, x, y, 1.0, 1.0,
            GDK_INTERP_BILINEAR, 255);
    g_object_unref(small);
    return out;
}

static void update_tray_icon(const ApiStatus *st) {
    if (!indicator) {
        return;
    }
    int variant = 0;
    if (tray_cfg.grey_icon) {
        variant |= 1;
    }
    if (tray_cfg.clipboard_indicator && st && st->online && !st->clipboard) {
        variant |= 2;
    }
    if (variant == last_icon_variant) {
        return;
    }
    if (variant == 0) {
        app_indicator_set_icon_full(indicator, icon_path, "JDownloader 2");
        last_icon_variant = 0;
        return;
    }
    GdkPixbuf *base = gdk_pixbuf_new_from_file(icon_path, NULL);
    if (!base) {
        return;
    }
    GdkPixbuf *current = base;
    if (variant & 1) {
        GdkPixbuf *grey = pixbuf_to_grey(current);
        if (grey) {
            if (current != base) {
                g_object_unref(current);
            }
            current = grey;
        }
    }
    if (variant & 2) {
        GdkPixbuf *badged = pixbuf_add_clipboard_badge(current);
        if (badged) {
            if (current != base) {
                g_object_unref(current);
            }
            current = badged;
        }
    }
    if (current == base) {
        g_object_unref(base);
        return;
    }
    if (generated_icon_path) {
        g_unlink(generated_icon_path);
        g_free(generated_icon_path);
    }
    generated_icon_path = g_build_filename(g_get_tmp_dir(),
            "jd-tray-icon-XXXXXX.png", NULL);
    gchar *tmpl = g_strdup(generated_icon_path);
    g_free(generated_icon_path);
    generated_icon_path = NULL;
    int fd = g_mkstemp(tmpl);
    if (fd >= 0) {
        close(fd);
        if (gdk_pixbuf_save(current, tmpl, "png", NULL, NULL)) {
            generated_icon_path = tmpl;
            app_indicator_set_icon_full(indicator, generated_icon_path, "JDownloader 2");
            last_icon_variant = variant;
        } else {
            g_free(tmpl);
        }
    } else {
        g_free(tmpl);
    }
    g_object_unref(current);
    if (base != current) {
        g_object_unref(base);
    }
}

/* ------------------------------------------------------------------------- */
/* Formatting / UI                                                            */
/* ------------------------------------------------------------------------- */

static void format_size(gint64 bytes, gchar *buf, gsize buflen) {
    if (bytes < 0) {
        bytes = 0;
    }
    gboolean french = g_strcmp0(current_lang_code, "fr") == 0;
    if (bytes >= 1024LL * 1024 * 1024) {
        g_snprintf(buf, buflen, "%.2f %s", (double)bytes / (1024.0 * 1024.0 * 1024.0),
                french ? "Go" : "GB");
    } else if (bytes >= 1024LL * 1024) {
        g_snprintf(buf, buflen, "%.2f %s", (double)bytes / (1024.0 * 1024.0),
                french ? "Mo" : "MB");
    } else if (bytes >= 1024LL) {
        g_snprintf(buf, buflen, "%.1f %s", (double)bytes / 1024.0,
                french ? "Ko" : "KB");
    } else {
        g_snprintf(buf, buflen, "%" G_GINT64_FORMAT " %s", bytes,
                french ? "o" : "B");
    }
}

static gchar *make_status_text(const ApiStatus *s) {
    if (!s->online) {
        return g_strdup(tr(TR_WAITING));
    }
    GString *out = g_string_new(NULL);
    if (s->pause) {
        g_string_append(out, tr(TR_PAUSED));
    } else if (s->running || s->speed > 0) {
        gchar sp[64];
        format_size(s->speed, sp, sizeof(sp));
        g_string_append_printf(out, tr(TR_DOWNLOADING_FMT), sp);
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
        g_string_append(out, tr(TR_INACTIVE));
    }
    if (s->limit) {
        gchar ls[64];
        format_size(s->limitspeed, ls, sizeof(ls));
        g_string_append_printf(out, tr(TR_LIMIT_SUFFIX_FMT), ls);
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
                    st.pause ? tr(TR_RESUME) : tr(TR_PAUSE));
        }
        if (st.pause != ui_pause_state) {
            ui_pause_state = st.pause;
            update_pause_icon();
        }
        set_check_active(item_premium, st.premium);
        set_check_active(item_clipboard, st.clipboard);
        set_check_active(item_auto_reconnect, st.reconnect);
        set_check_active(item_speed_limit, st.limit);
        set_check_active(item_silent, st.silent);
        silent_mode_state = st.silent;
        if (item_update) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(item_update),
                    st.update_available ? tr(TR_UPDATE_INSTALL) : tr(TR_UPDATE));
        }
        if (item_speed_limit) {
            gchar ls[64];
            format_size(st.limit ? st.limitspeed : 0, ls, sizeof(ls));
            gchar *label = st.limit
                    ? g_strdup_printf(tr(TR_SPEED_LIMIT_FMT), ls)
                    : g_strdup(tr(TR_SPEED_LIMIT));
            gtk_menu_item_set_label(GTK_MENU_ITEM(item_speed_limit), label);
            g_free(label);
        }
    } else {
        set_item_visible(item_start, TRUE);
        set_item_visible(item_stop, FALSE);
        set_item_visible(item_pause, FALSE);
    }
    update_tray_icon(&st);

    gint64 now_ms = g_get_monotonic_time() / 1000;
    if (now_ms - last_cfg_read_ms > 2000) {
        last_cfg_read_ms = now_ms;
        if (i18n_refresh()) {
            build_menu();
        }
        if (jd_theme_icons_present() && apply_menu_icons()) {
            menu_icons_ready = TRUE;
        } else if (!menu_icons_ready) {
            menu_icons_ready = apply_menu_icons();
        }
        read_tray_config(&tray_cfg);
        gboolean visible = tray_cfg.enabled;
        if (visible && tray_cfg.hide_when_window_visible) {
            if (now_ms - last_vis_check_ms > 1000) {
                last_vis_check_ms = now_ms;
                cached_window_visible = jd_window_visible();
            }
            if (cached_window_visible) {
                visible = FALSE;
            }
        }
        if (indicator) {
            app_indicator_set_status(indicator,
                    visible ? APP_INDICATOR_STATUS_ACTIVE : APP_INDICATOR_STATUS_PASSIVE);
        }
        gchar *tooltip_body = (tray_cfg.tooltip_enabled && visible) ? g_strdup(status_text) : g_strdup("");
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
        if (tray_cfg.tooltip_enabled && tray_cfg.enabled) {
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
    gchar *uresp = NULL;
    if (http_get_path("/update/isUpdateAvailable", &uresp, 1500)) {
        s.update_available = json_get_bool(uresp, "data", FALSE);
        if (!s.update_available) {
            s.update_available = json_get_bool(uresp, "updateAvailable", FALSE);
        }
    }
    g_free(uresp);
    gchar *sresp = NULL;
    if (http_get_path("/config/get?interfaceName=org.jdownloader.settings.SilentModeSettings"
            "&storage=null&key=manualenabled", &sresp, 1500)) {
        s.silent = json_get_bool(sresp, "data", FALSE);
    }
    g_free(sresp);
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

    item_status = add_item(menu, tr(TR_STARTUP), NULL, NULL);
    gtk_widget_set_sensitive(item_status, FALSE);
    add_separator(menu);

    item_show = add_item(menu, tr(TR_SHOW), G_CALLBACK(on_show_window), NULL);
    item_hide = add_item(menu, tr(TR_HIDE), G_CALLBACK(on_hide_window), NULL);
    add_separator(menu);

    item_start = add_item(menu, tr(TR_START), G_CALLBACK(on_start_downloads), NULL);
    item_stop = add_item(menu, tr(TR_STOP), G_CALLBACK(on_stop_downloads), NULL);
    item_pause = add_item(menu, tr(TR_PAUSE), G_CALLBACK(on_pause_downloads), NULL);
    item_update = add_item(menu, tr(TR_UPDATE), G_CALLBACK(on_update), NULL);
    item_reconnect = add_item(menu, tr(TR_RECONNECT), G_CALLBACK(on_reconnect), NULL);
    item_open_folder = add_item(menu, tr(TR_OPEN_FOLDER),
            G_CALLBACK(on_open_folder), NULL);
    add_separator(menu);

    item_premium = add_check_item(menu, tr(TR_PREMIUM), "premium");
    item_clipboard = add_check_item(menu, tr(TR_CLIPBOARD), "clipboard");
    item_auto_reconnect = add_check_item(menu, tr(TR_AUTO_RECONNECT), "reconnect");
    item_speed_limit = add_check_item(menu, tr(TR_SPEED_LIMIT), "speedlimit");
    item_silent = add_check_item(menu, tr(TR_SILENT), "silent");
    add_separator(menu);

    GtkWidget *settings = add_submenu(menu, tr(TR_SETTINGS), &item_settings);
    item_chunks = add_item(settings, tr(TR_CHUNKS_MENU),
            G_CALLBACK(on_chunks_dialog), NULL);
    item_parallel = add_item(settings, tr(TR_PARALLEL_MENU),
            G_CALLBACK(on_parallel_dialog), NULL);
    item_per_host = add_item(settings, tr(TR_PER_HOST_MENU),
            G_CALLBACK(on_per_host_dialog), NULL);
    item_speed_value = add_item(settings, tr(TR_SPEED_VALUE_MENU),
            G_CALLBACK(on_speed_limit_dialog), NULL);
    add_separator(menu);

    item_exit = add_item(menu, tr(TR_EXIT), G_CALLBACK(on_exit_click), NULL);

    gtk_widget_show_all(menu);
    app_indicator_set_menu(indicator, GTK_MENU(menu));
    app_indicator_set_secondary_activate_target(indicator, item_show);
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
    i18n_init();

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
    app_indicator_set_tooltip_body(indicator, tr(TR_STARTUP));
    app_indicator_set_status(indicator, APP_INDICATOR_STATUS_ACTIVE);
    build_menu();
    g_signal_connect(indicator, "activate", G_CALLBACK(on_indicator_activate), NULL);

    main_loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGTERM, on_quit_signal, NULL);
    g_unix_signal_add(SIGINT, on_quit_signal, NULL);
    g_timeout_add(500, ui_tick, NULL);
    g_thread_unref(g_thread_new("jd-tray-poll", poll_thread, NULL));

    g_main_loop_run(main_loop);

    g_atomic_int_set(&running, 0);
    if (generated_icon_path) {
        g_unlink(generated_icon_path);
        g_free(generated_icon_path);
    }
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
