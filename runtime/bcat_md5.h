/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt and NOTICE.txt.
   MD5 for the BCAT wire digest (not for security). RFC 1321 algorithm. */
typedef struct { u32 h[4]; u64 bytes; u8 block[64]; unsigned used; } BcatMd5;
static u32 bcat_rot(u32 x,unsigned n){ return (x<<n)|(x>>(32-n)); }
static void bcat_md5_block(BcatMd5* m,const u8* p){
  static const u32 k[64]={
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
  static const unsigned s[64]={
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
  u32 w[16]; for(unsigned i=0;i<16;i++) w[i]=(u32)p[4*i]|(u32)p[4*i+1]<<8|(u32)p[4*i+2]<<16|(u32)p[4*i+3]<<24;
  u32 a=m->h[0],b=m->h[1],c=m->h[2],d=m->h[3];
  for(unsigned i=0;i<64;i++){
    u32 f,g;
    if(i<16){ f=(b&c)|(~b&d); g=i; }
    else if(i<32){ f=(d&b)|(~d&c); g=(5*i+1)%16; }
    else if(i<48){ f=b^c^d; g=(3*i+5)%16; }
    else { f=c^(b|~d); g=7*i%16; }
    u32 old=d; d=c; c=b; b+=bcat_rot(a+f+k[i]+w[g],s[i]); a=old;
  }
  m->h[0]+=a; m->h[1]+=b; m->h[2]+=c; m->h[3]+=d;
}
static void bcat_md5_init(BcatMd5* m){ memset(m,0,sizeof *m); m->h[0]=0x67452301; m->h[1]=0xefcdab89; m->h[2]=0x98badcfe; m->h[3]=0x10325476; }
static void bcat_md5_update(BcatMd5* m,const u8* p,size_t n){
  m->bytes+=n;
  while(n){ size_t k=64-m->used; if(k>n) k=n; memcpy(m->block+m->used,p,k); m->used+=(unsigned)k; p+=k; n-=k;
    if(m->used==64){ bcat_md5_block(m,m->block); m->used=0; } }
}
static void bcat_md5_final(BcatMd5* m,u8 digest[16]){
  u64 bits=m->bytes*8; u8 pad[72]={0x80}; size_t n=m->used<56?56-m->used:120-m->used;
  for(unsigned i=0;i<8;i++) pad[n+i]=(u8)(bits>>(8*i));
  bcat_md5_update(m,pad,n+8);
  for(unsigned i=0;i<16;i++) digest[i]=(u8)(m->h[i/4]>>(8*(i%4)));
}
