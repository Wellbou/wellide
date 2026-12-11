/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Regression and unit tests for links_parse, wl_direct_list, settings_load, themes_reload. */
#include "../src/wellide.h"
#include <glib/gstdio.h>
#include <string.h>

static void test_links_ss_legacy_and_sip002(void)
{
    /* legacy ss:// with '/', '?', '#' inside decoded password and '@' in fragment */
    const char *raw = "aes-256-gcm:pa/ss?w#ord@1.2.3.4:8388";
    g_autofree char *b64 = g_base64_encode((const guchar *)raw, strlen(raw));
    g_autofree char *uri = g_strdup_printf("ss://%s#user@node", b64);

    g_autoptr(GPtrArray) list = links_parse(uri);
    g_assert_cmpuint(list->len, ==, 1);
    Server *s = list->pdata[0];
    g_assert_cmpstr(s->name, ==, "user@node");
    g_assert_cmpstr(s->server, ==, "1.2.3.4");
    g_assert_cmpint(s->port, ==, 8388);
    g_assert_cmpstr(json_object_get_string_member(s->ob, "method"), ==, "aes-256-gcm");
    g_assert_cmpstr(json_object_get_string_member(s->ob, "password"), ==, "pa/ss?w#ord");
}

static void test_links_spaces_and_validation(void)
{
    /* spaces in fragment must not truncate server name */
    const char *vless = "vless://11111111-1111-1111-1111-111111111111@example.com:443?security=tls#\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA Germany 1\n"
                        "vless://@example.com:443#empty-user\n"
                        "tuic://@example.com:443#empty-tuic\n"
                        "ss://:pass@example.com:443#empty-method\n"
                        "vless://11111111-1111-1111-1111-111111111111@[::1]bad:443#bad-ipv6\n"
                        "vless://11111111-1111-1111-1111-111111111111@example.com:443abc#bad-port\n";
    g_autoptr(GPtrArray) list = links_parse(vless);
    g_assert_cmpuint(list->len, ==, 1);
    Server *s = list->pdata[0];
    g_assert_cmpstr(s->name, ==, "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA Germany 1");
    g_assert_cmpstr(s->cc, ==, "DE");
}

static void test_links_vmess_validation(void)
{
    const char *bad_json = "{\"add\":\"\",\"id\":\"uuid\",\"port\":\"443\"}";
    g_autofree char *b64_bad = g_base64_encode((const guchar *)bad_json, strlen(bad_json));
    g_autofree char *u_bad = g_strdup_printf("vmess://%s", b64_bad);
    g_autoptr(GPtrArray) l1 = links_parse(u_bad);
    g_assert_cmpuint(l1->len, ==, 0);

    const char *null_json = "{\"add\":\"v.example.com\",\"id\":\"1111\",\"port\":null,\"aid\":{}}";
    g_autofree char *b64_null = g_base64_encode((const guchar *)null_json, strlen(null_json));
    g_autofree char *u_null = g_strdup_printf("vmess://%s", b64_null);
    g_autoptr(GPtrArray) l_null = links_parse(u_null);
    g_assert_cmpuint(l_null->len, ==, 0);

    const char *ok_json = "{\"add\":\"v.example.com\",\"id\":\"1111\",\"port\":\"8443\",\"tls\":\"1\",\"ps\":\"VM\"}";
    g_autofree char *b64_ok = g_base64_encode((const guchar *)ok_json, strlen(ok_json));
    g_autofree char *u_ok = g_strdup_printf("vmess://%s", b64_ok);
    g_autoptr(GPtrArray) l2 = links_parse(u_ok);
    g_assert_cmpuint(l2->len, ==, 1);
    Server *s = l2->pdata[0];
    g_assert_cmpint(s->port, ==, 8443);
    g_assert_true(json_object_has_member(s->ob, "tls"));
}

static void test_links_singbox_json(void)
{
    /* malformed outbounds must not crash */
    g_autoptr(GPtrArray) l_null = links_parse("{\"outbounds\": null}");
    g_assert_cmpuint(l_null->len, ==, 0);

    const char *json =
        "{\"outbounds\":["
        "  123,"
        "  {\"type\":\"wireguard\",\"tag\":\"wg0\",\"peers\":[{\"server\":\"1.2.3.4\",\"server_port\":51820}]},"
        "  {\"type\":\"socks\",\"tag\":\"local-socks\",\"server\":\"127.0.0.1\",\"server_port\":1080,"
        "   \"detour\":\"loop\",\"bind_interface\":\"eth0\",\"routing_mark\":123},"
        "  {\"type\":\"vless\",\"tag\":\"bad-port\",\"server\":\"a.com\",\"server_port\":0}"
        "]}";
    g_autoptr(GPtrArray) list = links_parse(json);
    g_assert_cmpuint(list->len, ==, 2);

    Server *wg = list->pdata[0];
    g_assert_cmpstr(wg->name, ==, "wg0");
    g_assert_false(json_object_has_member(wg->ob, "server"));

    Server *sk = list->pdata[1];
    g_assert_false(sk->separator);
    g_assert_nonnull(sk->ob);
    g_assert_false(json_object_has_member(sk->ob, "detour"));
    g_assert_false(json_object_has_member(sk->ob, "bind_interface"));
    g_assert_false(json_object_has_member(sk->ob, "routing_mark"));
}

static void test_direct_sites_normalization(void)
{
    const char *input =
        ":123\n"
        "1.2.3.0/024\n"
        "https://[2001:db8::1]:443/path\n"
        "example.com?a=1#frag\n"
        "www.ru\n"
        "www.example.org\n"
        "EXAMPLE.ORG\n";
    g_autoptr(GPtrArray) a = wl_direct_list(input);
    g_assert_cmpuint(a->len, ==, 5);
    g_assert_cmpstr(a->pdata[0], ==, "1.2.3.0/24");
    g_assert_cmpstr(a->pdata[1], ==, "2001:db8::1");
    g_assert_cmpstr(a->pdata[2], ==, "example.com");
    g_assert_cmpstr(a->pdata[3], ==, "www.ru");
    g_assert_cmpstr(a->pdata[4], ==, "example.org");
}

static void test_settings_port_collision_and_themes(void)
{
    g_autofree char *cfg_dir = wl_config_dir();
    g_autofree char *ini = g_build_filename(cfg_dir, "settings.ini", NULL);
    g_assert_true(g_file_set_contents(ini, "[main]\nport=12400\napi_port=12400\n", -1, NULL));
    settings_load();
    g_assert_cmpint(S.port, ==, 12400);
    g_assert_cmpint(S.api_port, !=, S.port);

    g_autofree char *tdir = themes_dir();
    g_autofree char *dotini = g_build_filename(tdir, ".ini", NULL);
    g_assert_true(g_file_set_contents(dotini, "[theme]\nname=Bad\n", -1, NULL));
    themes_reload();
    GPtrArray *ts = themes_list();
    for (guint i = 0; i < ts->len; i++) {
        Theme *t = ts->pdata[i];
        g_assert_cmpstr(t->id, !=, "");
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_autofree char *tmp = g_dir_make_tmp("wellide-test-XXXXXX", NULL);
    g_assert_nonnull(tmp);
    g_autofree char *cfg = g_build_filename(tmp, "cfg", NULL);
    g_autofree char *cache = g_build_filename(tmp, "cache", NULL);
    g_setenv("XDG_CONFIG_HOME", cfg, TRUE);
    g_setenv("XDG_CACHE_HOME", cache, TRUE);

    g_test_add_func("/links/ss_legacy_and_sip002", test_links_ss_legacy_and_sip002);
    g_test_add_func("/links/spaces_and_validation", test_links_spaces_and_validation);
    g_test_add_func("/links/vmess_validation", test_links_vmess_validation);
    g_test_add_func("/links/singbox_json", test_links_singbox_json);
    g_test_add_func("/settings/direct_sites_normalization", test_direct_sites_normalization);
    g_test_add_func("/settings/port_collision_and_themes", test_settings_port_collision_and_themes);
    return g_test_run();
}
