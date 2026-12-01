/* Secure channel for PC multiplayer (outputs/MUA3-Multiplayer-Security-Plan.md).
   Windows CNG only: X25519, HKDF-SHA256 (from HMAC-SHA256), PBKDF2-SHA256, AES-256-GCM. No sockets here: callers move
   the bytes. Every function checks sizes before reading, and nothing received is trusted until it authenticates. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define NS_PUB 64            /* X25519 public key as CNG exports it (X then Y) */
#define NS_ROOM 16           /* room ID: random, chosen by the host */
#define NS_HELLO_LEN (6 + NS_ROOM + NS_PUB + 16)
#define NS_REPLY_LEN (6 + NS_PUB + NS_PUB + 16 + 32)
#define NS_FINISH_LEN (6 + 32)
#define NS_HDR 11            /* 'M', version, type, 8-byte sequence */
#define NS_TAG 16
#define NS_MAX_PAYLOAD 1400  /* fits a typical internet packet */
#define NS_MAX_PACKET (NS_HDR + NS_MAX_PAYLOAD + NS_TAG)

enum { NS_OK = 0, NS_ERR_CRYPTO = -1, NS_ERR_FORMAT = -2, NS_ERR_AUTH = -3, NS_ERR_REPLAY = -4, NS_ERR_SIZE = -5, NS_ERR_STATE = -6, NS_ERR_PIN = -7 };

typedef struct { void* priv; uint8_t pub[NS_PUB]; } NsKeyPair;
typedef struct {
  void* tx; void* rx;              /* AES-GCM keys */
  uint8_t dir_tx[4], dir_rx[4];
  uint64_t seq_tx, rx_max, rx_bits; int rx_any, ready;
} NsSession;
typedef struct { NsKeyPair eph; uint8_t room[NS_ROOM], pwkey[32], hello[NS_HELLO_LEN], pin[NS_PUB]; int pinned, state; } NsClientHs;
typedef struct { uint8_t transcript[32], conf_c[32], keys[64], hconf[32]; int state; } NsHostHs;
typedef struct { double tokens, rate, burst; uint64_t last_ms; } NsBucket;

int  ns_init(void);
int  ns_random(void* out, size_t n);
int  ns_keypair_new(NsKeyPair* k);
void ns_keypair_free(NsKeyPair* k);
/* The room's password key. Empty password for public rooms (then the joiner must pin the host key). */
int  ns_password_key(const char* password, const uint8_t room[NS_ROOM], uint8_t out[32]);

/* client: hello -> (host reply) -> finish + ready session. pin = host's public key from a listing, or NULL */
int  ns_client_hello(NsClientHs* hs, const uint8_t room[NS_ROOM], const uint8_t pwkey[32], const uint8_t* pin, uint8_t out[NS_HELLO_LEN]);
int  ns_client_finish(NsClientHs* hs, const uint8_t* reply, size_t n, uint8_t out[NS_FINISH_LEN], NsSession* s);
/* host: (hello) -> reply; (finish) -> ready session. A wrong password or a forged key fails here, before any game data. */
int  ns_host_reply(const NsKeyPair* host, const uint8_t room[NS_ROOM], const uint8_t pwkey[32], const uint8_t* hello, size_t n, NsHostHs* hs, uint8_t out[NS_REPLY_LEN]);
int  ns_host_accept(NsHostHs* hs, const uint8_t* finish, size_t n, NsSession* s);
void ns_session_free(NsSession* s);

/* packets: returns the output length, or a negative NS_ERR */
int  ns_seal(NsSession* s, const uint8_t* payload, size_t n, uint8_t* out, size_t cap);
int  ns_open(NsSession* s, const uint8_t* pkt, size_t n, uint8_t* out, size_t cap);

/* simple token bucket for rate limits */
void ns_bucket_init(NsBucket* b, double rate_per_s, double burst, uint64_t now_ms);
int  ns_bucket_take(NsBucket* b, double cost, uint64_t now_ms);
