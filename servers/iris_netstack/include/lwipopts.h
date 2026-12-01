/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/iris_netstack/include/lwipopts.h
 * Purpose: lwIP 2.2.0 compile-time configuration for Ring 3 iris_netstack.
 *          Single-threaded event-driven core (NO_SYS=1) with IPv4, ARP, ICMP,
 *          UDP, TCP, DHCP, DNS, and Raw ICMP ping support.
 *
 * Licensing: MIT License. Permissive Zone 1 server header.
 */

#ifndef IRIS_LWIPOPTS_H_
#define IRIS_LWIPOPTS_H_

/* Event-driven single-threaded core (driven by zx_object_wait_many) */
#define NO_SYS                          1
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0
#define SYS_LIGHTWEIGHT_PROT            0

/* Memory & buffer tuning (generous for high-throughput desktop/server workloads) */
#define MEM_ALIGNMENT                   8
#define MEM_SIZE                        (512 * 1024)
#define MEMP_NUM_PBUF                   64
#define MEMP_NUM_RAW_PCB                8
#define MEMP_NUM_UDP_PCB                32
#define MEMP_NUM_TCP_PCB                64
#define MEMP_NUM_TCP_PCB_LISTEN         16
#define MEMP_NUM_TCP_SEG                128
#define MEMP_NUM_SYS_TIMEOUT            32
#define PBUF_POOL_SIZE                  128
#define PBUF_POOL_BUFSIZE               1600

/* Core protocols */
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ICMP                       1
#define LWIP_RAW                        1
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_DHCP                       1
#define LWIP_DNS                        1
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_CHECKSUM_CTRL_PER_NETIF    0

/* TCP tuning */
#define TCP_MSS                         1460
#define TCP_WND                         (32 * TCP_MSS)
#define TCP_SND_BUF                     (32 * TCP_MSS)
#define TCP_SND_QUEUELEN                ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))
#define LWIP_TCP_KEEPALIVE              1

/* Loopback interface (127.0.0.1) */
#define LWIP_HAVE_LOOPIF                1
#define LWIP_NETIF_LOOPBACK             1
#define LWIP_LOOPBACK_MAX_PBUFS         32

/* Statistics & debugging (keep silent in production builds) */
#define LWIP_STATS                      0
#define LWIP_DEBUG                      0

#endif /* IRIS_LWIPOPTS_H_ */
