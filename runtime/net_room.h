/* PC rooms for the game's LOCAL mode (security plan: outputs/MUA3-Multiplayer-Security-Plan.md).
   Star layout: joiners talk only to the host. Every packet after the room probe goes through net_secure.
   Step 3: rooms on this PC, the home network (broadcast search) and the internet (FUA3.ini online_join = the host's
   address; the host's router port opened by UPnP while hosting). UDP ports online_port..+7 (default NR_PORT0).
   Layouts follow switchbrew libnx ldn.h. */
#pragma once
#include <stdint.h>

#define NR_INFO 0x480          /* LdnNetworkInfo */
#define NR_MAX_NODES 8
#define NR_MAX_SCAN 8
#define NR_PORT0 39100

typedef struct {
  uint8_t intent[0x10];        /* LdnIntentId from the game's network config */
  uint16_t channel; uint8_t node_max; uint16_t version;
  uint16_t security_mode;
  char nick[0x20];
} NrHostConfig;

int  nr_init(void);
/* host */
int  nr_host_start(const NrHostConfig* cfg, const uint8_t* adv, uint32_t adv_size);
void nr_host_set_adv(const uint8_t* adv, uint32_t adv_size);
void nr_host_set_accept(int accept);
/* joiner: filter = the game's LdnScanFilter (0x60) or NULL; fills up to max NetworkInfo entries, returns the count */
int  nr_scan(const uint8_t* filter, uint8_t (*out)[NR_INFO], int max);
int  nr_connect(const uint8_t info[NR_INFO], const char nick[0x20], uint16_t version);
void nr_stop(void);            /* leave or close, whichever applies */
/* both */
int  nr_get_info(uint8_t out[NR_INFO]);          /* 0 when in a room */
int  nr_take_updates(uint8_t out[NR_MAX_NODES]); /* LdnNodeLatestUpdate state_change per node: 1 joined, 2 left; cleared */
int  nr_my_node(void);                           /* -1 when not in a room */
int  nr_lost(void);                              /* joiner: host gone or kicked us */
void nr_set_notify(void (*fn)(void*), void* arg);
/* game data between room members (virtual UDP). dst_node 0xFF = everyone else. Returns 0, or -1 if not in a room / too big.
   The handler runs on the network thread; it must not call back into nr_*. */
#define NR_DATA_MAX (1400 - 7)
int  nr_send(int dst_node, uint16_t src_port, uint16_t dst_port, const uint8_t* data, uint32_t len);
void nr_set_data_handler(void (*fn)(int src_node, uint16_t src_port, uint16_t dst_port, const uint8_t* data, uint32_t len));
