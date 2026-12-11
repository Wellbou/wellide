/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Profiles: subscription URL or pasted links. Stored as
 *   ~/.config/wellide/profiles.json   (metadata)
 *   ~/.config/wellide/profiles/<id>.txt (raw subscription body)
 * The raw body is re-parsed on load, so parser fixes apply retroactively. */
#include "wellide.h"
#include <string.h>

GPtrArray *PROFILES;
SoupSession *HTTP;

#define SUB_UA "Wellide/" WL_VERSION " (HiddifyNext compatible; sing-box)"

static void profile_free(Profile *p)
{
    g_free(p->id); g_free(p->name); g_free(p->url);
    if (p->servers) g_ptr_array_unref(p->servers);
    g_free(p);
}

static char *profiles_dir(void)
{
    g_autofree char *d = wl_config_dir();
    char *pd = g_build_filename(d, "profiles", NULL);
    g_mkdir_with_parents(pd, 0700);
    return pd;
}

static gboolean valid_profile_id(const char *id)
{
    if (!id || !*id) return FALSE;
    for (const char *c = id; *c; c++)
        if (!g_ascii_isalnum(*c) && *c != '-' && *c != '_') return FALSE;
    return TRUE;
}

static char *body_path(const char *id)
{
    g_autofree char *d = profiles_dir();
    g_autofree char *f = g_strdup_printf("%s.txt", id);
    return g_build_filename(d, f, NULL);
}

/* give every server a unique, stable outbound tag based on its name */
static void assign_tags(GPtrArray *servers)
{
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_add(seen, g_strdup("auto"));
    g_hash_table_add(seen, g_strdup("select"));
    g_hash_table_add(seen, g_strdup("direct"));
    for (guint i = 0; i < servers->len; i++) {
        Server *s = servers->pdata[i];
        char *tag = g_strdup(s->name);
        for (int n = 2; g_hash_table_contains(seen, tag); n++) {
            g_free(tag);
            tag = g_strdup_printf("%s #%d", s->name, n);
        }
        g_hash_table_add(seen, g_strdup(tag));
        g_free(s->tag);
        s->tag = tag;
        if (s->ob) json_object_set_string_member(s->ob, "tag", tag);
    }
}

static void profile_set_body(Profile *p, const char *body)
{
    if (p->servers) g_ptr_array_unref(p->servers);
    p->servers = links_parse(body);
    assign_tags(p->servers);
}

int profile_server_count(Profile *p)
{
    int n = 0;
    for (guint i = 0; p && p->servers && i < p->servers->len; i++)
        if (!((Server *)p->servers->pdata[i])->separator) n++;
    return n;
}

Profile *profile_by_id(const char *id)
{
    for (guint i = 0; id && i < PROFILES->len; i++) {
        Profile *p = PROFILES->pdata[i];
        if (!strcmp(p->id, id)) return p;
    }
    return NULL;
}

Profile *profile_active(void)
{
    Profile *p = profile_by_id(S.active);
    if (!p && PROFILES->len) p = PROFILES->pdata[0];
    return p;
}

Server *profile_find_server(Profile *p, const char *tag)
{
    for (guint i = 0; p && tag && i < p->servers->len; i++) {
        Server *s = p->servers->pdata[i];
        if (s->tag && !strcmp(s->tag, tag)) return s;
    }
    return NULL;
}

void profiles_save(void)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    if (!b) return;   /* type system broken: keep the old file */
    json_builder_begin_array(b);
    for (guint i = 0; i < PROFILES->len; i++) {
        Profile *p = PROFILES->pdata[i];
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");       json_builder_add_string_value(b, p->id);
        json_builder_set_member_name(b, "name");     json_builder_add_string_value(b, p->name);
        if (p->url) { json_builder_set_member_name(b, "url"); json_builder_add_string_value(b, p->url); }
        json_builder_set_member_name(b, "upload");   json_builder_add_int_value(b, p->upload);
        json_builder_set_member_name(b, "download"); json_builder_add_int_value(b, p->download);
        json_builder_set_member_name(b, "total");    json_builder_add_int_value(b, p->total);
        json_builder_set_member_name(b, "expire");   json_builder_add_int_value(b, p->expire);
        json_builder_set_member_name(b, "updated");  json_builder_add_int_value(b, p->updated);
        json_builder_set_member_name(b, "interval"); json_builder_add_int_value(b, p->interval_h);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    g_autoptr(JsonGenerator) g = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    /* type system broken: skip the save, keep the old file */
    if (!g || !root) return;
    json_generator_set_pretty(g, TRUE);
    json_generator_set_root(g, root);
    gsize len = 0;
    g_autofree char *data = json_generator_to_data(g, &len);
    if (!data) return;
    g_autofree char *d = wl_config_dir();
    g_autofree char *f = g_build_filename(d, "profiles.json", NULL);
    /* atomic: a crash mid-save must not truncate the profile list */
    g_file_set_contents_full(f, data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

void profiles_load(void)
{
    PROFILES = g_ptr_array_new_with_free_func((GDestroyNotify)profile_free);
    g_autofree char *d = wl_config_dir();
    g_autofree char *f = g_build_filename(d, "profiles.json", NULL);
    g_autoptr(JsonParser) jp = json_parser_new();
    if (!json_parser_load_from_file(jp, f, NULL)) return;
    JsonNode *root = json_parser_get_root(jp);
    if (!JSON_NODE_HOLDS_ARRAY(root)) return;
    JsonArray *a = json_node_get_array(root);
    for (guint i = 0; i < json_array_get_length(a); i++) {
        JsonObject *o = json_array_get_object_element(a, i);
        if (!o) continue;   /* hand-edited file: skip anything that is not an object */
        Profile *p = g_new0(Profile, 1);
        p->id = g_strdup(json_object_get_string_member_with_default(o, "id", ""));
        if (!valid_profile_id(p->id)) { profile_free(p); continue; }
        p->name = g_strdup(json_object_get_string_member_with_default(o, "name", "Profile"));
        const char *url = json_object_get_string_member_with_default(o, "url", NULL);
        p->url = url ? g_strdup(url) : NULL;
        p->upload = MAX(0, json_object_get_int_member_with_default(o, "upload", 0));
        p->download = MAX(0, json_object_get_int_member_with_default(o, "download", 0));
        p->total = MAX(0, json_object_get_int_member_with_default(o, "total", 0));
        p->expire = MAX(0, json_object_get_int_member_with_default(o, "expire", 0));
        p->updated = MAX(0, json_object_get_int_member_with_default(o, "updated", 0));
        p->interval_h = CLAMP((int)json_object_get_int_member_with_default(o, "interval", 12), 1, 8760);
        g_autofree char *bp = body_path(p->id);
        g_autofree char *body = NULL;
        g_file_get_contents(bp, &body, NULL, NULL);
        profile_set_body(p, body);
        g_ptr_array_add(PROFILES, p);
    }
}

void profile_delete(Profile *p)
{
    g_autofree char *bp = body_path(p->id);
    g_unlink(bp);
    if (S.active && !strcmp(S.active, p->id)) {
        g_free(S.active);
        S.active = g_strdup("");
    }
    g_ptr_array_remove(PROFILES, p);
    profiles_save();
    settings_save();
}

/* ---------- fetching ---------- */

static void parse_userinfo(Profile *p, const char *h)
{
    if (!h) return;
    char **kv = g_strsplit(h, ";", -1);
    for (int i = 0; kv[i]; i++) {
        char *e = strchr(kv[i], '=');
        if (!e) continue;
        *e = 0;
        g_strstrip(kv[i]);
        gint64 v = MAX(0, g_ascii_strtoll(e + 1, NULL, 10));
        if (!strcmp(kv[i], "upload")) p->upload = v;
        else if (!strcmp(kv[i], "download")) p->download = v;
        else if (!strcmp(kv[i], "total")) p->total = v;
        else if (!strcmp(kv[i], "expire")) p->expire = v;
    }
    g_strfreev(kv);
}

static char *header_title(SoupMessageHeaders *h)
{
    const char *t = soup_message_headers_get_one(h, "profile-title");
    if (t) {
        if (g_str_has_prefix(t, "base64:")) {
            gsize n = 0;
            guchar *raw = g_base64_decode(t + 7, &n);
            char *r = g_strndup((char *)raw, n);
            g_free(raw);
            if (g_utf8_validate(r, -1, NULL)) return r;
            g_free(r);
        } else if (g_utf8_validate(t, -1, NULL)) {
            return g_strdup(t);
        }
    }
    const char *cd = soup_message_headers_get_one(h, "content-disposition");
    const char *fn = cd ? strstr(cd, "filename=") : NULL;
    if (fn) {
        fn += 9;
        size_t len = strcspn(fn, ";\r\n");
        char *r = g_strndup(fn, len);
        g_strdelimit(r, "\"", ' ');
        g_strstrip(r);
        if (*r && g_utf8_validate(r, -1, NULL)) return r;
        g_free(r);
    }
    return NULL;
}

typedef void (*HttpBoundedCb)(GBytes *bytes, guint status, const char *err, gpointer ud);

typedef struct {
    SoupMessage *msg;
    GInputStream *stream;
    GByteArray *buf;
    guint8 chunk[32768];
    gsize limit;
    guint status;
    HttpBoundedCb cb;
    gpointer ud;
} HttpBounded;

static void http_bounded_free(HttpBounded *hb)
{
    if (hb->stream) g_object_unref(hb->stream);
    if (hb->buf) g_byte_array_unref(hb->buf);
    if (hb->msg) g_object_unref(hb->msg);
    g_free(hb);
}

static void http_bounded_read_next(HttpBounded *hb);

static void on_http_chunk(GObject *src, GAsyncResult *res, gpointer ud)
{
    HttpBounded *hb = ud;
    GError *err = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, &err);
    if (n < 0) {
        hb->cb(NULL, hb->status, err ? err->message : "read error", hb->ud);
        g_clear_error(&err);
        http_bounded_free(hb);
        return;
    }
    if (n == 0) {
        g_autoptr(GBytes) b = g_byte_array_free_to_bytes(g_steal_pointer(&hb->buf));
        hb->cb(b, hb->status, NULL, hb->ud);
        http_bounded_free(hb);
        return;
    }
    if (hb->buf->len + (gsize)n > hb->limit) {
        hb->cb(NULL, hb->status, N_("ответ сервера слишком большой", "server response too large"), hb->ud);
        http_bounded_free(hb);
        return;
    }
    g_byte_array_append(hb->buf, hb->chunk, (guint)n);
    http_bounded_read_next(hb);
}

static void http_bounded_read_next(HttpBounded *hb)
{
    g_input_stream_read_async(hb->stream, hb->chunk, sizeof(hb->chunk), G_PRIORITY_DEFAULT, NULL, on_http_chunk, hb);
}

static void on_http_open(GObject *src, GAsyncResult *res, gpointer ud)
{
    HttpBounded *hb = ud;
    GError *err = NULL;
    hb->stream = soup_session_send_finish(SOUP_SESSION(src), res, &err);
    hb->status = soup_message_get_status(hb->msg);
    if (!hb->stream || hb->status != 200) {
        g_autofree char *msg = err ? g_strdup(err->message) : g_strdup_printf("HTTP %u", hb->status);
        g_clear_error(&err);
        hb->cb(NULL, hb->status, msg, hb->ud);
        http_bounded_free(hb);
        return;
    }
    hb->buf = g_byte_array_new();
    http_bounded_read_next(hb);
}

static void http_get_bounded(SoupMessage *msg, int prio, gsize limit, HttpBoundedCb cb, gpointer ud)
{
    HttpBounded *hb = g_new0(HttpBounded, 1);
    hb->msg = msg;
    hb->limit = limit;
    hb->cb = cb;
    hb->ud = ud;
    soup_session_send_async(HTTP, msg, prio, NULL, on_http_open, hb);
}

/* A request is tracked by profile id, never by pointer: the user can
 * delete a profile while a fetch is in flight, and the reply must not
 * touch freed memory. A new profile is owned by its fetch until the
 * moment it is added to PROFILES. */
typedef struct {
    char *id;
    char *url;        /* captured up front: the profile may be gone later */
    Profile *owned;   /* non-NULL only while is_new */
    gboolean is_new;
    ProfileDoneCb cb;
    gpointer ud;
    SoupMessage *msg;
} Fetch;

static void fetch_done(Fetch *f)
{
    g_free(f->id);
    g_free(f->url);
    g_free(f);
}

static void finish_profile(Fetch *f, const char *body, SoupMessageHeaders *h)
{
    Profile *p = f->is_new ? f->owned : profile_by_id(f->id);
    if (!p) {
        f->cb(NULL, NULL, f->ud);   /* deleted while the request was in flight */
        return;
    }
    g_autoptr(GPtrArray) test = links_parse(body);
    if (test->len == 0) {
        f->cb(NULL, N_("в подписке не нашлось поддерживаемых серверов", "no supported servers in this subscription"), f->ud);
        if (f->is_new) profile_free(p);
        return;
    }
    if (h) {
        parse_userinfo(p, soup_message_headers_get_one(h, "subscription-userinfo"));
        const char *iv = soup_message_headers_get_one(h, "profile-update-interval");
        if (iv) {
            gint64 iv_v = g_ascii_strtoll(iv, NULL, 10);
            if (iv_v > 0) p->interval_h = (int)CLAMP(iv_v, 1, 8760);
        }
        g_autofree char *title = header_title(h);
        if (title && f->is_new) { g_free(p->name); p->name = g_steal_pointer(&title); }
    }
    p->updated = g_get_real_time() / G_USEC_PER_SEC;
    g_autofree char *bp = body_path(p->id);
    GError *we = NULL;
    if (!g_file_set_contents_full(bp, body, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &we)) {
        f->cb(NULL, we ? we->message : N_("не удалось сохранить профиль", "could not save profile"), f->ud);
        g_clear_error(&we);
        if (f->is_new) profile_free(p);
        return;
    }
    profile_set_body(p, body);
    if (f->is_new) {
        g_ptr_array_add(PROFILES, p);
        if (!S.active || !*S.active || !profile_by_id(S.active)) {
            g_free(S.active);
            S.active = g_strdup(p->id);
            settings_save();
        }
    }
    profiles_save();
    f->cb(p->id, NULL, f->ud);
}

static void on_fetched(GBytes *bytes, guint status, const char *err, gpointer data)
{
    Fetch *f = data;
    if (err || !bytes || status != 200) {
        f->cb(NULL, err ? err : N_("ошибка загрузки", "download failed"), f->ud);
        if (f->is_new) profile_free(f->owned);
    } else {
        gsize n = 0;
        const char *d = g_bytes_get_data(bytes, &n);
        if (n > 0 && d && memchr(d, '\0', n)) {
            f->cb(NULL, N_("некорректный (бинарный) ответ подписки", "invalid (binary) subscription response"), f->ud);
            if (f->is_new) profile_free(f->owned);
        } else {
            g_autofree char *raw = (n > 0 && d) ? g_strndup(d, n) : g_strdup("");
            g_autofree char *body = g_utf8_validate(raw, -1, NULL)
                ? g_steal_pointer(&raw) : g_utf8_make_valid(raw, (gssize)n);
            finish_profile(f, body, soup_message_get_response_headers(f->msg));
        }
    }
    fetch_done(f);
}

static void fetch(Fetch *f)
{
    f->msg = soup_message_new("GET", f->url);
    if (!f->msg) {
        f->cb(NULL, N_("неверная ссылка", "invalid link"), f->ud);
        if (f->is_new) profile_free(f->owned);
        fetch_done(f);
        return;
    }
    soup_message_headers_replace(soup_message_get_request_headers(f->msg), "User-Agent", SUB_UA);
    http_get_bounded(f->msg, G_PRIORITY_DEFAULT, 16 * 1024 * 1024, on_fetched, f);
}

void profile_add_async(const char *input, ProfileDoneCb cb, gpointer ud)
{
    g_autofree char *in = g_strstrip(g_strdup(input));
    Fetch *f = g_new0(Fetch, 1);
    f->is_new = TRUE;
    f->cb = cb;
    f->ud = ud;
    Profile *p = f->owned = g_new0(Profile, 1);
    p->id = g_uuid_string_random();
    f->id = g_strdup(p->id);
    p->interval_h = 12;

    gboolean is_url = (g_str_has_prefix(in, "http://") || g_str_has_prefix(in, "https://"))
                      && !strpbrk(in, " \n");
    if (is_url) {
        /* hiddify-style links carry the name in the fragment */
        char *hash = strchr(in, '#');
        if (hash) {
            p->name = g_uri_unescape_string(hash + 1, NULL);
            *hash = 0;
        }
        if (!p->name || !*p->name) {
            g_free(p->name);
            g_autoptr(GUri) u = g_uri_parse(in, G_URI_FLAGS_NONE, NULL);
            p->name = g_strdup(u && g_uri_get_host(u) ? g_uri_get_host(u) : N_("Подписка", "Subscription"));
        }
        p->url = g_strdup(in);
        f->url = g_strdup(p->url);
        fetch(f);
    } else {
        p->name = g_strdup(N_("Мои ссылки", "My links"));
        finish_profile(f, in, NULL);
        fetch_done(f);
    }
}

void profile_update_async(Profile *p, ProfileDoneCb cb, gpointer ud)
{
    if (!p->url) { cb(p->id, NULL, ud); return; }
    Fetch *f = g_new0(Fetch, 1);
    f->id = g_strdup(p->id);
    f->url = g_strdup(p->url);
    f->cb = cb;
    f->ud = ud;
    fetch(f);
}

/* ---------- regional rule sets ("my country's sites go direct") ---------- */

typedef struct { const char *region, *geoip, *geosite; } RuleSrc;
static const RuleSrc RULES[] = {
    { "ru", "geoip-ru", "geosite-category-ru" },
    { "ir", "geoip-ir", "geosite-category-ir" },
    { "cn", "geoip-cn", "geosite-cn" },
};

char *rules_path(const char *name)
{
    g_autofree char *d = wl_cache_dir();
    g_autofree char *f = g_strdup_printf("%s.srs", name);
    return g_build_filename(d, f, NULL);
}

gboolean rules_available(const char *region, gboolean *geoip, gboolean *geosite)
{
    *geoip = *geosite = FALSE;
    for (guint i = 0; region && i < G_N_ELEMENTS(RULES); i++) {
        if (strcmp(RULES[i].region, region)) continue;
        g_autofree char *a = rules_path(RULES[i].geoip);
        g_autofree char *b = rules_path(RULES[i].geosite);
        *geoip = g_file_test(a, G_FILE_TEST_EXISTS);
        *geosite = g_file_test(b, G_FILE_TEST_EXISTS);
    }
    return *geoip || *geosite;
}

static void on_rule(GBytes *b, guint status, const char *err, gpointer data)
{
    char *name = data;
    gsize n = 0;
    const char *d = b ? g_bytes_get_data(b, &n) : NULL;
    /* .srs files start with the "SRS" magic */
    if (!err && status == 200 && n > 3 && !memcmp(d, "SRS", 3)) {
        g_autofree char *p = rules_path(name);
        if (g_file_set_contents_full(p, d, (gssize)n, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL)) {
            S.rules_updated = g_get_real_time() / G_USEC_PER_SEC;
            settings_save();
        }
    }
    g_free(name);
}

static void fetch_rule(const char *repo, const char *name, gboolean force)
{
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    g_autofree char *p = rules_path(name);
    GStatBuf st;
    if (!force && g_stat(p, &st) == 0 && (now - (gint64)st.st_mtime) < 7 * 86400) return;
    g_autofree char *url = g_strdup_printf(
        "https://raw.githubusercontent.com/SagerNet/%s/rule-set/%s.srs", repo, name);
    SoupMessage *m = soup_message_new("GET", url);
    if (!m) return;
    http_get_bounded(m, G_PRIORITY_LOW, 32 * 1024 * 1024, on_rule, g_strdup(name));
}

void rules_update_async(gboolean force)
{
    for (guint i = 0; i < G_N_ELEMENTS(RULES); i++) {
        if (g_strcmp0(S.region, RULES[i].region)) continue;
        fetch_rule("sing-geoip", RULES[i].geoip, force);
        fetch_rule("sing-geosite", RULES[i].geosite, force);
    }
}
