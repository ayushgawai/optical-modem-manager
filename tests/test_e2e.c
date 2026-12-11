/* End-to-end: real modemd + modemctl over a Unix socket, then the NETCONF and
 * gRPC front ends when they were built. Usage: test_e2e BUILD_DIR [MODELS_DIR]
 * OM_WRAP="valgrind --error-exitcode=1 --leak-check=full" wraps modemd and
 * modem-netconf, so their Valgrind verdict becomes this test's verdict. */
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SOCK "e2e.sock"
static int passed, failed;
static char out[8192];

static void nap(long ms) { nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL); }

/* Runs a shell command in BUILD_DIR, capturing stdout+stderr into `out`. */
static int run(const char *fmt, ...)
{
    char cmd[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    strcat(cmd, " 2>&1");
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    size_t n = fread(out, 1, sizeof(out) - 1, p);
    out[n] = 0;
    int status = pclose(p);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void expect(const char *pattern, const char *what)
{
    if (strstr(out, pattern)) { ++passed; return; }
    ++failed;
    fprintf(stderr, "FAIL %s\n  wanted: %s\n  got:    %s\n", what, pattern, out);
}

static void ctl(const char *args, const char *pattern)
{
    run("./modemctl %s", args);
    expect(pattern, args);
}

static const char *wrap(void) { const char *w = getenv("OM_WRAP"); return w ? w : ""; }

static void netconf(void)
{
    const char *nc = "xmlns=\"urn:ietf:params:xml:ns:netconf:base:1.0\"";
    const char *m = "xmlns=\"urn:optical:modem\"";
    FILE *f = fopen("e2e-session.xml", "w");
    if (!f) { ++failed; return; }
    fprintf(f, "<hello %s><capabilities><capability>urn:ietf:params:netconf:base:1.0"
        "</capability></capabilities></hello>]]>]]>\n", nc);
    fprintf(f, "<rpc message-id=\"1\" %s><edit-config><target><running/></target><config>"
        "<modem %s><line-rate>200</line-rate><modulation>qam16</modulation>"
        "<slot-count>8</slot-count></modem></config></edit-config></rpc>]]>]]>\n", nc, m);
    fprintf(f, "<rpc message-id=\"2\" %s><get-config><source><running/></source>"
        "</get-config></rpc>]]>]]>\n", nc);
    fprintf(f, "<rpc message-id=\"3\" %s><edit-config><target><running/></target><config>"
        "<modem %s><modulation>qpsk</modulation><line-rate>400</line-rate>"
        "<slot-count>16</slot-count></modem></config></edit-config></rpc>]]>]]>\n", nc, m);
    fprintf(f, "<rpc message-id=\"4\" %s><get/></rpc>]]>]]>\n", nc);
    fprintf(f, "<rpc message-id=\"5\" %s><lock/></rpc>]]>]]>\n", nc);
    fprintf(f, "<rpc message-id=\"6\" %s><close-session/></rpc>]]>]]>\n", nc);
    fclose(f);
    int rc = run("%s ./modem-netconf < e2e-session.xml", wrap());
    if (rc) { ++failed; fprintf(stderr, "FAIL netconf exit %d: %s\n", rc, out); }
    expect("message-id=\"1\"><ok/>", "netconf edit-config");
    expect("<line-rate>200</line-rate><modulation>qam16</modulation><first-slot>0</first-slot>"
           "<slot-count>8</slot-count></modem>", "netconf get-config");
    expect("message-id=\"3\"><rpc-error><error-type>application</error-type>"
           "<error-tag>invalid-value</error-tag>", "netconf rejects 400G QPSK");
    expect("<alarms><link-loss>false</link-loss><register-error>false</register-error>",
           "netconf get alarms");
    expect("message-id=\"5\"><rpc-error><error-type>application</error-type>"
           "<error-tag>operation-not-supported</error-tag>", "netconf unsupported op");
    expect("message-id=\"6\"><ok/>", "netconf close-session");
    unlink("e2e-session.xml");
}

static void telemetry(const char *models)
{
    if (access("modem-telemetry", X_OK) || run("command -v grpcurl")) {
        puts("SKIP: gRPC telemetry (needs modem-telemetry built with nghttp2, and grpcurl)");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) { execl("./modem-telemetry", "modem-telemetry", "--port", "50557", (char *)NULL); _exit(127); }
    nap(300);
    run("grpcurl -plaintext -import-path %s -proto telemetry.proto -d '{}' "
        "127.0.0.1:50557 optical.Telemetry/Subscribe", models);
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    expect("\"sequence\": 5", "grpc stream of five samples");
}

int main(int argc, char **argv)
{
    if (argc < 2 || chdir(argv[1])) { fputs("usage: test_e2e BUILD_DIR [MODELS_DIR]\n", stderr); return 2; }
    signal(SIGPIPE, SIG_IGN);
    setenv("OM_SOCKET", SOCK, 1);
    unsetenv("OM_CONTROL_FD");
    unlink(SOCK);
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "exec %s ./modemd --socket " SOCK, wrap());
    pid_t daemon = fork();
    if (daemon == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
    struct stat st;
    for (int i = 0; stat(SOCK, &st); ++i) {
        if (i == 300) { fputs("daemon did not start\n", stderr); kill(daemon, SIGKILL); return 1; }
        nap(50);
    }

    ctl("show", "OK rate=100 modulation=4 first=0 slots=4 generation=1");
    ctl("set 400 qam16 0 16", "OK");
    ctl("set - qpsk - -", "ERR invalid-value");          /* QPSK capped at 200G */
    ctl("set 200 qpsk 8 8", "OK");
    ctl("show", "rate=200 modulation=4 first=8 slots=8 generation=3");
    ctl("set 200 - 12 8", "ERR invalid-value");          /* slots 12..19 overflow */
    ctl("reboot", "ERR invalid-value");
    ctl("set 100", "ERR invalid-value");
    ctl("fault link-down", "OK");
    ctl("alarms", "link-loss=1");
    ctl("show", "rx_mdbm=-60000 osnr_mdb=0");
    ctl("fault register-error", "OK");
    ctl("set 100 - 0 4", "ERR operation-failed");
    ctl("alarms", "register-error=1");
    ctl("show", "generation=3");
    ctl("set 100 - 0 4", "OK");
    ctl("alarms", "link-loss=1 register-error=0");
    ctl("fault link-up", "OK");
    /* The interrupt thread must have acknowledged all four alarm transitions. */
    for (int i = 0; i < 100 && (run("./modemctl alarms"), !strstr(out, "events=4 observed=4")); ++i)
        nap(50);
    expect("events=4 observed=4", "irq thread caught up");
    if (run("./modemctl bogus") != 1) { ++failed; fputs("FAIL modemctl exit status\n", stderr); }

    if (access("modem-netconf", X_OK)) puts("SKIP: modem-netconf not built (libxml2 missing)");
    else netconf();
    telemetry(argc > 2 ? argv[2] : "../models");

    int status = -1;
    kill(daemon, SIGTERM);
    waitpid(daemon, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        ++failed; fprintf(stderr, "FAIL daemon exit status %d\n", status);
    }
    if (!stat(SOCK, &st)) { ++failed; fputs("FAIL socket not unlinked\n", stderr); }
    printf("test_e2e: %d checks passed, %d failed\n", passed, failed);
    return failed != 0;
}
