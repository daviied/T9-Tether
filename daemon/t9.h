// t9tetherd - user-space RNDIS USB tethering for macOS.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <signal.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "RNDIS code assumes a little-endian host (x86_64 / arm64)"
#endif

// IPv4 values are in network byte order.
typedef struct {
    uint32_t ip, mask, gw, server, dns[2];
    uint32_t lease;           // seconds
    char ifname[32];
    char devname[160];
} netcfg_t;

extern netcfg_t g_cfg;
extern volatile sig_atomic_t g_stop;

void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *ipstr(uint32_t ip);

// usb_rndis.c
typedef struct rndis_dev rndis_dev;
typedef void (*frame_cb)(const uint8_t *frame, size_t len);
int        usb_list(void);
rndis_dev *rndis_open(uint16_t vid, uint16_t pid);
int        rndis_init(rndis_dev *d, uint8_t mac[6]);
int        rndis_send_frame(rndis_dev *d, const uint8_t *frame, size_t len);
int        rndis_recv(rndis_dev *d, frame_cb cb);   // <0 on fatal error
void       rndis_abort(rndis_dev *d);
void       rndis_close(rndis_dev *d);

// net.c
void net_start(rndis_dev *d, const uint8_t mac[6]);
int  net_dhcp(void);
int  net_renew(void);          // 0 ok, 1 no reply, -1 NAK / changed
int  net_resolve_gw(void);
void net_attach_tun(int fd);
bool net_dead(void);
void net_stop(void);

// utun.c
int utun_open(char *ifname, size_t len);
