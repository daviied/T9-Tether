// Minimal Ethernet <-> utun bridge: DHCP client, ARP, IPv4 forwarding.
#include "t9.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>

netcfg_t g_cfg;

static rndis_dev *g_dev;
static uint8_t g_mac[6];
static int g_tun = -1;
static volatile int g_dead;
static pthread_t rx_th, tun_th;
static bool tun_started;

// ---------------------------------------------------------------- ARP cache

static pthread_mutex_t arp_lk = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t ip; uint8_t mac[6]; } arp_tab[32];
static int arp_next;

static void arp_learn(uint32_t ip, const uint8_t *mac) {
    if (!ip || (mac[0] & 1)) return;
    pthread_mutex_lock(&arp_lk);
    int i;
    for (i = 0; i < 32 && arp_tab[i].ip != ip; i++) {}
    if (i == 32) { i = arp_next; arp_next = (arp_next + 1) % 32; }
    arp_tab[i].ip = ip;
    memcpy(arp_tab[i].mac, mac, 6);
    pthread_mutex_unlock(&arp_lk);
}

static bool arp_get(uint32_t ip, uint8_t *mac) {
    bool ok = false;
    pthread_mutex_lock(&arp_lk);
    for (int i = 0; i < 32; i++)
        if (arp_tab[i].ip == ip) { memcpy(mac, arp_tab[i].mac, 6); ok = true; break; }
    pthread_mutex_unlock(&arp_lk);
    return ok;
}

static void send_arp(uint16_t op, const uint8_t *dmac, uint32_t tip) {
    uint8_t f[42];
    memcpy(f, op == 1 ? (const uint8_t *)"\xff\xff\xff\xff\xff\xff" : dmac, 6);
    memcpy(f + 6, g_mac, 6);
    f[12] = 0x08; f[13] = 0x06;
    f[14] = 0; f[15] = 1; f[16] = 0x08; f[17] = 0; f[18] = 6; f[19] = 4;
    f[20] = 0; f[21] = (uint8_t)op;
    memcpy(f + 22, g_mac, 6);
    memcpy(f + 28, &g_cfg.ip, 4);
    if (op == 1) memset(f + 32, 0, 6); else memcpy(f + 32, dmac, 6);
    memcpy(f + 38, &tip, 4);
    rndis_send_frame(g_dev, f, sizeof f);
}

// ---------------------------------------------------------------- DHCP

enum { S_DISC, S_OFFER, S_REQ, S_ACK, S_NAK };
static volatile int dh_state;
static uint32_t dh_xid;
static uint32_t o_ip, o_mask, o_gw, o_srv, o_dns[2], o_lease;

static uint16_t csum(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)(p[n - 1] << 8);
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (uint16_t)~s;
}

static void send_dhcp(uint8_t type, uint32_t req_ip, uint32_t srv) {
    uint8_t f[14 + 20 + 8 + 320];
    memset(f, 0, sizeof f);
    memset(f, 0xff, 6);
    memcpy(f + 6, g_mac, 6);
    f[12] = 0x08; f[13] = 0x00;
    uint8_t *ip = f + 14, *udp = ip + 20, *dh = udp + 8;

    dh[0] = 1; dh[1] = 1; dh[2] = 6;
    memcpy(dh + 4, &dh_xid, 4);
    dh[10] = 0x80;   // broadcast flag
    memcpy(dh + 28, g_mac, 6);
    dh[236] = 0x63; dh[237] = 0x82; dh[238] = 0x53; dh[239] = 0x63;
    uint8_t *o = dh + 240;
    *o++ = 53; *o++ = 1; *o++ = type;
    *o++ = 61; *o++ = 7; *o++ = 1; memcpy(o, g_mac, 6); o += 6;
    if (req_ip) { *o++ = 50; *o++ = 4; memcpy(o, &req_ip, 4); o += 4; }
    if (srv) { *o++ = 54; *o++ = 4; memcpy(o, &srv, 4); o += 4; }
    *o++ = 12; *o++ = 8; memcpy(o, "t9tether", 8); o += 8;
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51;
    *o++ = 255;
    size_t dlen = 320;   // padded, >= 300 per RFC
    (void)o;

    uint16_t ulen = (uint16_t)(8 + dlen), tlen = (uint16_t)(20 + ulen);
    udp[0] = 0; udp[1] = 68; udp[2] = 0; udp[3] = 67;
    udp[4] = ulen >> 8; udp[5] = ulen & 0xff;
    ip[0] = 0x45; ip[2] = tlen >> 8; ip[3] = tlen & 0xff;
    ip[8] = 64; ip[9] = 17;
    memset(ip + 16, 0xff, 4);
    uint16_t c = csum(ip, 20);
    ip[10] = c >> 8; ip[11] = c & 0xff;
    rndis_send_frame(g_dev, f, 14 + tlen);
}

static void dhcp_rx(const uint8_t *eth, const uint8_t *dh, size_t n) {
    if (n < 240 || dh[0] != 2 || memcmp(dh + 4, &dh_xid, 4) || memcmp(dh + 28, g_mac, 6)) return;
    if (dh[236] != 0x63 || dh[237] != 0x82 || dh[238] != 0x53 || dh[239] != 0x63) return;
    uint8_t type = 0;
    uint32_t mask = htonl(0xffffff00), gw = 0, srv = 0, dns[2] = {0}, lease = 3600;
    for (size_t i = 240; i < n;) {
        uint8_t opt = dh[i];
        if (opt == 255) break;
        if (opt == 0) { i++; continue; }
        if (i + 2 > n) break;
        uint8_t l = dh[i + 1];
        const uint8_t *v = dh + i + 2;
        if (i + 2 + l > n) break;
        if (opt == 53 && l >= 1) type = v[0];
        if (opt == 1 && l >= 4) memcpy(&mask, v, 4);
        if (opt == 3 && l >= 4) memcpy(&gw, v, 4);
        if (opt == 54 && l >= 4) memcpy(&srv, v, 4);
        if (opt == 51 && l >= 4) { memcpy(&lease, v, 4); lease = ntohl(lease); }
        if (opt == 6) for (int k = 0; k < 2 && (k + 1) * 4 <= l; k++) memcpy(&dns[k], v + k * 4, 4);
        i += 2 + l;
    }
    if (srv) arp_learn(srv, eth + 6);
    if ((type == 2 && dh_state == S_DISC) || (type == 5 && dh_state == S_REQ)) {
        memcpy(&o_ip, dh + 16, 4);
        o_mask = mask; o_gw = gw ? gw : srv; o_srv = srv; o_lease = lease;
        o_dns[0] = dns[0] ? dns[0] : o_gw; o_dns[1] = dns[1];
        dh_state = type == 2 ? S_OFFER : S_ACK;
    } else if (type == 6 && dh_state == S_REQ) {
        dh_state = S_NAK;
    }
}

static bool wait_state(int want_min, int ms) {
    for (int t = 0; t < ms && !g_dead && !g_stop; t += 50) {
        if (dh_state >= want_min) return true;
        usleep(50000);
    }
    return dh_state >= want_min;
}

static void apply_lease(void) {
    g_cfg.ip = o_ip; g_cfg.mask = o_mask; g_cfg.gw = o_gw; g_cfg.server = o_srv;
    g_cfg.dns[0] = o_dns[0]; g_cfg.dns[1] = o_dns[1]; g_cfg.lease = o_lease;
}

int net_dhcp(void) {
    for (int attempt = 0; attempt < 6 && !g_dead && !g_stop; attempt++) {
        dh_xid = arc4random();
        dh_state = S_DISC;
        send_dhcp(1, 0, 0);
        if (!wait_state(S_OFFER, 3000)) continue;
        logmsg("DHCP offer %s from %s", ipstr(o_ip), ipstr(o_srv));
        dh_state = S_REQ;
        send_dhcp(3, o_ip, o_srv);
        if (!wait_state(S_ACK, 3000) || dh_state != S_ACK) continue;
        apply_lease();
        logmsg("DHCP lease %s mask %s gw %s dns %s (%us)", ipstr(g_cfg.ip), ipstr(g_cfg.mask),
               ipstr(g_cfg.gw), ipstr(g_cfg.dns[0]), g_cfg.lease);
        return 0;
    }
    return -1;
}

int net_renew(void) {
    dh_xid = arc4random();
    dh_state = S_REQ;
    send_dhcp(3, g_cfg.ip, g_cfg.server);
    if (!wait_state(S_ACK, 3000)) return 1;
    if (dh_state != S_ACK || o_ip != g_cfg.ip) return -1;
    apply_lease();
    return 0;
}

int net_resolve_gw(void) {
    uint8_t mac[6];
    for (int i = 0; i < 10 && !g_dead; i++) {
        if (arp_get(g_cfg.gw, mac)) return 0;
        send_arp(1, NULL, g_cfg.gw);
        usleep(300000);
    }
    return arp_get(g_cfg.gw, mac) ? 0 : -1;
}

// ---------------------------------------------------------------- RX path

static void on_frame(const uint8_t *f, size_t n) {
    if (n < 14) return;
    uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
    if (et == 0x0806 && n >= 42) {
        uint32_t sip, tip;
        memcpy(&sip, f + 28, 4);
        memcpy(&tip, f + 38, 4);
        arp_learn(sip, f + 22);
        if (f[21] == 1 && g_cfg.ip && tip == g_cfg.ip) send_arp(2, f + 22, sip);
        return;
    }
    if (et != 0x0800 || n < 34) return;
    const uint8_t *ip = f + 14;
    size_t ihl = (size_t)(ip[0] & 0x0f) * 4, tot = (size_t)(ip[2] << 8 | ip[3]);
    if ((ip[0] >> 4) != 4 || ihl < 20 || tot < ihl || tot > n - 14) return;
    if (ip[9] == 17 && tot >= ihl + 8 && ip[ihl + 2] == 0 && ip[ihl + 3] == 68) {
        dhcp_rx(f, ip + ihl + 8, tot - ihl - 8);
        if (!g_cfg.ip) return;
    }
    int fd = g_tun;
    if (fd < 0) return;
    uint32_t dst;
    memcpy(&dst, ip + 16, 4);
    if (dst != g_cfg.ip && dst != 0xffffffff && dst != (g_cfg.ip | ~g_cfg.mask) && (ip[16] & 0xf0) != 0xe0) return;
    uint8_t buf[4 + 2048];
    if (tot > 2048) return;
    uint32_t af = htonl(AF_INET);
    memcpy(buf, &af, 4);
    memcpy(buf + 4, ip, tot);
    if (write(fd, buf, 4 + tot) < 0 && errno != ENOBUFS) logmsg("utun write: %s", strerror(errno));
}

static void *rx_thread(void *a) {
    (void)a;
    while (!g_dead)
        if (rndis_recv(g_dev, on_frame) < 0) g_dead = 1;
    return NULL;
}

// ---------------------------------------------------------------- TX path

static void *tun_thread(void *a) {
    (void)a;
    uint8_t buf[4 + 2048], f[14 + 2048];
    struct pollfd p = {.fd = g_tun, .events = POLLIN};
    while (!g_dead) {
        int r = poll(&p, 1, 500);
        if (r <= 0) continue;
        ssize_t n = read(g_tun, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            logmsg("utun read: %s", strerror(errno));
            break;
        }
        if (n < 24) continue;
        uint32_t af;
        memcpy(&af, buf, 4);
        if (ntohl(af) != AF_INET) continue;   // IPv4 only
        const uint8_t *ip = buf + 4;
        size_t len = (size_t)n - 4;
        uint32_t dst;
        memcpy(&dst, ip + 16, 4);
        uint8_t *mac = f;
        if (dst == 0xffffffff || dst == (g_cfg.ip | ~g_cfg.mask)) {
            memset(mac, 0xff, 6);
        } else if ((ip[16] & 0xf0) == 0xe0) {
            mac[0] = 0x01; mac[1] = 0x00; mac[2] = 0x5e;
            mac[3] = ip[17] & 0x7f; mac[4] = ip[18]; mac[5] = ip[19];
        } else {
            uint32_t nh = ((dst ^ g_cfg.ip) & g_cfg.mask) == 0 ? dst : g_cfg.gw;
            if (!arp_get(nh, mac)) { send_arp(1, NULL, nh); continue; }
        }
        memcpy(f + 6, g_mac, 6);
        f[12] = 0x08; f[13] = 0x00;
        memcpy(f + 14, ip, len);
        rndis_send_frame(g_dev, f, 14 + len);
    }
    return NULL;
}

// ---------------------------------------------------------------- lifecycle

void net_start(rndis_dev *d, const uint8_t mac[6]) {
    g_dev = d;
    memcpy(g_mac, mac, 6);
    g_dead = 0;
    g_tun = -1;
    tun_started = false;
    memset(arp_tab, 0, sizeof arp_tab);
    pthread_create(&rx_th, NULL, rx_thread, NULL);
}

void net_attach_tun(int fd) {
    g_tun = fd;
    tun_started = pthread_create(&tun_th, NULL, tun_thread, NULL) == 0;
}

bool net_dead(void) { return g_dead; }

void net_stop(void) {
    g_dead = 1;
    rndis_abort(g_dev);
    pthread_join(rx_th, NULL);
    if (tun_started) pthread_join(tun_th, NULL);
    tun_started = false;
    g_tun = -1;
    g_dev = NULL;
}
