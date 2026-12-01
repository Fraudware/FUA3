/* Secure channel for PC multiplayer: see net_secure.h and outputs/MUA3-Multiplayer-Security-Plan.md.
   Handshake (3 messages, before any game data):
     HELLO  client -> host : 'M',1,1, pad x3, room, client ephemeral public, client random
     REPLY  host -> client : 'M',1,2, pad x3, host ephemeral public, host session public, host random, host confirm
     FINISH client -> host : 'M',1,3, pad x3, client confirm
   T = SHA-256(HELLO || REPLY without its confirm). Shared secrets: DH(client eph, host eph), DH(client eph, host session).
   PRK = HMAC(T, ss1 || ss2 || password key); 128 bytes from HKDF-Expand(PRK, "MUA3 v1 keys"):
   client->host key, host->client key, host confirm key, client confirm key.
   Host confirm = HMAC(kh, T); client confirm = HMAC(kc, T || host confirm). Each side checks the other's in constant time.
   Note: a recorded handshake lets someone try passwords offline (CNG offers no PAKE); PBKDF2's 200k rounds slow that,
   and strong room passwords matter. Public rooms pin the host's session key from the signed listing instead. */
#include <windows.h>
#include <bcrypt.h>
#include <string.h>
#include "net_secure.h"

#ifndef BCRYPT_ECDH_ALGORITHM
#define BCRYPT_ECDH_ALGORITHM L"ECDH"
#endif
#ifndef BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC
#define BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC 0x504B4345
#endif
#ifndef BCRYPT_ECC_CURVE_NAME
#define BCRYPT_ECC_CURVE_NAME L"ECCCurveName"
#endif
#ifndef BCRYPT_ECC_CURVE_25519
#define BCRYPT_ECC_CURVE_25519 L"curve25519"
#endif
#ifndef BCRYPT_KDF_RAW_SECRET
#define BCRYPT_KDF_RAW_SECRET L"TRUNCATE"
#endif
#define OK(x) (BCRYPT_SUCCESS(x))
#define PBKDF2_ROUNDS 200000

static BCRYPT_ALG_HANDLE g_ecdh, g_sha, g_hmac, g_aes;

int ns_init(void){
  if(g_aes) return NS_OK;
  if(!OK(BCryptOpenAlgorithmProvider(&g_ecdh,BCRYPT_ECDH_ALGORITHM,NULL,0))) return NS_ERR_CRYPTO;
  if(!OK(BCryptSetProperty(g_ecdh,BCRYPT_ECC_CURVE_NAME,(PUCHAR)BCRYPT_ECC_CURVE_25519,sizeof(BCRYPT_ECC_CURVE_25519),0))) return NS_ERR_CRYPTO;
  if(!OK(BCryptOpenAlgorithmProvider(&g_sha,BCRYPT_SHA256_ALGORITHM,NULL,0))) return NS_ERR_CRYPTO;
  if(!OK(BCryptOpenAlgorithmProvider(&g_hmac,BCRYPT_SHA256_ALGORITHM,NULL,BCRYPT_ALG_HANDLE_HMAC_FLAG))) return NS_ERR_CRYPTO;
  BCRYPT_ALG_HANDLE aes;
  if(!OK(BCryptOpenAlgorithmProvider(&aes,BCRYPT_AES_ALGORITHM,NULL,0))) return NS_ERR_CRYPTO;
  if(!OK(BCryptSetProperty(aes,BCRYPT_CHAINING_MODE,(PUCHAR)BCRYPT_CHAIN_MODE_GCM,sizeof(BCRYPT_CHAIN_MODE_GCM),0))) return NS_ERR_CRYPTO;
  g_aes=aes; return NS_OK; }

int ns_random(void* out, size_t n){ return OK(BCryptGenRandom(NULL,out,(ULONG)n,BCRYPT_USE_SYSTEM_PREFERRED_RNG))? NS_OK : NS_ERR_CRYPTO; }

static void wipe(void* p, size_t n){ SecureZeroMemory(p,n); }
static int same(const uint8_t* a, const uint8_t* b, size_t n){ uint8_t d=0; for(size_t i=0;i<n;i++) d|=a[i]^b[i]; return d==0; }

static int sha256(const void* a, size_t an, const void* b, size_t bn, uint8_t out[32]){
  BCRYPT_HASH_HANDLE h; if(!OK(BCryptCreateHash(g_sha,&h,NULL,0,NULL,0,0))) return NS_ERR_CRYPTO;
  int r= OK(BCryptHashData(h,(PUCHAR)a,(ULONG)an,0)) && (!bn || OK(BCryptHashData(h,(PUCHAR)b,(ULONG)bn,0))) && OK(BCryptFinishHash(h,out,32,0));
  BCryptDestroyHash(h); return r? NS_OK : NS_ERR_CRYPTO; }
static int hmac(const uint8_t* key, size_t kn, const void* a, size_t an, const void* b, size_t bn, uint8_t out[32]){
  BCRYPT_HASH_HANDLE h; if(!OK(BCryptCreateHash(g_hmac,&h,NULL,0,(PUCHAR)key,(ULONG)kn,0))) return NS_ERR_CRYPTO;
  int r= OK(BCryptHashData(h,(PUCHAR)a,(ULONG)an,0)) && (!bn || OK(BCryptHashData(h,(PUCHAR)b,(ULONG)bn,0))) && OK(BCryptFinishHash(h,out,32,0));
  BCryptDestroyHash(h); return r? NS_OK : NS_ERR_CRYPTO; }
/* HKDF-Expand (RFC 5869) */
static int hkdf_expand(const uint8_t prk[32], const char* info, uint8_t* out, size_t n){
  uint8_t t[32], blk[32+64+1]; size_t tl=0, done=0, il=strlen(info); uint8_t c=1;
  if(il>64) return NS_ERR_FORMAT;
  while(done<n){ size_t bl=0; memcpy(blk,t,tl); bl=tl; memcpy(blk+bl,info,il); bl+=il; blk[bl++]=c++;
    if(hmac(prk,32,blk,bl,NULL,0,t)) return NS_ERR_CRYPTO;
    tl=32;
    size_t take= n-done<32? n-done : 32; memcpy(out+done,t,take); done+=take; }
  wipe(t,sizeof t); wipe(blk,sizeof blk); return NS_OK; }

int ns_keypair_new(NsKeyPair* k){
  BCRYPT_KEY_HANDLE h; memset(k,0,sizeof *k);
  if(ns_init()) return NS_ERR_CRYPTO;
  if(!OK(BCryptGenerateKeyPair(g_ecdh,&h,255,0)) || !OK(BCryptFinalizeKeyPair(h,0))) return NS_ERR_CRYPTO;
  uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB)+NS_PUB]; ULONG got=0;
  if(!OK(BCryptExportKey(h,NULL,BCRYPT_ECCPUBLIC_BLOB,blob,sizeof blob,&got,0)) || got!=sizeof blob){ BCryptDestroyKey(h); return NS_ERR_CRYPTO; }
  memcpy(k->pub,blob+sizeof(BCRYPT_ECCKEY_BLOB),NS_PUB); k->priv=h; return NS_OK; }
void ns_keypair_free(NsKeyPair* k){ if(k->priv) BCryptDestroyKey((BCRYPT_KEY_HANDLE)k->priv); memset(k,0,sizeof *k); }

static int dh(const NsKeyPair* mine, const uint8_t theirs[NS_PUB], uint8_t out[32]){
  uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB)+NS_PUB]; BCRYPT_ECCKEY_BLOB* hdr=(BCRYPT_ECCKEY_BLOB*)blob;
  hdr->dwMagic=BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC; hdr->cbKey=32; memcpy(blob+sizeof *hdr,theirs,NS_PUB);
  BCRYPT_KEY_HANDLE pk; BCRYPT_SECRET_HANDLE sec; ULONG got=0; int r=NS_ERR_CRYPTO;
  if(!OK(BCryptImportKeyPair(g_ecdh,NULL,BCRYPT_ECCPUBLIC_BLOB,&pk,blob,sizeof blob,0))) return NS_ERR_FORMAT;
  if(OK(BCryptSecretAgreement((BCRYPT_KEY_HANDLE)mine->priv,pk,&sec,0))){
    if(OK(BCryptDeriveKey(sec,BCRYPT_KDF_RAW_SECRET,NULL,out,32,&got,0)) && got==32){
      uint8_t z=0; for(int i=0;i<32;i++) z|=out[i]; r= z? NS_OK : NS_ERR_FORMAT; }   /* all-zero = a low-order point: refuse */
    BCryptDestroySecret(sec); }
  BCryptDestroyKey(pk); return r; }

int ns_password_key(const char* pw, const uint8_t room[NS_ROOM], uint8_t out[32]){
  if(ns_init()) return NS_ERR_CRYPTO;
  uint8_t salt[9+NS_ROOM]; memcpy(salt,"MUA3 room",9); memcpy(salt+9,room,NS_ROOM);
  size_t n= pw? strlen(pw) : 0; if(n>256) return NS_ERR_SIZE;
  return OK(BCryptDeriveKeyPBKDF2(g_hmac,(PUCHAR)(n? pw : ""),(ULONG)n,salt,sizeof salt,PBKDF2_ROUNDS,out,32,0))? NS_OK : NS_ERR_CRYPTO; }

static void head(uint8_t* p, uint8_t type){ p[0]='M'; p[1]=1; p[2]=type; p[3]=p[4]=p[5]=0; }
static int head_ok(const uint8_t* p, uint8_t type){ return p[0]=='M' && p[1]==1 && p[2]==type && !p[3] && !p[4] && !p[5]; }

static int aes_key(const uint8_t k[32], void** out){
  BCRYPT_KEY_HANDLE h; if(!OK(BCryptGenerateSymmetricKey(g_aes,&h,NULL,0,(PUCHAR)k,32,0))) return NS_ERR_CRYPTO; *out=h; return NS_OK; }
static int session_from(const uint8_t keys[64], int is_client, NsSession* s){
  memset(s,0,sizeof *s);
  if(aes_key(is_client? keys : keys+32,&s->tx) || aes_key(is_client? keys+32 : keys,&s->rx)){ ns_session_free(s); return NS_ERR_CRYPTO; }
  memcpy(s->dir_tx,is_client? "C2H " : "H2C ",4); memcpy(s->dir_rx,is_client? "H2C " : "C2H ",4); s->ready=1; return NS_OK; }
/* T, then the 128 key bytes */
static int derive(const uint8_t* hello, const uint8_t* reply_body, const uint8_t ss1[32], const uint8_t ss2[32], const uint8_t pwkey[32], uint8_t T[32], uint8_t okm[128]){
  if(sha256(hello,NS_HELLO_LEN,reply_body,NS_REPLY_LEN-32,T)) return NS_ERR_CRYPTO;
  uint8_t ikm[96], prk[32]; memcpy(ikm,ss1,32); memcpy(ikm+32,ss2,32); memcpy(ikm+64,pwkey,32);
  int r= hmac(T,32,ikm,sizeof ikm,NULL,0,prk) || hkdf_expand(prk,"MUA3 v1 keys",okm,128);
  wipe(ikm,sizeof ikm); wipe(prk,sizeof prk); return r? NS_ERR_CRYPTO : NS_OK; }

int ns_client_hello(NsClientHs* hs, const uint8_t room[NS_ROOM], const uint8_t pwkey[32], const uint8_t* pin, uint8_t out[NS_HELLO_LEN]){
  memset(hs,0,sizeof *hs);
  if(ns_keypair_new(&hs->eph)) return NS_ERR_CRYPTO;
  memcpy(hs->room,room,NS_ROOM); memcpy(hs->pwkey,pwkey,32); if(pin){ memcpy(hs->pin,pin,NS_PUB); hs->pinned=1; }
  head(out,1); memcpy(out+6,room,NS_ROOM); memcpy(out+6+NS_ROOM,hs->eph.pub,NS_PUB);
  if(ns_random(out+6+NS_ROOM+NS_PUB,16)) return NS_ERR_CRYPTO;
  memcpy(hs->hello,out,NS_HELLO_LEN); hs->state=1; return NS_OK; }

int ns_client_finish(NsClientHs* hs, const uint8_t* reply, size_t n, uint8_t out[NS_FINISH_LEN], NsSession* s){
  int r=NS_ERR_AUTH; uint8_t ss1[32], ss2[32], T[32], okm[128], want[32];
  if(hs->state!=1) return NS_ERR_STATE;
  if(n!=NS_REPLY_LEN || !head_ok(reply,2)) return NS_ERR_FORMAT;
  const uint8_t* heph=reply+6; const uint8_t* hstat=heph+NS_PUB;
  if(hs->pinned && !same(hstat,hs->pin,NS_PUB)) return NS_ERR_PIN;
  if(dh(&hs->eph,heph,ss1) || dh(&hs->eph,hstat,ss2)) return NS_ERR_FORMAT;
  if(derive(hs->hello,reply,ss1,ss2,hs->pwkey,T,okm)) { r=NS_ERR_CRYPTO; goto done; }
  if(hmac(okm+64,32,T,32,NULL,0,want)) { r=NS_ERR_CRYPTO; goto done; }
  if(!same(want,reply+NS_REPLY_LEN-32,32)) goto done;                              /* wrong password or not this host */
  head(out,3);
  if(hmac(okm+96,32,T,32,reply+NS_REPLY_LEN-32,32,out+6)) { r=NS_ERR_CRYPTO; goto done; }
  r=session_from(okm,1,s); if(!r) hs->state=2;
done:
  wipe(ss1,32); wipe(ss2,32); wipe(okm,sizeof okm); ns_keypair_free(&hs->eph); wipe(hs->pwkey,32); return r; }

int ns_host_reply(const NsKeyPair* host, const uint8_t room[NS_ROOM], const uint8_t pwkey[32], const uint8_t* hello, size_t n, NsHostHs* hs, uint8_t out[NS_REPLY_LEN]){
  NsKeyPair eph; uint8_t ss1[32], ss2[32], T[32], okm[128]; int r;
  memset(hs,0,sizeof *hs);
  if(n!=NS_HELLO_LEN || !head_ok(hello,1)) return NS_ERR_FORMAT;
  if(!same(hello+6,room,NS_ROOM)) return NS_ERR_AUTH;                                 /* not this room */
  if(ns_keypair_new(&eph)) return NS_ERR_CRYPTO;
  const uint8_t* ceph=hello+6+NS_ROOM;
  r= dh(&eph,ceph,ss1); if(!r) r=dh(host,ceph,ss2);
  if(!r){ head(out,2); memcpy(out+6,eph.pub,NS_PUB); memcpy(out+6+NS_PUB,host->pub,NS_PUB); r=ns_random(out+6+2*NS_PUB,16); }
  if(!r) r=derive(hello,out,ss1,ss2,pwkey,T,okm);
  if(!r) r=hmac(okm+64,32,T,32,NULL,0,out+NS_REPLY_LEN-32);
  if(!r) r=hmac(okm+96,32,T,32,out+NS_REPLY_LEN-32,32,hs->conf_c);
  if(!r){ memcpy(hs->keys,okm,64); memcpy(hs->transcript,T,32); hs->state=1; }
  ns_keypair_free(&eph); wipe(ss1,32); wipe(ss2,32); wipe(okm,sizeof okm); return r; }

int ns_host_accept(NsHostHs* hs, const uint8_t* finish, size_t n, NsSession* s){
  int r=NS_ERR_AUTH;
  if(hs->state!=1) return NS_ERR_STATE;
  if(n!=NS_FINISH_LEN || !head_ok(finish,3)) r=NS_ERR_FORMAT;
  else if(same(finish+6,hs->conf_c,32)) r=session_from(hs->keys,0,s);
  wipe(hs,sizeof *hs); return r; }                                                      /* one try per handshake */

void ns_session_free(NsSession* s){ if(s->tx) BCryptDestroyKey(s->tx); if(s->rx) BCryptDestroyKey(s->rx); wipe(s,sizeof *s); }

static void nonce(const uint8_t dir[4], uint64_t seq, uint8_t out[12]){ memcpy(out,dir,4); for(int i=0;i<8;i++) out[4+i]=(uint8_t)(seq>>(56-8*i)); }
static int gcm(void* key, int enc, const uint8_t n12[12], const uint8_t* aad, size_t an, const uint8_t* in, size_t len, uint8_t* out, uint8_t tag[16]){
  BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai; BCRYPT_INIT_AUTH_MODE_INFO(ai);
  ai.pbNonce=(PUCHAR)n12; ai.cbNonce=12; ai.pbAuthData=(PUCHAR)aad; ai.cbAuthData=(ULONG)an; ai.pbTag=tag; ai.cbTag=16;
  ULONG got=0; NTSTATUS st= enc? BCryptEncrypt((BCRYPT_KEY_HANDLE)key,(PUCHAR)in,(ULONG)len,&ai,NULL,0,out,(ULONG)len,&got,0)
                              : BCryptDecrypt((BCRYPT_KEY_HANDLE)key,(PUCHAR)in,(ULONG)len,&ai,NULL,0,out,(ULONG)len,&got,0);
  return OK(st) && got==len? NS_OK : NS_ERR_AUTH; }

int ns_seal(NsSession* s, const uint8_t* p, size_t n, uint8_t* out, size_t cap){
  if(!s->ready) return NS_ERR_STATE;
  if(n>NS_MAX_PAYLOAD || cap<NS_HDR+n+NS_TAG) return NS_ERR_SIZE;
  if(s->seq_tx==UINT64_MAX) return NS_ERR_STATE;                                       /* never reuse a nonce */
  uint64_t seq=++s->seq_tx; uint8_t n12[12];
  out[0]='M'; out[1]=1; out[2]=0x10; for(int i=0;i<8;i++) out[3+i]=(uint8_t)(seq>>(56-8*i));
  nonce(s->dir_tx,seq,n12);
  if(gcm(s->tx,1,n12,out,NS_HDR,p,n,out+NS_HDR,out+NS_HDR+n)) return NS_ERR_CRYPTO;
  return (int)(NS_HDR+n+NS_TAG); }

int ns_open(NsSession* s, const uint8_t* pkt, size_t n, uint8_t* out, size_t cap){
  if(!s->ready) return NS_ERR_STATE;
  if(n<NS_HDR+NS_TAG || n>NS_MAX_PACKET) return NS_ERR_SIZE;
  if(pkt[0]!='M' || pkt[1]!=1 || pkt[2]!=0x10) return NS_ERR_FORMAT;
  size_t len=n-NS_HDR-NS_TAG; if(cap<len) return NS_ERR_SIZE;
  uint64_t seq=0; for(int i=0;i<8;i++) seq=(seq<<8)|pkt[3+i];
  if(!seq) return NS_ERR_FORMAT;
  if(s->rx_any){ if(seq<=s->rx_max){ uint64_t back=s->rx_max-seq; if(back>=64 || (s->rx_bits>>back)&1) return NS_ERR_REPLAY; } }
  uint8_t n12[12], tag[16]; nonce(s->dir_rx,seq,n12); memcpy(tag,pkt+n-NS_TAG,16);
  if(gcm(s->rx,0,n12,pkt,NS_HDR,pkt+NS_HDR,len,out,tag)){ wipe(out,len); return NS_ERR_AUTH; }
  /* only an authentic packet moves the replay window */
  if(!s->rx_any){ s->rx_any=1; s->rx_max=seq; s->rx_bits=1; }
  else if(seq>s->rx_max){ uint64_t sh=seq-s->rx_max; s->rx_bits= sh>=64? 1 : (s->rx_bits<<sh)|1; s->rx_max=seq; }
  else s->rx_bits|=1ull<<(s->rx_max-seq);
  return (int)len; }

void ns_bucket_init(NsBucket* b, double rate, double burst, uint64_t now){ b->rate=rate; b->burst=burst; b->tokens=burst; b->last_ms=now; }
int ns_bucket_take(NsBucket* b, double cost, uint64_t now){
  if(now>b->last_ms){ b->tokens+=(double)(now-b->last_ms)*b->rate/1000.0; if(b->tokens>b->burst) b->tokens=b->burst; b->last_ms=now; }
  if(b->tokens<cost) return 0;
  b->tokens-=cost; return 1; }
