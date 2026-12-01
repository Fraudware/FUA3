/* Minimal UPnP Internet Gateway client: lets a host open its one co-op UDP port on the home router while hosting.
   Used by the game (net_room.c, while a room is open) and the launcher (Online window: "Find my address").
   Talks only to the router that answers on the local network (SSDP 239.255.255.250:1900, then plain HTTP to that
   router's LAN address). Everything the router sends is bounded and parsed as text; nothing is executed. Windows only. */
#pragma once

typedef struct {
  char host[64];        /* router LAN address (dotted IPv4) */
  int  port;            /* router HTTP port */
  char control[256];    /* control path of WANIPConnection / WANPPPConnection */
  char service[128];     /* its service type */
  char local_ip[64];    /* this PC's address towards the router */
} UpnpIgd;

/* 0 = found a router that offers port mapping */
int upnp_find(UpnpIgd* g, int timeout_ms);
/* 0 = ok; out receives the router's internet address (dotted IPv4) */
int upnp_external_ip(const UpnpIgd* g, char* out, int cap);
/* open / close UDP port (same number outside and inside) to this PC. 0 = ok */
int upnp_add_udp(const UpnpIgd* g, int port, const char* description);
int upnp_delete_udp(const UpnpIgd* g, int port);
/* 1 if a dotted IPv4 address is private / shared (10/8, 172.16/12, 192.168/16, 100.64/10, 169.254/16, 127/8):
   a router reporting one of these is itself behind another router (carrier-grade NAT), so friends can't reach it */
int upnp_ip_is_private(const char* ip);
