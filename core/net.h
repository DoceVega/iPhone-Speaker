/* Receiver-side UDP: says hello to the PC, keeps the link busy, feeds the jitter buffer. */
#ifndef PS_NET_H
#define PS_NET_H
#include "receiver.h"

typedef struct ps_net ps_net;
/* keepalive_ms: how often to ping the PC. Returns NULL if the address is invalid. */
ps_net *ps_net_start(ps_receiver *r, const char *pc_ip, int keepalive_ms);
void ps_net_stop(ps_net *n);
float ps_net_rtt_ms(ps_net *n);   /* -1 until the PC has answered */
#endif
