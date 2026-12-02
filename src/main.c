#include "dl.h"
#include "fs.h"
#include "http.h"
#include "launcher.h"
#include "log.h"
#include "settings.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"
#include "web.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <ps5/kernel.h>
#include <sys/sysctl.h>
int sceSystemServicePowerTick(int type);
#endif

#define GAP_MS       3000
#define AWAKE_TICK   25000

static char STATE_DIR[256], LOG_PATH[300], STOP_FLAG[300], PID_FILE[300];

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void power_keep_awake(void)
{
#ifdef __PROSPERO__
    sceSystemServicePowerTick(0);
    typedef int (*reset_fn_t)(void);
    static reset_fn_t fn;
    static int looked_up;
    if (!looked_up) {
        looked_up = 1;
        fn = (reset_fn_t)dlsym(RTLD_DEFAULT, "sceShellCoreUtilResetAutoPowerDownTimer");
    }
    if (fn) fn();
#endif
}

static void power_enter_rest_mode(void)
{
#ifdef __PROSPERO__
    typedef int (*standby_fn_t)(void);
    standby_fn_t fn = (standby_fn_t)dlsym(RTLD_DEFAULT, "sceSystemStateMgrEnterStandby");
    if (fn) {
        log_line("main: calling sceSystemStateMgrEnterStandby()");
        fn();
    } else {
        log_line("main: sceSystemStateMgrEnterStandby not available on this firmware");
    }
#else
    log_line("main: rest mode requested (host stub)");
#endif
}

static int process_name(pid_t pid, char *out, size_t n)
{
#ifdef __PROSPERO__
    static unsigned char buf[4096];
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    size_t sz = sizeof(buf);
    if (sysctl(mib, 4, buf, &sz, NULL, 0) != 0 || sz < 447 + 20) return 0;
    snprintf(out, n, "%.19s", (const char *)buf + 447);
    return out[0] != 0;
#else
    (void)pid;
    (void)out;
    (void)n;
    return 0;
#endif
}

static void replace_running_copy(void)
{
    int fd = open(STOP_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) close(fd);
    int pfd = open(PID_FILE, O_RDONLY);
    if (pfd >= 0) {
        char buf[32];
        ssize_t r = read(pfd, buf, sizeof(buf) - 1);
        close(pfd);
        pid_t old = r > 0 ? (pid_t)atoi((buf[r] = 0, buf)) : 0;
        if (old > 1 && old != getpid() && kill(old, 0) == 0) {
            char mine[24] = "", theirs[24] = "";
            int named = process_name(getpid(), mine, sizeof(mine)) && process_name(old, theirs, sizeof(theirs));
            log_line("main: pid %d from the last run is alive (\"%s\", we are \"%s\")", (int)old, theirs, mine);
            if (named && strcmp(mine, theirs) == 0) {
                int t = 0;
                for (; t < 100 && kill(old, 0) == 0; t++) sleep_ms(100);
                if (kill(old, 0) == 0) {
                    log_line("main: the old copy did not stop in 10 s, ending it");
                    kill(old, SIGKILL);
                    sleep_ms(300);
                } else {
                    log_line("main: the old copy stopped after %d ms", t * 100);
                }
            } else {
                log_line("main: that pid is another process, left alone");
                sleep_ms(500);
            }
        }
    }
    unlink(STOP_FLAG);
    pfd = open(PID_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (pfd >= 0) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
        if (write(pfd, buf, (size_t)n) != n) log_line("main: pid file not written");
        close(pfd);
    }
}

static void set_paths(void)
{
#ifdef __PROSPERO__
    snprintf(STATE_DIR, sizeof(STATE_DIR), "/data/ps5dm");
    mkdir("/data", 0755);
#else
    const char *home = getenv("PS5DM_HOME");
    static char root[256];
    snprintf(root, sizeof(root), "%s", home && home[0] ? home : "/tmp/ps5dm-home");
    mkdir(root, 0755);
    const char *roots[] = { root };
    fs_set_roots(roots, 1);
    snprintf(STATE_DIR, sizeof(STATE_DIR), "%s/ps5dm", root);
#endif
    mkdir(STATE_DIR, 0755);
    snprintf(LOG_PATH, sizeof(LOG_PATH), "%s/ps5dm.txt", STATE_DIR);
    snprintf(STOP_FLAG, sizeof(STOP_FLAG), "%s/stop", STATE_DIR);
    snprintf(PID_FILE, sizeof(PID_FILE), "%s/ps5dm.pid", STATE_DIR);
}

static void trim_log(void)
{
    struct stat st;
    if (stat(LOG_PATH, &st) == 0 && st.st_size > LOG_MAX_BYTES) {
        char old[320];
        snprintf(old, sizeof(old), "%s.old", LOG_PATH);
        rename(LOG_PATH, old);
    }
}

static void log_system_and_elevate(void)
{
#ifdef __PROSPERO__
    uint32_t fw = kernel_get_fw_version();
    uint8_t caps[16];
    memset(caps, 0xff, sizeof(caps));
    int a = kernel_set_ucred_authid(-1, 0x4800000000010003ULL);
    int c = kernel_set_ucred_caps(-1, caps);
    log_line("main: firmware %x.%02x, pid %d, rights raised (authid %s, caps %s)", (fw >> 24) & 0xFF, (fw >> 16) & 0xFF,
             (int)getpid(), a == 0 ? "ok" : "refused", c == 0 ? "ok" : "refused");
#endif
}

int main(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    set_paths();
    trim_log();
    log_init(LOG_PATH);
    log_thread_name("main");
    log_catch_crashes(ui_text(UI_CRASH));

    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    log_line("==================================================");
    log_line("%s %s (build %d), %04d-%02d-%02d %02d:%02d", PSDM_NAME, PSDM_VERSION, PSDM_BUILD, tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);

    char ip[INET_ADDRSTRLEN];
    int have_ip = local_ipv4(ip, sizeof(ip));
    if (have_ip) notify_ps5(ui_text(UI_RUNNING_IP), PSDM_VERSION, ip, PSDM_PORT);
    else notify_ps5(ui_text(UI_RUNNING), PSDM_VERSION);
    log_line("main: address %s, page port %d, language %s", have_ip ? ip : "(none)", PSDM_PORT, ui_lang_code());

    log_step("replacing a running copy");
    replace_running_copy();
    log_step("raising rights");
    log_system_and_elevate();
    log_step("loading settings");
    settings_init(STATE_DIR);
    log_step("starting HTTP");
    if (!http_init()) log_line("main: the HTTP library did not start: downloads will fail");
    log_step("starting downloads");
    fs_set_busy_check(dl_busy_path);
    if (!dl_init(STATE_DIR)) log_line("main: the download queue did not start");
    log_step("starting the page");
    if (!web_init(PSDM_PORT, LOG_PATH)) log_line("main: the page did not start");
    log_step("installing the tile");
    launcher_install(PSDM_PORT);
    log_step("running");
    log_line("main: started");

    long long last = now_ms(), last_awake = 0;
    int was_busy = 0;
    while (g_running && !web_exit_requested()) {
        if (access(STOP_FLAG, F_OK) == 0) {
            unlink(STOP_FLAG);
            log_line("main: asked to stop by a newer copy");
            break;
        }
        sleep_ms(250);
        long long now = now_ms();
        if (now - last > GAP_MS) log_line("main: the loop stood still for %lld ms (rest mode?)", now - last);
        last = now;

        int busy = dl_is_active() || fs_job_running();
        if (busy) {
            was_busy = 1;
            if (settings_keep_awake() && now - last_awake >= AWAKE_TICK) {
                power_keep_awake();
                last_awake = now;
            }
        } else if (was_busy) {
            was_busy = 0;
            if (settings_rest_on_done()) {
                log_line("main: all downloads and file jobs finished, entering rest mode in 10 s");
                notify_ps5("%s", ui_text(UI_REST_SOON));
                int aborted = 0;
                for (int i = 0; i < 40 && g_running && !web_exit_requested(); i++) {
                    sleep_ms(250);
                    if (!settings_rest_on_done() || dl_is_active() || fs_job_running()) {
                        aborted = 1;
                        log_line("main: rest mode cancelled (new activity or setting turned off)");
                        break;
                    }
                }
                if (!aborted && g_running && !web_exit_requested()) {
                    settings_clear_rest_on_done();
                    power_enter_rest_mode();
                }
            }
        }
    }

    log_step("stopping");
    log_line("main: shutting down");
    dl_stop();
    fs_stop();
    web_cleanup();
    unlink(PID_FILE);
    notify_ps5("%s", ui_text(UI_STOPPED));
    log_line("main: stopped");
    log_close();
    return 0;
}
