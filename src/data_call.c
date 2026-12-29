// SPDX-License-Identifier: Apache-2.0
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>

#include "data_call.h"
#include "libqrtr.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "qrild-data", __VA_ARGS__)

#define QMI_WDS 1
#define QMI_WDA 26
#define QMI_DPM 47

#define WDS_START_NETWORK 0x0020
#define WDS_STOP_NETWORK 0x0021
#define WDS_PKT_SRVC_STATUS 0x0022
#define WDS_GET_CURRENT_SETTINGS 0x002d
#define WDS_SET_IP_FAMILY 0x004d
#define WDS_BIND_DATA_PORT 0x0089
#define WDS_BIND_MUX_DATA_PORT 0x00a2
#define WDA_SET_DATA_FORMAT 0x0020
#define DPM_OPEN_PORT 0x0020

#define SIO_PORT_A2_MUX_RMNET0 0x0e04
#define EP_TYPE_BAM_DMUX 5
#define WDS_CLIENT_TYPE_TETHERED 0
#define WDS_CLIENT_TYPE_EMBEDDED 1

#define QMI_REQUEST 0
#define QMI_RESPONSE 2
#define QMI_INDICATION 4
#define QMI_HEADER 7

struct msg {
    uint8_t data[2048];
    size_t len;
};

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static void msg_init(struct msg *m, uint16_t id)
{
    static uint16_t txn;

    m->data[0] = QMI_REQUEST;
    put16(m->data + 1, ++txn ? txn : ++txn);
    put16(m->data + 3, id);
    put16(m->data + 5, 0);
    m->len = QMI_HEADER;
}

static void msg_add(struct msg *m, uint8_t type, const void *value, uint16_t len)
{
    if (m->len + 3 + len > sizeof(m->data))
        return;
    m->data[m->len] = type;
    put16(m->data + m->len + 1, len);
    memcpy(m->data + m->len + 3, value, len);
    m->len += 3 + len;
    put16(m->data + 5, m->len - QMI_HEADER);
}

static void msg_add8(struct msg *m, uint8_t type, uint8_t v) { msg_add(m, type, &v, 1); }

static void msg_add32(struct msg *m, uint8_t type, uint32_t v)
{
    uint8_t b[4] = {v, v >> 8, v >> 16, v >> 24};

    msg_add(m, type, b, 4);
}

static const uint8_t *msg_find(const struct msg *m, uint8_t type, uint16_t min_len)
{
    size_t off = QMI_HEADER;

    while (off + 3 <= m->len) {
        uint16_t len = get16(m->data + off + 1);

        if (off + 3 + len > m->len)
            break;
        if (m->data[off] == type)
            return len >= min_len ? m->data + off + 3 : NULL;
        off += 3 + len;
    }
    return NULL;
}

static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int msg_recv(struct data_family *f, struct msg *m, int timeout_ms)
{
    uint32_t node, port;
    int n;

    if (qrtr_poll(f->sock, timeout_ms) <= 0)
        return -ETIMEDOUT;
    n = qrtr_recvfrom(f->sock, m->data, sizeof(m->data), &node, &port);
    if (n < 0)
        return -errno;
    if (node != f->node || port != f->port || n < QMI_HEADER)
        return -EAGAIN;
    m->len = n;
    return 0;
}

static int transact(struct data_family *f, struct msg *req, struct msg *resp, int timeout_ms)
{
    int64_t end = now_ms() + timeout_ms;
    const uint8_t *res;

    if (qrtr_sendto(f->sock, f->node, f->port, req->data, req->len) < 0)
        return -EIO;
    for (;;) {
        int64_t left = end - now_ms();
        int rc;

        if (left <= 0)
            return -ETIMEDOUT;
        rc = msg_recv(f, resp, left);
        if (rc == -EAGAIN)
            continue;
        if (rc)
            return rc;
        if (resp->data[0] == QMI_RESPONSE && get16(resp->data + 1) == get16(req->data + 1))
            break;
    }
    res = msg_find(resp, 0x02, 4);
    if (!res)
        return -EPROTO;
    return get16(res) ? get16(res + 2) : 0;
}

static void family_close(struct data_family *f)
{
    if (f->sock >= 0)
        qrtr_close(f->sock);
    memset(f, 0, sizeof(*f));
    f->sock = -1;
}

static int family_open(struct data_family *f, uint32_t service)
{
    struct qrtr_packet pkt;
    struct sockaddr_qrtr sq;
    socklen_t sl;
    char buf[256];
    int found = 0, n;
    int sock = qrtr_open(0);

    if (sock < 0)
        return -ENODEV;
    if (qrtr_new_lookup(sock, service, 0, 0) < 0)
        goto fail;
    while (!found && qrtr_poll(sock, 2000) > 0) {
        sl = sizeof(sq);
        n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&sq, &sl);
        if (n < 0 || qrtr_decode(&pkt, buf, n, &sq) || pkt.type != QRTR_TYPE_NEW_SERVER)
            continue;
        if (!pkt.service && !pkt.node && !pkt.port)
            break;
        f->node = pkt.node;
        f->port = pkt.port;
        found = 1;
    }
    qrtr_close(sock);
    if (!found)
        return -ENODEV;
    f->sock = qrtr_open(0);
    return f->sock < 0 ? -ENODEV : 0;

fail:
    qrtr_close(sock);
    return -ENODEV;
}

static int link_set(int channel, bool up)
{
    struct ifreq ifr = {0};
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int rc = -1;

    if (fd < 0)
        return -errno;
    snprintf(ifr.ifr_name, IFNAMSIZ, "wwan%d", channel);
    if (!ioctl(fd, SIOCGIFFLAGS, &ifr)) {
        ifr.ifr_flags = up ? ifr.ifr_flags | IFF_UP : ifr.ifr_flags & ~IFF_UP;
        rc = ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    if (rc) {
        rc = -errno;
        LOG("wwan%d %s failed: %s", channel, up ? "up" : "down", strerror(errno));
    }
    close(fd);
    return rc;
}

static void open_data_port(void)
{
    static bool done;
    struct data_family dpm = {.sock = -1};
    struct msg req, resp;
    uint8_t hw[17] = {1, EP_TYPE_BAM_DMUX, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int rc;

    if (done || family_open(&dpm, QMI_DPM))
        return;
    msg_init(&req, DPM_OPEN_PORT);
    msg_add(&req, 0x11, hw, sizeof(hw));
    rc = transact(&dpm, &req, &resp, 5000);
    LOG("dpm open port (BAM_DMUX): %d", rc);
    done = !rc;
    family_close(&dpm);
}

static void set_data_format(void)
{
    static bool done;
    struct data_family wda = {.sock = -1};
    struct msg req, resp;
    uint8_t ep[8] = {EP_TYPE_BAM_DMUX, 0, 0, 0, 0, 0, 0, 0};
    int rc;

    open_data_port();
    if (done || family_open(&wda, QMI_WDA))
        return;
    msg_init(&req, WDA_SET_DATA_FORMAT);
    msg_add32(&req, 0x11, 2);
    msg_add32(&req, 0x12, 0);
    msg_add32(&req, 0x13, 0);
    msg_add(&req, 0x17, ep, sizeof(ep));
    rc = transact(&wda, &req, &resp, 5000);
    LOG("set raw-ip data format: %d", rc);
    done = !rc;
    family_close(&wda);
}

static void format_addr(char *dst, size_t len, int af, const uint8_t *tlv, int prefix)
{
    char text[INET6_ADDRSTRLEN];
    uint8_t raw[16];

    if (!tlv)
        return;
    if (af == AF_INET) {
        uint32_t v = htonl(get32(tlv));

        memcpy(raw, &v, 4);
    } else {
        memcpy(raw, tlv, 16);
    }
    if (!inet_ntop(af, raw, text, sizeof(text)))
        return;
    if (prefix >= 0)
        snprintf(dst, len, "%s/%d", text, prefix);
    else
        snprintf(dst, len, "%s", text);
}

static int set_ipv4(int channel, uint32_t address, uint32_t mask)
{
    struct ifreq ifr = {0};
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int rc = 0;

    if (fd < 0)
        return -errno;
    snprintf(ifr.ifr_name, IFNAMSIZ, "wwan%d", channel);
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(address);
    if (ioctl(fd, SIOCSIFADDR, &ifr)) {
        rc = -errno;
    } else if (address) {
        sin->sin_addr.s_addr = htonl(mask);
        if (ioctl(fd, SIOCSIFNETMASK, &ifr)) {
            rc = -errno;
            sin->sin_addr.s_addr = INADDR_ANY;
            ioctl(fd, SIOCSIFADDR, &ifr);
        }
    }
    close(fd);
    if (rc)
        LOG("wwan%d IPv4 configuration failed: %s", channel, strerror(-rc));
    return rc;
}

static int get_settings(struct data_family *f, bool v6, int channel)
{
    struct msg req, resp;
    const uint8_t *p;
    int rc;

    msg_init(&req, WDS_GET_CURRENT_SETTINGS);
    msg_add32(&req, 0x10, 0x0010 | 0x0100 | 0x0200 | 0x2000);
    rc = transact(f, &req, &resp, 5000);
    if (rc)
        return rc;

    if (v6) {
        p = msg_find(&resp, 0x25, 17);
        if (p)
            format_addr(f->address, sizeof(f->address), AF_INET6, p, p[16]);
        format_addr(f->gateway, sizeof(f->gateway), AF_INET6, msg_find(&resp, 0x26, 17), -1);
        format_addr(f->dns[0], sizeof(f->dns[0]), AF_INET6, msg_find(&resp, 0x27, 16), -1);
        format_addr(f->dns[1], sizeof(f->dns[1]), AF_INET6, msg_find(&resp, 0x28, 16), -1);
    } else {
        const uint8_t *address = msg_find(&resp, 0x1e, 4);
        const uint8_t *netmask = msg_find(&resp, 0x21, 4);
        uint32_t mask = netmask ? get32(netmask) : UINT32_MAX;

        if (!address || !get32(address))
            return -ENODATA;
        rc = set_ipv4(channel, get32(address), mask);
        if (rc)
            return rc;
        format_addr(f->address, sizeof(f->address), AF_INET, address, __builtin_popcount(mask));
        format_addr(f->gateway, sizeof(f->gateway), AF_INET, msg_find(&resp, 0x20, 4), -1);
        format_addr(f->dns[0], sizeof(f->dns[0]), AF_INET, msg_find(&resp, 0x15, 4), -1);
        format_addr(f->dns[1], sizeof(f->dns[1]), AF_INET, msg_find(&resp, 0x16, 4), -1);
    }
    p = msg_find(&resp, 0x29, 4);
    f->mtu = p ? get32(p) : 1500;
    return f->address[0] ? 0 : -ENODATA;
}

static int family_start(struct data_family *f, int channel, const struct data_request *d, bool v6,
                        int *end_reason)
{
    struct msg req, resp;
    const uint8_t *p;
    uint8_t port[2];
    int rc = family_open(f, QMI_WDS);

    if (rc)
        return rc;

    uint8_t ep[8] = {EP_TYPE_BAM_DMUX, 0, 0, 0, 0, 0, 0, 0};

    msg_init(&req, WDS_BIND_MUX_DATA_PORT);
    msg_add(&req, 0x10, ep, sizeof(ep));
    msg_add8(&req, 0x11, channel);
    msg_add32(&req, 0x13, WDS_CLIENT_TYPE_EMBEDDED);
    rc = transact(f, &req, &resp, 5000);
    if (rc) {
        LOG("bind mux data port %d: %d", channel, rc);
        msg_init(&req, WDS_BIND_DATA_PORT);
        put16(port, SIO_PORT_A2_MUX_RMNET0 + channel);
        msg_add(&req, 0x01, port, 2);
        rc = transact(f, &req, &resp, 5000);
        if (rc) {
            LOG("bind data port %d: %d", channel, rc);
            if (channel)
                goto fail;
        }
    }

    msg_init(&req, WDS_SET_IP_FAMILY);
    msg_add8(&req, 0x01, v6 ? 6 : 4);
    rc = transact(f, &req, &resp, 5000);
    if (rc)
        LOG("set ip family: %d", rc);

    msg_init(&req, WDS_START_NETWORK);
    msg_add(&req, 0x14, d->apn, strlen(d->apn));
    msg_add8(&req, 0x19, v6 ? 6 : 4);
    if (d->auth > 0) {
        msg_add8(&req, 0x16, d->auth);
        msg_add(&req, 0x17, d->user, strlen(d->user));
        msg_add(&req, 0x18, d->password, strlen(d->password));
    }
    rc = transact(f, &req, &resp, 45000);
    p = rc ? NULL : msg_find(&resp, 0x01, 4);
    if (!p) {
        const uint8_t *why = rc > 0 ? msg_find(&resp, 0x11, 4) : NULL;

        if (why)
            *end_reason = get16(why + 2);
        LOG("start IPv%d: error %d, end reason %d/%d", v6 ? 6 : 4, rc,
            why ? get16(why) : -1, why ? get16(why + 2) : -1);
        rc = rc ? rc : -EPROTO;
        goto fail;
    }
    f->handle = get32(p);

    rc = get_settings(f, v6, channel);
    if (rc) {
        LOG("get IPv%d settings: %d", v6 ? 6 : 4, rc);
        goto fail;
    }
    return 0;

fail:
    family_close(f);
    return rc;
}

static void family_stop(struct data_family *f)
{
    struct msg req, resp;

    if (f->sock < 0)
        return;
    msg_init(&req, WDS_STOP_NETWORK);
    msg_add32(&req, 0x01, f->handle);
    transact(f, &req, &resp, 10000);
    family_close(f);
}

void data_call_init(struct data_call *call, int channel)
{
    memset(call, 0, sizeof(*call));
    call->channel = channel;
    call->v4.sock = -1;
    call->v6.sock = -1;
}

int data_call_start(struct data_call *call, const struct data_request *req, int *end_reason)
{
    int rc4 = -ENOENT, rc6 = -ENOENT;

    *end_reason = 0;
    set_data_format();
    int rc = link_set(call->channel, true);
    if (rc)
        return rc;
    if (req->ipv4)
        rc4 = family_start(&call->v4, call->channel, req, false, end_reason);
    if (req->ipv6)
        rc6 = family_start(&call->v6, call->channel, req, true, end_reason);
    call->active = !rc4 || !rc6;
    if (call->active)
        return 0;
    link_set(call->channel, false);
    return req->ipv6 ? rc6 : rc4;
}

void data_call_stop(struct data_call *call)
{
    if (call->v4.sock >= 0)
        set_ipv4(call->channel, 0, 0);
    family_stop(&call->v4);
    family_stop(&call->v6);
    link_set(call->channel, false);
    call->active = false;
}

static bool family_poll(struct data_family *f)
{
    struct msg m;
    const uint8_t *p;
    int rc;

    if (f->sock < 0)
        return false;
    while ((rc = msg_recv(f, &m, 0)) != -ETIMEDOUT) {
        if (rc == -EAGAIN)
            continue;
        if (rc)
            break;
        if (m.data[0] != QMI_INDICATION || get16(m.data + 3) != WDS_PKT_SRVC_STATUS)
            continue;
        p = msg_find(&m, 0x01, 1);
        if (p && p[0] == 1) {
            family_close(f);
            return true;
        }
    }
    return false;
}

bool data_call_poll(struct data_call *call)
{
    bool dropped4 = family_poll(&call->v4);
    bool dropped6 = family_poll(&call->v6);

    if (!dropped4 && !dropped6)
        return false;
    if (dropped4)
        set_ipv4(call->channel, 0, 0);
    if (call->v4.sock < 0 && call->v6.sock < 0) {
        link_set(call->channel, false);
        call->active = false;
    }
    return true;
}
