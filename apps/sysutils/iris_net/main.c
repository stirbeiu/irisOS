/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/sysutils/iris_net/main.c
 * Purpose: Ring 3 networking diagnostics & POSIX BSD socket test utility
 *          (`/System/Bin/iris_net`). Supports:
 *            - `iris_net info`           : Query MAC, DHCP, IPv4, GW, DNS, RX/TX
 *            - `iris_net ping <ip>`      : ICMP echo request with microsecond RTT
 *            - `iris_net resolve <host>` : DNS A-record resolution via lwIP
 *            - `iris_net loopback`       : Multi-threaded POSIX TCP loopback test
 *            - `iris_net http <host>`    : Live HTTP/1.0 GET over POSIX TCP socket
 *
 * Licensing: MIT License. Permissive Zone 1 system utility.
 */

#include <iris/ipc.h>
#include <zircon/syscalls.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

extern zx_handle_t iris_get_net_channel(void);

static void fmt_ipv4(uint32_t ip, char out[20]) {
    snprintf(out, 20, "%u.%u.%u.%u",
             ip & 0xFFu, (ip >> 8) & 0xFFu, (ip >> 16) & 0xFFu, (ip >> 24) & 0xFFu);
}

static bool parse_ipv4(const char* s, uint32_t* out_net) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!s || sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    *out_net = (uint32_t)(a | (b << 8) | (c << 16) | (d << 24));
    return true;
}

static zx_status_t net_rpc(uint32_t opcode, const void* req_p, uint32_t req_len,
                           void* rep_p, uint32_t rep_cap, uint32_t* out_rep_len) {
    zx_handle_t ch = iris_get_net_channel();
    if (ch == ZX_HANDLE_INVALID) return ZX_ERR_UNAVAILABLE;

    static uint32_t s_txid = 7000;
    uint8_t tx[sizeof(iris_msg_hdr_t) + 512] __attribute__((aligned(8)));
    if (req_len > 512) return ZX_ERR_INVALID_ARGS;
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)tx;
    iris_msg_hdr_init(hdr, IRIS_PROTO_NET, opcode, ++s_txid, req_len);
    if (req_len > 0 && req_p) memcpy(tx + sizeof(iris_msg_hdr_t), req_p, req_len);

    zx_status_t st = zx_channel_write(ch, 0, tx, (uint32_t)(sizeof(iris_msg_hdr_t) + req_len), NULL, 0);
    if (st != ZX_OK) return st;

    zx_signals_t obs = 0;
    st = zx_object_wait_one(ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                            zx_deadline_after(ZX_SEC(10)), &obs);
    if (st != ZX_OK || !(obs & ZX_CHANNEL_READABLE)) return ZX_ERR_TIMED_OUT;

    uint8_t rx[sizeof(iris_msg_hdr_t) + 512] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    st = zx_channel_read(ch, 0, rx, NULL, sizeof(rx), 0, &ab, &ah);
    if (st != ZX_OK || ab < sizeof(iris_msg_hdr_t)) return ZX_ERR_IO;

    const iris_msg_hdr_t* rh = (const iris_msg_hdr_t*)rx;
    if (rh->status != ZX_OK) return rh->status;

    uint32_t plen = ab - (uint32_t)sizeof(iris_msg_hdr_t);
    if (rep_p && rep_cap > 0 && plen > 0) {
        uint32_t copy = (plen < rep_cap) ? plen : rep_cap;
        memcpy(rep_p, rx + sizeof(iris_msg_hdr_t), copy);
    }
    if (out_rep_len) *out_rep_len = plen;
    return ZX_OK;
}

static int cmd_info(void) {
    iris_net_info_t info;
    memset(&info, 0, sizeof(info));
    zx_status_t st = net_rpc(IRIS_NET_OP_GET_INFO, NULL, 0, &info, sizeof(info), NULL);
    if (st != ZX_OK) {
        printf("iris_net: netstack unavailable (status=%d)\n", st);
        return 1;
    }
    char ip[20], mask[20], gw[20], dns[20];
    fmt_ipv4(info.ipv4_addr, ip);
    fmt_ipv4(info.ipv4_mask, mask);
    fmt_ipv4(info.ipv4_gw, gw);
    fmt_ipv4(info.ipv4_dns, dns);

    printf("Interface: en0 (virtio-net-pci + lwIP 2.2.0)\n");
    printf("  MAC:     %02x:%02x:%02x:%02x:%02x:%02x\n",
           info.mac[0], info.mac[1], info.mac[2], info.mac[3], info.mac[4], info.mac[5]);
    printf("  Link:    %s  (DHCP: %s)\n",
           info.link_up ? "UP" : "DOWN",
           info.dhcp_bound ? "BOUND" : "PENDING");
    printf("  IPv4:    %s  Mask: %s\n", ip, mask);
    printf("  Gateway: %s  DNS:  %s\n", gw, dns);
    printf("  Stats:   RX=%llu pkts, TX=%llu pkts\n",
           (unsigned long long)info.rx_packets, (unsigned long long)info.tx_packets);
    return 0;
}

static int cmd_ping(const char* target) {
    uint32_t ip = 0;
    if (!parse_ipv4(target, &ip)) {
        iris_net_resolve_req_t dreq;
        memset(&dreq, 0, sizeof(dreq));
        snprintf(dreq.hostname, sizeof(dreq.hostname), "%s", target);
        iris_net_resolve_resp_t dresp = {};
        if (net_rpc(IRIS_NET_OP_RESOLVE, &dreq, sizeof(dreq), &dresp, sizeof(dresp), NULL) != ZX_OK) {
            printf("iris_net: cannot resolve '%s'\n", target);
            return 1;
        }
        ip = dresp.ipv4_addr;
    }
    char ip_str[20];
    fmt_ipv4(ip, ip_str);
    printf("PING %s (%s): 32 data bytes\n", target, ip_str);

    int ok = 0;
    for (int i = 0; i < 4; ++i) {
        iris_net_ping_req_t preq = { ip, 2000 };
        iris_net_ping_resp_t presp = {};
        zx_status_t st = net_rpc(IRIS_NET_OP_PING, &preq, sizeof(preq), &presp, sizeof(presp), NULL);
        if (st == ZX_OK) {
            printf("  32 bytes from %s: seq=%u time=%.2f ms\n",
                   ip_str, presp.seq, (double)presp.rtt_us / 1000.0);
            ok++;
        } else {
            printf("  Request timeout for seq=%d (status=%d)\n", i + 1, st);
        }
        if (i < 3) zx_nanosleep(zx_deadline_after(ZX_MSEC(250)));
    }
    printf("--- %s ping statistics: %d/4 packets received ---\n", ip_str, ok);
    return (ok > 0) ? 0 : 1;
}

static int cmd_resolve(const char* host) {
    iris_net_resolve_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.hostname, sizeof(req.hostname), "%s", host);
    iris_net_resolve_resp_t resp = {};
    zx_status_t st = net_rpc(IRIS_NET_OP_RESOLVE, &req, sizeof(req), &resp, sizeof(resp), NULL);
    if (st != ZX_OK) {
        printf("iris_net: DNS resolution failed for '%s' (status=%d)\n", host, st);
        return 1;
    }
    char ip[20];
    fmt_ipv4(resp.ipv4_addr, ip);
    printf("%s -> %s\n", host, ip);
    return 0;
}

typedef struct {
    uint16_t port;
    int      status;
} loopback_srv_arg_t;

static void* loopback_server_thread(void* arg) {
    loopback_srv_arg_t* a = (loopback_srv_arg_t*)arg;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { a->status = -1; return NULL; }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(a->port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0) {
        close(lfd);
        a->status = -2;
        return NULL;
    }
    a->status = 1; /* ready */

    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int cfd = accept(lfd, (struct sockaddr*)&peer, &plen);
    if (cfd >= 0) {
        char buf[128];
        ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            (void)send(cfd, buf, (size_t)n, 0);
        }
        close(cfd);
    }
    close(lfd);
    return NULL;
}

static int cmd_loopback(void) {
    printf("[iris_net] Running POSIX BSD TCP loopback test on 127.0.0.1:18080...\n");
    loopback_srv_arg_t arg = { 18080, 0 };
    pthread_t th;
    if (pthread_create(&th, NULL, loopback_server_thread, &arg) != 0) {
        printf("[ FAIL ] pthread_create failed\n");
        return 1;
    }
    while (arg.status == 0) {
        zx_nanosleep(zx_deadline_after(ZX_MSEC(5)));
    }
    if (arg.status < 0) {
        pthread_join(th, NULL);
        printf("[ FAIL ] TCP loopback server setup failed (%d)\n", arg.status);
        return 1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("[ FAIL ] socket() failed (errno=%d)\n", errno);
        return 1;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(18080);
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr*)&dst, sizeof(dst)) != 0) {
        printf("[ FAIL ] connect() failed (errno=%d)\n", errno);
        close(fd);
        return 1;
    }

    const char* msg = "Hello from irisOS BSD sockets + lwIP!";
    ssize_t sent = send(fd, msg, strlen(msg), 0);
    char reply[128];
    memset(reply, 0, sizeof(reply));
    ssize_t got = recv(fd, reply, sizeof(reply) - 1, 0);
    close(fd);
    pthread_join(th, NULL);

    if (sent == (ssize_t)strlen(msg) && got == sent && strcmp(reply, msg) == 0) {
        printf("[ PASS ] TCP loopback echo verified (%zd bytes): \"%s\"\n", got, reply);
        return 0;
    }
    printf("[ FAIL ] TCP loopback mismatch (sent=%zd, got=%zd)\n", sent, got);
    return 1;
}

static int cmd_http(const char* host) {
    uint32_t ip = 0;
    if (!parse_ipv4(host, &ip)) {
        iris_net_resolve_req_t dreq;
        memset(&dreq, 0, sizeof(dreq));
        snprintf(dreq.hostname, sizeof(dreq.hostname), "%s", host);
        iris_net_resolve_resp_t dresp = {};
        if (net_rpc(IRIS_NET_OP_RESOLVE, &dreq, sizeof(dreq), &dresp, sizeof(dresp), NULL) != ZX_OK) {
            printf("iris_net: cannot resolve '%s'\n", host);
            return 1;
        }
        ip = dresp.ipv4_addr;
    }
    char ip_str[20];
    fmt_ipv4(ip, ip_str);
    printf("Connecting to %s (%s:80)...\n", host, ip_str);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("socket() failed (errno=%d)\n", errno);
        return 1;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(80);
    dst.sin_addr.s_addr = ip;

    if (connect(fd, (struct sockaddr*)&dst, sizeof(dst)) != 0) {
        printf("connect() failed (errno=%d)\n", errno);
        close(fd);
        return 1;
    }

    char req[256];
    int rlen = snprintf(req, sizeof(req),
                        "GET / HTTP/1.0\r\nHost: %s\r\nUser-Agent: irisOS/1.0\r\nConnection: close\r\n\r\n",
                        host);
    (void)send(fd, req, (size_t)rlen, 0);

    char buf[513];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    if (n > 0) {
        buf[n] = '\0';
        printf("%s\n", buf);
    } else {
        printf("(no data received, n=%zd)\n", n);
    }
    close(fd);
    return (n > 0) ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc < 2 || strcmp(argv[1], "info") == 0) {
        return cmd_info();
    }
    if (strcmp(argv[1], "ping") == 0 && argc >= 3) {
        return cmd_ping(argv[2]);
    }
    if (strcmp(argv[1], "resolve") == 0 && argc >= 3) {
        return cmd_resolve(argv[2]);
    }
    if (strcmp(argv[1], "loopback") == 0) {
        return cmd_loopback();
    }
    if (strcmp(argv[1], "http") == 0 && argc >= 3) {
        return cmd_http(argv[2]);
    }
    printf("Usage: iris_net <info | ping <ip> | resolve <host> | loopback | http <host>>\n");
    return 1;
}
