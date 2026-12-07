// t9tetherd: connect an RNDIS USB tether (Franklin T9, Android) to macOS.
#include "t9.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <getopt.h>
#include <sys/stat.h>
#include <arpa/inet.h>

volatile sig_atomic_t g_stop;

static const char *status_path, *stop_path;
static pid_t owner_pid;
static uint16_t opt_vid, opt_pid;
static bool opt_dns = true, opt_route = true;
static const char *SVC = "State:/Network/Service/T9Tether";

void logmsg(const char *fmt, ...) {
    char ts[16];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    fprintf(stderr, "%s ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

const char *ipstr(uint32_t ip) {
    static char bufs[8][INET_ADDRSTRLEN];
    static int n;
    char *b = bufs[n++ & 7];
    inet_ntop(AF_INET, &ip, b, INET_ADDRSTRLEN);
    return b;
}

static void set_status(const char *state, const char *detail) {
    logmsg("[%s] %s", state, detail);
    if (!status_path) return;
    char tmp[1024], safe[256];
    size_t j = 0;
    for (size_t i = 0; detail[i] && j < sizeof safe - 1; i++)
        safe[j++] = (detail[i] == '"' || detail[i] == '\\') ? '\'' : detail[i];
    safe[j] = 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", status_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    bool up = !strcmp(state, "connected");
    fprintf(f, "{\"state\":\"%s\",\"detail\":\"%s\",\"pid\":%d,\"time\":%ld,"
               "\"ip\":\"%s\",\"gateway\":\"%s\",\"dns\":\"%s\",\"iface\":\"%s\",\"device\":\"%s\"}\n",
            state, safe, getpid(), (long)time(NULL), up ? ipstr(g_cfg.ip) : "", up ? ipstr(g_cfg.gw) : "",
            up ? ipstr(g_cfg.dns[0]) : "", up ? g_cfg.ifname : "", g_cfg.devname);
    fclose(f);
    chmod(tmp, 0644);
    rename(tmp, status_path);
}

static int run(const char *fmt, ...) {
    char cmd[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    logmsg("$ %s", cmd);
    return system(cmd);
}

static void scutil(const char *script) {
    FILE *p = popen("/usr/sbin/scutil", "w");
    if (!p) return;
    fputs(script, p);
    pclose(p);
}

static bool should_quit(void) {
    if (g_stop) return true;
    if (stop_path && access(stop_path, F_OK) == 0) {
        unlink(stop_path);
        logmsg("Stop requested");
        g_stop = 1;
    }
    if (owner_pid > 0 && kill(owner_pid, 0) < 0 && errno == ESRCH) {
        logmsg("Owner app exited");
        g_stop = 1;
    }
    return g_stop;
}

static void on_signal(int s) { (void)s; g_stop = 1; }

// ---------------------------------------------------------------- network config

static void net_up(void) {
    const char *ifn = g_cfg.ifname;
    uint32_t net = g_cfg.ip & g_cfg.mask;
    int prefix = __builtin_popcount(ntohl(g_cfg.mask));
    run("/sbin/ifconfig %s inet %s %s netmask 255.255.255.255 mtu 1500 up", ifn, ipstr(g_cfg.ip), ipstr(g_cfg.ip));
    run("/sbin/route -q -n add -net %s/%d -interface %s", ipstr(net), prefix, ifn);
    if (opt_route) {
        run("/sbin/route -q -n add -net 0.0.0.0/1 -interface %s", ifn);
        run("/sbin/route -q -n add -net 128.0.0.0/1 -interface %s", ifn);
    }
    if (opt_dns) {
        char s[1024];
        snprintf(s, sizeof s,
                 "d.init\nd.add Addresses * %s\nd.add SubnetMasks * %s\nd.add InterfaceName %s\n"
                 "d.add Router %s\nd.add OverridePrimary # 1\nset %s/IPv4\n"
                 "d.init\nd.add ServerAddresses * %s %s\nd.add SearchOrder # 1\nset %s/DNS\nquit\n",
                 ipstr(g_cfg.ip), ipstr(g_cfg.mask), ifn, ipstr(g_cfg.gw), SVC,
                 ipstr(g_cfg.dns[0]), g_cfg.dns[1] ? ipstr(g_cfg.dns[1]) : "", SVC);
        scutil(s);
        run("/usr/bin/dscacheutil -flushcache; /usr/bin/killall -HUP mDNSResponder 2>/dev/null");
    }
}

static void net_down(void) {
    if (!g_cfg.ifname[0]) return;
    char s[256];
    snprintf(s, sizeof s, "remove %s/IPv4\nremove %s/DNS\nquit\n", SVC, SVC);
    scutil(s);
    if (opt_route) {
        run("/sbin/route -q -n delete -net 0.0.0.0/1 -interface %s", g_cfg.ifname);
        run("/sbin/route -q -n delete -net 128.0.0.0/1 -interface %s", g_cfg.ifname);
    }
    if (opt_dns) run("/usr/bin/dscacheutil -flushcache; /usr/bin/killall -HUP mDNSResponder 2>/dev/null");
}

// ---------------------------------------------------------------- one session

// Returns when the device goes away, an error occurs, or a stop is requested.
static void session(void) {
    memset(&g_cfg, 0, sizeof g_cfg);
    set_status("searching", "Looking for T9 / RNDIS USB device. Turn on USB tethering.");
    rndis_dev *d = NULL;
    while (!should_quit() && !(d = rndis_open(opt_vid, opt_pid))) sleep(2);
    if (!d) return;

    char msg[256];
    snprintf(msg, sizeof msg, "Found %s, starting RNDIS", g_cfg.devname);
    set_status("connecting", msg);
    uint8_t mac[6];
    if (rndis_init(d, mac)) {
        set_status("error", "RNDIS init failed. Replug the device or toggle USB tethering.");
        rndis_close(d);
        sleep(3);
        return;
    }
    net_start(d, mac);

    set_status("connecting", "Requesting IP address (DHCP)");
    int tun = -1;
    if (net_dhcp()) {
        if (!g_stop) set_status("error", "No DHCP reply from device");
        goto out;
    }
    if (net_resolve_gw()) logmsg("Gateway %s did not answer ARP; continuing", ipstr(g_cfg.gw));

    tun = utun_open(g_cfg.ifname, sizeof g_cfg.ifname);
    if (tun < 0) {
        set_status("error", "Cannot create utun interface (run as root)");
        goto out;
    }
    net_attach_tun(tun);
    net_up();
    snprintf(msg, sizeof msg, "Online via %s", g_cfg.devname);
    set_status("connected", msg);

    time_t start = time(NULL), next_renew = start + (g_cfg.lease ? g_cfg.lease / 2 : 1800);
    while (!should_quit() && !net_dead()) {
        sleep(1);
        if (time(NULL) >= next_renew) {
            int r = net_renew();
            if (r < 0) { set_status("error", "DHCP lease lost"); break; }
            next_renew = time(NULL) + (r == 0 ? g_cfg.lease / 2 : 30);
            if (r == 0) logmsg("DHCP lease renewed (%us)", g_cfg.lease);
        }
    }
    if (net_dead() && !g_stop) set_status("searching", "Device disconnected, waiting for it");
    net_down();
out:
    net_stop();
    if (tun >= 0) close(tun);
    rndis_close(d);
}

// ---------------------------------------------------------------- main

static void usage(void) {
    fprintf(stderr,
            "usage: t9tetherd [options]\n"
            "  --list              list USB devices and interfaces, then exit\n"
            "  --vid HEX --pid HEX only use this USB device\n"
            "  --status FILE       write JSON status here\n"
            "  --stop-file FILE    exit when this file appears\n"
            "  --owner-pid PID     exit when this process exits\n"
            "  --no-dns            do not change DNS\n"
            "  --no-default-route  only route the device subnet\n");
}

int main(int argc, char **argv) {
    static struct option lo[] = {
        {"list", no_argument, 0, 'l'},       {"vid", required_argument, 0, 'v'},
        {"pid", required_argument, 0, 'p'},  {"status", required_argument, 0, 's'},
        {"stop-file", required_argument, 0, 'x'}, {"owner-pid", required_argument, 0, 'o'},
        {"no-dns", no_argument, 0, 'D'},     {"no-default-route", no_argument, 0, 'R'},
        {"help", no_argument, 0, 'h'},       {0, 0, 0, 0}};
    int c;
    bool list = false;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 'l': list = true; break;
        case 'v': opt_vid = (uint16_t)strtoul(optarg, NULL, 16); break;
        case 'p': opt_pid = (uint16_t)strtoul(optarg, NULL, 16); break;
        case 's': status_path = optarg; break;
        case 'x': stop_path = optarg; break;
        case 'o': owner_pid = (pid_t)atoi(optarg); break;
        case 'D': opt_dns = false; break;
        case 'R': opt_route = false; break;
        default: usage(); return 2;
        }
    }
    if (list) return usb_list();
    if (geteuid() != 0) {
        fprintf(stderr, "t9tetherd must run as root (sudo).\n");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if (stop_path) unlink(stop_path);
    logmsg("t9tetherd started (pid %d)", getpid());

    while (!should_quit()) {
        session();
        if (!g_stop) sleep(2);
    }
    memset(&g_cfg, 0, sizeof g_cfg);
    set_status("stopped", "Disconnected");
    return 0;
}
