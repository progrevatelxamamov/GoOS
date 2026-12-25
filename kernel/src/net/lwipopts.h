/*
 * lwIP options for GoOS: threaded stack (NO_SYS=0) on top of the
 * scheduler-backed sys_arch port, TCP/UDP/RAW/DHCP/DNS, sockets and
 * netconn APIs, software checksums, stats off.
 */
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* Threaded mode: core runs in the tcpip thread. */
#define NO_SYS 0
#define SYS_LIGHTWEIGHT_PROT 1
#define LWIP_COMPAT_MUTEX 0
#define LWIP_TCPIP_CORE_LOCKING 1

/* Memory: lwIP's own heap (mem.c) inside a static BSS arena. */
#define MEM_LIBC_MALLOC 0
#define MEM_SIZE (256 * 1024)
#define MEM_ALIGNMENT 8

/* Pools. */
#define MEMP_NUM_PBUF 32
#define PBUF_POOL_SIZE 32
#define PBUF_POOL_BUFSIZE 1536
#define MEMP_NUM_UDP_PCB 8
#define MEMP_NUM_TCP_PCB 8
#define MEMP_NUM_TCP_SEG 32
#define MEMP_NUM_SYS_TIMEOUT 16
#define MEMP_NUM_NETBUF 8
#define MEMP_NUM_NETCONN 8
#define MEMP_NUM_TCPIP_MSG_API 8
#define MEMP_NUM_TCPIP_MSG_INPKT 16

/* TCP tuning. */
#define TCP_MSS 1460
#define TCP_WND 8192
#define TCP_SND_BUF 8192

/* IPv4 features. */
#define LWIP_ARP 1
#define ARP_TABLE_SIZE 10
#define ARP_MAXAGE 300
#define IP_FORWARD 0
#define IP_REASSEMBLY 1
#define IP_FRAG 1
#define LWIP_ICMP 1
#define LWIP_DHCP 1
#define DHCP_DOES_ARP_CHECK 0

/* Transports and APIs. */
#define LWIP_UDP 1
#define LWIP_TCP 1
#define LWIP_RAW 1
#define LWIP_NETIF_API 1
#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_NETIF_LINK_CALLBACK 1
#define LWIP_NETCONN 1
#define LWIP_SOCKET 1
#define LWIP_DNS 1
#define DNS_MAX_SERVERS 2

/* tcpip thread mailbox. */
#define TCPIP_MBOX_SIZE 32
#define TCPIP_THREAD_NAME "tcpip"

/* Diagnostics off; asserts stay on (cc.h LWIP_PLATFORM_ASSERT). */
#define LWIP_STATS 0
#define LWIP_DEBUG 0

#endif /* LWIPOPTS_H */
