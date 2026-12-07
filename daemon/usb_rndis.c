// RNDIS host over IOKit user-space USB (IOUSBLib). No kext needed.
#include "t9.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

typedef IOUSBInterfaceInterface300 **Intf;
typedef IOUSBDeviceInterface245 **Dev;

#define RNDIS_PACKET_MSG      0x00000001
#define RNDIS_INIT_MSG        0x00000002
#define RNDIS_HALT_MSG        0x00000003
#define RNDIS_QUERY_MSG       0x00000004
#define RNDIS_SET_MSG         0x00000005
#define RNDIS_INDICATE_MSG    0x00000007
#define RNDIS_CMPLT           0x80000000
#define OID_802_3_PERM_ADDR   0x01010101
#define OID_GEN_PKT_FILTER    0x0001010E
#define PKT_FILTER            0x0000000D   // directed | all-multicast | broadcast
#define RX_BUF                65536

struct rndis_dev {
    Intf ci, di;
    uint8_t ctrl_num;
    UInt8 int_ref, in_ref, out_ref;
    uint16_t out_mps;
    uint32_t reqid;
    pthread_mutex_t lock;
    uint8_t *rx, *tx;
};

static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static int prop_int(io_registry_entry_t s, const char *key, int def) {
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0);
    CFRelease(k);
    int r = def;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &r);
        CFRelease(v);
    }
    return r;
}

static bool is_rndis(int c, int s, int p) {
    return (c == 0xE0 && s == 0x01 && p == 0x03) ||   // wireless controller / RNDIS
           (c == 0x02 && s == 0x02 && p == 0xFF) ||   // CDC ACM, vendor protocol (Microsoft RNDIS)
           (c == 0xEF && s == 0x04 && p == 0x01);     // misc / RNDIS over Ethernet
}

// ---------------------------------------------------------------- listing

int usb_list(void) {
    io_iterator_t it;
    if (IOServiceGetMatchingServices(0, IOServiceMatching("IOUSBHostDevice"), &it)) {
        fprintf(stderr, "Cannot list USB devices\n");
        return 1;
    }
    io_service_t dev;
    int n = 0;
    while ((dev = IOIteratorNext(it))) {
        io_name_t name;
        IORegistryEntryGetName(dev, name);
        printf("%s  [%04x:%04x]  configs=%d\n", name, prop_int(dev, "idVendor", 0) & 0xffff,
               prop_int(dev, "idProduct", 0) & 0xffff, prop_int(dev, "bNumConfigurations", 0));
        io_iterator_t ci;
        if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &ci) == 0) {
            io_registry_entry_t c;
            while ((c = IOIteratorNext(ci))) {
                int cls = prop_int(c, "bInterfaceClass", -1);
                if (cls >= 0) {
                    int sc = prop_int(c, "bInterfaceSubClass", -1), pr = prop_int(c, "bInterfaceProtocol", -1);
                    printf("    if%-2d class %02x/%02x/%02x%s\n", prop_int(c, "bInterfaceNumber", -1), cls, sc, pr,
                           is_rndis(cls, sc, pr) ? "  <-- RNDIS control" : (cls == 0x0A ? "  (CDC data)" : ""));
                }
                IOObjectRelease(c);
            }
            IOObjectRelease(ci);
        }
        IOObjectRelease(dev);
        n++;
    }
    IOObjectRelease(it);
    if (!n) printf("No USB devices found.\n");
    return 0;
}

// ---------------------------------------------------------------- open

static Intf open_intf(io_service_t s) {
    IOCFPlugInInterface **plug = NULL;
    SInt32 score;
    if (IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score) || !plug)
        return NULL;
    Intf i = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&i);
    IODestroyPlugInInterface(plug);
    if (!i) return NULL;
    IOReturn kr = (*i)->USBInterfaceOpen(i);
    if (kr == kIOReturnExclusiveAccess) {
        logmsg("Interface busy, trying to seize it from the kernel driver");
        kr = (*i)->USBInterfaceOpenSeize(i);
    }
    if (kr) {
        logmsg("USBInterfaceOpen failed: 0x%08x", kr);
        (*i)->Release(i);
        return NULL;
    }
    return i;
}

static void close_intf(Intf i) {
    if (!i) return;
    (*i)->USBInterfaceClose(i);
    (*i)->Release(i);
}

static io_service_t find_data_intf(io_registry_entry_t dev, int ctrl_num) {
    io_iterator_t it;
    if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &it)) return 0;
    io_service_t c, best = 0;
    while ((c = IOIteratorNext(it))) {
        if (prop_int(c, "bInterfaceClass", -1) == 0x0A) {
            int num = prop_int(c, "bInterfaceNumber", -1);
            if (!best || num == ctrl_num + 1) {
                if (best) IOObjectRelease(best);
                best = c;
                continue;
            }
        }
        IOObjectRelease(c);
    }
    IOObjectRelease(it);
    return best;
}

static rndis_dev *open_pair(io_service_t ctrl, io_service_t data, int ctrl_num) {
    rndis_dev *d = calloc(1, sizeof *d);
    d->ctrl_num = (uint8_t)ctrl_num;
    pthread_mutex_init(&d->lock, NULL);
    if (!(d->ci = open_intf(ctrl)) || !(d->di = open_intf(data))) goto fail;

    UInt8 n = 0;
    (*d->di)->GetNumEndpoints(d->di, &n);
    if (n == 0) {   // CDC-style: alt setting 1 carries the bulk endpoints
        (*d->di)->SetAlternateInterface(d->di, 1);
        (*d->di)->GetNumEndpoints(d->di, &n);
    }
    for (UInt8 r = 1; r <= n; r++) {
        UInt8 dir, num, tt, interval;
        UInt16 mps;
        if ((*d->di)->GetPipeProperties(d->di, r, &dir, &num, &tt, &mps, &interval)) continue;
        if (tt != kUSBBulk) continue;
        if (dir == kUSBIn && !d->in_ref) d->in_ref = r;
        if (dir == kUSBOut && !d->out_ref) { d->out_ref = r; d->out_mps = mps; }
    }
    UInt8 cn = 0;
    (*d->ci)->GetNumEndpoints(d->ci, &cn);
    for (UInt8 r = 1; r <= cn; r++) {
        UInt8 dir, num, tt, interval;
        UInt16 mps;
        if ((*d->ci)->GetPipeProperties(d->ci, r, &dir, &num, &tt, &mps, &interval) == 0 && tt == kUSBInterrupt && dir == kUSBIn)
            d->int_ref = r;
    }
    if (!d->in_ref || !d->out_ref) {
        logmsg("RNDIS data interface has no bulk endpoints");
        goto fail;
    }
    if (!d->out_mps) d->out_mps = 512;
    d->rx = malloc(RX_BUF);
    d->tx = malloc(4096);
    return d;
fail:
    close_intf(d->ci);
    close_intf(d->di);
    free(d);
    return NULL;
}

static rndis_dev *find_and_open(uint16_t vid, uint16_t pid) {
    io_iterator_t it;
    if (IOServiceGetMatchingServices(0, IOServiceMatching("IOUSBHostInterface"), &it)) return NULL;
    io_service_t s;
    rndis_dev *d = NULL;
    while (!d && (s = IOIteratorNext(it))) {
        if (!is_rndis(prop_int(s, "bInterfaceClass", -1), prop_int(s, "bInterfaceSubClass", -1),
                      prop_int(s, "bInterfaceProtocol", -1))) {
            IOObjectRelease(s);
            continue;
        }
        io_registry_entry_t dev;
        if (IORegistryEntryGetParentEntry(s, kIOServicePlane, &dev)) {
            IOObjectRelease(s);
            continue;
        }
        int v = prop_int(dev, "idVendor", 0) & 0xffff, p = prop_int(dev, "idProduct", 0) & 0xffff;
        if ((!vid || v == vid) && (!pid || p == pid)) {
            int num = prop_int(s, "bInterfaceNumber", 0);
            io_service_t data = find_data_intf(dev, num);
            if (data) {
                if ((d = open_pair(s, data, num))) {
                    io_name_t nm;
                    IORegistryEntryGetName(dev, nm);
                    snprintf(g_cfg.devname, sizeof g_cfg.devname, "%s [%04x:%04x]", nm, v, p);
                }
                IOObjectRelease(data);
            } else {
                logmsg("RNDIS control interface found but no data interface");
            }
        }
        IOObjectRelease(dev);
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return d;
}

// If a device has an RNDIS configuration that is not active, switch to it.
static bool cfg_has_rndis(IOUSBConfigurationDescriptorPtr cd) {
    const uint8_t *p = (const uint8_t *)cd, *end = p + USBToHostWord(cd->wTotalLength);
    while (p + 2 <= end && p[0]) {
        if (p[1] == kUSBInterfaceDesc && p[0] >= 9 && is_rndis(p[5], p[6], p[7])) return true;
        p += p[0];
    }
    return false;
}

static bool try_switch_config(uint16_t vid, uint16_t pid) {
    io_iterator_t it;
    if (IOServiceGetMatchingServices(0, IOServiceMatching("IOUSBHostDevice"), &it)) return false;
    io_service_t s;
    bool switched = false;
    while (!switched && (s = IOIteratorNext(it))) {
        int v = prop_int(s, "idVendor", 0) & 0xffff, p = prop_int(s, "idProduct", 0) & 0xffff;
        if ((vid && v != vid) || (pid && p != pid)) { IOObjectRelease(s); continue; }
        IOCFPlugInInterface **plug = NULL;
        SInt32 score;
        Dev dev = NULL;
        if (IOCreatePlugInInterfaceForService(s, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score) == 0 && plug) {
            (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID245), (LPVOID *)&dev);
            IODestroyPlugInInterface(plug);
        }
        IOObjectRelease(s);
        if (!dev) continue;
        UInt8 n = 0, cur = 0;
        (*dev)->GetNumberOfConfigurations(dev, &n);
        (*dev)->GetConfiguration(dev, &cur);
        int target = -1;
        bool cur_ok = false;
        for (UInt8 i = 0; i < n; i++) {
            IOUSBConfigurationDescriptorPtr cd;
            if ((*dev)->GetConfigurationDescriptorPtr(dev, i, &cd) || !cfg_has_rndis(cd)) continue;
            if (cd->bConfigurationValue == cur) cur_ok = true;
            else if (target < 0) target = cd->bConfigurationValue;
        }
        if (!cur_ok && target >= 0) {
            logmsg("Switching [%04x:%04x] from config %d to RNDIS config %d", v, p, cur, target);
            IOReturn kr = (*dev)->USBDeviceOpenSeize(dev);
            if (kr == 0) {
                kr = (*dev)->SetConfiguration(dev, (UInt8)target);
                (*dev)->USBDeviceClose(dev);
            }
            if (kr) logmsg("Config switch failed: 0x%08x", kr);
            else switched = true;
        }
        (*dev)->Release(dev);
    }
    IOObjectRelease(it);
    return switched;
}

rndis_dev *rndis_open(uint16_t vid, uint16_t pid) {
    rndis_dev *d = find_and_open(vid, pid);
    if (!d && try_switch_config(vid, pid)) {
        sleep(3);
        d = find_and_open(vid, pid);
    }
    return d;
}

// ---------------------------------------------------------------- control channel

static IOReturn ctrl(rndis_dev *d, bool in, void *buf, uint16_t len, uint32_t *done) {
    IOUSBDevRequestTO r = {0};
    r.bmRequestType = USBmakebmRequestType(in ? kUSBIn : kUSBOut, kUSBClass, kUSBInterface);
    r.bRequest = in ? 1 : 0;   // GET_ENCAPSULATED_RESPONSE / SEND_ENCAPSULATED_COMMAND
    r.wIndex = d->ctrl_num;
    r.wLength = len;
    r.pData = buf;
    r.noDataTimeout = 2000;
    r.completionTimeout = 5000;
    IOReturn kr = (*d->ci)->ControlRequestTO(d->ci, 0, &r);
    if (done) *done = r.wLenDone;
    return kr;
}

static int rndis_cmd(rndis_dev *d, uint8_t *msg, uint8_t *resp, uint32_t *rlen) {
    uint32_t type = rd32(msg), len = rd32(msg + 4), id = ++d->reqid;
    wr32(msg + 8, id);
    IOReturn kr = ctrl(d, false, msg, (uint16_t)len, NULL);
    if (kr) {
        logmsg("RNDIS command 0x%x send failed: 0x%08x", type, kr);
        return -1;
    }
    if (d->int_ref) {   // wait for "response available" notification
        uint8_t nb[16];
        UInt32 sz = sizeof nb;
        if ((*d->ci)->ReadPipeTO(d->ci, d->int_ref, nb, &sz, 1000, 1000))
            (*d->ci)->ClearPipeStall(d->ci, d->int_ref);
    }
    for (int tries = 0; tries < 50; tries++) {
        uint32_t got = 0;
        kr = ctrl(d, true, resp, 1025, &got);
        if (kr == 0 && got >= 16) {
            uint32_t rt = rd32(resp);
            if (rt == (type | RNDIS_CMPLT) && rd32(resp + 8) == id) {
                uint32_t status = rd32(resp + 12);
                if (status) {
                    logmsg("RNDIS command 0x%x status 0x%08x", type, status);
                    return -1;
                }
                *rlen = got;
                return 0;
            }
        }
        usleep(20000);
    }
    logmsg("RNDIS command 0x%x: no response", type);
    return -1;
}

int rndis_init(rndis_dev *d, uint8_t mac[6]) {
    uint8_t msg[64], resp[1025];
    uint32_t rlen;

    memset(msg, 0, sizeof msg);
    wr32(msg, RNDIS_INIT_MSG); wr32(msg + 4, 24);
    wr32(msg + 12, 1); wr32(msg + 16, 0); wr32(msg + 20, 0x4000);
    if (rndis_cmd(d, msg, resp, &rlen)) return -1;
    logmsg("RNDIS initialized (device max transfer %u)", rlen >= 40 ? rd32(resp + 36) : 0);

    memset(msg, 0, sizeof msg);
    wr32(msg, RNDIS_QUERY_MSG); wr32(msg + 4, 28); wr32(msg + 12, OID_802_3_PERM_ADDR);
    bool have_mac = false;
    if (rndis_cmd(d, msg, resp, &rlen) == 0) {
        uint32_t ilen = rd32(resp + 16), off = rd32(resp + 20);
        if (ilen >= 6 && 8 + off + 6 <= rlen) {
            memcpy(mac, resp + 8 + off, 6);
            have_mac = true;
        }
    }
    if (!have_mac) {
        arc4random_buf(mac, 6);
        mac[0] = (mac[0] & 0xFE) | 0x02;
    }
    logmsg("Host MAC %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    memset(msg, 0, sizeof msg);
    wr32(msg, RNDIS_SET_MSG); wr32(msg + 4, 32); wr32(msg + 12, OID_GEN_PKT_FILTER);
    wr32(msg + 16, 4); wr32(msg + 20, 20); wr32(msg + 28, PKT_FILTER);
    if (rndis_cmd(d, msg, resp, &rlen)) return -1;
    return 0;
}

// ---------------------------------------------------------------- data channel

int rndis_send_frame(rndis_dev *d, const uint8_t *frame, size_t len) {
    if (len > 4096 - 45) return -1;
    pthread_mutex_lock(&d->lock);
    uint8_t *b = d->tx;
    memset(b, 0, 44);
    uint32_t total = 44 + (uint32_t)len;
    wr32(b, RNDIS_PACKET_MSG); wr32(b + 4, total); wr32(b + 8, 36); wr32(b + 12, (uint32_t)len);
    memcpy(b + 44, frame, len);
    UInt32 xfer = total;
    if (xfer % d->out_mps == 0) b[xfer++] = 0;   // avoid needing a zero-length packet
    IOReturn kr = (*d->di)->WritePipe(d->di, d->out_ref, b, xfer);
    if (kr == kIOUSBPipeStalled) (*d->di)->ClearPipeStallBothEnds(d->di, d->out_ref);
    pthread_mutex_unlock(&d->lock);
    return kr ? -1 : 0;
}

int rndis_recv(rndis_dev *d, frame_cb cb) {
    UInt32 sz = RX_BUF;
    IOReturn kr = (*d->di)->ReadPipe(d->di, d->in_ref, d->rx, &sz);
    if (kr == kIOUSBPipeStalled) {
        (*d->di)->ClearPipeStallBothEnds(d->di, d->in_ref);
        return 0;
    }
    if (kr) {
        logmsg("USB read ended: 0x%08x", kr);
        return -1;
    }
    uint32_t pos = 0;
    while (pos + 44 <= sz) {
        const uint8_t *m = d->rx + pos;
        uint32_t type = rd32(m), mlen = rd32(m + 4), doff = rd32(m + 8), dlen = rd32(m + 12);
        if (type != RNDIS_PACKET_MSG || mlen < 44 || pos + mlen > sz) break;
        if (8 + doff + dlen <= mlen) cb(m + 8 + doff, dlen);
        pos += mlen;
    }
    return 0;
}

void rndis_abort(rndis_dev *d) {
    if (d && d->di) (*d->di)->AbortPipe(d->di, d->in_ref);
}

void rndis_close(rndis_dev *d) {
    if (!d) return;
    uint8_t msg[12] = {0};
    wr32(msg, RNDIS_HALT_MSG); wr32(msg + 4, 12); wr32(msg + 8, ++d->reqid);
    ctrl(d, false, msg, sizeof msg, NULL);
    close_intf(d->di);
    close_intf(d->ci);
    free(d->rx);
    free(d->tx);
    pthread_mutex_destroy(&d->lock);
    free(d);
}
