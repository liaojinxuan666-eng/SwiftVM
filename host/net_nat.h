#ifndef SWIFTVM_NET_NAT_H
#define SWIFTVM_NET_NAT_H

#include <stdint.h>

#include "machine.h"
#include "virtio_net.h"

typedef struct SvmNetNat SvmNetNat;

/* Creates a zero-dependency user-mode NAT backend (ARP, RFC 2131 DHCP, ICMP,
   host-native async DNS proxy, UDP, and reliable TCP with retransmit/flow-control)
   on 10.0.2.0/24 (guest 10.0.2.15, gateway 10.0.2.2, DNS 10.0.2.3) attached to `nic`. */
SvmNetNat *svm_net_nat_create(HvMachine *m, HvVirtioNet *nic);

/* Called from board_tick or virtio-net notify (under hv_dev_lock) to deliver queued RX frames. */
void svm_net_nat_deliver(void *opaque);

/* Stops the host I/O thread, closes all sockets, and frees the NAT instance. */
void svm_net_nat_destroy(SvmNetNat *nat);

#endif
