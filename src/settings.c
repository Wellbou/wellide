/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wellide.h"
#include <string.h>

Settings S;
gboolean WL_RU;

static char *ensure_dir(const char *base, const char *sub)
{
    char *d = g_build_filename(base, sub, NULL);
    g_mkdir_with_parents(d, 0700);
    return d;
}

char *wl_config_dir(void) { return ensure_dir(g_get_user_config_dir(), "wellide"); }
char *wl_cache_dir(void)  { return ensure_dir(g_get_user_cache_dir(), "wellide"); }

static char *ini_path(void)
{
    g_autofree char *d = wl_config_dir();
    return g_build_filename(d, "settings.ini", NULL);
}

static char *kf_str(GKeyFile *kf, const char *k, const char *def)
{
    char *v = g_key_file_get_string(kf, "main", k, NULL);
    return v ? v : g_strdup(def);
}

static int kf_int(GKeyFile *kf, const char *k, int def)
{
    GError *e = NULL;
    int v = g_key_file_get_integer(kf, "main", k, &e);
    if (e) { g_error_free(e); return def; }
    return v;
}

static gboolean kf_bool(GKeyFile *kf, const char *k, gboolean def)
{
    GError *e = NULL;
    gboolean v = g_key_file_get_boolean(kf, "main", k, &e);
    if (e) { g_error_free(e); return def; }
    return v;
}

static void detect_lang(void)
{
    if (!g_strcmp0(S.lang, "ru")) { WL_RU = TRUE; return; }
    if (!g_strcmp0(S.lang, "en")) { WL_RU = FALSE; return; }
    const char *const *langs = g_get_language_names();
    WL_RU = FALSE;
    for (int i = 0; langs[i]; i++) {
        if (g_str_has_prefix(langs[i], "ru") || g_str_has_prefix(langs[i], "uk") ||
            g_str_has_prefix(langs[i], "be")) { WL_RU = TRUE; return; }
        if (g_str_has_prefix(langs[i], "en")) return;
    }
#ifdef G_OS_WIN32
    {
        g_autofree char *l = g_win32_getlocale();
        WL_RU = l && (g_str_has_prefix(l, "ru") || g_str_has_prefix(l, "uk") || g_str_has_prefix(l, "be"));
    }
#endif
}

/* default region: the user's own country, if we have rules for it */
static const char *region_from_locale(const char *loc)
{
    if (!loc) return NULL;
    if (g_str_has_prefix(loc, "ru")) return "ru";
    if (g_str_has_prefix(loc, "fa")) return "ir";
    if (g_str_has_prefix(loc, "zh_CN") || g_str_has_prefix(loc, "zh-CN")) return "cn";
    return NULL;
}

static const char *default_region(void)
{
    const char *const *langs = g_get_language_names();
    for (int i = 0; langs[i]; i++) {
        const char *r = region_from_locale(langs[i]);
        if (r) return r;
    }
#ifdef G_OS_WIN32
    {
        g_autofree char *l = g_win32_getlocale();
        const char *r = region_from_locale(l);
        if (r) return r;
    }
#endif
    return "";
}

void settings_load(void)
{
    g_autoptr(GKeyFile) kf = g_key_file_new();
    g_autofree char *p = ini_path();
    gboolean fresh = !g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL);

    S.lang = kf_str(kf, "lang", "auto");
    detect_lang();
    S.theme = kf_str(kf, "theme", "void");
    if (!strcmp(S.theme, "paper")) { g_free(S.theme); S.theme = g_strdup("notebook"); }  /* v0.1 name */
    S.mode = CLAMP(kf_int(kf, "mode", MODE_TUN), 0, 2);
    /* v0.1 had a boolean bypass_ru */
    if (g_key_file_has_key(kf, "main", "region", NULL))
        S.region = kf_str(kf, "region", "");
    else if (!fresh && g_key_file_has_key(kf, "main", "bypass_ru", NULL))
        S.region = g_strdup(kf_bool(kf, "bypass_ru", TRUE) ? "ru" : "");
    else
        S.region = g_strdup(default_region());
    S.auto_skip_region = kf_bool(kf, "auto_skip_region", TRUE);
    S.direct_sites = kf_str(kf, "direct_sites", "");
    S.port = CLAMP(kf_int(kf, "port", 12400), 1024, 65535);
    S.api_port = CLAMP(kf_int(kf, "api_port", 12409), 1024, 65535);
    if (S.api_port == S.port) S.api_port = (S.port == 65535) ? 65534 : S.port + 1;
    S.autoconnect = kf_bool(kf, "autoconnect", FALSE);
    S.start_hidden = kf_bool(kf, "start_hidden", FALSE);
    S.animations = kf_bool(kf, "animations", TRUE);
    S.eco_fps = kf_bool(kf, "eco_fps", FALSE);
    S.active = kf_str(kf, "active", "");
    S.selected = kf_str(kf, "selected", "auto");
    S.sysproxy_set = kf_bool(kf, "sysproxy_set", FALSE);
    S.kde_prev_type = kf_str(kf, "kde_prev_type", "0");
    S.kde_prev_http = kf_str(kf, "kde_prev_http", "");
    S.kde_prev_https = kf_str(kf, "kde_prev_https", "");
    S.kde_prev_ftp = kf_str(kf, "kde_prev_ftp", "");
    S.kde_prev_socks = kf_str(kf, "kde_prev_socks", "");
    S.kde_prev_noproxy = kf_str(kf, "kde_prev_noproxy", "");
    S.gnome_prev_mode = kf_str(kf, "gnome_prev_mode", "none");
    S.gnome_prev_http_host = kf_str(kf, "gnome_prev_http_host", "");
    S.gnome_prev_http_port = kf_int(kf, "gnome_prev_http_port", 0);
    S.gnome_prev_https_host = kf_str(kf, "gnome_prev_https_host", "");
    S.gnome_prev_https_port = kf_int(kf, "gnome_prev_https_port", 0);
    S.gnome_prev_socks_host = kf_str(kf, "gnome_prev_socks_host", "");
    S.gnome_prev_socks_port = kf_int(kf, "gnome_prev_socks_port", 0);
    S.gnome_prev_ignore = kf_str(kf, "gnome_prev_ignore", "");
    S.win_prev_enable = kf_int(kf, "win_prev_enable", 0);
    S.win_prev_server = kf_str(kf, "win_prev_server", "");
    S.win_prev_override = kf_str(kf, "win_prev_override", "");
    S.win_prev_pac = kf_str(kf, "win_prev_pac", "");
    S.rules_updated = g_key_file_get_int64(kf, "main", "rules_updated", NULL);
    if (strcmp(S.region, "ru") && strcmp(S.region, "ir") && strcmp(S.region, "cn")) {
        g_free(S.region);
        S.region = g_strdup("");
    }
}

void settings_save(void)
{
    g_autoptr(GKeyFile) kf = g_key_file_new();
    g_key_file_set_string(kf, "main", "lang", S.lang);
    g_key_file_set_string(kf, "main", "theme", S.theme);
    g_key_file_set_integer(kf, "main", "mode", S.mode);
    g_key_file_set_string(kf, "main", "region", S.region);
    g_key_file_set_boolean(kf, "main", "auto_skip_region", S.auto_skip_region);
    g_key_file_set_string(kf, "main", "direct_sites", S.direct_sites ? S.direct_sites : "");
    g_key_file_set_integer(kf, "main", "port", S.port);
    g_key_file_set_integer(kf, "main", "api_port", S.api_port);
    g_key_file_set_boolean(kf, "main", "autoconnect", S.autoconnect);
    g_key_file_set_boolean(kf, "main", "start_hidden", S.start_hidden);
    g_key_file_set_boolean(kf, "main", "animations", S.animations);
    g_key_file_set_boolean(kf, "main", "eco_fps", S.eco_fps);
    g_key_file_set_string(kf, "main", "active", S.active ? S.active : "");
    g_key_file_set_string(kf, "main", "selected", S.selected ? S.selected : "auto");
    g_key_file_set_boolean(kf, "main", "sysproxy_set", S.sysproxy_set);
    g_key_file_set_string(kf, "main", "kde_prev_type", S.kde_prev_type ? S.kde_prev_type : "0");
    g_key_file_set_string(kf, "main", "kde_prev_http", S.kde_prev_http ? S.kde_prev_http : "");
    g_key_file_set_string(kf, "main", "kde_prev_https", S.kde_prev_https ? S.kde_prev_https : "");
    g_key_file_set_string(kf, "main", "kde_prev_ftp", S.kde_prev_ftp ? S.kde_prev_ftp : "");
    g_key_file_set_string(kf, "main", "kde_prev_socks", S.kde_prev_socks ? S.kde_prev_socks : "");
    g_key_file_set_string(kf, "main", "kde_prev_noproxy", S.kde_prev_noproxy ? S.kde_prev_noproxy : "");
    g_key_file_set_string(kf, "main", "gnome_prev_mode", S.gnome_prev_mode ? S.gnome_prev_mode : "none");
    g_key_file_set_string(kf, "main", "gnome_prev_http_host", S.gnome_prev_http_host ? S.gnome_prev_http_host : "");
    g_key_file_set_integer(kf, "main", "gnome_prev_http_port", S.gnome_prev_http_port);
    g_key_file_set_string(kf, "main", "gnome_prev_https_host", S.gnome_prev_https_host ? S.gnome_prev_https_host : "");
    g_key_file_set_integer(kf, "main", "gnome_prev_https_port", S.gnome_prev_https_port);
    g_key_file_set_string(kf, "main", "gnome_prev_socks_host", S.gnome_prev_socks_host ? S.gnome_prev_socks_host : "");
    g_key_file_set_integer(kf, "main", "gnome_prev_socks_port", S.gnome_prev_socks_port);
    g_key_file_set_string(kf, "main", "gnome_prev_ignore", S.gnome_prev_ignore ? S.gnome_prev_ignore : "");
    g_key_file_set_integer(kf, "main", "win_prev_enable", S.win_prev_enable);
    g_key_file_set_string(kf, "main", "win_prev_server", S.win_prev_server ? S.win_prev_server : "");
    g_key_file_set_string(kf, "main", "win_prev_override", S.win_prev_override ? S.win_prev_override : "");
    g_key_file_set_string(kf, "main", "win_prev_pac", S.win_prev_pac ? S.win_prev_pac : "");
    g_key_file_set_int64(kf, "main", "rules_updated", S.rules_updated);

    /* atomic: a crash mid-write must not truncate every setting */
    gsize len = 0;
    g_autofree char *data = g_key_file_to_data(kf, &len, NULL);
    g_autofree char *p = ini_path();
    if (data) g_file_set_contents_full(p, data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

/* ---------- custom direct-sites list ----------
 * Free-form text (usually one entry per line) -> normalized entries:
 * URLs lose their scheme, path and port, "www." is dropped, domains are
 * lowercased, bare IPs stay, "ip/prefix" pairs pass through. Entries
 * that don't look like a domain or an IP are dropped. */

static gboolean valid_domain(const char *s)
{
    size_t len = strlen(s);
    if (len < 3 || len > 253 || !strchr(s, '.')) return FALSE;
    if (s[0] == '.' || s[len - 1] == '.') return FALSE;
    char **labels = g_strsplit(s, ".", -1);
    gboolean ok = TRUE;
    for (int i = 0; ok && labels[i]; i++) {
        const char *l = labels[i];
        size_t n = strlen(l);
        if (n == 0 || n > 63 || l[0] == '-' || l[n - 1] == '-') { ok = FALSE; break; }
        for (size_t j = 0; l[j]; j++)
            if (!g_ascii_isalnum(l[j]) && l[j] != '-') { ok = FALSE; break; }
    }
    g_strfreev(labels);
    return ok;
}

static char *norm_site(const char *raw)
{
    if (!raw) return NULL;
    g_autofree char *s = g_strdup(raw);
    g_strstrip(s);
    char *host = s;
    if (!*host) return NULL;

    char *scheme = strstr(host, "://");
    if (scheme) host = scheme + 3;
    if (!*host) return NULL;                     /* "https://" with nothing after it */

    /* "1.2.3.0/24" passes through as a CIDR; otherwise cut at path/query/fragment */
    size_t cut = strcspn(host, "/?#");
    if (host[cut] == '/') {
        host[cut] = '\0';
        const char *pfx = host + cut + 1;
        gboolean digits = *pfx && strlen(pfx) <= 3;
        for (const char *c = pfx; digits && *c; c++)
            if (!g_ascii_isdigit(*c)) digits = FALSE;
        int pfx_v = digits ? atoi(pfx) : -1;
        int pfx_max = strchr(host, ':') ? 128 : 32;
        if (digits && pfx_v >= 0 && pfx_v <= pfx_max && g_hostname_is_ip_address(host)) {
            g_autofree char *ip = g_ascii_strdown(host, -1);
            return g_strdup_printf("%s/%d", ip, pfx_v);
        }
        /* otherwise the slash starts a URL path: keep host only */
    } else if (host[cut]) {
        host[cut] = '\0';
    }

    if (host[0] == '[') {
        char *rb = strchr(host, ']');
        if (rb && (rb[1] == '\0' || rb[1] == ':')) {
            *rb = '\0';
            host++;
        } else {
            return NULL;
        }
    } else if (!g_hostname_is_ip_address(host)) {       /* port; bare IPv6 uses colons */
        char *colon = strrchr(host, ':');
        if (colon) *colon = '\0';
    }
    while (*host == '.') host++;
    size_t hlen = strlen(host);
    while (hlen > 0 && host[hlen - 1] == '.') host[--hlen] = '\0';
    if (!*host) return NULL;

    if (g_hostname_is_ip_address(host)) return g_ascii_strdown(host, -1);
    if (g_str_has_prefix(host, "www.") && strchr(host + 4, '.')) host += 4;
    char *lc = g_ascii_strdown(host, -1);
    if (lc && !g_str_is_ascii(lc)) {          /* IDN: сайт.рф -> xn--… */
        char *idn = g_hostname_to_ascii(lc);
        g_free(lc);
        lc = idn;
    }
    if (!lc || !valid_domain(lc)) { g_free(lc); return NULL; }
    return lc;
}

GPtrArray *wl_direct_list(const char *text)
{
    GPtrArray *a = g_ptr_array_new_full(8, g_free);
    if (!text || !*text) return a;
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char **parts = g_strsplit_set(text, " \t\r\n,;", -1);
    for (int i = 0; parts[i]; i++) {
        char *e = norm_site(parts[i]);
        if (!e || g_hash_table_contains(seen, e)) { g_free(e); continue; }
        g_hash_table_add(seen, g_strdup(e));
        g_ptr_array_add(a, e);
        if (a->len >= 1000) break;   /* keep the generated config sane */
    }
    g_strfreev(parts);
    return a;
}

char *fmt_bytes(gint64 b)
{
    if (b < 0) b = 0;
    const char *ru[] = { "Б", "КБ", "МБ", "ГБ", "ТБ" };
    const char *en[] = { "B", "KB", "MB", "GB", "TB" };
    const char **u = WL_RU ? ru : en;
    double v = (double)b;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    if (i == 0) return g_strdup_printf("%d %s", (int)v, u[i]);
    return g_strdup_printf(v < 10 ? "%.2f %s" : v < 100 ? "%.1f %s" : "%.0f %s", v, u[i]);
}

char *flag_emoji(const char *cc)
{
    if (!cc || strlen(cc) != 2 || !g_ascii_isalpha(cc[0]) || !g_ascii_isalpha(cc[1])) {
#ifdef G_OS_WIN32
        return g_strdup("•");
#else
        return g_strdup("🌐");
#endif
    }
#ifdef G_OS_WIN32
    return g_strdup_printf("[%c%c]", g_ascii_toupper(cc[0]), g_ascii_toupper(cc[1]));
#else
    gunichar a = 0x1F1E6 + (g_ascii_toupper(cc[0]) - 'A');
    gunichar b = 0x1F1E6 + (g_ascii_toupper(cc[1]) - 'A');
    char buf[16] = { 0 };
    int n = g_unichar_to_utf8(a, buf);
    g_unichar_to_utf8(b, buf + n);
    return g_strdup(buf);
#endif
}

/* first regional-indicator pair in the text -> "NL" */
char *cc_from_flag(const char *text)
{
    if (!text) return NULL;
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar a = g_utf8_get_char(p);
        if (a < 0x1F1E6 || a > 0x1F1FF) continue;
        const char *q = g_utf8_next_char(p);
        if (!*q) break;
        gunichar b = g_utf8_get_char(q);
        if (b < 0x1F1E6 || b > 0x1F1FF) continue;
        char cc[3] = { (char)('A' + (a - 0x1F1E6)), (char)('A' + (b - 0x1F1E6)), 0 };
        return g_strdup(cc);
    }
    return NULL;
}
