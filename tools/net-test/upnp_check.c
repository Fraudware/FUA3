#include <stdio.h>
#include "net_upnp.h"
int main(void){ UpnpIgd g; if(upnp_find(&g,3000)){ puts("router: no UPnP answer"); return 0; }
 char ip[64]; printf("router: UPnP found (%s)\n", g.service);
 if(upnp_external_ip(&g,ip,sizeof ip)) puts("external address: not given"); else printf("external address: %s\n", upnp_ip_is_private(ip)? "PRIVATE (carrier-grade NAT)" : "public (friends can reach a room here)"); return 0; }
