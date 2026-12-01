/* Original, cached crystal illustrations: four silhouettes, cut facets,
   translucent light and a soft alpha glow. No external art/runtime assets. */
#include <math.h>
typedef struct { float x,y,z; } StoneVertex;
typedef struct { StoneVertex a,b,c; float light; } StoneFacet;
static HBITMAP g_stone_art[4][2];
static float stone_clamp(float x,float max){return x<0?0:x>max?max:x;}
static StoneFacet stone_facet(StoneVertex a,StoneVertex b,StoneVertex c) {
    float ux=b.x-a.x,uy=b.y-a.y,uz=b.z-a.z,vx=c.x-a.x,vy=c.y-a.y,vz=c.z-a.z;
    float nx=uy*vz-uz*vy,ny=uz*vx-ux*vz,nz=ux*vy-uy*vx;
    if(nz<0){nx=-nx;ny=-ny;nz=-nz;}
    float norm=sqrtf(nx*nx+ny*ny+nz*nz);
    float light=norm>0?(-.42f*nx-.55f*ny+.72f*nz)/norm:0;
    StoneFacet f={a,b,c,.32f+.7f*stone_clamp(light,1)};return f;
}
static int stone_inside(const StoneFacet* f,float x,float y) {
    float ab=(f->b.x-f->a.x)*(y-f->a.y)-(f->b.y-f->a.y)*(x-f->a.x);
    float bc=(f->c.x-f->b.x)*(y-f->b.y)-(f->c.y-f->b.y)*(x-f->b.x);
    float ca=(f->a.x-f->c.x)*(y-f->c.y)-(f->a.y-f->c.y)*(x-f->c.x);
    return (ab>=0 && bc>=0 && ca>=0)||(ab<=0 && bc<=0 && ca<=0);
}
static HBITMAP make_stone_art(int n,int present) {
    static const float outlines[4][10][2]={
        {{-.35f,-.96f},{.25f,-1},{.62f,-.7f},{.7f,-.18f},{.62f,.54f},{.28f,.95f},{-.28f,1},{-.67f,.48f},{-.7f,-.3f},{-.58f,-.74f}},
        {{-.3f,-1},{.3f,-.9f},{.6f,-.65f},{.72f,-.14f},{.6f,.45f},{.35f,.8f},{-.1f,1},{-.58f,.72f},{-.75f,.15f},{-.65f,-.5f}},
        {{-.4f,-.95f},{.18f,-1},{.62f,-.62f},{.85f,-.1f},{.78f,.48f},{.25f,.92f},{-.4f,.86f},{-.78f,.35f},{-.85f,-.2f},{-.6f,-.65f}},
        {{-.1f,-1},{.4f,-.78f},{.62f,-.38f},{.64f,.24f},{.3f,.74f},{-.05f,1},{-.5f,.76f},{-.75f,.2f},{-.6f,-.45f},{-.32f,-.8f}}
    };
    StoneVertex outer[10],inner[10],center={-.04f,.02f,1};StoneFacet faces[30];
    for(int i=0;i<10;i++){
        outer[i]=(StoneVertex){outlines[n][i][0],outlines[n][i][1],.05f};
        inner[i]=(StoneVertex){outer[i].x*.64f-.04f,outer[i].y*.65f-.03f,.69f+(i%3)*.035f};
    }
    for(int i=0;i<10;i++){
        int j=(i+1)%10;
        faces[i*3]=stone_facet(outer[i],outer[j],inner[j]);
        faces[i*3+1]=stone_facet(outer[i],inner[j],inner[i]);
        faces[i*3+2]=stone_facet(inner[i],inner[j],center);
    }
    BITMAPINFO info={0};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth=52;info.bmiHeader.biHeight=-52;info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
    DWORD* pixels=NULL;HBITMAP bitmap=CreateDIBSection(NULL,&info,DIB_RGB_COLORS,(void**)&pixels,NULL,0);
    if(!bitmap || !pixels){if(bitmap)DeleteObject(bitmap);return NULL;}
    COLORREF hue=stone_colour(n);float red=GetRValue(hue),green=GetGValue(hue),blue=GetBValue(hue);
    for(int y=0;y<52;y++)for(int x=0;x<52;x++){
        float pr=0,pg=0,pb=0,pa=0;
        for(int sy=0;sy<4;sy++)for(int sx=0;sx<4;sx++){
            float u=(x+(sx+.5f)/4-26)/15.f,v=(y+(sy+.5f)/4-26)/19.f;
            float rr=red,gg=green,bb=blue;
            float alpha=present?.5f*expf(-1.35f*(u*u+v*v)):0;
            for(int f=0;f<30;f++)if(stone_inside(&faces[f],u,v)){
                float core=expf(-7*u*u-4*v*v)*.35f;
                float glint=expf(-65*(u+.32f)*(u+.32f)-48*(v+.48f)*(v+.48f));
                float shine=expf(-170*(u+.48f)*(u+.48f)-180*(v+.68f)*(v+.68f));
                float light=faces[f].light+core;
                if(present){
                    rr=stone_clamp(red*light+55*core+130*glint+220*shine,255);
                    gg=stone_clamp(green*light+55*core+130*glint+220*shine,255);
                    bb=stone_clamp(blue*light+55*core+130*glint+220*shine,255);
                    alpha=.97f;
                } else {
                    rr=35+45*light;gg=44+45*light;bb=39+45*light;alpha=.64f;
                }
                break;
            }
            pr+=rr*alpha;pg+=gg*alpha;pb+=bb*alpha;pa+=alpha*255;
        }
        /* AlphaBlend requires premultiplied BGRA, including antialiased edges. */
        pixels[y*52+x]=((DWORD)(pa/16+.5f)<<24)|((DWORD)(pr/16+.5f)<<16)|((DWORD)(pg/16+.5f)<<8)|(DWORD)(pb/16+.5f);
    }
    return bitmap;
}
static void comic_gem(HDC dc,int x,int y,int n,int present) {
    present=!!present;
    if(!g_stone_art[n][present])g_stone_art[n][present]=make_stone_art(n,present);
    if(!g_stone_art[n][present])return;
    HDC source=CreateCompatibleDC(dc);HGDIOBJ old=SelectObject(source,g_stone_art[n][present]);
    BLENDFUNCTION blend={AC_SRC_OVER,0,255,AC_SRC_ALPHA};
    AlphaBlend(dc,x-14,y-9,52,52,source,0,0,52,52,blend);
    SelectObject(source,old);DeleteDC(source);
}
static void destroy_stone_art(void){
    for(int n=0;n<4;n++)for(int state=0;state<2;state++)if(g_stone_art[n][state]){
        DeleteObject(g_stone_art[n][state]);g_stone_art[n][state]=NULL;
    }
}
