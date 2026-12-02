#pragma once

#include "lwip/err.h"

struct pbuf;
struct netif;

#ifdef __cplusplus
extern "C" {
#endif

err_t mradio_tunnel_input(struct pbuf *packet, struct netif *radio);

#ifdef __cplusplus
}
#endif

#define LWIP_HOOK_UNKNOWN_ETH_PROTOCOL(packet, radio) mradio_tunnel_input(packet, radio)
