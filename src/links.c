/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Share-link parser: vless / vmess / trojan / ss / hysteria2 / tuic
 * -> sing-box outbound objects. Also accepts base64-wrapped lists and
 * raw sing-box JSON ({"outbounds":[...]}) subscriptions. */
#include "wellide.h"
#include <string.h>

void server_free(Server *s)
{
    if (!s) return;
    g_free(s->tag); g_free(s->name); g_free(s->proto); g_free(s->server); g_free(s->cc);
    if (s->ob) json_object_unref(s->ob);
    g_free(s);
}

/* ---- small helpers ---- */

static char *unesc(const char *s)
{
    if (!s) return NULL;
    char *r = g_uri_unescape_string(s, NULL);
    if (!r) r = g_strdup(s);
    if (!g_utf8_validate(r, -1, NULL)) {
        char *v = g_utf8_make_valid(r, -1);
        g_free(r);
        r = v;
    }
    return r;
}

static GHashTable *parse_query(const char *q)
{
    GHashTable *h = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (!q) return h;
    char **parts = g_strsplit(q, "&", -1);
    for (int i = 0; parts[i]; i++) {
        if (!*parts[i]) continue;
        char *eq = strchr(parts[i], '=');
        char *k, *v;
        if (eq) { *eq = 0; k = unesc(parts[i]); v = unesc(eq + 1); }
        else    { k = unesc(parts[i]); v = g_strdup(""); }
        g_hash_table_replace(h, k, v);
    }
    g_strfreev(parts);
    return h;
}

static const char *q_get(GHashTable *q, const char *k)
{
    const char *v = g_hash_table_lookup(q, k);
    return (v && *v) ? v : NULL;
}

static gboolean q_true(GHashTable *q, const char *k)
{
    const char *v = q_get(q, k);
    return v && (!strcmp(v, "1") || !g_ascii_strcasecmp(v, "true"));
}

static char *b64_decode_loose(const char *in)
{
    if (!in) return NULL;
    GString *s = g_string_new(NULL);
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (g_ascii_isspace(c) || c == '=') continue;
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
        if (!g_ascii_isalnum(c) && c != '+' && c != '/') {
            g_string_free(s, TRUE);
            return NULL;
        }
        g_string_append_c(s, c);
    }
    if (s->len == 0 || (s->len % 4) == 1) {
        g_string_free(s, TRUE);
        return NULL;
    }
    while (s->len % 4) g_string_append_c(s, '=');
    gsize n = 0;
    guchar *raw = g_base64_decode(s->str, &n);
    g_string_free(s, TRUE);
    if (!raw || n == 0) { g_free(raw); return NULL; }
    if (memchr(raw, '\0', n)) { g_free(raw); return NULL; }
    char *r = g_strndup((char *)raw, n);
    g_free(raw);
    if (!g_utf8_validate(r, -1, NULL)) { g_free(r); return NULL; }
    return r;
}

/* host:port with optional [ipv6] */
static gboolean split_hostport(const char *hp, char **host, int *port)
{
    if (!hp || !*hp) return FALSE;
    const char *colon = NULL;
    if (hp[0] == '[') {
        const char *rb = strchr(hp, ']');
        if (!rb || (rb[1] != '\0' && rb[1] != ':')) return FALSE;
        *host = g_strndup(hp + 1, rb - hp - 1);
        colon = (rb[1] == ':') ? rb + 1 : NULL;
    } else {
        colon = strrchr(hp, ':');
        *host = colon ? g_strndup(hp, colon - hp) : g_strdup(hp);
        if (strchr(*host, ':')) { g_free(*host); *host = NULL; return FALSE; }
    }
    if (!**host) { g_free(*host); *host = NULL; return FALSE; }
    if (colon) {
        if (!colon[1]) { g_free(*host); *host = NULL; return FALSE; }
        char *end = NULL;
        long pv = strtol(colon + 1, &end, 10);
        if (*end != '\0' || pv < 1 || pv > 65535) {
            g_free(*host); *host = NULL; return FALSE;
        }
        *port = (int)pv;
    } else {
        *port = 443;
    }
    return TRUE;
}

typedef struct {
    char *scheme, *user, *host, *query, *name;
    int port;
} Url;

static void url_clear(Url *u)
{
    g_free(u->scheme); g_free(u->user); g_free(u->host);
    g_free(u->query); g_free(u->name);
}

/* scheme://user@host:port?query#name — user may be empty */
static gboolean url_split(const char *link, Url *u)
{
    memset(u, 0, sizeof *u);
    const char *sep = strstr(link, "://");
    if (!sep) return FALSE;
    u->scheme = g_ascii_strdown(link, sep - link);
    g_autofree char *rest = g_strdup(sep + 3);

    char *hash = strchr(rest, '#');
    if (hash) { *hash = 0; u->name = unesc(hash + 1); }
    char *qm = strchr(rest, '?');
    if (qm) { *qm = 0; u->query = g_strdup(qm + 1); }
    char *slash = strchr(rest, '/');
    if (slash) *slash = 0;
    char *at = strrchr(rest, '@');
    const char *hp = rest;
    if (at) { *at = 0; u->user = unesc(rest); hp = at + 1; }
    return split_hostport(hp, &u->host, &u->port);
}

/* ---- sing-box object builders ---- */

static JsonObject *jobj(void) { return json_object_new(); }

static JsonArray *csv_array(const char *csv)
{
    JsonArray *a = json_array_new();
    char **p = g_strsplit(csv, ",", -1);
    for (int i = 0; p[i]; i++) {
        g_strstrip(p[i]);
        if (*p[i]) json_array_add_string_element(a, p[i]);
    }
    g_strfreev(p);
    return a;
}

static JsonObject *make_tls(GHashTable *q, const char *host, gboolean force)
{
    const char *sec = q_get(q, "security");
    gboolean reality = sec && !g_ascii_strcasecmp(sec, "reality");
    if (!force && !reality && !(sec && !g_ascii_strcasecmp(sec, "tls"))) return NULL;

    JsonObject *t = jobj();
    json_object_set_boolean_member(t, "enabled", TRUE);
    const char *sni = q_get(q, "sni");
    if (!sni) sni = q_get(q, "peer");
    if (!sni) sni = q_get(q, "host");
    json_object_set_string_member(t, "server_name", sni ? sni : host);
    if (q_true(q, "allowInsecure") || q_true(q, "insecure") || q_true(q, "allow_insecure"))
        json_object_set_boolean_member(t, "insecure", TRUE);
    const char *alpn = q_get(q, "alpn");
    if (alpn) json_object_set_array_member(t, "alpn", csv_array(alpn));
    const char *cs = q_get(q, "cs");
    if (cs) {
        g_autofree char *c = g_strdelimit(g_strdup(cs), ":", ',');
        json_object_set_array_member(t, "cipher_suites", csv_array(c));
    }
    const char *fp = q_get(q, "fp");
    if (fp || reality) {
        JsonObject *u = jobj();
        json_object_set_boolean_member(u, "enabled", TRUE);
        json_object_set_string_member(u, "fingerprint", fp ? fp : "chrome");
        json_object_set_object_member(t, "utls", u);
    }
    if (reality) {
        JsonObject *r = jobj();
        json_object_set_boolean_member(r, "enabled", TRUE);
        const char *pbk = q_get(q, "pbk");
        const char *sid = q_get(q, "sid");
        json_object_set_string_member(r, "public_key", pbk ? pbk : "");
        json_object_set_string_member(r, "short_id", sid ? sid : "");
        json_object_set_object_member(t, "reality", r);
    }
    return t;
}

/* returns FALSE for transports sing-box can't do (xhttp, kcp, quic-v2ray) */
static gboolean add_transport(JsonObject *ob, GHashTable *q, const char **label)
{
    const char *type = q_get(q, "type");
    if (!type) type = q_get(q, "net");
    if (!type || !strcmp(type, "tcp") || !strcmp(type, "raw")) {
        const char *ht = q_get(q, "headerType");
        if (ht && !strcmp(ht, "http")) {
            JsonObject *t = jobj();
            json_object_set_string_member(t, "type", "http");
            const char *h = q_get(q, "host");
            if (h) json_object_set_array_member(t, "host", csv_array(h));
            const char *p = q_get(q, "path");
            if (p) json_object_set_string_member(t, "path", p);
            json_object_set_object_member(ob, "transport", t);
            *label = "tcp/http";
        } else *label = "tcp";
        return TRUE;
    }
    JsonObject *t = jobj();
    const char *host = q_get(q, "host");
    const char *path = q_get(q, "path");
    if (!strcmp(type, "ws")) {
        json_object_set_string_member(t, "type", "ws");
        g_autofree char *p = g_strdup(path ? path : "/");
        char *ed = strstr(p, "?ed=");
        if (ed) {
            json_object_set_int_member(t, "max_early_data", atoi(ed + 4));
            json_object_set_string_member(t, "early_data_header_name", "Sec-WebSocket-Protocol");
            *ed = 0;
        }
        json_object_set_string_member(t, "path", p);
        if (host) {
            JsonObject *h = jobj();
            json_object_set_string_member(h, "Host", host);
            json_object_set_object_member(t, "headers", h);
        }
        *label = "ws";
    } else if (!strcmp(type, "grpc")) {
        json_object_set_string_member(t, "type", "grpc");
        const char *sn = q_get(q, "serviceName");
        json_object_set_string_member(t, "service_name", sn ? sn : (path ? path : ""));
        *label = "grpc";
    } else if (!strcmp(type, "httpupgrade")) {
        json_object_set_string_member(t, "type", "httpupgrade");
        if (host) json_object_set_string_member(t, "host", host);
        json_object_set_string_member(t, "path", path ? path : "/");
        *label = "httpupgrade";
    } else if (!strcmp(type, "http") || !strcmp(type, "h2")) {
        json_object_set_string_member(t, "type", "http");
        if (host) json_object_set_array_member(t, "host", csv_array(host));
        if (path) json_object_set_string_member(t, "path", path);
        *label = "h2";
    } else {
        json_object_unref(t);
        return FALSE;
    }
    json_object_set_object_member(ob, "transport", t);
    return TRUE;
}

static Server *new_server(const char *name, const char *scheme, const char *tr,
                          const char *host, int port, JsonObject *ob, gboolean is_share)
{
    Server *s = g_new0(Server, 1);
    s->name = g_strdup(name && *name ? name : (host && *host ? host : scheme));
    g_strstrip(s->name);
    s->proto = tr ? g_strdup_printf("%s · %s", scheme, tr) : g_strdup(scheme);
    s->server = g_strdup(host);
    s->port = port;
    s->cc = cc_from_flag(s->name);
    s->ob = ob;
    s->delay = -1;
    /* providers put "0.0.0.0" entries in share links as section headers */
    if (is_share && host && (!strcmp(host, "0.0.0.0") || !strcmp(host, "127.0.0.1"))) {
        s->separator = TRUE;
        if (s->ob) { json_object_unref(s->ob); s->ob = NULL; }
    }
    if (s->ob && host && *host && port > 0) {
        json_object_set_string_member(s->ob, "server", host);
        json_object_set_int_member(s->ob, "server_port", port);
    }
    return s;
}

/* ---- per-protocol ---- */

static Server *parse_vless_trojan(const char *link, gboolean trojan)
{
    Url u;
    if (!url_split(link, &u) || !u.user || !*u.user) { url_clear(&u); return NULL; }
    g_autoptr(GHashTable) q = parse_query(u.query);
    JsonObject *ob = jobj();
    const char *tr = NULL;
    if (trojan) {
        json_object_set_string_member(ob, "type", "trojan");
        json_object_set_string_member(ob, "password", u.user);
    } else {
        json_object_set_string_member(ob, "type", "vless");
        json_object_set_string_member(ob, "uuid", u.user);
        const char *flow = q_get(q, "flow");
        if (flow) json_object_set_string_member(ob, "flow", flow);
        json_object_set_string_member(ob, "packet_encoding", "xudp");
    }
    if (!add_transport(ob, q, &tr)) {
        json_object_unref(ob); url_clear(&u); return NULL;
    }
    JsonObject *tls = make_tls(q, u.host, trojan && !q_get(q, "security"));
    if (tls) json_object_set_object_member(ob, "tls", tls);
    g_autofree char *label = g_strdup_printf("%s%s", tr,
        tls ? (json_object_has_member(tls, "reality") ? " · reality" : " · tls") : "");
    Server *s = new_server(u.name, trojan ? "trojan" : "vless", label, u.host, u.port, ob, TRUE);
    url_clear(&u);
    return s;
}

static Server *parse_vmess(const char *link)
{
    g_autofree char *js = b64_decode_loose(link + 8);
    if (!js) return NULL;
    g_autoptr(JsonParser) p = json_parser_new();
    if (!json_parser_load_from_data(p, js, -1, NULL)) return NULL;
    JsonNode *root = json_parser_get_root(p);
    if (!JSON_NODE_HOLDS_OBJECT(root)) return NULL;
    JsonObject *v = json_node_get_object(root);

    /* vmess json fields may be numbers or strings */
    #define VS(k) (json_object_has_member(v, k) && JSON_NODE_HOLDS_VALUE(json_object_get_member(v, k)) \
                   ? json_node_dup_string(json_object_get_member(v, k)) : NULL)
    g_autofree char *add = VS("add"), *id = VS("id"), *ps = VS("ps"), *net = VS("net"),
                    *host = VS("host"), *path = VS("path"), *tls = VS("tls"), *sni = VS("sni"),
                    *scy = VS("scy"), *alpn = VS("alpn"), *fp = VS("fp"), *type = VS("type"),
                    *ins = VS("insecure"), *ains = VS("allowInsecure");
    #undef VS
    int port = 0, aid = 0;
    if (json_object_has_member(v, "port")) {
        JsonNode *n = json_object_get_member(v, "port");
        if (JSON_NODE_HOLDS_VALUE(n))
            port = json_node_get_value_type(n) == G_TYPE_STRING ? atoi(json_node_get_string(n)) : (int)json_node_get_int(n);
    }
    if (json_object_has_member(v, "aid")) {
        JsonNode *n = json_object_get_member(v, "aid");
        if (JSON_NODE_HOLDS_VALUE(n))
            aid = json_node_get_value_type(n) == G_TYPE_STRING ? atoi(json_node_get_string(n)) : (int)json_node_get_int(n);
    }
    if (!add || !*add || !id || !*id || port <= 0 || port > 65535) return NULL;
    if (aid < 0) aid = 0;

    g_autoptr(GHashTable) q = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
    g_hash_table_insert(q, "type", g_strdup(net && *net ? net : "tcp"));
    if (host) g_hash_table_insert(q, "host", g_strdup(host));
    if (path) g_hash_table_insert(q, "path", g_strdup(path));
    if (type) g_hash_table_insert(q, "headerType", g_strdup(type));
    if (net && !strcmp(net, "grpc") && path) g_hash_table_insert(q, "serviceName", g_strdup(path));
    if (tls && (!g_ascii_strcasecmp(tls, "tls") || !strcmp(tls, "1") || !g_ascii_strcasecmp(tls, "true")))
        g_hash_table_insert(q, "security", g_strdup("tls"));
    if ((ins && (!strcmp(ins, "1") || !g_ascii_strcasecmp(ins, "true"))) ||
        (ains && (!strcmp(ains, "1") || !g_ascii_strcasecmp(ains, "true"))))
        g_hash_table_insert(q, "allowInsecure", g_strdup("1"));
    if (sni) g_hash_table_insert(q, "sni", g_strdup(sni));
    if (alpn) g_hash_table_insert(q, "alpn", g_strdup(alpn));
    if (fp) g_hash_table_insert(q, "fp", g_strdup(fp));

    JsonObject *ob = jobj();
    json_object_set_string_member(ob, "type", "vmess");
    json_object_set_string_member(ob, "uuid", id);
    json_object_set_string_member(ob, "security", scy && *scy ? scy : "auto");
    json_object_set_int_member(ob, "alter_id", aid);
    json_object_set_string_member(ob, "packet_encoding", "xudp");
    const char *tr = NULL;
    if (!add_transport(ob, q, &tr)) { json_object_unref(ob); return NULL; }
    JsonObject *t = make_tls(q, add, FALSE);
    if (t) json_object_set_object_member(ob, "tls", t);
    g_autofree char *label = g_strdup_printf("%s%s", tr, t ? " · tls" : "");
    return new_server(ps, "vmess", label, add, port, ob, TRUE);
}

static Server *parse_ss(const char *link)
{
    const char *body_start = link + 5;
    size_t head_span = strcspn(body_start, "#?");
    gboolean sip002 = memchr(body_start, '@', head_span) != NULL;

    g_autofree char *method = NULL, *pass = NULL, *host = NULL, *name = NULL;
    int port = 0;

    if (!sip002) {
        /* legacy form: ss://base64(method:pass@host:port)#name */
        g_autofree char *b64 = g_strndup(body_start, head_span);
        const char *hash = strchr(body_start + head_span, '#');
        if (hash) name = unesc(hash + 1);
        g_autofree char *dec = b64_decode_loose(b64);
        if (!dec) return NULL;
        char *at = strrchr(dec, '@');
        if (!at) return NULL;
        *at = '\0';
        char *colon = strchr(dec, ':');
        if (!colon) return NULL;
        method = g_strndup(dec, colon - dec);
        pass = g_strdup(colon + 1);
        if (!split_hostport(at + 1, &host, &port)) return NULL;
    } else {
        Url u;
        if (!url_split(link, &u) || !u.user || !*u.user) { url_clear(&u); return NULL; }
        char *colon = strchr(u.user, ':');
        if (colon) {
            method = g_strndup(u.user, colon - u.user);
            pass = g_strdup(colon + 1);
        } else {
            g_autofree char *dec = b64_decode_loose(u.user);
            char *c2 = dec ? strchr(dec, ':') : NULL;
            if (c2) { method = g_strndup(dec, c2 - dec); pass = g_strdup(c2 + 1); }
        }
        host = g_steal_pointer(&u.host);
        port = u.port;
        name = g_steal_pointer(&u.name);
        url_clear(&u);
    }

    if (!method || !*method || !pass) return NULL;
    JsonObject *ob = jobj();
    json_object_set_string_member(ob, "type", "shadowsocks");
    json_object_set_string_member(ob, "method", method);
    json_object_set_string_member(ob, "password", pass);
    return new_server(name, "ss", method, host, port, ob, TRUE);
}

static Server *parse_hy2(const char *link)
{
    Url u;
    if (!url_split(link, &u)) { url_clear(&u); return NULL; }
    g_autoptr(GHashTable) q = parse_query(u.query);
    JsonObject *ob = jobj();
    json_object_set_string_member(ob, "type", "hysteria2");
    json_object_set_string_member(ob, "password", u.user ? u.user : "");
    const char *obfs = q_get(q, "obfs");
    if (obfs) {
        JsonObject *o = jobj();
        json_object_set_string_member(o, "type", obfs);
        const char *op = q_get(q, "obfs-password");
        json_object_set_string_member(o, "password", op ? op : "");
        json_object_set_object_member(ob, "obfs", o);
    }
    JsonObject *tls = make_tls(q, u.host, TRUE);
    json_object_remove_member(tls, "utls");
    if (!json_object_has_member(tls, "alpn")) {
        JsonArray *a = json_array_new();
        json_array_add_string_element(a, "h3");
        json_object_set_array_member(tls, "alpn", a);
    }
    json_object_set_object_member(ob, "tls", tls);
    Server *s = new_server(u.name, "hysteria2", NULL, u.host, u.port, ob, TRUE);
    url_clear(&u);
    return s;
}

static Server *parse_tuic(const char *link)
{
    Url u;
    if (!url_split(link, &u) || !u.user || !*u.user) { url_clear(&u); return NULL; }
    g_autoptr(GHashTable) q = parse_query(u.query);
    char *colon = strchr(u.user, ':');
    JsonObject *ob = jobj();
    json_object_set_string_member(ob, "type", "tuic");
    if (colon) {
        *colon = 0;
        if (!*u.user) { json_object_unref(ob); url_clear(&u); return NULL; }
        json_object_set_string_member(ob, "password", colon + 1);
    }
    json_object_set_string_member(ob, "uuid", u.user);
    const char *cc = q_get(q, "congestion_control");
    json_object_set_string_member(ob, "congestion_control", cc ? cc : "bbr");
    const char *urm = q_get(q, "udp_relay_mode");
    if (urm) json_object_set_string_member(ob, "udp_relay_mode", urm);
    JsonObject *tls = make_tls(q, u.host, TRUE);
    json_object_remove_member(tls, "utls");
    if (!json_object_has_member(tls, "alpn")) {
        JsonArray *a = json_array_new();
        json_array_add_string_element(a, "h3");
        json_object_set_array_member(tls, "alpn", a);
    }
    json_object_set_object_member(ob, "tls", tls);
    Server *s = new_server(u.name, "tuic", NULL, u.host, u.port, ob, TRUE);
    url_clear(&u);
    return s;
}

static Server *parse_line(const char *l)
{
    if (g_str_has_prefix(l, "vless://"))  return parse_vless_trojan(l, FALSE);
    if (g_str_has_prefix(l, "trojan://")) return parse_vless_trojan(l, TRUE);
    if (g_str_has_prefix(l, "vmess://"))  return parse_vmess(l);
    if (g_str_has_prefix(l, "ss://"))     return parse_ss(l);
    if (g_str_has_prefix(l, "hysteria2://") || g_str_has_prefix(l, "hy2://")) return parse_hy2(l);
    if (g_str_has_prefix(l, "tuic://"))   return parse_tuic(l);
    return NULL;
}

static void strip_unsafe_json_fields(JsonObject *ob)
{
    static const char *unsafe[] = {
        "detour", "bind_interface", "routing_mark",
        "inet4_bind_address", "inet6_bind_address",
        "private_key_path", "certificate_path", "key_path", "ca_path", NULL
    };
    for (int i = 0; unsafe[i]; i++) json_object_remove_member(ob, unsafe[i]);
    if (json_object_has_member(ob, "tls") && JSON_NODE_HOLDS_OBJECT(json_object_get_member(ob, "tls"))) {
        JsonObject *tls = json_object_get_object_member(ob, "tls");
        json_object_remove_member(tls, "certificate_path");
        json_object_remove_member(tls, "key_path");
    }
}

/* sing-box JSON subscription: keep proxy-type outbounds with basic validation */
static void parse_singbox_json(JsonObject *root, GPtrArray *out)
{
    JsonNode *out_node = json_object_get_member(root, "outbounds");
    if (!out_node || !JSON_NODE_HOLDS_ARRAY(out_node)) return;
    JsonArray *arr = json_node_get_array(out_node);
    static const char *ok[] = { "vless", "vmess", "trojan", "shadowsocks", "hysteria2",
                                "hysteria", "tuic", "wireguard", "socks", "http",
                                "anytls", "shadowtls", "ssh", NULL };
    for (guint i = 0; i < json_array_get_length(arr); i++) {
        JsonNode *elem = json_array_get_element(arr, i);
        if (!elem || !JSON_NODE_HOLDS_OBJECT(elem)) continue;
        JsonObject *o = json_node_get_object(elem);
        const char *type = json_object_get_string_member_with_default(o, "type", "");
        if (!g_strv_contains(ok, type)) continue;
        const char *srv = json_object_get_string_member_with_default(o, "server", "");
        gint64 port = json_object_get_int_member_with_default(o, "server_port", 0);
        gboolean wg_peers = !strcmp(type, "wireguard") && json_object_has_member(o, "peers");
        if (!wg_peers && (!*srv || port < 1 || port > 65535)) continue;
        const char *tag = json_object_get_string_member_with_default(o, "tag", "");
        if (!*tag) tag = *srv ? srv : type;
        JsonNode *copy = json_node_copy(elem);
        JsonObject *ob = json_object_ref(json_node_get_object(copy));
        json_node_unref(copy);
        strip_unsafe_json_fields(ob);
        g_ptr_array_add(out, new_server(tag, type, NULL, *srv ? srv : NULL, (int)port, ob, FALSE));
    }
}

GPtrArray *links_parse(const char *text)
{
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)server_free);
    if (!text) return out;
    g_autofree char *t = g_strstrip(g_strdup(text));

    if (t[0] == '{') {
        g_autoptr(JsonParser) p = json_parser_new();
        if (json_parser_load_from_data(p, t, -1, NULL) &&
            JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p)))
            parse_singbox_json(json_node_get_object(json_parser_get_root(p)), out);
        return out;
    }

    g_autofree char *decoded = strstr(t, "://") ? NULL : b64_decode_loose(t);
    const char *src = decoded ? decoded : t;

    char **lines = g_strsplit_set(src, "\r\n", -1);
    for (int i = 0; lines[i]; i++) {
        g_strstrip(lines[i]);
        if (!*lines[i]) continue;
        Server *s = parse_line(lines[i]);
        if (s) g_ptr_array_add(out, s);
    }
    g_strfreev(lines);
    return out;
}
