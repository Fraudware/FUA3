/* UPnP Internet Gateway client. See net_upnp.h. Protocol: UPnP Device Architecture 1.1 (SSDP M-SEARCH, device
   description, SOAP control) and the WANIPConnection:1/2 / WANPPPConnection:1 service actions AddPortMapping,
   DeletePortMapping and GetExternalIPAddress. Never logs addresses. */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net_upnp.h"

#define DESC_MAX (64 * 1024)

static int wsa_up(void){ static int ok=-1; if(ok<0){ WSADATA w; ok= WSAStartup(MAKEWORD(2,2),&w)==0; } return ok? 0 : -1; }

int upnp_ip_is_private(const char* ip){
  unsigned a,b,c,d; if(!ip || sscanf(ip,"%u.%u.%u.%u",&a,&b,&c,&d)!=4) return 1;
  return a==10 || a==127 || a==0 || (a==172 && b>=16 && b<=31) || (a==192 && b==168) || (a==100 && b>=64 && b<=127) || (a==169 && b==254);
}

/* case-insensitive search in a bounded buffer */
static const char* find_ci(const char* s, const char* end, const char* needle){
  size_t n=strlen(needle);
  for(const char* p=s; p+n<=end; p++) if(!_strnicmp(p,needle,n)) return p;
  return NULL;
}
/* text between <tag> and </tag> (tag without namespace prefix match: also accepts <x:tag>) */
static int tag_text(const char* s, const char* end, const char* tag, char* out, int cap, const char** after){
  char open[96], close[96]; snprintf(open,sizeof open,"%s>",tag); snprintf(close,sizeof close,"</");
  for(const char* p=s; p<end; ){
    const char* t=find_ci(p,end,open); if(!t) return -1;
    /* the char before the tag name must be '<' or ':' (namespace prefix) */
    if(t>s && (t[-1]=='<' || t[-1]==':')){
      const char* v=t+strlen(open);
      const char* e=find_ci(v,end,close); if(!e) return -1;
      int n=(int)(e-v); while(n && (v[0]==' '||v[0]=='\r'||v[0]=='\n'||v[0]=='\t')){ v++; n--; }
      while(n && (v[n-1]==' '||v[n-1]=='\r'||v[n-1]=='\n'||v[n-1]=='\t')) n--;
      if(n>=cap) return -1;
      memcpy(out,v,(size_t)n); out[n]=0; if(after) *after=e; return 0; }
    p=t+1; }
  return -1;
}

/* plain HTTP over TCP to the router; returns the body length (0-terminated in body) or -1. Status must be 200. */
static int http(const char* host, int port, const char* request, int reqlen, char* body, int cap, char* local_ip, int lcap){
  if(wsa_up()) return -1;
  SOCKET s=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP); if(s==INVALID_SOCKET) return -1;
  DWORD to=3000; setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,(const char*)&to,sizeof to); setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,(const char*)&to,sizeof to);
  struct sockaddr_in a; memset(&a,0,sizeof a); a.sin_family=AF_INET; a.sin_port=htons((u_short)port);
  if(inet_pton(AF_INET,host,&a.sin_addr)!=1 || connect(s,(struct sockaddr*)&a,sizeof a)){ closesocket(s); return -1; }
  if(local_ip){ struct sockaddr_in me; int ml=sizeof me; if(!getsockname(s,(struct sockaddr*)&me,&ml)) inet_ntop(AF_INET,&me.sin_addr,local_ip,(size_t)lcap); }
  for(int sent=0; sent<reqlen; ){ int k=send(s,request+sent,reqlen-sent,0); if(k<=0){ closesocket(s); return -1; } sent+=k; }
  char* buf=malloc(DESC_MAX+1); if(!buf){ closesocket(s); return -1; }
  int n=0; for(;;){ if(n>=DESC_MAX) break; int k=recv(s,buf+n,DESC_MAX-n,0); if(k<=0) break; n+=k; }
  closesocket(s); buf[n]=0;
  int rc=-1;
  const char* hdr_end=strstr(buf,"\r\n\r\n");
  if(n>12 && !strncmp(buf,"HTTP/1.",7) && !strncmp(buf+8," 200",4) && hdr_end){
    const char* b=hdr_end+4; int blen=(int)(buf+n-b);
    int chunked= find_ci(buf,hdr_end,"transfer-encoding: chunked")!=NULL;
    int o=0;
    if(chunked){
      const char* p=b; const char* end=buf+n;
      while(p<end){ char* e; unsigned long sz=strtoul(p,&e,16); const char* crlf=strstr(p,"\r\n"); if(!crlf || e==p) break;
        p=crlf+2; if(!sz) break; if(sz>(unsigned long)(end-p) || o+(int)sz>=cap) break;
        memcpy(body+o,p,sz); o+=(int)sz; p+=sz; if(p+2<=end) p+=2; }
    } else { o= blen<cap? blen : cap-1; memcpy(body,b,(size_t)o); }
    body[o]=0; rc=o; }
  free(buf); return rc;
}

/* "http://1.2.3.4:5678/path" -> host, port, path. Only a dotted IPv4 host is accepted (a router, not a name). */
static int parse_url(const char* url, char* host, int hcap, int* port, char* path, int pcap){
  if(_strnicmp(url,"http://",7)) return -1;
  const char* h=url+7; const char* e=h; while(*e && *e!=':' && *e!='/') e++;
  if(e-h<=0 || e-h>=hcap) return -1;
  memcpy(host,h,(size_t)(e-h)); host[e-h]=0;
  struct in_addr t; if(inet_pton(AF_INET,host,&t)!=1) return -1;
  *port=80; if(*e==':'){ *port=atoi(e+1); while(*e && *e!='/') e++; }
  if(*port<=0 || *port>65535) return -1;
  if(!*e){ if(pcap<2) return -1; strcpy(path,"/"); return 0; }
  if((int)strlen(e)>=pcap) return -1;
  strcpy(path,e); return 0;
}

static int try_description(UpnpIgd* g, const char* location, const char* from_ip){
  char host[64], path[256]; int port;
  if(parse_url(location,host,sizeof host,&port,path,sizeof path)) return -1;
  if(strcmp(host,from_ip)) return -1;                          /* only the device that answered, never a redirect */
  char req[512]; int rl=snprintf(req,sizeof req,"GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",path,host,port);
  if(rl<=0 || rl>=(int)sizeof req) return -1;
  char* xml=malloc(DESC_MAX+1); if(!xml) return -1;
  int n=http(host,port,req,rl,xml,DESC_MAX+1,g->local_ip,sizeof g->local_ip);
  int rc=-1;
  static const char* types[]={"urn:schemas-upnp-org:service:WANIPConnection:2","urn:schemas-upnp-org:service:WANIPConnection:1","urn:schemas-upnp-org:service:WANPPPConnection:1",NULL};
  for(int t=0; n>0 && types[t] && rc; t++){
    const char* p=xml; const char* end=xml+n; char st[128];
    while(!tag_text(p,end,"serviceType",st,sizeof st,&p)){
      if(_stricmp(st,types[t])) continue;
      char ctl[200]; const char* svc_end=find_ci(p,end,"</service>"); if(!svc_end) svc_end=end;
      if(tag_text(p,svc_end,"controlURL",ctl,sizeof ctl,NULL)) continue;
      if(!_strnicmp(ctl,"http://",7)){ char h2[64], p2[256]; int port2;
        if(parse_url(ctl,h2,sizeof h2,&port2,p2,sizeof p2) || strcmp(h2,host)) continue;
        port=port2; snprintf(g->control,sizeof g->control,"%s",p2); }
      else if(ctl[0]=='/') snprintf(g->control,sizeof g->control,"%s",ctl);
      else snprintf(g->control,sizeof g->control,"/%s",ctl);
      snprintf(g->host,sizeof g->host,"%s",host); g->port=port; snprintf(g->service,sizeof g->service,"%s",st);
      rc=0; break; }
  }
  free(xml); return rc;
}

int upnp_find(UpnpIgd* g, int timeout_ms){
  memset(g,0,sizeof *g);
  if(wsa_up()) return -1;
  SOCKET s=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP); if(s==INVALID_SOCKET) return -1;
  struct sockaddr_in any; memset(&any,0,sizeof any); any.sin_family=AF_INET;
  if(bind(s,(struct sockaddr*)&any,sizeof any)){ closesocket(s); return -1; }
  DWORD ttl=2; setsockopt(s,IPPROTO_IP,IP_MULTICAST_TTL,(const char*)&ttl,sizeof ttl);
  struct sockaddr_in mc; memset(&mc,0,sizeof mc); mc.sin_family=AF_INET; mc.sin_port=htons(1900); inet_pton(AF_INET,"239.255.255.250",&mc.sin_addr);
  static const char* sts[]={"urn:schemas-upnp-org:device:InternetGatewayDevice:1","urn:schemas-upnp-org:device:InternetGatewayDevice:2",
                            "urn:schemas-upnp-org:service:WANIPConnection:1","urn:schemas-upnp-org:service:WANPPPConnection:1",NULL};
  /* ask on every network adapter: with VPN / VMware / Hyper-V adapters Windows' default choice is often not the
     one the router is on */
  INTERFACE_INFO ifs[16]; DWORD got=0; int nif=0; struct in_addr ifa[17];
  if(!WSAIoctl(s,SIO_GET_INTERFACE_LIST,NULL,0,ifs,sizeof ifs,&got,NULL,NULL))
    for(DWORD i=0;i<got/sizeof ifs[0];i++) if((ifs[i].iiFlags&IFF_UP) && !(ifs[i].iiFlags&IFF_LOOPBACK) && ifs[i].iiAddress.AddressIn.sin_addr.s_addr)
      ifa[nif++]=ifs[i].iiAddress.AddressIn.sin_addr;
  if(!nif){ ifa[0].s_addr=INADDR_ANY; nif=1; }
  for(int round=0; round<2; round++) for(int f=0;f<nif;f++){
    setsockopt(s,IPPROTO_IP,IP_MULTICAST_IF,(const char*)&ifa[f],sizeof ifa[f]);
    for(int i=0;sts[i];i++){
      char m[256]; int ml=snprintf(m,sizeof m,"M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 2\r\nST: %s\r\n\r\n",sts[i]);
      sendto(s,m,ml,0,(struct sockaddr*)&mc,sizeof mc); } }
  char tried[8][300]; int ntried=0; int rc=-1;
  ULONGLONG end=GetTickCount64()+(ULONGLONG)timeout_ms;
  while(rc && GetTickCount64()<end){
    fd_set rs; FD_ZERO(&rs); FD_SET(s,&rs); ULONGLONG left=end-GetTickCount64(); struct timeval tv={0,(long)(left>200? 200000 : left*1000)};
    if(select(0,&rs,NULL,NULL,&tv)<=0) continue;
    char b[1500]; struct sockaddr_in from; int fl=sizeof from;
    int n=recvfrom(s,b,sizeof b-1,0,(struct sockaddr*)&from,&fl); if(n<=0) continue; b[n]=0;
    if(strncmp(b,"HTTP/1.1 200",12) && strncmp(b,"HTTP/1.0 200",12)) continue;
    const char* loc=find_ci(b,b+n,"\nlocation:"); if(!loc) continue;
    loc+=10; while(*loc==' ') loc++;
    char url[300]; int k=0; while(loc[k] && loc[k]!='\r' && loc[k]!='\n' && k<(int)sizeof url-1){ url[k]=loc[k]; k++; } url[k]=0;
    int seen=0; for(int i=0;i<ntried;i++) if(!strcmp(tried[i],url)) seen=1;
    if(seen || ntried>=8) continue;
    strcpy(tried[ntried++],url);
    char from_ip[64]; inet_ntop(AF_INET,&from.sin_addr,from_ip,sizeof from_ip);
    rc=try_description(g,url,from_ip);
  }
  closesocket(s);
  if(rc) memset(g,0,sizeof *g);
  return rc;
}

static int soap(const UpnpIgd* g, const char* action, const char* args, char* resp, int cap){
  char body[1400]; int bl=snprintf(body,sizeof body,
    "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
    "<s:Body><u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>\r\n",action,g->service,args,action);
  if(bl<=0 || bl>=(int)sizeof body) return -1;
  char req[2200]; int rl=snprintf(req,sizeof req,
    "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"%s#%s\"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
    g->control,g->host,g->port,g->service,action,bl,body);
  if(rl<=0 || rl>=(int)sizeof req) return -1;
  return http(g->host,g->port,req,rl,resp,cap,NULL,0)<0? -1 : 0;
}

int upnp_external_ip(const UpnpIgd* g, char* out, int cap){
  char r[4096]; if(!g->host[0] || soap(g,"GetExternalIPAddress","",r,sizeof r)) return -1;
  char ip[64]; if(tag_text(r,r+strlen(r),"NewExternalIPAddress",ip,sizeof ip,NULL)) return -1;
  struct in_addr t; if(inet_pton(AF_INET,ip,&t)!=1 || (int)strlen(ip)>=cap) return -1;
  strcpy(out,ip); return 0;
}

int upnp_add_udp(const UpnpIgd* g, int port, const char* description){
  if(!g->host[0] || !g->local_ip[0]) return -1;
  char r[4096];
  /* lease 0 = until removed (we remove it when the room closes); some routers only take a timed lease */
  static const int leases[]={0,7200};
  for(int i=0;i<2;i++){
    char a[700]; snprintf(a,sizeof a,"<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>UDP</NewProtocol>"
      "<NewInternalPort>%d</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
      "<NewPortMappingDescription>%s</NewPortMappingDescription><NewLeaseDuration>%d</NewLeaseDuration>",port,port,g->local_ip,description,leases[i]);
    if(!soap(g,"AddPortMapping",a,r,sizeof r)) return 0; }
  return -1;
}

int upnp_delete_udp(const UpnpIgd* g, int port){
  if(!g->host[0]) return -1;
  char a[300], r[4096]; snprintf(a,sizeof a,"<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>UDP</NewProtocol>",port);
  return soap(g,"DeletePortMapping",a,r,sizeof r);
}
#endif
