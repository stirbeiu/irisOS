/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/iris_netstack/src/main.c
 * Purpose: Ring 3 / EL0 TCP/IP Network Stack Server (`iris_netstack`).
 *          Embeds BSD 3-Clause lwIP 2.2.0 (NO_SYS=1) and serves BSD socket,
 *          DNS resolution, and ICMP ping IPCs (`IRIS_PROTO_NET`) to all
 *          user-space applications while exchanging raw Ethernet frames with
 *          the isolated `virtio_net` PCIe driver over `IRIS_PROTO_DRIVER`.
 *
 * Lifecycle:
 *  - Spawned by `iris_init` inside `g_job_servers` with:
 *      PA_HND(PA_USER0, 0) -> Primary IRIS_PROTO_NET control channel
 *      PA_HND(PA_USER1, 0) -> Optional virtio_net driver channel (IRIS_PROTO_DRIVER)
 *  - Runs an event-driven `zx_object_wait_many` loop pumping lwIP timers,
 *    loopback packets, virtio_net RX frames, and multi-client socket IPCs.
 *
 * Licensing: MIT License (wrapper) + BSD 3-Clause (lwIP). Permissive Zone 1.
 */

#include <iris/ipc.h>
#include <zircon/process.h>
#include <zircon/processargs.h>
#include <zircon/syscalls.h>

#include "lwip/init.h"
#include "lwip/timeouts.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "lwip/raw.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip4_addr.h"
#include "netif/ethernet.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==============================================================================
 * Constants & Logging
 * ============================================================================== */

#define MAX_NET_CLIENTS         64
#define MAX_NET_SOCKETS         64
#define TCP_RX_BUF_CAP          32768u
#define UDP_RX_QUEUE_LEN        16
#define TCP_ACCEPT_QUEUE_LEN    8
#define MAX_PENDING_DNS         8
#define MAX_FRAME_LEN           1536u
#define MAX_IPC_SOCK_CHUNK      16384u

/* POSIX socket constants matching mlibc */
#define IRIS_AF_INET            2u
#define IRIS_SOCK_STREAM        1u
#define IRIS_SOCK_DGRAM         2u

typedef enum {
    STATUS_OKAY = 0,
    STATUS_FAIL = 1,
    STATUS_WARN = 2
} log_level_t;

static void log_status(log_level_t lvl, const char* tag, const char* fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    const char* prefix = (lvl == STATUS_OKAY) ? "[ OKAY ]" :
                         (lvl == STATUS_WARN) ? "[ WARN ]" : "[ FAIL ]";
    char out[320];
    int n = snprintf(out, sizeof(out), "%s %s - %s\n", prefix, tag, msg);
    if (n > 0) {
        zx_debug_write(out, (size_t)n);
    }
}

/* ==============================================================================
 * lwIP Platform Hooks (sys_now, PRNG)
 * ============================================================================== */

static uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

uint32_t iris_lwip_rand(void) {
    uint64_t x = g_rng_state ^ zx_clock_get_monotonic();
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

u32_t sys_now(void) {
    return (u32_t)(zx_clock_get_monotonic() / 1000000ULL);
}

/* ==============================================================================
 * Network Interface (virtio_net bridge)
 * ============================================================================== */

static zx_handle_t g_drv_ch = ZX_HANDLE_INVALID;
static struct netif g_netif;
static bool        g_has_nic    = false;
static bool        g_dhcp_bound = false;
static uint8_t     g_mac[6]     = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32_t    g_mtu        = 1500u;
static uint64_t    g_rx_packets = 0;
static uint64_t    g_tx_packets = 0;

static err_t iris_netif_linkoutput(struct netif* netif, struct pbuf* p) {
    (void)netif;
    if (g_drv_ch == ZX_HANDLE_INVALID || !p || p->tot_len == 0 || p->tot_len > MAX_FRAME_LEN) {
        return ERR_IF;
    }

    uint8_t msg[sizeof(iris_msg_hdr_t) + MAX_FRAME_LEN] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)msg;
    iris_msg_hdr_init(hdr, IRIS_PROTO_DRIVER, IRIS_NET_DRV_OP_TX, 0, p->tot_len);

    uint16_t copied = pbuf_copy_partial(p, msg + sizeof(iris_msg_hdr_t), p->tot_len, 0);
    if (copied != p->tot_len) {
        return ERR_BUF;
    }

    zx_status_t st = zx_channel_write(g_drv_ch, 0, msg,
                                      (uint32_t)(sizeof(iris_msg_hdr_t) + p->tot_len),
                                      NULL, 0);
    if (st != ZX_OK) {
        return ERR_IF;
    }
    g_tx_packets++;
    return ERR_OK;
}

static void iris_netif_status_cb(struct netif* netif) {
    if (netif_is_up(netif) && !ip4_addr_isany_val(*netif_ip4_addr(netif))) {
        g_dhcp_bound = true;
        uint32_t ip  = netif_ip4_addr(netif)->addr;
        uint32_t msk = netif_ip4_netmask(netif)->addr;
        uint32_t gw  = netif_ip4_gw(netif)->addr;
        const ip_addr_t* dns = dns_getserver(0);
        uint32_t dns_ip = dns ? ip_2_ip4(dns)->addr : 0;
        log_status(STATUS_OKAY, "iris_netstack",
                   "DHCP bound: IP %u.%u.%u.%u/%u.%u.%u.%u GW %u.%u.%u.%u DNS %u.%u.%u.%u",
                   ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, (ip >> 24) & 0xFF,
                   msk & 0xFF, (msk >> 8) & 0xFF, (msk >> 16) & 0xFF, (msk >> 24) & 0xFF,
                   gw & 0xFF, (gw >> 8) & 0xFF, (gw >> 16) & 0xFF, (gw >> 24) & 0xFF,
                   dns_ip & 0xFF, (dns_ip >> 8) & 0xFF, (dns_ip >> 16) & 0xFF, (dns_ip >> 24) & 0xFF);
    }
}

static err_t iris_netif_init_cb(struct netif* netif) {
    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->hostname = "irisOS";
    netif->output = etharp_output;
    netif->linkoutput = iris_netif_linkoutput;
    netif->hwaddr_len = ETH_HWADDR_LEN;
    memcpy(netif->hwaddr, g_mac, 6);
    netif->mtu = (u16_t)g_mtu;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

static bool query_virtio_net_info(void) {
    if (g_drv_ch == ZX_HANDLE_INVALID) return false;

    iris_msg_hdr_t req;
    iris_msg_hdr_init(&req, IRIS_PROTO_DRIVER, IRIS_NET_DRV_OP_GET_INFO, 1, 0);
    if (zx_channel_write(g_drv_ch, 0, &req, sizeof(req), NULL, 0) != ZX_OK) {
        return false;
    }

    zx_signals_t obs = 0;
    if (zx_object_wait_one(g_drv_ch, ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED,
                           zx_deadline_after(ZX_SEC(5)), &obs) != ZX_OK ||
        !(obs & ZX_CHANNEL_READABLE)) {
        return false;
    }

    uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_drv_info_t) + 32] __attribute__((aligned(8)));
    uint32_t ab = 0, ah = 0;
    if (zx_channel_read(g_drv_ch, 0, rep_buf, NULL, sizeof(rep_buf), 0, &ab, &ah) != ZX_OK ||
        ab < sizeof(iris_msg_hdr_t) + sizeof(iris_net_drv_info_t)) {
        return false;
    }

    const iris_msg_hdr_t* rep = (const iris_msg_hdr_t*)rep_buf;
    if (rep->status != ZX_OK) return false;

    const iris_net_drv_info_t* info = (const iris_net_drv_info_t*)(rep_buf + sizeof(iris_msg_hdr_t));
    memcpy(g_mac, info->mac, 6);
    g_mtu = info->mtu ? info->mtu : 1500u;
    return true;
}

static void drain_driver_rx(void) {
    if (g_drv_ch == ZX_HANDLE_INVALID) return;

    uint8_t msg[sizeof(iris_msg_hdr_t) + MAX_FRAME_LEN + 64] __attribute__((aligned(8)));
    for (int iter = 0; iter < 64; ++iter) {
        uint32_t ab = 0, ah = 0;
        zx_status_t st = zx_channel_read(g_drv_ch, 0, msg, NULL, sizeof(msg), 0, &ab, &ah);
        if (st == ZX_ERR_SHOULD_WAIT) break;
        if (st != ZX_OK) {
            zx_handle_close(g_drv_ch);
            g_drv_ch = ZX_HANDLE_INVALID;
            g_has_nic = false;
            break;
        }
        if (ab < sizeof(iris_msg_hdr_t)) continue;
        const iris_msg_hdr_t* hdr = (const iris_msg_hdr_t*)msg;
        if (hdr->magic != IRIS_IPC_MAGIC || hdr->protocol != IRIS_PROTO_DRIVER ||
            hdr->opcode != IRIS_NET_DRV_EVT_RX || hdr->payload_len == 0 ||
            ab < sizeof(iris_msg_hdr_t) + hdr->payload_len) {
            continue;
        }

        struct pbuf* p = pbuf_alloc(PBUF_RAW, (u16_t)hdr->payload_len, PBUF_POOL);
        if (p) {
            pbuf_take(p, msg + sizeof(iris_msg_hdr_t), (u16_t)hdr->payload_len);
            g_rx_packets++;
            if (g_netif.input(p, &g_netif) != ERR_OK) {
                pbuf_free(p);
            }
        }
    }
}

/* ==============================================================================
 * Client Channels & Socket Table
 * ============================================================================== */

static zx_handle_t g_clients[MAX_NET_CLIENTS];
static uint32_t    g_next_sock_id = 1;

typedef struct udp_dgram {
    uint8_t* data;
    uint32_t len;
    uint32_t src_ipv4;
    uint16_t src_port;
} udp_dgram_t;

typedef struct net_socket {
    bool            in_use;
    uint32_t        sock_id;
    int             owner_client;
    uint32_t        type; /* IRIS_SOCK_STREAM or IRIS_SOCK_DGRAM */

    /* lwIP PCBs */
    struct tcp_pcb* tpcb;
    struct udp_pcb* upcb;

    /* TCP state & RX ring */
    bool            tcp_connected;
    bool            tcp_eof;
    bool            tcp_error;
    bool            tcp_listening;
    uint8_t*        rx_buf;
    uint32_t        rx_head;
    uint32_t        rx_tail;
    uint32_t        rx_count;

    /* TCP accepted backlog */
    struct tcp_pcb* accept_q[TCP_ACCEPT_QUEUE_LEN];
    int             accept_count;

    /* UDP datagram queue */
    udp_dgram_t     udp_q[UDP_RX_QUEUE_LEN];
    int             udp_count;

    /* Deferred IPC reply state (non-blocking event loop!) */
    bool            pending_connect;
    iris_msg_hdr_t  connect_hdr;

    bool            pending_accept;
    iris_msg_hdr_t  accept_hdr;

    bool            pending_recv;
    iris_msg_hdr_t  recv_hdr;
    uint32_t        recv_max_len;
} net_socket_t;

static net_socket_t g_sockets[MAX_NET_SOCKETS];

static net_socket_t* find_socket(int client_slot, uint32_t sock_id) {
    if (sock_id == 0) return NULL;
    for (int i = 0; i < MAX_NET_SOCKETS; ++i) {
        if (g_sockets[i].in_use && g_sockets[i].sock_id == sock_id &&
            g_sockets[i].owner_client == client_slot) {
            return &g_sockets[i];
        }
    }
    return NULL;
}

static net_socket_t* alloc_socket(int client_slot, uint32_t type) {
    for (int i = 0; i < MAX_NET_SOCKETS; ++i) {
        if (!g_sockets[i].in_use) {
            net_socket_t* s = &g_sockets[i];
            memset(s, 0, sizeof(*s));
            s->in_use       = true;
            s->sock_id      = g_next_sock_id++;
            s->owner_client = client_slot;
            s->type         = type;
            return s;
        }
    }
    return NULL;
}

static void send_simple_reply(int client_slot, const iris_msg_hdr_t* req, zx_status_t st) {
    if (client_slot < 0 || client_slot >= MAX_NET_CLIENTS) return;
    zx_handle_t ch = g_clients[client_slot];
    if (ch == ZX_HANDLE_INVALID) return;
    iris_msg_hdr_t rep;
    iris_msg_hdr_init_reply(&rep, req, st, 0);
    (void)zx_channel_write(ch, 0, &rep, sizeof(rep), NULL, 0);
}

static void free_socket(net_socket_t* s) {
    if (!s || !s->in_use) return;

    if (s->tpcb) {
        tcp_arg(s->tpcb, NULL);
        tcp_recv(s->tpcb, NULL);
        tcp_err(s->tpcb, NULL);
        tcp_accept(s->tpcb, NULL);
        if (tcp_close(s->tpcb) != ERR_OK) {
            tcp_abort(s->tpcb);
        }
        s->tpcb = NULL;
    }
    if (s->upcb) {
        udp_recv(s->upcb, NULL, NULL);
        udp_remove(s->upcb);
        s->upcb = NULL;
    }
    for (int i = 0; i < s->accept_count; ++i) {
        if (s->accept_q[i]) {
            tcp_abort(s->accept_q[i]);
            s->accept_q[i] = NULL;
        }
    }
    for (int i = 0; i < s->udp_count; ++i) {
        free(s->udp_q[i].data);
        s->udp_q[i].data = NULL;
    }
    free(s->rx_buf);
    memset(s, 0, sizeof(*s));
}

static void close_client_sockets(int client_slot) {
    for (int i = 0; i < MAX_NET_SOCKETS; ++i) {
        if (g_sockets[i].in_use && g_sockets[i].owner_client == client_slot) {
            free_socket(&g_sockets[i]);
        }
    }
}

/* ==============================================================================
 * Deferred Socket Reply Fulfillers
 * ============================================================================== */

static void try_fulfill_recv(net_socket_t* s) {
    if (!s || !s->in_use || !s->pending_recv) return;
    zx_handle_t ch = (s->owner_client >= 0 && s->owner_client < MAX_NET_CLIENTS)
                         ? g_clients[s->owner_client] : ZX_HANDLE_INVALID;
    if (ch == ZX_HANDLE_INVALID) {
        s->pending_recv = false;
        return;
    }

    if (s->type == IRIS_SOCK_STREAM) {
        if (s->rx_count > 0) {
            uint32_t take = s->rx_count;
            if (take > s->recv_max_len) take = s->recv_max_len;
            if (take > MAX_IPC_SOCK_CHUNK) take = MAX_IPC_SOCK_CHUNK;

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t) + MAX_IPC_SOCK_CHUNK] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_recv_resp_t* resp = (iris_net_recv_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            uint8_t* dst = rep_buf + sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t);

            for (uint32_t i = 0; i < take; ++i) {
                dst[i] = s->rx_buf[s->rx_head];
                s->rx_head = (s->rx_head + 1u) % TCP_RX_BUF_CAP;
            }
            s->rx_count -= take;
            if (s->tpcb) {
                tcp_recved(s->tpcb, (u16_t)take);
            }

            memset(resp, 0, sizeof(*resp));
            resp->bytes_read = take;
            iris_msg_hdr_init_reply(hdr, &s->recv_hdr, ZX_OK,
                                    (uint32_t)(sizeof(iris_net_recv_resp_t) + take));
            (void)zx_channel_write(ch, 0, rep_buf,
                                   (uint32_t)(sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t) + take),
                                   NULL, 0);
            s->pending_recv = false;
        } else if (s->tcp_eof || s->tcp_error) {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_recv_resp_t* resp = (iris_net_recv_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            memset(resp, 0, sizeof(*resp));
            resp->bytes_read = 0;
            iris_msg_hdr_init_reply(hdr, &s->recv_hdr, s->tcp_error ? ZX_ERR_PEER_CLOSED : ZX_OK,
                                    sizeof(iris_net_recv_resp_t));
            (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            s->pending_recv = false;
        }
    } else if (s->type == IRIS_SOCK_DGRAM && s->udp_count > 0) {
        udp_dgram_t dg = s->udp_q[0];
        for (int i = 0; i + 1 < s->udp_count; ++i) {
            s->udp_q[i] = s->udp_q[i + 1];
        }
        s->udp_count--;

        uint32_t take = dg.len;
        if (take > s->recv_max_len) take = s->recv_max_len;
        if (take > MAX_IPC_SOCK_CHUNK) take = MAX_IPC_SOCK_CHUNK;

        uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t) + MAX_IPC_SOCK_CHUNK] __attribute__((aligned(8)));
        iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
        iris_net_recv_resp_t* resp = (iris_net_recv_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
        uint8_t* dst = rep_buf + sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t);

        if (take > 0 && dg.data) {
            memcpy(dst, dg.data, take);
        }
        free(dg.data);

        memset(resp, 0, sizeof(*resp));
        resp->bytes_read = take;
        resp->src_ipv4   = dg.src_ipv4;
        resp->src_port   = dg.src_port;
        iris_msg_hdr_init_reply(hdr, &s->recv_hdr, ZX_OK,
                                (uint32_t)(sizeof(iris_net_recv_resp_t) + take));
        (void)zx_channel_write(ch, 0, rep_buf,
                               (uint32_t)(sizeof(iris_msg_hdr_t) + sizeof(iris_net_recv_resp_t) + take),
                               NULL, 0);
        s->pending_recv = false;
    }
}

/* Forward declarations for lwIP TCP callbacks */
static err_t on_tcp_recv(void* arg, struct tcp_pcb* tpcb, struct pbuf* p, err_t err);
static void  on_tcp_err(void* arg, err_t err);

static void try_fulfill_accept(net_socket_t* s) {
    if (!s || !s->in_use || !s->pending_accept || s->accept_count <= 0) return;
    zx_handle_t ch = (s->owner_client >= 0 && s->owner_client < MAX_NET_CLIENTS)
                         ? g_clients[s->owner_client] : ZX_HANDLE_INVALID;
    if (ch == ZX_HANDLE_INVALID) {
        s->pending_accept = false;
        return;
    }

    struct tcp_pcb* new_pcb = s->accept_q[0];
    for (int i = 0; i + 1 < s->accept_count; ++i) {
        s->accept_q[i] = s->accept_q[i + 1];
    }
    s->accept_count--;

    /* Allocate a dedicated channel for the accepted socket so it never contends with listener accept() */
    int child_slot = s->owner_client;
    zx_handle_t child_cli = ZX_HANDLE_INVALID;
    for (int i = 1; i < MAX_NET_CLIENTS; ++i) {
        if (g_clients[i] == ZX_HANDLE_INVALID) {
            zx_handle_t srv = ZX_HANDLE_INVALID, cli = ZX_HANDLE_INVALID;
            if (zx_channel_create(0, &srv, &cli) == ZX_OK) {
                g_clients[i] = srv;
                child_slot = i;
                child_cli = cli;
            }
            break;
        }
    }

    net_socket_t* ns = alloc_socket(child_slot, IRIS_SOCK_STREAM);
    if (!ns) {
        if (child_cli != ZX_HANDLE_INVALID) {
            zx_handle_close(child_cli);
            zx_handle_close(g_clients[child_slot]);
            g_clients[child_slot] = ZX_HANDLE_INVALID;
        }
        tcp_abort(new_pcb);
        send_simple_reply(s->owner_client, &s->accept_hdr, ZX_ERR_NO_RESOURCES);
        s->pending_accept = false;
        return;
    }

    ns->tpcb = new_pcb;
    ns->tcp_connected = true;
    ns->rx_buf = (uint8_t*)malloc(TCP_RX_BUF_CAP);
    tcp_arg(new_pcb, ns);
    tcp_recv(new_pcb, on_tcp_recv);
    tcp_err(new_pcb, on_tcp_err);

    uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_addr_resp_t)] __attribute__((aligned(8)));
    iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
    iris_net_addr_resp_t* resp = (iris_net_addr_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
    memset(resp, 0, sizeof(*resp));
    resp->sock_id   = ns->sock_id;
    resp->ipv4_addr = ip_2_ip4(&new_pcb->remote_ip)->addr;
    resp->port      = lwip_htons(new_pcb->remote_port);
    iris_msg_hdr_init_reply(hdr, &s->accept_hdr, ZX_OK, sizeof(*resp));
    uint32_t nh = (child_cli != ZX_HANDLE_INVALID) ? 1u : 0u;
    (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), nh ? &child_cli : NULL, nh);
    s->pending_accept = false;
}

/* ==============================================================================
 * lwIP TCP & UDP Callbacks
 * ============================================================================== */

static err_t on_tcp_connected(void* arg, struct tcp_pcb* tpcb, err_t err) {
    (void)tpcb;
    net_socket_t* s = (net_socket_t*)arg;
    if (!s || !s->in_use) return ERR_OK;

    if (err == ERR_OK) {
        s->tcp_connected = true;
        if (s->pending_connect) {
            send_simple_reply(s->owner_client, &s->connect_hdr, ZX_OK);
            s->pending_connect = false;
        }
    } else {
        s->tcp_error = true;
        if (s->pending_connect) {
            send_simple_reply(s->owner_client, &s->connect_hdr, ZX_ERR_CONNECTION_REFUSED);
            s->pending_connect = false;
        }
    }
    return ERR_OK;
}

static err_t on_tcp_recv(void* arg, struct tcp_pcb* tpcb, struct pbuf* p, err_t err) {
    (void)tpcb;
    net_socket_t* s = (net_socket_t*)arg;
    if (!s || !s->in_use) {
        if (p) pbuf_free(p);
        return ERR_OK;
    }

    if (p == NULL || err != ERR_OK) {
        s->tcp_eof = true;
        try_fulfill_recv(s);
        return ERR_OK;
    }

    if (!s->rx_buf) {
        s->rx_buf = (uint8_t*)malloc(TCP_RX_BUF_CAP);
    }
    if (!s->rx_buf) {
        pbuf_free(p);
        return ERR_MEM;
    }

    if (s->rx_count + p->tot_len > TCP_RX_BUF_CAP) {
        /* Apply TCP backpressure until client drains rx_buf */
        return ERR_MEM;
    }

    for (struct pbuf* q = p; q != NULL; q = q->next) {
        const uint8_t* src = (const uint8_t*)q->payload;
        for (u16_t i = 0; i < q->len; ++i) {
            s->rx_buf[s->rx_tail] = src[i];
            s->rx_tail = (s->rx_tail + 1u) % TCP_RX_BUF_CAP;
        }
        s->rx_count += q->len;
    }
    pbuf_free(p);

    try_fulfill_recv(s);
    return ERR_OK;
}

static void on_tcp_err(void* arg, err_t err) {
    (void)err;
    net_socket_t* s = (net_socket_t*)arg;
    if (!s || !s->in_use) return;

    /* lwIP has already freed tpcb before invoking tcp_err! */
    s->tpcb = NULL;
    s->tcp_error = true;

    if (s->pending_connect) {
        send_simple_reply(s->owner_client, &s->connect_hdr, ZX_ERR_CONNECTION_REFUSED);
        s->pending_connect = false;
    }
    if (s->pending_recv) {
        try_fulfill_recv(s);
    }
}

static err_t on_tcp_accept(void* arg, struct tcp_pcb* newpcb, err_t err) {
    net_socket_t* s = (net_socket_t*)arg;
    if (!s || !s->in_use || err != ERR_OK || !newpcb) {
        return ERR_VAL;
    }
    if (s->accept_count >= TCP_ACCEPT_QUEUE_LEN) {
        tcp_abort(newpcb);
        return ERR_ABRT;
    }
    s->accept_q[s->accept_count++] = newpcb;
    try_fulfill_accept(s);
    return ERR_OK;
}

static void on_udp_recv(void* arg, struct udp_pcb* pcb, struct pbuf* p,
                        const ip_addr_t* addr, u16_t port) {
    (void)pcb;
    net_socket_t* s = (net_socket_t*)arg;
    if (!s || !s->in_use || !p) {
        if (p) pbuf_free(p);
        return;
    }
    if (s->udp_count >= UDP_RX_QUEUE_LEN) {
        pbuf_free(p);
        return;
    }

    uint8_t* copy = (uint8_t*)malloc(p->tot_len ? p->tot_len : 1);
    if (!copy) {
        pbuf_free(p);
        return;
    }
    pbuf_copy_partial(p, copy, p->tot_len, 0);

    udp_dgram_t* dg = &s->udp_q[s->udp_count++];
    dg->data     = copy;
    dg->len      = p->tot_len;
    dg->src_ipv4 = addr ? ip_2_ip4(addr)->addr : 0;
    dg->src_port = lwip_htons(port);
    pbuf_free(p);

    try_fulfill_recv(s);
}

/* ==============================================================================
 * Async DNS Resolution (IRIS_NET_OP_RESOLVE)
 * ============================================================================== */

typedef struct pending_dns {
    bool           in_use;
    int            client_slot;
    iris_msg_hdr_t req_hdr;
} pending_dns_t;

static pending_dns_t g_pending_dns[MAX_PENDING_DNS];

static void on_dns_found(const char* name, const ip_addr_t* ipaddr, void* arg) {
    (void)name;
    pending_dns_t* pd = (pending_dns_t*)arg;
    if (!pd || !pd->in_use) return;

    int slot = pd->client_slot;
    iris_msg_hdr_t req = pd->req_hdr;
    pd->in_use = false;

    if (slot < 0 || slot >= MAX_NET_CLIENTS || g_clients[slot] == ZX_HANDLE_INVALID) {
        return;
    }
    if (ipaddr) {
        uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_resolve_resp_t)] __attribute__((aligned(8)));
        iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
        iris_net_resolve_resp_t* resp = (iris_net_resolve_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
        resp->ipv4_addr = ip_2_ip4(ipaddr)->addr;
        iris_msg_hdr_init_reply(hdr, &req, ZX_OK, sizeof(*resp));
        (void)zx_channel_write(g_clients[slot], 0, rep_buf, sizeof(rep_buf), NULL, 0);
    } else {
        send_simple_reply(slot, &req, ZX_ERR_NOT_FOUND);
    }
}

/* ==============================================================================
 * Async ICMP Ping (IRIS_NET_OP_PING)
 * ============================================================================== */

#define IRIS_PING_ID 0x4952u

static struct raw_pcb* g_ping_pcb = NULL;
static bool            g_ping_active = false;
static int             g_ping_client = -1;
static iris_msg_hdr_t  g_ping_req_hdr;
static uint16_t        g_ping_seq = 0;
static zx_time_t       g_ping_start_ns = 0;
static zx_time_t       g_ping_deadline_ns = 0;

static u8_t on_icmp_raw_recv(void* arg, struct raw_pcb* pcb, struct pbuf* p, const ip_addr_t* addr) {
    (void)arg; (void)pcb; (void)addr;
    if (!g_ping_active || !p || p->tot_len < (PBUF_IP_HLEN + sizeof(struct icmp_echo_hdr))) {
        return 0;
    }

    uint8_t ip_hdr_byte = 0;
    pbuf_copy_partial(p, &ip_hdr_byte, 1, 0);
    uint16_t ip_hlen = (uint16_t)((ip_hdr_byte & 0x0Fu) * 4u);
    if (p->tot_len < ip_hlen + sizeof(struct icmp_echo_hdr)) {
        return 0;
    }

    struct icmp_echo_hdr iecho;
    pbuf_copy_partial(p, &iecho, sizeof(iecho), ip_hlen);
    if (iecho.type == ICMP_ER && iecho.id == lwip_htons(IRIS_PING_ID) &&
        iecho.seqno == lwip_htons(g_ping_seq)) {
        zx_time_t now = zx_clock_get_monotonic();
        uint32_t rtt_us = (now > g_ping_start_ns) ? (uint32_t)((now - g_ping_start_ns) / 1000ULL) : 1u;

        int slot = g_ping_client;
        g_ping_active = false;
        if (slot >= 0 && slot < MAX_NET_CLIENTS && g_clients[slot] != ZX_HANDLE_INVALID) {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_ping_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_ping_resp_t* resp = (iris_net_ping_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            resp->rtt_us = rtt_us;
            resp->seq    = g_ping_seq;
            iris_msg_hdr_init_reply(hdr, &g_ping_req_hdr, ZX_OK, sizeof(*resp));
            (void)zx_channel_write(g_clients[slot], 0, rep_buf, sizeof(rep_buf), NULL, 0);
        }
        pbuf_free(p);
        return 1; /* consumed */
    }
    return 0;
}

static void check_ping_timeout(void) {
    if (g_ping_active && zx_clock_get_monotonic() >= g_ping_deadline_ns) {
        int slot = g_ping_client;
        g_ping_active = false;
        send_simple_reply(slot, &g_ping_req_hdr, ZX_ERR_TIMED_OUT);
    }
}

/* ==============================================================================
 * Client IPC Dispatch
 * ============================================================================== */

static void handle_client_message(int client_slot, const uint8_t* msg_buf, uint32_t ab, bool* out_shutdown) {
    if (ab < sizeof(iris_msg_hdr_t)) return;
    const iris_msg_hdr_t* req = (const iris_msg_hdr_t*)msg_buf;
    if (req->magic != IRIS_IPC_MAGIC) return;

    if (req->protocol == IRIS_PROTO_SYSTEM) {
        if (req->opcode == IRIS_SYS_OP_SHUTDOWN) {
            send_simple_reply(client_slot, req, ZX_OK);
            if (out_shutdown) *out_shutdown = true;
        } else if (req->opcode == IRIS_SYS_OP_PING) {
            iris_msg_hdr_t rep;
            iris_msg_hdr_init(&rep, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_PONG, req->txid, 0);
            (void)zx_channel_write(g_clients[client_slot], 0, &rep, sizeof(rep), NULL, 0);
        }
        return;
    }

    if (req->protocol != IRIS_PROTO_NET) {
        send_simple_reply(client_slot, req, ZX_ERR_NOT_SUPPORTED);
        return;
    }

    const uint8_t* payload = msg_buf + sizeof(iris_msg_hdr_t);
    zx_handle_t ch = g_clients[client_slot];

    switch (req->opcode) {
        case IRIS_NET_OP_OPEN_CLIENT: {
            int free_slot = -1;
            for (int i = 1; i < MAX_NET_CLIENTS; ++i) {
                if (g_clients[i] == ZX_HANDLE_INVALID) {
                    free_slot = i;
                    break;
                }
            }
            if (free_slot < 0) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_RESOURCES);
                return;
            }
            zx_handle_t srv = ZX_HANDLE_INVALID, cli = ZX_HANDLE_INVALID;
            if (zx_channel_create(0, &srv, &cli) != ZX_OK) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_RESOURCES);
                return;
            }
            g_clients[free_slot] = srv;
            iris_msg_hdr_t rep;
            iris_msg_hdr_init_reply(&rep, req, ZX_OK, 0);
            (void)zx_channel_write(ch, 0, &rep, sizeof(rep), &cli, 1);
            return;
        }

        case IRIS_NET_OP_GET_INFO: {
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_info_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_info_t* info = (iris_net_info_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            memset(info, 0, sizeof(*info));
            memcpy(info->mac, g_mac, 6);
            info->link_up    = g_has_nic ? 1u : 0u;
            info->dhcp_bound = g_dhcp_bound ? 1u : 0u;
            if (g_has_nic) {
                info->ipv4_addr = netif_ip4_addr(&g_netif)->addr;
                info->ipv4_mask = netif_ip4_netmask(&g_netif)->addr;
                info->ipv4_gw   = netif_ip4_gw(&g_netif)->addr;
            }
            const ip_addr_t* dns = dns_getserver(0);
            info->ipv4_dns   = dns ? ip_2_ip4(dns)->addr : 0;
            info->rx_packets = g_rx_packets;
            info->tx_packets = g_tx_packets;
            iris_msg_hdr_init_reply(hdr, req, ZX_OK, sizeof(*info));
            (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            return;
        }

        case IRIS_NET_OP_SOCKET: {
            if (req->payload_len < sizeof(iris_net_socket_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_socket_req_t* sreq = (const iris_net_socket_req_t*)payload;
            if (sreq->domain != IRIS_AF_INET ||
                (sreq->type != IRIS_SOCK_STREAM && sreq->type != IRIS_SOCK_DGRAM)) {
                send_simple_reply(client_slot, req, ZX_ERR_NOT_SUPPORTED);
                return;
            }
            net_socket_t* s = alloc_socket(client_slot, sreq->type);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_RESOURCES);
                return;
            }
            if (sreq->type == IRIS_SOCK_STREAM) {
                s->tpcb = tcp_new_ip_type(IPADDR_TYPE_V4);
                if (!s->tpcb) {
                    free_socket(s);
                    send_simple_reply(client_slot, req, ZX_ERR_NO_MEMORY);
                    return;
                }
                s->rx_buf = (uint8_t*)malloc(TCP_RX_BUF_CAP);
                tcp_arg(s->tpcb, s);
                tcp_recv(s->tpcb, on_tcp_recv);
                tcp_err(s->tpcb, on_tcp_err);
            } else {
                s->upcb = udp_new_ip_type(IPADDR_TYPE_V4);
                if (!s->upcb) {
                    free_socket(s);
                    send_simple_reply(client_slot, req, ZX_ERR_NO_MEMORY);
                    return;
                }
                udp_recv(s->upcb, on_udp_recv, s);
            }

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_socket_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_socket_resp_t* resp = (iris_net_socket_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            resp->sock_id = s->sock_id;
            iris_msg_hdr_init_reply(hdr, req, ZX_OK, sizeof(*resp));
            (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            return;
        }

        case IRIS_NET_OP_CLOSE: {
            if (req->payload_len < sizeof(iris_net_sock_ctl_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_sock_ctl_req_t* creq = (const iris_net_sock_ctl_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, creq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            free_socket(s);
            send_simple_reply(client_slot, req, ZX_OK);
            return;
        }

        case IRIS_NET_OP_BIND: {
            if (req->payload_len < sizeof(iris_net_addr_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_addr_req_t* areq = (const iris_net_addr_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, areq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            ip_addr_t ip;
            ip_addr_set_ip4_u32_val(ip, areq->ipv4_addr);
            u16_t port = lwip_ntohs(areq->port);
            err_t err = ERR_VAL;
            if (s->type == IRIS_SOCK_STREAM && s->tpcb) {
                err = tcp_bind(s->tpcb, &ip, port);
            } else if (s->type == IRIS_SOCK_DGRAM && s->upcb) {
                err = udp_bind(s->upcb, &ip, port);
            }
            send_simple_reply(client_slot, req, (err == ERR_OK) ? ZX_OK : ZX_ERR_ALREADY_BOUND);
            return;
        }

        case IRIS_NET_OP_LISTEN: {
            if (req->payload_len < sizeof(iris_net_sock_ctl_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_sock_ctl_req_t* lreq = (const iris_net_sock_ctl_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, lreq->sock_id);
            if (!s || s->type != IRIS_SOCK_STREAM || !s->tpcb) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            u8_t backlog = (lreq->arg > 0 && lreq->arg <= 16u) ? (u8_t)lreq->arg : 8u;
            struct tcp_pcb* lpcb = tcp_listen_with_backlog(s->tpcb, backlog);
            if (!lpcb) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_MEMORY);
                return;
            }
            s->tpcb = lpcb;
            s->tcp_listening = true;
            tcp_arg(lpcb, s);
            tcp_accept(lpcb, on_tcp_accept);
            send_simple_reply(client_slot, req, ZX_OK);
            return;
        }

        case IRIS_NET_OP_ACCEPT: {
            if (req->payload_len < sizeof(iris_net_accept_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_accept_req_t* areq = (const iris_net_accept_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, areq->sock_id);
            if (!s || !s->tcp_listening) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_STATE);
                return;
            }
            s->pending_accept = true;
            s->accept_hdr = *req;
            try_fulfill_accept(s);
            return;
        }

        case IRIS_NET_OP_CONNECT: {
            if (req->payload_len < sizeof(iris_net_addr_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_addr_req_t* creq = (const iris_net_addr_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, creq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            ip_addr_t ip;
            ip_addr_set_ip4_u32_val(ip, creq->ipv4_addr);
            u16_t port = lwip_ntohs(creq->port);

            if (s->type == IRIS_SOCK_STREAM && s->tpcb) {
                err_t err = tcp_connect(s->tpcb, &ip, port, on_tcp_connected);
                if (err != ERR_OK) {
                    send_simple_reply(client_slot, req, ZX_ERR_CONNECTION_REFUSED);
                    return;
                }
                s->pending_connect = true;
                s->connect_hdr = *req;
                return;
            } else if (s->type == IRIS_SOCK_DGRAM && s->upcb) {
                err_t err = udp_connect(s->upcb, &ip, port);
                send_simple_reply(client_slot, req, (err == ERR_OK) ? ZX_OK : ZX_ERR_IO);
                return;
            }
            send_simple_reply(client_slot, req, ZX_ERR_BAD_STATE);
            return;
        }

        case IRIS_NET_OP_SEND: {
            if (req->payload_len < sizeof(iris_net_send_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_send_req_t* sreq = (const iris_net_send_req_t*)payload;
            if (req->payload_len < sizeof(iris_net_send_req_t) + sreq->len) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            net_socket_t* s = find_socket(client_slot, sreq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            const uint8_t* data = payload + sizeof(iris_net_send_req_t);
            uint32_t sent = 0;

            if (s->type == IRIS_SOCK_STREAM) {
                if (!s->tpcb || s->tcp_error) {
                    send_simple_reply(client_slot, req, ZX_ERR_PEER_CLOSED);
                    return;
                }
                u16_t avail = tcp_sndbuf(s->tpcb);
                uint32_t to_send = (sreq->len < avail) ? sreq->len : avail;
                if (to_send > 0) {
                    err_t err = tcp_write(s->tpcb, data, (u16_t)to_send, TCP_WRITE_FLAG_COPY);
                    if (err != ERR_OK) {
                        send_simple_reply(client_slot, req, ZX_ERR_SHOULD_WAIT);
                        return;
                    }
                    (void)tcp_output(s->tpcb);
                    sent = to_send;
                }
            } else if (s->type == IRIS_SOCK_DGRAM && s->upcb) {
                struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)sreq->len, PBUF_RAM);
                if (!p) {
                    send_simple_reply(client_slot, req, ZX_ERR_NO_MEMORY);
                    return;
                }
                pbuf_take(p, data, (u16_t)sreq->len);
                err_t err;
                if (sreq->has_dst) {
                    ip_addr_t dst;
                    ip_addr_set_ip4_u32_val(dst, sreq->dst_ipv4);
                    err = udp_sendto(s->upcb, p, &dst, lwip_ntohs(sreq->dst_port));
                } else {
                    err = udp_send(s->upcb, p);
                }
                pbuf_free(p);
                if (err != ERR_OK) {
                    send_simple_reply(client_slot, req, ZX_ERR_IO);
                    return;
                }
                sent = sreq->len;
            }

            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_send_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_send_resp_t* resp = (iris_net_send_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            resp->bytes_sent = sent;
            iris_msg_hdr_init_reply(hdr, req, ZX_OK, sizeof(*resp));
            (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            return;
        }

        case IRIS_NET_OP_RECV: {
            if (req->payload_len < sizeof(iris_net_recv_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_recv_req_t* rreq = (const iris_net_recv_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, rreq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            s->pending_recv = true;
            s->recv_hdr     = *req;
            s->recv_max_len = rreq->max_len ? rreq->max_len : MAX_IPC_SOCK_CHUNK;
            try_fulfill_recv(s);
            return;
        }

        case IRIS_NET_OP_SHUTDOWN: {
            if (req->payload_len < sizeof(iris_net_sock_ctl_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_sock_ctl_req_t* sreq = (const iris_net_sock_ctl_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, sreq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            if (s->type == IRIS_SOCK_STREAM && s->tpcb) {
                int shut_rx = (sreq->arg == 0 || sreq->arg == 2) ? 1 : 0;
                int shut_tx = (sreq->arg == 1 || sreq->arg == 2) ? 1 : 0;
                (void)tcp_shutdown(s->tpcb, shut_rx, shut_tx);
            }
            send_simple_reply(client_slot, req, ZX_OK);
            return;
        }

        case IRIS_NET_OP_SOCKNAME: {
            if (req->payload_len < sizeof(iris_net_sockname_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_sockname_req_t* nreq = (const iris_net_sockname_req_t*)payload;
            net_socket_t* s = find_socket(client_slot, nreq->sock_id);
            if (!s) {
                send_simple_reply(client_slot, req, ZX_ERR_BAD_HANDLE);
                return;
            }
            uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_addr_resp_t)] __attribute__((aligned(8)));
            iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
            iris_net_addr_resp_t* resp = (iris_net_addr_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
            memset(resp, 0, sizeof(*resp));
            resp->sock_id = s->sock_id;
            if (s->type == IRIS_SOCK_STREAM && s->tpcb) {
                resp->ipv4_addr = nreq->peer ? ip_2_ip4(&s->tpcb->remote_ip)->addr
                                             : ip_2_ip4(&s->tpcb->local_ip)->addr;
                resp->port      = lwip_htons(nreq->peer ? s->tpcb->remote_port : s->tpcb->local_port);
            } else if (s->type == IRIS_SOCK_DGRAM && s->upcb) {
                resp->ipv4_addr = nreq->peer ? ip_2_ip4(&s->upcb->remote_ip)->addr
                                             : ip_2_ip4(&s->upcb->local_ip)->addr;
                resp->port      = lwip_htons(nreq->peer ? s->upcb->remote_port : s->upcb->local_port);
            }
            iris_msg_hdr_init_reply(hdr, req, ZX_OK, sizeof(*resp));
            (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            return;
        }

        case IRIS_NET_OP_RESOLVE: {
            if (req->payload_len < sizeof(iris_net_resolve_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            const iris_net_resolve_req_t* dreq = (const iris_net_resolve_req_t*)payload;
            char host[256];
            memcpy(host, dreq->hostname, sizeof(host) - 1);
            host[sizeof(host) - 1] = '\0';

            pending_dns_t* pd = NULL;
            for (int i = 0; i < MAX_PENDING_DNS; ++i) {
                if (!g_pending_dns[i].in_use) {
                    pd = &g_pending_dns[i];
                    break;
                }
            }
            if (!pd) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_RESOURCES);
                return;
            }
            pd->in_use      = true;
            pd->client_slot = client_slot;
            pd->req_hdr     = *req;

            ip_addr_t resolved;
            err_t err = dns_gethostbyname(host, &resolved, on_dns_found, pd);
            if (err == ERR_OK) {
                pd->in_use = false;
                uint8_t rep_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_resolve_resp_t)] __attribute__((aligned(8)));
                iris_msg_hdr_t* hdr = (iris_msg_hdr_t*)rep_buf;
                iris_net_resolve_resp_t* resp = (iris_net_resolve_resp_t*)(rep_buf + sizeof(iris_msg_hdr_t));
                resp->ipv4_addr = ip_2_ip4(&resolved)->addr;
                iris_msg_hdr_init_reply(hdr, req, ZX_OK, sizeof(*resp));
                (void)zx_channel_write(ch, 0, rep_buf, sizeof(rep_buf), NULL, 0);
            } else if (err != ERR_INPROGRESS) {
                pd->in_use = false;
                send_simple_reply(client_slot, req, ZX_ERR_NOT_FOUND);
            }
            return;
        }

        case IRIS_NET_OP_PING: {
            if (req->payload_len < sizeof(iris_net_ping_req_t)) {
                send_simple_reply(client_slot, req, ZX_ERR_INVALID_ARGS);
                return;
            }
            if (!g_ping_pcb || g_ping_active) {
                send_simple_reply(client_slot, req, ZX_ERR_SHOULD_WAIT);
                return;
            }
            const iris_net_ping_req_t* preq = (const iris_net_ping_req_t*)payload;
            uint32_t timeout_ms = preq->timeout_ms ? preq->timeout_ms : 2000u;

            struct pbuf* p = pbuf_alloc(PBUF_IP, (u16_t)(sizeof(struct icmp_echo_hdr) + 32), PBUF_RAM);
            if (!p) {
                send_simple_reply(client_slot, req, ZX_ERR_NO_MEMORY);
                return;
            }
            struct icmp_echo_hdr* iecho = (struct icmp_echo_hdr*)p->payload;
            ICMPH_TYPE_SET(iecho, ICMP_ECHO);
            ICMPH_CODE_SET(iecho, 0);
            iecho->chksum = 0;
            iecho->id     = lwip_htons(IRIS_PING_ID);
            g_ping_seq++;
            iecho->seqno  = lwip_htons(g_ping_seq);
            uint8_t* data = (uint8_t*)iecho + sizeof(struct icmp_echo_hdr);
            for (int i = 0; i < 32; ++i) data[i] = (uint8_t)(0x41 + (i % 26));
            iecho->chksum = inet_chksum(iecho, (u16_t)p->tot_len);

            ip_addr_t target;
            ip_addr_set_ip4_u32_val(target, preq->ipv4_addr);
            g_ping_active      = true;
            g_ping_client      = client_slot;
            g_ping_req_hdr     = *req;
            g_ping_start_ns    = zx_clock_get_monotonic();
            g_ping_deadline_ns = g_ping_start_ns + ((zx_time_t)timeout_ms * 1000000ULL);

            err_t err = raw_sendto(g_ping_pcb, p, &target);
            pbuf_free(p);
            if (err != ERR_OK) {
                g_ping_active = false;
                send_simple_reply(client_slot, req, ZX_ERR_IO);
            }
            return;
        }

        default:
            send_simple_reply(client_slot, req, ZX_ERR_NOT_SUPPORTED);
            return;
    }
}

/* ==============================================================================
 * Main Event Loop
 * ============================================================================== */

int main(void) {
    for (int i = 0; i < MAX_NET_CLIENTS; ++i) {
        g_clients[i] = ZX_HANDLE_INVALID;
    }

    zx_handle_t server_ch = zx_take_startup_handle(PA_HND(PA_USER0, 0));
    g_drv_ch              = zx_take_startup_handle(PA_HND(PA_USER1, 0));
    if (server_ch == ZX_HANDLE_INVALID) {
        log_status(STATUS_FAIL, "iris_netstack", "Missing primary IPC server channel (PA_USER0).");
        return 1;
    }
    g_clients[0] = server_ch;

    /* 1. Initialize lwIP 2.2.0 core (NO_SYS=1) */
    lwip_init();

    /* 2. Query virtio_net hardware info and bring up primary Ethernet interface + DHCP */
    if (g_drv_ch != ZX_HANDLE_INVALID && query_virtio_net_info()) {
        ip4_addr_t ip, mask, gw;
        ip4_addr_set_zero(&ip);
        ip4_addr_set_zero(&mask);
        ip4_addr_set_zero(&gw);

        netif_add(&g_netif, &ip, &mask, &gw, NULL, iris_netif_init_cb, ethernet_input);
        netif_set_default(&g_netif);
        netif_set_status_callback(&g_netif, iris_netif_status_cb);
        netif_set_up(&g_netif);
        netif_set_link_up(&g_netif);
        dhcp_start(&g_netif);
        g_has_nic = true;

        log_status(STATUS_OKAY, "iris_netstack",
                   "lwIP 2.2.0 stack online (en0 MAC %02x:%02x:%02x:%02x:%02x:%02x, DHCP started).",
                   g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5]);
    } else {
        log_status(STATUS_WARN, "iris_netstack",
                   "lwIP 2.2.0 stack online in loopback-only mode (no virtio_net NIC).");
    }

    /* 3. Initialize raw ICMP PCB for IRIS_NET_OP_PING */
    g_ping_pcb = raw_new(IP_PROTO_ICMP);
    if (g_ping_pcb) {
        raw_recv(g_ping_pcb, on_icmp_raw_recv, NULL);
        raw_bind(g_ping_pcb, IP_ADDR_ANY);
    }

    /* 4. Main event-driven supervision loop */
    uint8_t msg_buf[sizeof(iris_msg_hdr_t) + sizeof(iris_net_send_req_t) + MAX_IPC_SOCK_CHUNK + 64] __attribute__((aligned(8)));
    bool shutdown = false;

    while (!shutdown) {
        /* Pump lwIP timers, loopback interface, and ping timeouts */
        sys_check_timeouts();
        netif_poll_all();
        check_ping_timeout();
        drain_driver_rx();

        zx_wait_item_t items[MAX_NET_CLIENTS + 1];
        int item_map[MAX_NET_CLIENTS + 1]; /* -1 = driver channel, >= 0 = client slot */
        uint32_t count = 0;

        if (g_drv_ch != ZX_HANDLE_INVALID) {
            items[count].handle  = g_drv_ch;
            items[count].waitfor = ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED;
            items[count].pending = 0;
            item_map[count]      = -1;
            count++;
        }
        for (int i = 0; i < MAX_NET_CLIENTS; ++i) {
            if (g_clients[i] != ZX_HANDLE_INVALID) {
                items[count].handle  = g_clients[i];
                items[count].waitfor = ZX_CHANNEL_READABLE | ZX_CHANNEL_PEER_CLOSED;
                items[count].pending = 0;
                item_map[count]      = i;
                count++;
            }
        }
        if (count == 0) break;

        /* Wait up to 10 ms so lwIP timers stay crisp without burning CPU */
        zx_status_t wst = zx_object_wait_many(items, count, zx_deadline_after(ZX_MSEC(10)));
        if (wst != ZX_OK && wst != ZX_ERR_TIMED_OUT) {
            break;
        }
        if (wst == ZX_ERR_TIMED_OUT) {
            continue;
        }

        for (uint32_t idx = 0; idx < count; ++idx) {
            if (items[idx].pending == 0) continue;

            int slot = item_map[idx];
            if (slot == -1) {
                if (items[idx].pending & ZX_CHANNEL_READABLE) {
                    drain_driver_rx();
                } else if (items[idx].pending & ZX_CHANNEL_PEER_CLOSED) {
                    zx_handle_close(g_drv_ch);
                    g_drv_ch = ZX_HANDLE_INVALID;
                    g_has_nic = false;
                }
                continue;
            }

            if (items[idx].pending & ZX_CHANNEL_READABLE) {
                for (;;) {
                    uint32_t ab = 0, ah = 0;
                    zx_handle_t dummy_hnds[4];
                    zx_status_t rst = zx_channel_read(g_clients[slot], 0, msg_buf, dummy_hnds,
                                                      sizeof(msg_buf), 4, &ab, &ah);
                    for (uint32_t hi = 0; hi < ah && hi < 4u; ++hi) {
                        if (dummy_hnds[hi] != ZX_HANDLE_INVALID) zx_handle_close(dummy_hnds[hi]);
                    }
                    if (rst == ZX_ERR_SHOULD_WAIT) break;
                    if (rst != ZX_OK) {
                        close_client_sockets(slot);
                        zx_handle_close(g_clients[slot]);
                        g_clients[slot] = ZX_HANDLE_INVALID;
                        if (slot == 0) shutdown = true;
                        break;
                    }
                    handle_client_message(slot, msg_buf, ab, &shutdown);
                    if (shutdown) break;
                }
            } else if (items[idx].pending & ZX_CHANNEL_PEER_CLOSED) {
                close_client_sockets(slot);
                zx_handle_close(g_clients[slot]);
                g_clients[slot] = ZX_HANDLE_INVALID;
                if (slot == 0) shutdown = true;
            }
        }
    }

    for (int i = 0; i < MAX_NET_SOCKETS; ++i) {
        if (g_sockets[i].in_use) free_socket(&g_sockets[i]);
    }
    if (g_ping_pcb) {
        raw_remove(g_ping_pcb);
        g_ping_pcb = NULL;
    }
    if (g_drv_ch != ZX_HANDLE_INVALID) {
        iris_msg_hdr_t sreq;
        iris_msg_hdr_init(&sreq, IRIS_PROTO_SYSTEM, IRIS_SYS_OP_SHUTDOWN, 999, 0);
        (void)zx_channel_write(g_drv_ch, 0, &sreq, sizeof(sreq), NULL, 0);
        zx_handle_close(g_drv_ch);
        g_drv_ch = ZX_HANDLE_INVALID;
    }
    for (int i = 0; i < MAX_NET_CLIENTS; ++i) {
        if (g_clients[i] != ZX_HANDLE_INVALID) {
            zx_handle_close(g_clients[i]);
            g_clients[i] = ZX_HANDLE_INVALID;
        }
    }
    return 0;
}
