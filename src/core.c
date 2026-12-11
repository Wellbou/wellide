/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sing-box process management + Clash API client. */
#include "wellide.h"
#include <gio/gio.h>
#include <string.h>
#ifdef G_OS_WIN32
#include <windows.h>
#include <shellapi.h>
#include <sddl.h>
#include <gio/gwin32inputstream.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#endif

#define TEST_URL "https://www.gstatic.com/generate_204"

#ifdef G_OS_WIN32
static HANDLE win_proc;
static DWORD win_pid;
static HANDLE win_helper_pipe = INVALID_HANDLE_VALUE;
static guint win_child_watch;
static gboolean win_using_helper;
#else
static GSubprocess *proc;
#endif
static CoreState state = ST_OFF;
static SoupSession *api;          /* local API, never proxied */
static GCancellable *traffic_cancel;
static GCancellable *run_cancel;
static guint ready_poll;
static guint traffic_retry_id;
static guint ping_gen;
static guint run_gen;
static gboolean proc_exited;
static gboolean stdout_open;
static int active_port = 12400;
static int active_api_port = 12409;
static int ready_tries;
static GString *last_err;          /* tail of core output, for error reports */
static gboolean restart_pending;
static gboolean ready_timeout;     /* start gave up waiting for the API */
static gint64 tot_up, tot_down;

CoreState core_state(void) { return state; }

/* Why the core is down. Only meaningful in ST_OFF: while it runs, last_err
 * holds a tail of its log rather than an error. */
const char *core_last_error(void)
{
    return state == ST_OFF && last_err && last_err->len ? last_err->str : NULL;
}

static void set_state(CoreState st, const char *err)
{
    state = st;
    ui_on_state(st, err);
}

static SoupSession *api_session(void)
{
    if (!api) api = soup_session_new_with_options("proxy-resolver", NULL, "timeout", 12, NULL);
    return api;
}

static char *api_url(const char *path)
{
    return g_strdup_printf("http://127.0.0.1:%d%s", active_api_port, path);
}

/* ---------- core binary / TUN permissions ----------
 * Linux: TUN needs CAP_NET_ADMIN. We keep a private copy of sing-box with
 * that capability (installed by install.sh or the settings button), so
 * Wellide itself never runs as root.
 * Windows: GUI runs asInvoker; Proxy/Local run directly, TUN launches an
 * elevated --tun-helper child over a Named Pipe with Job Object cleanup. */

#ifdef G_OS_WIN32
static char *win_exe_path(void)
{
    wchar_t wbuf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(NULL, wbuf, G_N_ELEMENTS(wbuf));
    if (n == 0 || n >= G_N_ELEMENTS(wbuf)) return NULL;
    return g_utf16_to_utf8((const gunichar2 *)wbuf, -1, NULL, NULL, NULL);
}

static char *exe_dir(void)
{
    g_autofree char *exe = win_exe_path();
    if (exe) return g_path_get_dirname(exe);
    return g_win32_get_package_installation_directory_of_module(NULL);
}

static char *find_bundled_singbox(void)
{
    g_autofree char *d = exe_dir();
    if (!d) return NULL;
    char *p = g_build_filename(d, "sing-box.exe", NULL);
    if (g_file_test(p, G_FILE_TEST_EXISTS)) return p;
    g_free(p);
    p = g_build_filename(d, "bin", "sing-box.exe", NULL);
    if (g_file_test(p, G_FILE_TEST_EXISTS)) return p;
    g_free(p);
    return NULL;
}

static gboolean win_wintun_present(void)
{
    const char *sb = core_bin();
    if (sb) {
        g_autofree char *sbd = g_path_get_dirname(sb);
        g_autofree char *wt = g_build_filename(sbd, "wintun.dll", NULL);
        if (g_file_test(wt, G_FILE_TEST_EXISTS)) return TRUE;
    }
    g_autofree char *d = exe_dir();
    if (d) {
        g_autofree char *wt = g_build_filename(d, "wintun.dll", NULL);
        if (g_file_test(wt, G_FILE_TEST_EXISTS)) return TRUE;
    }
    g_autofree char *in_path = g_find_program_in_path("wintun.dll");
    if (in_path) return TRUE;
    const char *sys = g_getenv("SystemRoot");
    if (sys) {
        g_autofree char *sw = g_build_filename(sys, "System32", "wintun.dll", NULL);
        if (g_file_test(sw, G_FILE_TEST_EXISTS)) return TRUE;
    }
    return FALSE;
}

static gboolean win_is_elevated(void)
{
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return FALSE;
    TOKEN_ELEVATION elev = { 0 };
    DWORD sz = 0;
    BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz);
    CloseHandle(tok);
    return ok && elev.TokenIsElevated != 0;
}

static HANDLE win_ensure_job(void)
{
    static HANDLE job;
    if (job) return job;
    job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = { 0 };
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }
    return job;
}

static BOOL WINAPI win_ignore_ctrl(DWORD type)
{
    (void)type;
    return TRUE;
}

static void win_ctrl_break(DWORD pid)
{
    if (!pid) return;
    FreeConsole();
    if (AttachConsole(pid)) {
        /* leave handler installed: GenerateConsoleCtrlEvent delivers asynchronously */
        SetConsoleCtrlHandler(win_ignore_ctrl, TRUE);
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid);
        FreeConsole();
    }
}

static gboolean win_spawn_singbox(const char *bin, const char *cfg_path, const char *cwd,
                                  HANDLE *out_proc, DWORD *out_pid, HANDLE *out_pipe, GError **err)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE r_pipe = NULL, w_pipe = NULL;
    if (!CreatePipe(&r_pipe, &w_pipe, &sa, 0)) {
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_FAILED, "CreatePipe failed (%lu)", GetLastError());
        return FALSE;
    }
    SetHandleInformation(r_pipe, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    g_autofree char *cmd = g_strdup_printf("\"%s\" run -c \"%s\" --disable-color", bin, cfg_path);
    g_autofree gunichar2 *wcmd = g_utf8_to_utf16(cmd, -1, NULL, NULL, NULL);
    g_autofree gunichar2 *wcwd = cwd ? g_utf8_to_utf16(cwd, -1, NULL, NULL, NULL) : NULL;

    SetEnvironmentVariableW(L"NO_COLOR", L"1");

    STARTUPINFOW si = { 0 };
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : NULL;
    si.hStdOutput = w_pipe;
    si.hStdError = w_pipe;

    PROCESS_INFORMATION pi = { 0 };
    BOOL ok = CreateProcessW(NULL, (LPWSTR)wcmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                             NULL, (LPCWSTR)wcwd, &si, &pi);
    DWORD le = ok ? 0 : GetLastError();
    CloseHandle(w_pipe);
    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);

    if (!ok) {
        CloseHandle(r_pipe);
        g_set_error(err, G_IO_ERROR, G_IO_ERROR_FAILED, "CreateProcessW failed (%lu)", le);
        return FALSE;
    }
    HANDLE job = win_ensure_job();
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    CloseHandle(pi.hThread);
    *out_proc = pi.hProcess;
    *out_pid = pi.dwProcessId;
    *out_pipe = r_pipe;
    return TRUE;
}

typedef struct {
    HANDLE log_pipe;
    HANDLE ctl_pipe;
    HANDLE child_stdout;
    HANDLE stop_evt;
} HelperIo;

static DWORD WINAPI helper_pump_thread(LPVOID ud)
{
    HelperIo *io = ud;
    char buf[4096];
    DWORD nread = 0, nwritten = 0;
    while (ReadFile(io->child_stdout, buf, sizeof(buf), &nread, NULL) && nread > 0) {
        if (!WriteFile(io->log_pipe, buf, nread, &nwritten, NULL)) break;
    }
    CloseHandle(io->child_stdout);
    io->child_stdout = INVALID_HANDLE_VALUE;
    return 0;
}

static DWORD WINAPI helper_ctrl_thread(LPVOID ud)
{
    HelperIo *io = ud;
    char buf[64];
    DWORD nread = 0;
    while (ReadFile(io->ctl_pipe, buf, sizeof(buf) - 1, &nread, NULL) && nread > 0) {
        buf[nread] = '\0';
        if (strstr(buf, "STOP")) break;
    }
    SetEvent(io->stop_evt);
    return 0;
}

int wl_win_tun_helper_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    g_auto(GStrv) wargv = g_win32_get_command_line();
    if (!wargv || g_strv_length(wargv) < 7) return 2;
    const char *log_name = wargv[2];
    const char *ctl_name = wargv[3];
    DWORD parent_pid = (DWORD)strtoul(wargv[4], NULL, 10);
    const char *cwd = wargv[5];
    const char *cfg = wargv[6];

    g_autofree char *bin = find_bundled_singbox();
    if (!bin) return 3;

    g_autofree gunichar2 *wlog = g_utf8_to_utf16(log_name, -1, NULL, NULL, NULL);
    g_autofree gunichar2 *wctl = g_utf8_to_utf16(ctl_name, -1, NULL, NULL, NULL);
    HANDLE log_pipe = wlog ? CreateFileW((LPCWSTR)wlog, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    HANDLE ctl_pipe = wctl ? CreateFileW((LPCWSTR)wctl, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    if (log_pipe == INVALID_HANDLE_VALUE || ctl_pipe == INVALID_HANDLE_VALUE) {
        if (log_pipe != INVALID_HANDLE_VALUE) CloseHandle(log_pipe);
        if (ctl_pipe != INVALID_HANDLE_VALUE) CloseHandle(ctl_pipe);
        return 4;
    }

    HANDLE parent = parent_pid ? OpenProcess(SYNCHRONIZE, FALSE, parent_pid) : NULL;
    HANDLE stop_evt = CreateEventW(NULL, TRUE, FALSE, NULL);

    HANDLE child_proc = NULL, child_out = NULL;
    DWORD child_pid = 0;
    GError *err = NULL;
    if (!win_spawn_singbox(bin, cfg, cwd, &child_proc, &child_pid, &child_out, &err)) {
        if (err) {
            DWORD nw = 0;
            g_autofree char *msg = g_strdup_printf("FATAL: %s\n", err->message);
            WriteFile(log_pipe, msg, (DWORD)strlen(msg), &nw, NULL);
            g_error_free(err);
        }
        if (parent) CloseHandle(parent);
        CloseHandle(stop_evt);
        CloseHandle(log_pipe);
        CloseHandle(ctl_pipe);
        return 5;
    }

    HelperIo io = { .log_pipe = log_pipe, .ctl_pipe = ctl_pipe, .child_stdout = child_out, .stop_evt = stop_evt };
    HANDLE t_pump = CreateThread(NULL, 0, helper_pump_thread, &io, 0, NULL);
    HANDLE t_ctrl = CreateThread(NULL, 0, helper_ctrl_thread, &io, 0, NULL);

    HANDLE waits[3];
    DWORD nw = 0;
    waits[nw++] = child_proc;
    waits[nw++] = stop_evt;
    if (parent) waits[nw++] = parent;

    DWORD res = WaitForMultipleObjects(nw, waits, FALSE, INFINITE);
    if (res != WAIT_OBJECT_0) {
        win_ctrl_break(child_pid);
        if (WaitForSingleObject(child_proc, 4000) == WAIT_TIMEOUT)
            TerminateProcess(child_proc, 1);
    }

    DWORD code = 0;
    GetExitCodeProcess(child_proc, &code);
    if (t_pump) { WaitForSingleObject(t_pump, 1500); CloseHandle(t_pump); }
    CancelIoEx(ctl_pipe, NULL);
    if (t_ctrl) { WaitForSingleObject(t_ctrl, 500); CloseHandle(t_ctrl); }
    CloseHandle(child_proc);
    if (parent) CloseHandle(parent);
    CloseHandle(stop_evt);
    CloseHandle(log_pipe);
    CloseHandle(ctl_pipe);
    return (int)code;
}
#endif

const char *core_bin(void)
{
    static char *bin;
    if (bin) return bin;
    const char *env = g_getenv("WELLIDE_SINGBOX");
    if (env && *env) return bin = g_strdup(env);
#ifdef G_OS_WIN32
    bin = find_bundled_singbox();
    if (!bin) bin = g_find_program_in_path("sing-box.exe");
    if (!bin) bin = g_strdup("sing-box.exe");
#else
    if (g_file_test(WL_BUNDLED_CORE, G_FILE_TEST_IS_EXECUTABLE)) bin = g_strdup(WL_BUNDLED_CORE);
    if (!bin && g_file_test(WL_TUN_BIN, G_FILE_TEST_IS_EXECUTABLE)) bin = g_strdup(WL_TUN_BIN);
    if (!bin) bin = g_find_program_in_path("sing-box");
    if (!bin) bin = g_strdup("sing-box");
#endif
    return bin;
}

#ifndef G_OS_WIN32
static gboolean is_trusted_root_bin(const char *path)
{
    struct stat st;
    if (!path || stat(path, &st) != 0) return FALSE;
    return S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 0022) == 0 && (st.st_mode & 0111) != 0;
}
#endif

static gboolean singbox_version_ok(const char *bin, char **found_ver)
{
    static GHashTable *cache;
    if (!cache) cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const char *cached = g_hash_table_lookup(cache, bin);
    if (!cached) {
        g_autofree char *out = NULL;
        const char *argv[] = { bin, "version", NULL };
        if (g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                         NULL, NULL, &out, NULL, NULL, NULL) && out) {
            const char *p = strstr(out, "sing-box version ");
            if (p) {
                p += 17;
                size_t len = strcspn(p, " \r\n");
                g_hash_table_insert(cache, g_strdup(bin), g_strndup(p, len));
                cached = g_hash_table_lookup(cache, bin);
            }
        }
    }
    if (!cached) return TRUE;   /* unknown: let sing-box try */
    if (found_ver) *found_ver = g_strdup(cached);
    int maj = 0, min = 0;
    if (sscanf(cached, "%d.%d", &maj, &min) == 2)
        return maj > 1 || (maj == 1 && min >= 12);
    return TRUE;
}

gboolean tun_ready(void)
{
#ifdef G_OS_WIN32
    const char *sb = core_bin();
    g_autofree char *in_path = g_find_program_in_path("sing-box.exe");
    gboolean has_sb = (sb && g_file_test(sb, G_FILE_TEST_EXISTS)) || in_path != NULL;
    return has_sb && win_wintun_present();
#else
    if (!g_file_test(WL_TUN_BIN, G_FILE_TEST_IS_EXECUTABLE)) return FALSE;
    return getxattr(WL_TUN_BIN, "security.capability", NULL, 0) > 0;
#endif
}

#ifndef G_OS_WIN32
static void on_setup_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    GError *e = NULL;
    gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &e);
    ok = ok && tun_ready();
    ui_on_tun_setup(ok, ok ? N_("TUN готов", "TUN is ready")
                           : (e ? e->message : N_("не удалось выдать права", "could not grant permissions")));
    g_clear_error(&e);
    g_object_unref(src);
}

/* polkit checks the groups of the *running* session, so a group freshly
 * added by setup would only work after logging in again. Each user who
 * runs setup therefore also gets a per-user rule that works immediately. */
static const char POLKIT_GROUP_RULE[] =
    "// Wellide TUN: sing-box sets DNS on its tunnel via systemd-resolved\n"
    "polkit.addRule(function(action, subject) {\n"
    "    if ((action.id == \"org.freedesktop.resolve1.set-dns-servers\" ||\n"
    "         action.id == \"org.freedesktop.resolve1.set-domains\" ||\n"
    "         action.id == \"org.freedesktop.resolve1.set-default-route\" ||\n"
    "         action.id == \"org.freedesktop.resolve1.set-dnssec\" ||\n"
    "         action.id == \"org.freedesktop.resolve1.set-dns-over-tls\" ||\n"
    "         action.id == \"org.freedesktop.resolve1.revert\") &&\n"
    "        subject.local && subject.active && subject.isInGroup(\"wellide\"))\n"
    "        return polkit.Result.YES;\n"
    "});";

static char *polkit_user_rule(const char *user)
{
    return g_strdup_printf(
        "// Wellide TUN for %s (works before re-login; see 49-wellide.rules)\n"
        "polkit.addRule(function(action, subject) {\n"
        "    if ((action.id == \"org.freedesktop.resolve1.set-dns-servers\" ||\n"
        "         action.id == \"org.freedesktop.resolve1.set-domains\" ||\n"
        "         action.id == \"org.freedesktop.resolve1.set-default-route\" ||\n"
        "         action.id == \"org.freedesktop.resolve1.set-dnssec\" ||\n"
        "         action.id == \"org.freedesktop.resolve1.set-dns-over-tls\" ||\n"
        "         action.id == \"org.freedesktop.resolve1.revert\") &&\n"
        "        subject.local && subject.active && subject.user == \"%s\")\n"
        "        return polkit.Result.YES;\n"
        "});", user, user);
}

static char *polkit_pkla_rule(const char *user)
{
    return g_strdup_printf(
        "[Wellide TUN systemd-resolved]\n"
        "Identity=unix-group:wellide;unix-user:%s\n"
        "Action=org.freedesktop.resolve1.set-dns-servers;org.freedesktop.resolve1.set-domains;"
        "org.freedesktop.resolve1.set-default-route;org.freedesktop.resolve1.set-dnssec;"
        "org.freedesktop.resolve1.set-dns-over-tls;org.freedesktop.resolve1.revert\n"
        "ResultAny=no\n"
        "ResultInactive=no\n"
        "ResultActive=yes\n", user);
}

static char *find_trusted_singbox(void)
{
    const char *candidates[] = {
        WL_BUNDLED_CORE,
        "/usr/bin/sing-box",
        "/usr/sbin/sing-box",
        "/usr/local/bin/sing-box",
        NULL
    };
    for (int i = 0; candidates[i]; i++)
        if (is_trusted_root_bin(candidates[i])) return g_strdup(candidates[i]);
    g_autofree char *in_path = g_find_program_in_path("sing-box");
    if (is_trusted_root_bin(in_path)) return g_steal_pointer(&in_path);
    return NULL;
}
#endif

void tun_setup_async(void)
{
#ifdef G_OS_WIN32
    gboolean ok = tun_ready();
    ui_on_tun_setup(ok, ok ? N_("TUN готов", "TUN is ready")
                           : N_("не найден sing-box.exe или wintun.dll", "sing-box.exe or wintun.dll not found"));
#else
    g_autofree char *sb = find_trusted_singbox();
    if (!sb) {
        ui_on_tun_setup(FALSE, N_("системный sing-box (owned by root) не найден",
                                  "trusted root-owned sing-box not found"));
        return;
    }
    const char *user = g_get_user_name();
    /* user names are [a-z_][a-z0-9_-]*; refuse anything that could break quoting */
    for (const char *c = user; *c; c++)
        if (!g_ascii_isalnum(*c) && *c != '_' && *c != '-' && *c != '.') {
            ui_on_tun_setup(FALSE, "bad user name"); return;
        }
    g_autofree char *urule = polkit_user_rule(user);
    g_autofree char *pkla = polkit_pkla_rule(user);
    const char *script =
        "set -e; "
        "getent group wellide >/dev/null || (command -v groupadd >/dev/null && groupadd -r wellide || addgroup -S wellide); "
        "command -v usermod >/dev/null && usermod -aG wellide \"$3\" || adduser \"$3\" wellide; "
        "install -D -o root -g wellide -m 0750 \"$1\" \"$2\"; "
        "setcap cap_net_admin,cap_net_bind_service+ep \"$2\"; "
        "if [ -d /etc/polkit-1/rules.d ]; then "
        "  printf '%s\\n' \"$4\" > /etc/polkit-1/rules.d/49-wellide.rules; "
        "  chmod 0644 /etc/polkit-1/rules.d/49-wellide.rules; "
        "  printf '%s\\n' \"$5\" > \"/etc/polkit-1/rules.d/49-wellide-user-$3.rules\"; "
        "  chmod 0644 \"/etc/polkit-1/rules.d/49-wellide-user-$3.rules\"; "
        "fi; "
        "if [ -d /etc/polkit-1/localauthority/50-local.d ]; then "
        "  printf '%s' \"$6\" > /etc/polkit-1/localauthority/50-local.d/49-wellide.pkla; "
        "  chmod 0644 /etc/polkit-1/localauthority/50-local.d/49-wellide.pkla; "
        "fi";
    GError *e = NULL;
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &e,
                                      "pkexec", "/bin/sh", "-c", script, "wellide-tun-setup",
                                      sb, WL_TUN_BIN, user, POLKIT_GROUP_RULE, urule, pkla, NULL);
    if (!p) { ui_on_tun_setup(FALSE, e->message); g_error_free(e); return; }
    g_subprocess_wait_check_async(p, NULL, on_setup_done, NULL);
#endif
}

/* ---------- config generation ---------- */

/* a server that exits inside the bypass country can't unblock anything */
gboolean server_in_region(Server *s)
{
    if (!S.region || !*S.region || !s->cc) return FALSE;
    return !g_ascii_strcasecmp(s->cc, S.region);
}

typedef struct { const char *region; const char *suffix[4]; const char *geoip, *geosite; } Region;
static const Region REGIONS[] = {
    { "ru", { ".ru", ".su", ".xn--p1ai", NULL }, "geoip-ru", "geosite-category-ru" },
    { "ir", { ".ir", NULL },                    "geoip-ir", "geosite-category-ir" },
    { "cn", { ".cn", NULL },                    "geoip-cn", "geosite-cn" },
};

static const Region *region_cur(void)
{
    for (guint i = 0; S.region && i < G_N_ELEMENTS(REGIONS); i++)
        if (!strcmp(REGIONS[i].region, S.region)) return &REGIONS[i];
    return NULL;
}

static void add_str_array(JsonBuilder *b, const char *name, const char *const *v)
{
    json_builder_set_member_name(b, name);
    json_builder_begin_array(b);
    for (int i = 0; v[i]; i++) json_builder_add_string_value(b, v[i]);
    json_builder_end_array(b);
}

/* GPtrArray -> NULL-terminated strv (points into the array's data) */
static const char **carr(const GPtrArray *a)
{
    const char **v = g_new0(const char *, a->len + 1);
    for (guint i = 0; i < a->len; i++) v[i] = a->pdata[i];
    return v;
}

/* the GObject type system can be broken (seen once right after boot:
 * every constructor returns NULL): report it instead of crashing */
static void json_backend_error(GError **err)
{
    g_set_error(err, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
                N_("внутренняя ошибка: JSON-сборщик недоступен, попробуйте перезапустить Wellide",
                   "internal error: JSON builder unavailable, try restarting Wellide"));
}

static char *build_config(Profile *p, GError **err)
{
    int n = profile_server_count(p);
    if (n == 0) {
        g_set_error_literal(err, G_IO_ERROR, G_IO_ERROR_FAILED, N_("в профиле нет серверов", "the profile has no servers"));
        return NULL;
    }
    const Region *rg = region_cur();
    gboolean have_geoip = FALSE, have_geosite = FALSE;
    if (rg) rules_available(rg->region, &have_geoip, &have_geosite);
    g_autofree char *geoip = rg ? rules_path(rg->geoip) : NULL;
    g_autofree char *geosite = rg ? rules_path(rg->geosite) : NULL;
    gboolean bypass = rg != NULL;
    gboolean tun = S.mode == MODE_TUN;

    /* user's own direct list: domains and IP CIDRs, both go direct */
    g_autoptr(GPtrArray) cd = g_ptr_array_new_full(8, g_free);   /* domains */
    g_autoptr(GPtrArray) ci = g_ptr_array_new_full(8, g_free);   /* ip_cidr */
    {
        g_autoptr(GPtrArray) sites = wl_direct_list(S.direct_sites);
        for (guint i = 0; i < sites->len; i++) {
            const char *e = sites->pdata[i];
            if (strchr(e, '/'))
                g_ptr_array_add(ci, g_strdup(e));
            else if (g_hostname_is_ip_address(e))
                g_ptr_array_add(ci, g_strdup_printf("%s/%d", e, strchr(e, ':') ? 128 : 32));
            else
                g_ptr_array_add(cd, g_strdup(e));
        }
    }
    g_autofree const char **doms = carr(cd);
    g_autofree const char **cidrs = carr(ci);

    const char *sel = S.selected && *S.selected ? S.selected : "auto";
    if (strcmp(sel, "auto")) {
        /* a separator (0.0.0.0 header row) has no outbound of its own */
        Server *cur = profile_find_server(p, sel);
        if (!cur || cur->separator) sel = "auto";
    }

    g_autoptr(JsonBuilder) b = json_builder_new();
    if (!b) { json_backend_error(err); return NULL; }
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "log");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "level"); json_builder_add_string_value(b, "info");
    json_builder_set_member_name(b, "timestamp"); json_builder_add_boolean_value(b, TRUE);
    json_builder_end_object(b);

    /* DNS: remote (through the tunnel) by default, local for RU and for
     * resolving proxy server hostnames */
    json_builder_set_member_name(b, "dns");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "servers");
    json_builder_begin_array(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "https");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "remote");
      json_builder_set_member_name(b, "server"); json_builder_add_string_value(b, "1.1.1.1");
      json_builder_set_member_name(b, "detour"); json_builder_add_string_value(b, "select");
      json_builder_end_object(b);
      /* "local" would go through systemd-resolved, whose sockets are
       * captured by TUN again -> resolving the proxy's own hostname
       * deadlocks. A plain UDP server is bound to the physical NIC by
       * auto_detect_interface. Yandex DNS answers RU domains correctly. */
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "udp");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "local");
      json_builder_set_member_name(b, "server");
      json_builder_add_string_value(b, !g_strcmp0(S.region, "ru") ? "77.88.8.8"
                                       : !g_strcmp0(S.region, "cn") ? "223.5.5.5" : "9.9.9.9");
      json_builder_end_object(b);
    json_builder_end_array(b);
    json_builder_set_member_name(b, "rules");
    json_builder_begin_array(b);
    if (cd->len) {
        json_builder_begin_object(b);
        add_str_array(b, "domain_suffix", doms);
        json_builder_set_member_name(b, "server"); json_builder_add_string_value(b, "local");
        json_builder_end_object(b);
    }
    if (bypass) {
        json_builder_begin_object(b);
        add_str_array(b, "domain_suffix", rg->suffix);
        json_builder_set_member_name(b, "server"); json_builder_add_string_value(b, "local");
        json_builder_end_object(b);
        if (have_geosite) {
            json_builder_begin_object(b);
            add_str_array(b, "rule_set", (const char *[]){ "geosite-local", NULL });
            json_builder_set_member_name(b, "server"); json_builder_add_string_value(b, "local");
            json_builder_end_object(b);
        }
    }
    json_builder_end_array(b);
    json_builder_set_member_name(b, "final"); json_builder_add_string_value(b, "remote");
    json_builder_set_member_name(b, "strategy"); json_builder_add_string_value(b, "ipv4_only");
    json_builder_end_object(b);

    /* inbounds */
    json_builder_set_member_name(b, "inbounds");
    json_builder_begin_array(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "mixed");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "mixed-in");
      json_builder_set_member_name(b, "listen"); json_builder_add_string_value(b, "127.0.0.1");
      json_builder_set_member_name(b, "listen_port"); json_builder_add_int_value(b, S.port);
      json_builder_end_object(b);
    if (tun) {
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "tun");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "tun-in");
      json_builder_set_member_name(b, "interface_name"); json_builder_add_string_value(b, "wellide0");
      /* IPv4 only: with an IPv6 address on the TUN, apps prefer AAAA and
       * most VPN exits (and many ISPs) can't carry IPv6 — the TLS handshake
       * then dies with "unexpected eof". Hiddify does the same. */
      add_str_array(b, "address", (const char *[]){ "172.19.0.1/30", NULL });
      json_builder_set_member_name(b, "mtu"); json_builder_add_int_value(b, 9000);
      json_builder_set_member_name(b, "auto_route"); json_builder_add_boolean_value(b, TRUE);
      json_builder_set_member_name(b, "strict_route"); json_builder_add_boolean_value(b, TRUE);
      /* gvisor: userspace TCP stack. "system"/"mixed" hand TCP to the kernel,
       * where firewalld (default zone rejects unknown ifaces) drops it. */
      json_builder_set_member_name(b, "stack"); json_builder_add_string_value(b, "gvisor");
      json_builder_end_object(b);
    }
    json_builder_end_array(b);

    /* outbounds: select -> [auto, servers...], auto = urltest */
    json_builder_set_member_name(b, "outbounds");
    json_builder_begin_array(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "selector");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "select");
      json_builder_set_member_name(b, "outbounds");
      json_builder_begin_array(b);
      json_builder_add_string_value(b, "auto");
      for (guint i = 0; i < p->servers->len; i++) {
          Server *s = p->servers->pdata[i];
          if (!s->separator && s->ob) json_builder_add_string_value(b, s->tag);
      }
      json_builder_end_array(b);
      json_builder_set_member_name(b, "default"); json_builder_add_string_value(b, sel);
      json_builder_set_member_name(b, "interrupt_exist_connections"); json_builder_add_boolean_value(b, TRUE);
      json_builder_end_object(b);

      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "urltest");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "auto");
      json_builder_set_member_name(b, "outbounds");
      json_builder_begin_array(b);
      {
          int foreign = 0;
          for (guint i = 0; i < p->servers->len; i++) {
              Server *s = p->servers->pdata[i];
              if (!s->separator && s->ob && !server_in_region(s)) foreign++;
          }
          for (guint i = 0; i < p->servers->len; i++) {
              Server *s = p->servers->pdata[i];
              if (s->separator || !s->ob || (S.auto_skip_region && foreign && server_in_region(s))) continue;
              json_builder_add_string_value(b, s->tag);
          }
      }
      json_builder_end_array(b);
      json_builder_set_member_name(b, "url"); json_builder_add_string_value(b, TEST_URL);
      /* short interval: a dead server must fall out of "auto" quickly */
      json_builder_set_member_name(b, "interval"); json_builder_add_string_value(b, "2m");
      json_builder_set_member_name(b, "idle_timeout"); json_builder_add_string_value(b, "30m");
      json_builder_set_member_name(b, "tolerance"); json_builder_add_int_value(b, 50);
      json_builder_end_object(b);

      for (guint i = 0; i < p->servers->len; i++) {
          Server *s = p->servers->pdata[i];
          if (s->separator || !s->ob) continue;
          JsonNode *n = json_node_new(JSON_NODE_OBJECT);
          json_node_set_object(n, s->ob);
          json_builder_add_value(b, n);
      }

      json_builder_begin_object(b);
      json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "direct");
      json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, "direct");
      json_builder_end_object(b);
    json_builder_end_array(b);

    /* routing */
    json_builder_set_member_name(b, "route");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "rules");
    json_builder_begin_array(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "action"); json_builder_add_string_value(b, "sniff");
      json_builder_end_object(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "protocol"); json_builder_add_string_value(b, "dns");
      json_builder_set_member_name(b, "action"); json_builder_add_string_value(b, "hijack-dns");
      json_builder_end_object(b);
      json_builder_begin_object(b);
      json_builder_set_member_name(b, "ip_is_private"); json_builder_add_boolean_value(b, TRUE);
      json_builder_set_member_name(b, "outbound"); json_builder_add_string_value(b, "direct");
      json_builder_end_object(b);
    if (cd->len) {
      json_builder_begin_object(b);
      add_str_array(b, "domain_suffix", doms);
      json_builder_set_member_name(b, "outbound"); json_builder_add_string_value(b, "direct");
      json_builder_end_object(b);
    }
    if (ci->len) {
      json_builder_begin_object(b);
      add_str_array(b, "ip_cidr", cidrs);
      json_builder_set_member_name(b, "outbound"); json_builder_add_string_value(b, "direct");
      json_builder_end_object(b);
    }
    if (bypass) {
      json_builder_begin_object(b);
      add_str_array(b, "domain_suffix", rg->suffix);
      json_builder_set_member_name(b, "outbound"); json_builder_add_string_value(b, "direct");
      json_builder_end_object(b);
      if (have_geoip || have_geosite) {
        json_builder_begin_object(b);
        const char *sets[3] = { NULL };
        int k = 0;
        if (have_geosite) sets[k++] = "geosite-local";
        if (have_geoip) sets[k++] = "geoip-local";
        add_str_array(b, "rule_set", sets);
        json_builder_set_member_name(b, "outbound"); json_builder_add_string_value(b, "direct");
        json_builder_end_object(b);
      }
    }
    json_builder_end_array(b);
    if (have_geoip || have_geosite) {
      json_builder_set_member_name(b, "rule_set");
      json_builder_begin_array(b);
      const char *tags[] = { "geosite-local", "geoip-local" };
      const char *paths[] = { geosite, geoip };
      gboolean have[] = { have_geosite, have_geoip };
      for (int i = 0; i < 2; i++) {
        if (!have[i]) continue;
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "type"); json_builder_add_string_value(b, "local");
        json_builder_set_member_name(b, "tag"); json_builder_add_string_value(b, tags[i]);
        json_builder_set_member_name(b, "format"); json_builder_add_string_value(b, "binary");
        json_builder_set_member_name(b, "path"); json_builder_add_string_value(b, paths[i]);
        json_builder_end_object(b);
      }
      json_builder_end_array(b);
    }
    json_builder_set_member_name(b, "final"); json_builder_add_string_value(b, "select");
    json_builder_set_member_name(b, "auto_detect_interface"); json_builder_add_boolean_value(b, TRUE);
    json_builder_set_member_name(b, "default_domain_resolver"); json_builder_add_string_value(b, "local");
    json_builder_end_object(b);

    json_builder_set_member_name(b, "experimental");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "clash_api");
    json_builder_begin_object(b);
    g_autofree char *ctl = g_strdup_printf("127.0.0.1:%d", active_api_port);
    json_builder_set_member_name(b, "external_controller"); json_builder_add_string_value(b, ctl);
    json_builder_end_object(b);
    json_builder_end_object(b);

    json_builder_end_object(b);

    g_autoptr(JsonGenerator) g = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    if (!g || !root) { json_backend_error(err); return NULL; }
    json_generator_set_root(g, root);
    json_generator_set_pretty(g, TRUE);
    char *out = json_generator_to_data(g, NULL);
    if (!out) json_backend_error(err);
    return out;
}

/* ---------- process I/O ---------- */

static void on_ignore_early(GObject *src, GAsyncResult *res, gpointer ud)
{
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    if (b) g_bytes_unref(b);
    g_object_unref(ud);
    /* the group test updates "now"; refresh the public IP afterwards */
    if (state == ST_ON) core_check_ip();
}

static char *strip_ansi(const char *s)
{
    GString *o = g_string_new(NULL);
    for (const char *p = s; *p; p++) {
        if (*p == 0x1b && p[1] == '[') {
            p += 2;
            while (*p && !g_ascii_isalpha(*p)) p++;
            if (!*p) break;
            continue;
        }
        g_string_append_c(o, *p);
    }
    return g_string_free(o, FALSE);
}

static void read_line(GDataInputStream *in, guint gen);

static void stop_polls(void)
{
    if (ready_poll) { g_source_remove(ready_poll); ready_poll = 0; }
    if (traffic_retry_id) { g_source_remove(traffic_retry_id); traffic_retry_id = 0; }
    if (traffic_cancel) {
        g_cancellable_cancel(traffic_cancel);
        g_clear_object(&traffic_cancel);
    }
    if (run_cancel) {
        g_cancellable_cancel(run_cancel);
        g_clear_object(&run_cancel);
    }
}

static void finish_core_exit(void)
{
    if (!proc_exited || stdout_open) return;
    stop_polls();
    if (S.mode == MODE_PROXY || S.sysproxy_set) sysproxy_disable();
    ui_on_traffic(-1, -1);

    CoreState was = state;
    if (restart_pending) {
        restart_pending = FALSE;
        state = ST_OFF;
        core_start();
        return;
    }
    if (was == ST_STOPPING) {
        /* a stop we asked for: quiet, unless the start ran out of time */
        g_autofree char *msg = NULL;
        if (ready_timeout && last_err->len) { msg = g_strdup(last_err->str); g_strstrip(msg); }
        ready_timeout = FALSE;
        set_state(ST_OFF, msg);
    } else {
        g_autofree char *e = last_err->len ? g_strdup(last_err->str)
                                           : g_strdup(N_("ядро sing-box неожиданно завершилось", "sing-box exited unexpectedly"));
        g_strstrip(e);
        set_state(ST_OFF, e);
    }
}

static void on_line(GObject *src, GAsyncResult *res, gpointer ud)
{
    GDataInputStream *in = G_DATA_INPUT_STREAM(src);
    guint gen = GPOINTER_TO_UINT(ud);
    gsize n = 0;
    GError *e = NULL;
    g_autofree char *raw = g_data_input_stream_read_line_finish(in, res, &n, &e);
    if (!raw) {
        g_clear_error(&e);
        g_object_unref(in);
        if (gen == run_gen) {
            stdout_open = FALSE;
            finish_core_exit();
        }
        return;
    }
    if (gen == run_gen) {
        g_autofree char *valid = g_utf8_make_valid(raw, (gssize)n);
        g_autofree char *clean = strip_ansi(valid);
        ui_on_log(clean);
        if (strstr(clean, "FATAL") || strstr(clean, "ERROR") || strstr(clean, "start service")) {
            if (last_err->len > 2000) g_string_erase(last_err, 0, last_err->len - 1000);
            g_string_append_printf(last_err, "%s\n", clean);
        }
    }
    read_line(in, gen);
}

static void read_line(GDataInputStream *in, guint gen)
{
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, on_line, GUINT_TO_POINTER(gen));
}

static void traffic_start(void);

static gboolean eof_grace_timeout(gpointer ud)
{
    if (GPOINTER_TO_UINT(ud) == run_gen && proc_exited && stdout_open) {
        stdout_open = FALSE;
        finish_core_exit();
    }
    return G_SOURCE_REMOVE;
}

#ifdef G_OS_WIN32
static void on_win_child_exit(GPid pid, gint status, gpointer ud)
{
    (void)status;
    guint gen = GPOINTER_TO_UINT(ud);
    g_spawn_close_pid(pid);
    if (gen != run_gen) return;
    win_child_watch = 0;
    win_proc = NULL;
    win_pid = 0;
    win_using_helper = FALSE;
    if (win_helper_pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(win_helper_pipe);
        win_helper_pipe = INVALID_HANDLE_VALUE;
    }
    proc_exited = TRUE;
    if (stdout_open) g_timeout_add(200, eof_grace_timeout, GUINT_TO_POINTER(gen));
    finish_core_exit();
}
#else
static void on_core_exit(GObject *src, GAsyncResult *res, gpointer ud)
{
    GSubprocess *p = G_SUBPROCESS(src);
    g_subprocess_wait_finish(p, res, NULL);
    guint gen = GPOINTER_TO_UINT(ud);
    if (p != proc || gen != run_gen) { g_object_unref(p); return; }   /* stale instance */
    g_clear_object(&proc);
    proc_exited = TRUE;
    if (stdout_open) g_timeout_add(200, eof_grace_timeout, GUINT_TO_POINTER(gen));
    finish_core_exit();
}
#endif

/* sing-box leaves urltest "now" at the first member until its first probe
 * round finishes, and that round can stall behind a dead server. Kick a
 * group delay test right away so "auto" picks a live server in ~5 s. */
static void kick_auto_test(void)
{
    g_autofree char *u = api_url("/group/auto/delay?timeout=4000&url=" TEST_URL);
    SoupMessage *m = soup_message_new("GET", u);
    soup_session_send_and_read_async(api_session(), m, G_PRIORITY_DEFAULT, run_cancel, on_ignore_early, m);
}

static void on_ready_reply(GObject *src, GAsyncResult *res, gpointer ud)
{
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    SoupMessage *m = ud;
    gboolean ok = b && soup_message_get_status(m) == 200;
    if (b) g_bytes_unref(b);
    g_object_unref(m);
    if (!ok || state != ST_STARTING) return;
    if (ready_poll) { g_source_remove(ready_poll); ready_poll = 0; }
    if (S.mode == MODE_PROXY) sysproxy_enable(active_port);
    set_state(ST_ON, NULL);
    kick_auto_test();
    traffic_start();
    core_check_ip();
}

static gboolean poll_ready(gpointer ud)
{
    if (state != ST_STARTING) { ready_poll = 0; return G_SOURCE_REMOVE; }
    if (++ready_tries > 60) {                      /* 15 s */
        ready_poll = 0;
        ready_timeout = TRUE;                      /* report it after the stop */
        g_string_append(last_err, N_("ядро не ответило за 15 секунд\n", "the core did not respond within 15 s\n"));
        core_stop();
        return G_SOURCE_REMOVE;
    }
    g_autofree char *u = api_url("/version");
    SoupMessage *m = soup_message_new("GET", u);
    soup_session_send_and_read_async(api_session(), m, G_PRIORITY_DEFAULT, run_cancel, on_ready_reply, m);
    return G_SOURCE_CONTINUE;
}

#ifdef G_OS_WIN32
typedef struct {
    HANDLE log_pipe;
    HANDLE ctl_pipe;
    char *log_name;
    char *ctl_name;
    HANDLE proc_dup;
    HANDLE done_evt;
    volatile LONG cancelled;
    guint gen;
    gboolean ok;
} WinPipeConn;

static gboolean on_win_pipe_ready(gpointer ud)
{
    WinPipeConn *wc = ud;
    if (!wc->ok || wc->gen != run_gen || state == ST_OFF) {
        if (wc->ok && wc->gen == run_gen && state == ST_STOPPING && wc->ctl_pipe != INVALID_HANDLE_VALUE) {
            DWORD nw = 0;
            WriteFile(wc->ctl_pipe, "STOP\n", 5, &nw, NULL);
        }
        if (wc->log_pipe != INVALID_HANDLE_VALUE) CloseHandle(wc->log_pipe);
        if (wc->ctl_pipe != INVALID_HANDLE_VALUE) CloseHandle(wc->ctl_pipe);
        g_free(wc->log_name);
        g_free(wc->ctl_name);
        g_free(wc);
        return G_SOURCE_REMOVE;
    }
    win_helper_pipe = wc->ctl_pipe;
    GInputStream *raw = g_win32_input_stream_new(wc->log_pipe, TRUE);
    GDataInputStream *in = g_data_input_stream_new(raw);
    g_data_input_stream_set_newline_type(in, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    g_object_unref(raw);
    stdout_open = TRUE;
    read_line(in, wc->gen);
    if (state == ST_STOPPING && win_helper_pipe != INVALID_HANDLE_VALUE) {
        DWORD nw = 0;
        WriteFile(win_helper_pipe, "STOP\n", 5, &nw, NULL);
    }
    g_free(wc->log_name);
    g_free(wc->ctl_name);
    g_free(wc);
    return G_SOURCE_REMOVE;
}

static gpointer win_pipe_abort_thread(gpointer ud)
{
    WinPipeConn *wc = ud;
    HANDLE waits[2] = { wc->done_evt, wc->proc_dup };
    DWORD nw = wc->proc_dup ? 2 : 1;
    DWORD r = WaitForMultipleObjects(nw, waits, FALSE, 10000);
    if (r != WAIT_OBJECT_0 && InterlockedCompareExchange(&wc->cancelled, 1, 0) == 0) {
        /* unblock synchronous ConnectNamedPipe if helper exited/stalled before connecting */
        g_autofree gunichar2 *wlog = g_utf8_to_utf16(wc->log_name, -1, NULL, NULL, NULL);
        g_autofree gunichar2 *wctl = g_utf8_to_utf16(wc->ctl_name, -1, NULL, NULL, NULL);
        if (wlog) {
            HANDLE d = CreateFileW((LPCWSTR)wlog, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (d != INVALID_HANDLE_VALUE) CloseHandle(d);
        }
        if (wctl) {
            HANDLE d = CreateFileW((LPCWSTR)wctl, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (d != INVALID_HANDLE_VALUE) CloseHandle(d);
        }
    }
    if (wc->proc_dup) CloseHandle(wc->proc_dup);
    CloseHandle(wc->done_evt);
    return NULL;
}

static gpointer win_pipe_connect_thread(gpointer ud)
{
    WinPipeConn *wc = ud;
    GThread *abort_thr = g_thread_new("tun-pipe-abort", win_pipe_abort_thread, wc);
    BOOL ok1 = ConnectNamedPipe(wc->log_pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
    BOOL ok2 = ok1 && !InterlockedCompareExchange(&wc->cancelled, 0, 0) &&
               (ConnectNamedPipe(wc->ctl_pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED);
    wc->ok = ok1 && ok2 && !InterlockedCompareExchange(&wc->cancelled, 0, 0);
    InterlockedExchange(&wc->cancelled, 1);
    SetEvent(wc->done_evt);
    g_thread_join(abort_thr);
    g_idle_add(on_win_pipe_ready, wc);
    return NULL;
}
#endif

void core_start(void)
{
    if (state != ST_OFF) return;
    if (!last_err) last_err = g_string_new(NULL);
    g_string_truncate(last_err, 0);
    ready_timeout = FALSE;

    Profile *p = profile_active();
    if (!p) { ui_on_state(ST_OFF, N_("сначала добавьте профиль (подписку)", "add a profile (subscription) first")); return; }

    const char *bin = core_bin();
    if (S.mode == MODE_TUN) {
        if (!tun_ready()) {
#ifdef G_OS_WIN32
            ui_on_state(ST_OFF, N_("не найден sing-box.exe или wintun.dll", "sing-box.exe or wintun.dll not found"));
#else
            ui_on_state(ST_OFF, N_("для TUN нужны права: Настройки → «Выдать права для TUN»", "TUN needs permissions: Settings → “Grant TUN permissions”"));
#endif
            return;
        }
#ifndef G_OS_WIN32
        bin = WL_TUN_BIN;
#endif
    }

    g_autofree char *found_ver = NULL;
    if (!singbox_version_ok(bin, &found_ver)) {
        g_autofree char *msg = g_strdup_printf(
            N_("нужен sing-box 1.12+, найден %s", "sing-box 1.12+ required, found %s"), found_ver);
        ui_on_state(ST_OFF, msg);
        return;
    }

    active_port = S.port;
    active_api_port = (S.api_port != S.port) ? S.api_port : ((S.port == 65535) ? 65534 : S.port + 1);

    GError *e = NULL;
    g_autofree char *cfg = build_config(p, &e);
    if (!cfg) {
        ui_on_state(ST_OFF, e && e->message ? e->message : N_("не удалось собрать конфиг", "could not build the config"));
        g_clear_error(&e); return;
    }
    g_autofree char *dir = wl_cache_dir();
    g_autofree char *path = g_build_filename(dir, "config.json", NULL);
    if (!g_file_set_contents_full(path, cfg, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &e)) {
        ui_on_state(ST_OFF, e->message); g_error_free(e); return;
    }

    run_gen++;
    proc_exited = FALSE;
    stdout_open = FALSE;
    if (run_cancel) { g_cancellable_cancel(run_cancel); g_clear_object(&run_cancel); }
    run_cancel = g_cancellable_new();
    set_state(ST_STARTING, NULL);
    tot_up = tot_down = 0;

#ifdef G_OS_WIN32
    if (S.mode == MODE_TUN && !win_is_elevated()) {
        g_autofree char *self = win_exe_path();
        if (!self) {
            set_state(ST_OFF, N_("не удалось определить путь к wellide.exe", "could not locate wellide.exe"));
            return;
        }
        guint32 rnd = g_random_int();
        g_autofree char *log_name = g_strdup_printf("\\\\.\\pipe\\wellide-tun-log-%lu-%u",
                                                    (unsigned long)GetCurrentProcessId(), rnd);
        g_autofree char *ctl_name = g_strdup_printf("\\\\.\\pipe\\wellide-tun-ctl-%lu-%u",
                                                    (unsigned long)GetCurrentProcessId(), rnd);
        g_autofree gunichar2 *wlog = g_utf8_to_utf16(log_name, -1, NULL, NULL, NULL);
        g_autofree gunichar2 *wctl = g_utf8_to_utf16(ctl_name, -1, NULL, NULL, NULL);
        PSECURITY_DESCRIPTOR sd = NULL;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;BA)(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &sd, NULL))
            sa.lpSecurityDescriptor = sd;

        HANDLE log_pipe = wlog ? CreateNamedPipeW((LPCWSTR)wlog, PIPE_ACCESS_INBOUND,
                                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                                1, 0, 65536, 0, &sa) : INVALID_HANDLE_VALUE;
        HANDLE ctl_pipe = wctl ? CreateNamedPipeW((LPCWSTR)wctl, PIPE_ACCESS_OUTBOUND,
                                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                                1, 4096, 0, 0, &sa) : INVALID_HANDLE_VALUE;
        if (sd) LocalFree(sd);
        if (log_pipe == INVALID_HANDLE_VALUE || ctl_pipe == INVALID_HANDLE_VALUE) {
            if (log_pipe != INVALID_HANDLE_VALUE) CloseHandle(log_pipe);
            if (ctl_pipe != INVALID_HANDLE_VALUE) CloseHandle(ctl_pipe);
            set_state(ST_OFF, N_("не удалось создать канал для TUN", "could not create TUN pipe"));
            return;
        }

        g_autofree char *params = g_strdup_printf("--tun-helper \"%s\" \"%s\" %lu \"%s\" \"%s\"",
                                                  log_name, ctl_name, (unsigned long)GetCurrentProcessId(), dir, path);
        g_autofree gunichar2 *wself = g_utf8_to_utf16(self, -1, NULL, NULL, NULL);
        g_autofree gunichar2 *wparams = g_utf8_to_utf16(params, -1, NULL, NULL, NULL);
        g_autofree gunichar2 *wcwd = g_utf8_to_utf16(dir, -1, NULL, NULL, NULL);

        SHELLEXECUTEINFOW sei = { 0 };
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = (LPCWSTR)wself;
        sei.lpParameters = (LPCWSTR)wparams;
        sei.lpDirectory = (LPCWSTR)wcwd;
        sei.nShow = SW_HIDE;
        if (!ShellExecuteExW(&sei) || !sei.hProcess) {
            DWORD le = GetLastError();
            CloseHandle(log_pipe);
            CloseHandle(ctl_pipe);
            set_state(ST_OFF, le == ERROR_CANCELLED
                ? N_("запуск TUN отменён (UAC)", "TUN launch cancelled (UAC)")
                : N_("не удалось запросить права администратора", "could not request administrator privileges"));
            return;
        }
        win_proc = sei.hProcess;
        win_pid = 0;
        win_using_helper = TRUE;
        win_child_watch = g_child_watch_add((GPid)win_proc, on_win_child_exit, GUINT_TO_POINTER(run_gen));

        WinPipeConn *wc = g_new0(WinPipeConn, 1);
        wc->log_pipe = log_pipe;
        wc->ctl_pipe = ctl_pipe;
        wc->log_name = g_strdup(log_name);
        wc->ctl_name = g_strdup(ctl_name);
        wc->done_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
        DuplicateHandle(GetCurrentProcess(), win_proc, GetCurrentProcess(), &wc->proc_dup,
                        SYNCHRONIZE, FALSE, 0);
        wc->gen = run_gen;
        g_thread_unref(g_thread_new("tun-pipe", win_pipe_connect_thread, wc));
    } else {
        HANDLE r_pipe = NULL;
        if (!win_spawn_singbox(bin, path, dir, &win_proc, &win_pid, &r_pipe, &e)) {
            set_state(ST_OFF, e->message);
            g_error_free(e);
            return;
        }
        win_using_helper = FALSE;
        GInputStream *raw = g_win32_input_stream_new(r_pipe, TRUE);
        GDataInputStream *in = g_data_input_stream_new(raw);
        g_data_input_stream_set_newline_type(in, G_DATA_STREAM_NEWLINE_TYPE_ANY);
        g_object_unref(raw);
        stdout_open = TRUE;
        read_line(in, run_gen);
        win_child_watch = g_child_watch_add((GPid)win_proc, on_win_child_exit, GUINT_TO_POINTER(run_gen));
    }
#else
    GSubprocessLauncher *l = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_subprocess_launcher_setenv(l, "NO_COLOR", "1", TRUE);
    g_subprocess_launcher_set_cwd(l, dir);
    proc = g_subprocess_launcher_spawn(l, &e, bin, "run", "-c", path, "--disable-color", NULL);
    g_object_unref(l);
    if (!proc) {
        set_state(ST_OFF, e->message);
        g_error_free(e);
        return;
    }
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
    g_data_input_stream_set_newline_type(in, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    stdout_open = TRUE;
    read_line(in, run_gen);
    g_subprocess_wait_async(proc, NULL, on_core_exit, GUINT_TO_POINTER(run_gen));
#endif
    ready_tries = 0;
    ready_poll = g_timeout_add(250, poll_ready, NULL);
}

static gboolean force_kill(gpointer ud)
{
    guint gen = GPOINTER_TO_UINT(ud);
    if (gen != run_gen) return G_SOURCE_REMOVE;
#ifdef G_OS_WIN32
    if (win_proc) {
        if (!win_using_helper) {
            TerminateProcess(win_proc, 1);
        } else {
            /* helper hung or failed to exit in time: drop handle & reset UI state */
            if (win_child_watch) { g_source_remove(win_child_watch); win_child_watch = 0; }
            g_spawn_close_pid((GPid)win_proc);
            win_proc = NULL;
            win_pid = 0;
            win_using_helper = FALSE;
            if (win_helper_pipe != INVALID_HANDLE_VALUE) {
                CloseHandle(win_helper_pipe);
                win_helper_pipe = INVALID_HANDLE_VALUE;
            }
            proc_exited = TRUE;
            stdout_open = FALSE;
            finish_core_exit();
        }
    }
#else
    if (proc) g_subprocess_force_exit(proc);
#endif
    return G_SOURCE_REMOVE;
}

void core_stop(void)
{
#ifdef G_OS_WIN32
    if (!win_proc || state == ST_STOPPING) return;
#else
    if (!proc || state == ST_STOPPING) return;
#endif
    stop_polls();
    if (S.mode == MODE_PROXY || S.sysproxy_set) sysproxy_disable();
    set_state(ST_STOPPING, NULL);
#ifdef G_OS_WIN32
    if (win_using_helper) {
        if (win_helper_pipe != INVALID_HANDLE_VALUE) {
            DWORD nw = 0;
            WriteFile(win_helper_pipe, "STOP\n", 5, &nw, NULL);
        }
        g_timeout_add_seconds(6, force_kill, GUINT_TO_POINTER(run_gen));
    } else {
        win_ctrl_break(win_pid);
        g_timeout_add_seconds(4, force_kill, GUINT_TO_POINTER(run_gen));
    }
#else
    g_subprocess_send_signal(proc, SIGTERM);
    g_timeout_add_seconds(4, force_kill, GUINT_TO_POINTER(run_gen));
#endif
}

void core_restart(void)
{
    if (state == ST_ON || state == ST_STARTING) {
        restart_pending = TRUE;
        core_stop();
    }
}

/* quitting: without this a pending restart relaunches the core while the
 * app is shutting down, and the quit path waits for a core nobody wants */
void core_cancel_restart(void)
{
    restart_pending = FALSE;
}

/* ---------- API calls ---------- */

static void on_ignore(GObject *src, GAsyncResult *res, gpointer ud)
{
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    if (b) g_bytes_unref(b);
    g_object_unref(ud);
}

void core_select(const char *tag)
{
    g_free(S.selected);
    S.selected = g_strdup(tag);
    settings_save();
    if (state != ST_ON) return;
    g_autofree char *u = api_url("/proxies/select");
    SoupMessage *m = soup_message_new("PUT", u);
    /* build with json-glib: g_strescape would mangle UTF-8 (emoji flags) */
    g_autoptr(JsonBuilder) jb = json_builder_new();
    if (!jb) { g_object_unref(m); return; }
    json_builder_begin_object(jb);
    json_builder_set_member_name(jb, "name");
    json_builder_add_string_value(jb, tag);
    json_builder_end_object(jb);
    g_autoptr(JsonNode) jn = json_builder_get_root(jb);
    g_autofree char *body = json_to_string(jn, FALSE);
    if (!body) { g_object_unref(m); return; }
    g_autoptr(GBytes) bb = g_bytes_new(body, strlen(body));
    soup_message_set_request_body_from_bytes(m, "application/json", bb);
    soup_session_send_and_read_async(api_session(), m, G_PRIORITY_DEFAULT, run_cancel, on_ignore, m);
    core_check_ip();
}

/* delay: via Clash API while running, plain TCP connect time otherwise.
 * core_test_all() feeds a queue with limited concurrency so a big list
 * doesn't stampede the network or the core. */
typedef struct { char *tag; SoupMessage *m; gint64 t0; gboolean queued; guint gen; } Delay;

static GQueue ping_q = G_QUEUE_INIT;
static int ping_inflight;
static void test_one(const char *tag, gboolean queued, guint gen);

static void ping_pump(void)
{
    while (ping_inflight < 6 && !g_queue_is_empty(&ping_q)) {
        g_autofree char *tag = g_queue_pop_head(&ping_q);
        ping_inflight++;
        test_one(tag, TRUE, ping_gen);
    }
}

static void delay_finish(Delay *d, int ms, gboolean tcp)
{
    if (d->gen == ping_gen) ui_on_delay(d->tag, ms, tcp);
    if (d->queued) { ping_inflight--; ping_pump(); }
    if (d->m) g_object_unref(d->m);
    g_free(d->tag);
    g_free(d);
}

static void on_delay(GObject *src, GAsyncResult *res, gpointer ud)
{
    Delay *d = ud;
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    int ms = 0;
    if (d->gen == ping_gen && b && soup_message_get_status(d->m) == 200) {
        g_autoptr(JsonParser) p = json_parser_new();
        gsize n;
        const char *data = g_bytes_get_data(b, &n);
        if (json_parser_load_from_data(p, data, n, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p)))
            ms = json_object_get_int_member_with_default(json_node_get_object(json_parser_get_root(p)), "delay", 0);
    }
    if (b) g_bytes_unref(b);
    delay_finish(d, ms, FALSE);
}

static void on_tcp(GObject *src, GAsyncResult *res, gpointer ud)
{
    Delay *d = ud;
    GSocketConnection *c = g_socket_client_connect_to_host_finish(G_SOCKET_CLIENT(src), res, NULL);
    int ms = c ? MAX(1, (int)((g_get_monotonic_time() - d->t0) / 1000)) : 0;
    if (c) { g_io_stream_close(G_IO_STREAM(c), NULL, NULL); g_object_unref(c); }
    g_object_unref(src);
    delay_finish(d, ms, TRUE);
}

static void test_one(const char *tag, gboolean queued, guint gen)
{
    Delay *d = g_new0(Delay, 1);
    d->tag = g_strdup(tag);
    d->queued = queued;
    d->gen = gen;
    if (state == ST_ON) {
        g_autofree char *esc = g_uri_escape_string(tag, NULL, FALSE);
        g_autofree char *path = g_strdup_printf("/proxies/%s/delay?timeout=5000&url=%s", esc, TEST_URL);
        g_autofree char *u = api_url(path);
        d->m = soup_message_new("GET", u);
        if (!d->m) { delay_finish(d, 0, FALSE); return; }
        soup_session_send_and_read_async(api_session(), d->m, G_PRIORITY_DEFAULT, run_cancel, on_delay, d);
        return;
    }
    Server *s = profile_find_server(profile_active(), tag);
    if (!s || !s->server) { delay_finish(d, 0, TRUE); return; }
    GSocketClient *c = g_socket_client_new();
    g_socket_client_set_timeout(c, 4);
    g_socket_client_set_enable_proxy(c, FALSE);
    d->t0 = g_get_monotonic_time();
    g_socket_client_connect_to_host_async(c, s->server, s->port, NULL, on_tcp, d);
}

void core_cancel_pings(void)
{
    ping_gen++;
    while (!g_queue_is_empty(&ping_q)) g_free(g_queue_pop_head(&ping_q));
}

void core_test_delay(const char *tag) { test_one(tag, FALSE, ping_gen); }

void core_test_all(void)
{
    Profile *p = profile_active();
    if (!p) return;
    core_cancel_pings();
    for (guint i = 0; i < p->servers->len; i++) {
        Server *s = p->servers->pdata[i];
        if (s->separator) continue;
        ui_on_delay(s->tag, -2, state != ST_ON);
        g_queue_push_tail(&ping_q, g_strdup(s->tag));
    }
    ping_pump();
}

/* traffic: /traffic streams one JSON object per second */
static void read_traffic(GDataInputStream *in);

static gboolean traffic_retry(gpointer ud)
{
    (void)ud;
    traffic_retry_id = 0;
    traffic_start();
    return G_SOURCE_REMOVE;
}

static void on_traffic_line(GObject *src, GAsyncResult *res, gpointer ud)
{
    GDataInputStream *in = G_DATA_INPUT_STREAM(src);
    gsize n = 0;
    GError *e = NULL;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(in, res, &n, &e);
    if (!line) {
        gboolean cancelled = e && g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&e);
        g_object_unref(in);
        /* stream dropped while still connected: reconnect */
        if (!cancelled && state == ST_ON) {
            if (traffic_retry_id) g_source_remove(traffic_retry_id);
            traffic_retry_id = g_timeout_add_seconds(1, traffic_retry, NULL);
        }
        return;
    }
    g_autoptr(JsonParser) p = json_parser_new();
    if (json_parser_load_from_data(p, line, n, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
        JsonObject *o = json_node_get_object(json_parser_get_root(p));
        gint64 up = json_object_get_int_member_with_default(o, "up", 0);
        gint64 down = json_object_get_int_member_with_default(o, "down", 0);
        tot_up += up; tot_down += down;
        ui_on_traffic(up, down);
    }
    read_traffic(in);
}

static void read_traffic(GDataInputStream *in)
{
    g_data_input_stream_read_line_async(in, G_PRIORITY_LOW, traffic_cancel, on_traffic_line, NULL);
}

static void on_traffic_open(GObject *src, GAsyncResult *res, gpointer ud)
{
    GError *e = NULL;
    GInputStream *s = soup_session_send_finish(SOUP_SESSION(src), res, &e);
    g_object_unref(ud);
    if (!s) {
        gboolean cancelled = e && g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_clear_error(&e);
        /* the request can land before the API listens: reconnect */
        if (!cancelled && state == ST_ON) {
            if (traffic_retry_id) g_source_remove(traffic_retry_id);
            traffic_retry_id = g_timeout_add_seconds(1, traffic_retry, NULL);
        }
        return;
    }
    GDataInputStream *in = g_data_input_stream_new(s);
    g_object_unref(s);
    read_traffic(in);
}

static void traffic_start(void)
{
    if (state != ST_ON) return;
    if (traffic_retry_id) { g_source_remove(traffic_retry_id); traffic_retry_id = 0; }
    if (traffic_cancel) { g_cancellable_cancel(traffic_cancel); g_object_unref(traffic_cancel); }
    traffic_cancel = g_cancellable_new();
    g_autofree char *u = api_url("/traffic");
    SoupMessage *m = soup_message_new("GET", u);
    /* the default 12s session timeout would kill the stream */
    static SoupSession *stream_sess;
    if (!stream_sess) stream_sess = soup_session_new_with_options("proxy-resolver", NULL, NULL);
    soup_session_send_async(stream_sess, m, G_PRIORITY_LOW, traffic_cancel, on_traffic_open, m);
}

gint64 core_total_up(void) { return tot_up; }
gint64 core_total_down(void) { return tot_down; }

/* public IP as seen through the tunnel; ip.sb first, ipwho.is fallback */
static const char *IP_URLS[] = { "https://api.ip.sb/geoip", "https://ipwho.is/" };

typedef struct { SoupMessage *m; int idx; guint gen; } IpReq;
static guint ip_gen;

static void ip_request(int idx, guint gen);

static void on_ip(GObject *src, GAsyncResult *res, gpointer ud)
{
    IpReq *r = ud;
    GBytes *b = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
    gboolean done = FALSE;
    if (r->gen == ip_gen && b && soup_message_get_status(r->m) == 200) {
        g_autoptr(JsonParser) p = json_parser_new();
        gsize n;
        const char *d = g_bytes_get_data(b, &n);
        if (json_parser_load_from_data(p, d, n, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
            JsonObject *o = json_node_get_object(json_parser_get_root(p));
            const char *ip = json_object_get_string_member_with_default(o, "ip", NULL);
            const char *cc = json_object_get_string_member_with_default(o, "country_code", "");
            if (ip) { ui_on_ip(ip, cc); done = TRUE; }
        }
    }
    if (b) g_bytes_unref(b);
    if (!done && r->gen == ip_gen && state == ST_ON) {
        if (r->idx + 1 < (int)G_N_ELEMENTS(IP_URLS)) ip_request(r->idx + 1, r->gen);
        else ui_on_ip(NULL, NULL);
    }
    g_object_unref(r->m);
    g_object_unref(src);
    g_free(r);
}

static void ip_request(int idx, guint gen)
{
    g_autofree char *proxy = g_strdup_printf("http://127.0.0.1:%d", active_port);
    GProxyResolver *pr = g_simple_proxy_resolver_new(proxy, NULL);
    SoupSession *s = soup_session_new_with_options("proxy-resolver", pr, "timeout", 10,
                                                   "user-agent", "curl/8", NULL);
    g_object_unref(pr);
    IpReq *r = g_new0(IpReq, 1);
    r->m = soup_message_new("GET", IP_URLS[idx]);
    r->idx = idx;
    r->gen = gen;
    soup_session_send_and_read_async(s, r->m, G_PRIORITY_LOW, run_cancel, on_ip, r);
}

static gboolean do_check_ip(gpointer ud)
{
    if (state == ST_ON && GPOINTER_TO_UINT(ud) == ip_gen) ip_request(0, ip_gen);
    return G_SOURCE_REMOVE;
}

void core_check_ip(void)
{
    ui_on_ip("…", NULL);
    /* newer checks supersede older ones (fast server switching) */
    ip_gen++;
    g_timeout_add(600, do_check_ip, GUINT_TO_POINTER(ip_gen));
}
