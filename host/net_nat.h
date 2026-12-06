#ifndef SWIFTVM_NET_NAT_H
#define SWIFTVM_NET_NAT_H

#include <stdint.h>

#include "machine.h"
#include "virtio_net.h"

typedef struct SvmNetNat SvmNetNat;

/* Creates a zero-dependency user-mode NAT backend (ARP, DHCP, ICMP, UDP/DNS, TCP)
   on 10.0.2.0/24 (guest 10.0.2.15, gateway 10.0.2.2, DNS 10.0.2.3) attached to `nic`. */
SvmNetNat *svm_net_nat_create(HvMachine *m, HvVirtioNet *nic);

/* Called from board_tick (under hv_dev_lock) to deliver queued RX Ethernet frames to guest. */
void svm_net_nat_deliver(void *opaque);

/* Stops the host I/O thread, closes all sockets, and frees the NAT instance. */
void svm_net_nat_destroy(SvmNetNat *nat);

#endif
