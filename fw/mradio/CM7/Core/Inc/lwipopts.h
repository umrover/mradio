#pragma once

// Morse's options, plus what the Infineon Wi-Fi glue needs on top
#include_next "lwipopts.h"

#define LWIP_NETIF_API 1
#define LWIP_NETIF_REMOVE_CALLBACK 1

#define LWIP_HOOK_FILENAME "lwip_hooks.h"

// room in front of each frame for the WHD bus headers, checked in wifi_radio.cpp
#define PBUF_LINK_ENCAPSULATION_HLEN 32

// control, the link test floods and relay, the Wi-Fi DHCP server, and spares
#undef MEMP_NUM_UDP_PCB
#define MEMP_NUM_UDP_PCB 9
