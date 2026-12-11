/* SPDX-License-Identifier: GPL-3.0-or-later */
/* System proxy for KDE (kioslaverc) and GNOME (gsettings). Firefox,
 * Chromium, Telegram etc. follow these when set to "system proxy".
 * Previous values are stored in settings so a crash can be undone on the
 * next launch (S.sysproxy_set). */
#include "wellide.h"
#include <string.h>

#ifdef G_OS_WIN32
/* ---------- Windows: WinINet per-user proxy ---------- */
#include <windows.h>
#include <wininet.h>

static void win_notify(void)
{
    InternetSetOptionW(NULL, INTERNET_OPTION_SETTINGS_CHANGED, NULL, 0);
    InternetSetOptionW(NULL, INTERNET_OPTION_REFRESH, NULL, 0);
}

static char *win_dup_wstr(const wchar_t *w)
{
    if (!w || !*w) return g_strdup("");
    char *u = g_utf16_to_utf8((const gunichar2 *)w, -1, NULL, NULL, NULL);
    return u ? u : g_strdup("");
}

static wchar_t *win_to_wstr(const char *s)
{
    gunichar2 *w = g_utf8_to_utf16(s ? s : "", -1, NULL, NULL, NULL);
    return (wchar_t *)w;
}

void sysproxy_enable(int port)
{
    if (!S.sysproxy_set) {
        INTERNET_PER_CONNECTION_OPTIONW q[4] = { 0 };
        q[0].dwOption = INTERNET_PER_CONN_FLAGS;
        q[1].dwOption = INTERNET_PER_CONN_PROXY_SERVER;
        q[2].dwOption = INTERNET_PER_CONN_PROXY_BYPASS;
        q[3].dwOption = INTERNET_PER_CONN_AUTOCONFIG_URL;
        INTERNET_PER_CONNECTION_OPTION_LISTW ql = {
            .dwSize = sizeof(ql),
            .pszConnection = NULL,
            .dwOptionCount = 4,
            .dwOptionError = 0,
            .pOptions = q,
        };
        DWORD sz = sizeof(ql);
        if (InternetQueryOptionW(NULL, INTERNET_OPTION_PER_CONNECTION_OPTION, &ql, &sz)) {
            S.win_prev_enable = (int)q[0].Value.dwValue;
            g_free(S.win_prev_server);
            g_free(S.win_prev_override);
            g_free(S.win_prev_pac);
            S.win_prev_server = win_dup_wstr(q[1].Value.pszValue);
            S.win_prev_override = win_dup_wstr(q[2].Value.pszValue);
            S.win_prev_pac = win_dup_wstr(q[3].Value.pszValue);
            if (q[1].Value.pszValue) GlobalFree(q[1].Value.pszValue);
            if (q[2].Value.pszValue) GlobalFree(q[2].Value.pszValue);
            if (q[3].Value.pszValue) GlobalFree(q[3].Value.pszValue);
        } else {
            S.win_prev_enable = PROXY_TYPE_DIRECT;
        }
    }

    wchar_t srv[64];
    swprintf(srv, 64, L"127.0.0.1:%d", port);
    const wchar_t *bypass =
        L"localhost;127.*;10.*;"
        L"172.16.*;172.17.*;172.18.*;172.19.*;172.20.*;172.21.*;172.22.*;172.23.*;"
        L"172.24.*;172.25.*;172.26.*;172.27.*;172.28.*;172.29.*;172.30.*;172.31.*;"
        L"192.168.*;<local>";
    wchar_t empty[1] = L"";

    INTERNET_PER_CONNECTION_OPTIONW opts[4] = { 0 };
    opts[0].dwOption = INTERNET_PER_CONN_FLAGS;
    opts[0].Value.dwValue = PROXY_TYPE_DIRECT | PROXY_TYPE_PROXY;
    opts[1].dwOption = INTERNET_PER_CONN_PROXY_SERVER;
    opts[1].Value.pszValue = srv;
    opts[2].dwOption = INTERNET_PER_CONN_PROXY_BYPASS;
    opts[2].Value.pszValue = (wchar_t *)bypass;
    opts[3].dwOption = INTERNET_PER_CONN_AUTOCONFIG_URL;
    opts[3].Value.pszValue = empty;

    INTERNET_PER_CONNECTION_OPTION_LISTW list = {
        .dwSize = sizeof(list),
        .pszConnection = NULL,
        .dwOptionCount = 4,
        .dwOptionError = 0,
        .pOptions = opts,
    };
    if (InternetSetOptionW(NULL, INTERNET_OPTION_PER_CONNECTION_OPTION, &list, sizeof(list))) {
        win_notify();
        S.sysproxy_set = TRUE;
        settings_save();
    }
}

void sysproxy_disable(void)
{
    if (!S.sysproxy_set) return;
    g_autofree wchar_t *srv = win_to_wstr(S.win_prev_server);
    g_autofree wchar_t *ovr = win_to_wstr(S.win_prev_override);
    g_autofree wchar_t *pac = win_to_wstr(S.win_prev_pac);
    DWORD flags = S.win_prev_enable ? (DWORD)S.win_prev_enable : PROXY_TYPE_DIRECT;

    INTERNET_PER_CONNECTION_OPTIONW opts[4] = { 0 };
    opts[0].dwOption = INTERNET_PER_CONN_FLAGS;
    opts[0].Value.dwValue = flags;
    opts[1].dwOption = INTERNET_PER_CONN_PROXY_SERVER;
    opts[1].Value.pszValue = srv ? srv : L"";
    opts[2].dwOption = INTERNET_PER_CONN_PROXY_BYPASS;
    opts[2].Value.pszValue = ovr ? ovr : L"";
    opts[3].dwOption = INTERNET_PER_CONN_AUTOCONFIG_URL;
    opts[3].Value.pszValue = pac ? pac : L"";

    INTERNET_PER_CONNECTION_OPTION_LISTW list = {
        .dwSize = sizeof(list),
        .pszConnection = NULL,
        .dwOptionCount = 4,
        .dwOptionError = 0,
        .pOptions = opts,
    };
    InternetSetOptionW(NULL, INTERNET_OPTION_PER_CONNECTION_OPTION, &list, sizeof(list));
    win_notify();
    S.sysproxy_set = FALSE;
    settings_save();
}

gboolean sysproxy_pending(void)
{
    return FALSE;   /* WinINet calls are in-process, nothing to wait for */
}

void sysproxy_flush(void) {}

#else /* ---------- Linux: KDE + GNOME ---------- */

/* Helper processes (kwriteconfig6/5, dbus-send) run through a sequential
 * async queue. The old g_spawn_sync calls blocked the UI thread: when the
 * session bus was busy the app froze mid-disconnect, the 4-second kill
 * timer never fired and the only way out was pkill. */
static GQueue cmd_q = G_QUEUE_INIT;
static GSubprocess *cmd_cur;

static void cmd_pump(void);

static void on_cmd_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    g_subprocess_wait_finish(G_SUBPROCESS(src), res, NULL);
    if (cmd_cur == G_SUBPROCESS(src)) g_clear_object(&cmd_cur);
    g_object_unref(src);
    g_strfreev(ud);
    cmd_pump();
}

static void cmd_pump(void)
{
    if (cmd_cur || g_queue_is_empty(&cmd_q)) return;
    char **argv = g_queue_pop_head(&cmd_q);
    GError *e = NULL;
    GSubprocess *p = g_subprocess_newv((const char *const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &e);
    if (p) {
        cmd_cur = p;
        g_subprocess_wait_async(p, NULL, on_cmd_done, argv);
        g_object_ref(p);
    } else {
        g_error_free(e);
        g_strfreev(argv);
        cmd_pump();
    }
}

static void run(const char *const *argv)
{
    g_autofree char *bin = g_find_program_in_path(argv[0]);
    if (!bin) return;
    g_queue_push_tail(&cmd_q, g_strdupv((char **)argv));
    cmd_pump();
}

gboolean sysproxy_pending(void)
{
    return cmd_cur != NULL || !g_queue_is_empty(&cmd_q);
}

void sysproxy_flush(void)
{
    if (cmd_cur) {
        g_subprocess_wait(cmd_cur, NULL, NULL);
        g_clear_object(&cmd_cur);
    }
    while (!g_queue_is_empty(&cmd_q)) {
        char **argv = g_queue_pop_head(&cmd_q);
        GSubprocess *p = g_subprocess_newv((const char *const *)argv,
            G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (p) {
            g_subprocess_wait(p, NULL, NULL);
            g_object_unref(p);
        }
        g_strfreev(argv);
    }
}

/* GNOME: read and write through GSettings in-process; dconf applies the
 * write on its own thread. No gsettings(1) spawn, nothing can hang. */
static GSettings *gnome_open(const char *schema)
{
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (!src) return NULL;
    g_autoptr(GSettingsSchema) sc = g_settings_schema_source_lookup(src, schema, TRUE);
    return sc ? g_settings_new(schema) : NULL;
}

static char *gnome_mode(void)
{
    g_autoptr(GSettings) m = gnome_open("org.gnome.system.proxy");
    return m ? g_settings_get_string(m, "mode") : NULL;
}

static void gnome_set_mode(const char *mode)
{
    g_autoptr(GSettings) m = gnome_open("org.gnome.system.proxy");
    if (m) {
        g_settings_set_string(m, "mode", mode);
        g_settings_sync();
    }
}

static void watch_start(int port);
static char *kde_read_key(const char *key, const char *def);

static const char *kde_write_bin(void)
{
    static char *bin;
    static gboolean probed;
    if (!probed) {
        probed = TRUE;
        bin = g_find_program_in_path("kwriteconfig6");
        if (!bin) bin = g_find_program_in_path("kwriteconfig5");
    }
    return bin;
}

static void kde_notify(void)
{
    g_autofree char *ds = g_find_program_in_path("dbus-send");
    if (ds) {
        run((const char *const[]){ "dbus-send", "--type=signal", "/KIO/Scheduler",
            "org.kde.KIO.Scheduler.reparseSlaveConfiguration", "string:", NULL });
        return;
    }
    g_autofree char *qd = g_find_program_in_path("qdbus6");
    if (!qd) qd = g_find_program_in_path("qdbus");
    if (qd) {
        run((const char *const[]){ qd, "org.kde.kiod6", "/KIO/Scheduler",
            "org.kde.KIO.Scheduler.reparseSlaveConfiguration", "", NULL });
    }
}

static void kde_set(const char *key, const char *val)
{
    const char *bin = kde_write_bin();
    if (!bin) return;
    run((const char *const[]){ bin, "--file", "kioslaverc",
        "--group", "Proxy Settings", "--key", key, val ? val : "", NULL });
}

static char *gnome_get_ignore(GSettings *m)
{
    g_auto(GStrv) v = g_settings_get_strv(m, "ignore-hosts");
    if (!v || !*v) return g_strdup("");
    return g_strjoinv(",", v);
}

static void gnome_set_ignore_str(GSettings *m, const char *csv)
{
    if (!csv || !*csv) {
        const char *empty[] = { NULL };
        g_settings_set_strv(m, "ignore-hosts", empty);
        return;
    }
    g_auto(GStrv) v = g_strsplit(csv, ",", -1);
    g_settings_set_strv(m, "ignore-hosts", (const char *const *)v);
}

void sysproxy_enable(int port)
{
    if (!S.sysproxy_set) {
        g_autofree char *kt = kde_read_key("ProxyType", "0");
        g_free(S.kde_prev_type);     S.kde_prev_type = g_strdup(kt && *kt ? kt : "0");
        g_free(S.kde_prev_http);     S.kde_prev_http = kde_read_key("httpProxy", "");
        g_free(S.kde_prev_https);    S.kde_prev_https = kde_read_key("httpsProxy", "");
        g_free(S.kde_prev_ftp);      S.kde_prev_ftp = kde_read_key("ftpProxy", "");
        g_free(S.kde_prev_socks);    S.kde_prev_socks = kde_read_key("socksProxy", "");
        g_free(S.kde_prev_noproxy);  S.kde_prev_noproxy = kde_read_key("NoProxyFor", "");

        g_autofree char *gm = gnome_mode();
        g_free(S.gnome_prev_mode);
        S.gnome_prev_mode = g_strdup(gm && *gm ? gm : "none");
        g_strstrip(S.gnome_prev_mode);
        g_autoptr(GSettings) gp = gnome_open("org.gnome.system.proxy");
        if (gp) {
            g_free(S.gnome_prev_ignore);
            S.gnome_prev_ignore = gnome_get_ignore(gp);
        }
        g_autoptr(GSettings) sh = gnome_open("org.gnome.system.proxy.http");
        if (sh) {
            g_free(S.gnome_prev_http_host);
            S.gnome_prev_http_host = g_settings_get_string(sh, "host");
            S.gnome_prev_http_port = g_settings_get_int(sh, "port");
        }
        g_autoptr(GSettings) ss = gnome_open("org.gnome.system.proxy.https");
        if (ss) {
            g_free(S.gnome_prev_https_host);
            S.gnome_prev_https_host = g_settings_get_string(ss, "host");
            S.gnome_prev_https_port = g_settings_get_int(ss, "port");
        }
        g_autoptr(GSettings) sk = gnome_open("org.gnome.system.proxy.socks");
        if (sk) {
            g_free(S.gnome_prev_socks_host);
            S.gnome_prev_socks_host = g_settings_get_string(sk, "host");
            S.gnome_prev_socks_port = g_settings_get_int(sk, "port");
        }
    }

    if (kde_write_bin()) {
        g_autofree char *http = g_strdup_printf("http://127.0.0.1 %d", port);
        g_autofree char *socks = g_strdup_printf("socks://127.0.0.1 %d", port);
        kde_set("httpProxy", http);
        kde_set("httpsProxy", http);
        kde_set("ftpProxy", http);
        kde_set("socksProxy", socks);
        kde_set("NoProxyFor", "localhost,127.0.0.0/8,::1,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16");
        kde_set("ProxyType", "1");
        kde_notify();
    }

    const char *schemes[] = { "http", "https", "socks" };
    for (int i = 0; i < 3; i++) {
        g_autofree char *schema = g_strdup_printf("org.gnome.system.proxy.%s", schemes[i]);
        g_autoptr(GSettings) s = gnome_open(schema);
        if (s) {
            g_settings_set_string(s, "host", "127.0.0.1");
            g_settings_set_int(s, "port", port);
        }
    }
    g_autoptr(GSettings) gp = gnome_open("org.gnome.system.proxy");
    if (gp) {
        const char *ign[] = { "localhost", "127.0.0.0/8", "::1", "10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", NULL };
        g_settings_set_strv(gp, "ignore-hosts", ign);
    }
    gnome_set_mode("manual");

    S.sysproxy_set = TRUE;
    settings_save();
    watch_start(port);
}

/* ---------- watchdog ----------
 * Other VPN apps (Hiddify on exit, NekoRay...) reset the desktop proxy and
 * silently send the browser direct. While we own the proxy, re-assert it
 * whenever kioslaverc or the GNOME proxy mode changes. Our own writes are
 * idempotent, so the monitor settling on "already correct" ends the loop. */

static GFileMonitor *kio_mon;
static GSettings *gnome_proxy;
static guint recheck_id;
static int watch_port;

static char *kde_read_key(const char *key, const char *def)
{
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "kioslaverc", NULL);
    g_autofree char *txt = NULL;
    if (!g_file_get_contents(path, &txt, NULL, NULL)) return g_strdup(def);
    gboolean in_group = FALSE;
    char **lines = g_strsplit(txt, "\n", -1);
    char *val = NULL;
    size_t klen = strlen(key);
    for (int i = 0; lines[i] && !val; i++) {
        char *l = g_strstrip(lines[i]);
        if (l[0] == '[') { in_group = g_str_has_prefix(l, "[Proxy Settings]"); continue; }
        if (in_group && g_str_has_prefix(l, key)) {
            char *p = l + klen;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '=') val = g_strstrip(g_strdup(p + 1));
        }
    }
    g_strfreev(lines);
    return val ? val : g_strdup(def);
}

static gboolean recheck(gpointer ud)
{
    recheck_id = 0;
    if (!S.sysproxy_set) return G_SOURCE_REMOVE;
    gboolean kde_bad = FALSE;
    if (kde_write_bin()) {
        g_autofree char *kt = kde_read_key("ProxyType", "0");
        kde_bad = strcmp(kt, "1") != 0;
    }
    g_autofree char *gm = gnome_proxy ? g_settings_get_string(gnome_proxy, "mode") : g_strdup("manual");
    if (kde_bad || strcmp(gm, "manual")) {
        sysproxy_enable(watch_port);   /* silently: nothing for the user to do */
    }
    return G_SOURCE_REMOVE;
}

static void schedule_recheck(void)
{
    if (recheck_id) g_source_remove(recheck_id);
    recheck_id = g_timeout_add(700, recheck, NULL);
}

static void on_kio_changed(GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent ev, gpointer ud)
{
    g_autofree char *base = f ? g_file_get_basename(f) : NULL;
    if (g_strcmp0(base, "kioslaverc") != 0) return;
    if (ev == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || ev == G_FILE_MONITOR_EVENT_CREATED ||
        ev == G_FILE_MONITOR_EVENT_RENAMED || ev == G_FILE_MONITOR_EVENT_MOVED_IN)
        schedule_recheck();
}

static void on_gnome_changed(GSettings *s, const char *key, gpointer ud) { schedule_recheck(); }

static void watch_start(int port)
{
    watch_port = port;
    if (!kio_mon && kde_write_bin()) {
        g_autoptr(GFile) dir = g_file_new_for_path(g_get_user_config_dir());
        /* monitor the directory: kwriteconfig replaces the file atomically */
        kio_mon = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
        if (kio_mon) g_signal_connect(kio_mon, "changed", G_CALLBACK(on_kio_changed), NULL);
    }
    if (!gnome_proxy) {
        GSettingsSchemaSource *src = g_settings_schema_source_get_default();
        g_autoptr(GSettingsSchema) sc = src ? g_settings_schema_source_lookup(src, "org.gnome.system.proxy", TRUE) : NULL;
        if (sc) {
            gnome_proxy = g_settings_new("org.gnome.system.proxy");
            g_signal_connect(gnome_proxy, "changed::mode", G_CALLBACK(on_gnome_changed), NULL);
        }
    }
}

static void watch_stop(void)
{
    if (recheck_id) { g_source_remove(recheck_id); recheck_id = 0; }
    g_clear_object(&kio_mon);
    g_clear_object(&gnome_proxy);
}

void sysproxy_disable(void)
{
    watch_stop();
    if (!S.sysproxy_set) return;
    if (kde_write_bin()) {
        kde_set("httpProxy", S.kde_prev_http);
        kde_set("httpsProxy", S.kde_prev_https);
        kde_set("ftpProxy", S.kde_prev_ftp);
        kde_set("socksProxy", S.kde_prev_socks);
        kde_set("NoProxyFor", S.kde_prev_noproxy);
        kde_set("ProxyType", S.kde_prev_type && *S.kde_prev_type ? S.kde_prev_type : "0");
        kde_notify();
    }
    g_autoptr(GSettings) sh = gnome_open("org.gnome.system.proxy.http");
    if (sh) {
        g_settings_set_string(sh, "host", S.gnome_prev_http_host ? S.gnome_prev_http_host : "");
        g_settings_set_int(sh, "port", S.gnome_prev_http_port);
    }
    g_autoptr(GSettings) ss = gnome_open("org.gnome.system.proxy.https");
    if (ss) {
        g_settings_set_string(ss, "host", S.gnome_prev_https_host ? S.gnome_prev_https_host : "");
        g_settings_set_int(ss, "port", S.gnome_prev_https_port);
    }
    g_autoptr(GSettings) sk = gnome_open("org.gnome.system.proxy.socks");
    if (sk) {
        g_settings_set_string(sk, "host", S.gnome_prev_socks_host ? S.gnome_prev_socks_host : "");
        g_settings_set_int(sk, "port", S.gnome_prev_socks_port);
    }
    g_autoptr(GSettings) gp = gnome_open("org.gnome.system.proxy");
    if (gp) gnome_set_ignore_str(gp, S.gnome_prev_ignore);
    gnome_set_mode(S.gnome_prev_mode && *S.gnome_prev_mode ? S.gnome_prev_mode : "none");
    S.sysproxy_set = FALSE;
    settings_save();
}

#endif
