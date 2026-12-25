/*
 * Network bring-up: runs in its own thread (created from main.c
 * after sched_init, since it needs the scheduler and the tcpip
 * thread).  Sequence: tcpip_init -> netif_add(e1000) via netifapi
 * -> default/up -> status callback -> DHCP start -> e1000 RX poll
 * thread -> UDP echo server thread (port 7001).
 */

#include <net/goos_net.h>
#include <drivers/e1000.h>
#include <drivers/virtio_net.h>
#include <sched.h>
#include <arch.h>
#include <string.h>
#include <stdio.h>

#include <lwip/tcpip.h>
#include <lwip/netifapi.h>
#include <lwip/dhcp.h>
#include <lwip/ip4_addr.h>
#include <lwip/sockets.h>
#include <netif/ethernet.h>

static void net_status_cb(struct netif *n) {
    if (n == 0 || ip4_addr_isany(netif_ip4_addr(n))) {
        return;
    }
    printf("net: %c%c0 address %s netmask %s gateway %s\n",
           n->name[0], n->name[1], ip4addr_ntoa(netif_ip4_addr(n)),
           ip4addr_ntoa(netif_ip4_netmask(n)), ip4addr_ntoa(netif_ip4_gw(n)));
}

static void udp_echo_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        printf("net: UDP echo socket failed\n");
        return;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(7001);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        printf("net: UDP echo bind failed\n");
        return;
    }
    printf("net: UDP echo listening on port 7001\n");
    static u8 buf[1600];
    for (;;) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&src,
                         &slen);
        if (n > 0) {
            (void)sendto(fd, buf, (size_t)n, 0, (struct sockaddr *)&src, slen);
        }
    }
}

static void netinit_thread(void *arg) {
    (void)arg;
    tcpip_init(0, 0);

    /* Prefer the e1000, fall back to virtio-net. */
    struct e1000_dev *e1000nic = e1000_probe_first();
    struct vnet_dev *vnic = (e1000nic == 0) ? vnet_probe_first() : 0;
    if (e1000nic == 0 && vnic == 0) {
        printf("net: no Ethernet controller found, networking disabled\n");
        thread_exit();
    }
    void *nic_priv;
    struct netif *netif;
    netif_init_fn init_fn;
    if (e1000nic != 0) {
        nic_priv = e1000nic;
        netif = e1000_netif_of(e1000nic);
        init_fn = e1000_netif_init;
    } else {
        nic_priv = vnic;
        netif = vnet_netif_of(vnic);
        init_fn = vnet_netif_init;
    }

    err_t err = netifapi_netif_add(netif, IP4_ADDR_ANY, IP4_ADDR_ANY,
                                   IP4_ADDR_ANY, nic_priv, init_fn,
                                   ethernet_input);
    if (err != ERR_OK) {
        printf("net: netif_add failed (%d)\n", (int)err);
        thread_exit();
    }
    netifapi_netif_set_default(netif);
    netifapi_netif_set_up(netif);
    LOCK_TCPIP_CORE();
    netif_set_status_callback(netif, net_status_cb);
    UNLOCK_TCPIP_CORE();

    err = netifapi_dhcp_start(netif);
    if (err != ERR_OK) {
        printf("net: DHCP start failed (%d), no address yet\n", (int)err);
    } else {
        printf("net: DHCP started (QEMU user-net usually grants 10.0.2.15)\n");
    }

    if (e1000nic != 0) {
        e1000_start_rx(e1000nic);
    } else {
        vnet_start_rx(vnic);
    }
    thread_create("udpecho", udp_echo_thread, 0, KSTACK_SIZE, true);
    printf("net: init done\n");
    thread_exit();
}

void net_after_sched_init(void) {
    thread_create("netinit", netinit_thread, 0, KSTACK_SIZE, true);
}
