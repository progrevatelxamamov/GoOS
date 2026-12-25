/* Network bring-up glue: starts the lwIP netinit thread that runs
 * tcpip_init, attaches the e1000 netif, starts DHCP and the RX poll
 * thread.  Called from main.c after sched_init(). */
#ifndef GOOS_NET_GOOS_NET_H
#define GOOS_NET_GOOS_NET_H

void net_after_sched_init(void);

#endif /* GOOS_NET_GOOS_NET_H */
