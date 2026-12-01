/* Comic Edition chrome. Existing setup/import/launch code remains authoritative. */
static COLORREF stone_colour(int n) {
    static const COLORREF c[4]={RGB(53,169,255),RGB(101,255,102),RGB(191,116,255),RGB(255,228,91)};
    return c[n];
}
static void fill_polygon(HDC dc,POINT* points,int count,COLORREF colour) {
    HBRUSH b=CreateSolidBrush(colour); HGDIOBJ oldb=SelectObject(dc,b),oldp=SelectObject(dc,GetStockObject(NULL_PEN));
    Polygon(dc,points,count); SelectObject(dc,oldb); SelectObject(dc,oldp); DeleteObject(b);
}
#include "stone_art.inc"
static void comic_draw_item_to(DRAWITEMSTRUCT* d);
/* drawn off screen, then copied in one step: the background fill no longer shows as a dark flash */
static void comic_draw_item(DRAWITEMSTRUCT* d) {
    int w=d->rcItem.right-d->rcItem.left,h=d->rcItem.bottom-d->rcItem.top;
    HDC mem=w>0&&h>0?CreateCompatibleDC(d->hDC):NULL;
    HBITMAP bmp=mem?CreateCompatibleBitmap(d->hDC,w,h):NULL;
    if(!bmp){ if(mem)DeleteDC(mem); comic_draw_item_to(d); return; }
    HGDIOBJ old=SelectObject(mem,bmp);
    DRAWITEMSTRUCT off=*d; off.hDC=mem; OffsetRect(&off.rcItem,-d->rcItem.left,-d->rcItem.top);
    comic_draw_item_to(&off);
    BitBlt(d->hDC,d->rcItem.left,d->rcItem.top,w,h,mem,0,0,SRCCOPY);
    SelectObject(mem,old); DeleteObject(bmp); DeleteDC(mem);
}
static void comic_draw_item_to(DRAWITEMSTRUCT* d) {
    DRAWITEMSTRUCT logical=*d;
    int saved=SaveDC(d->hDC);
    SetMapMode(d->hDC,MM_ANISOTROPIC);SetWindowExtEx(d->hDC,1000,1000,NULL);SetViewportExtEx(d->hDC,g_scale_milli,g_scale_milli,NULL);
    logical.rcItem.right=MulDiv(logical.rcItem.right,1000,g_scale_milli);
    logical.rcItem.bottom=MulDiv(logical.rcItem.bottom,1000,g_scale_milli);
    d=&logical;
    int stone=d->CtlID>=ID_STONE_BASE && d->CtlID<=ID_STONE_KEYS;
    int play=d->CtlID==ID_PLAY,disabled=(d->itemState&ODS_DISABLED)!=0,down=(d->itemState&ODS_SELECTED)!=0;
    RECT r=d->rcItem;
    HBRUSH bg=CreateSolidBrush(RGB(6,21,14)); FillRect(d->hDC,&r,bg); DeleteObject(bg);
    COLORREF fill=disabled?RGB(25,45,30):play?(down?RGB(83,207,52):RGB(123,255,67)):down?RGB(20,65,39):RGB(9,35,23);
    if(play) {
        POINT p[4]={{r.left+12,r.top},{r.right,r.top},{r.right-12,r.bottom},{r.left,r.bottom}};
        fill_polygon(d->hDC,p,4,fill);
    } else {
        HBRUSH b=CreateSolidBrush(fill); HPEN p=CreatePen(PS_SOLID,1,RGB(47,79,54));
        HGDIOBJ oldb=SelectObject(d->hDC,b),oldp=SelectObject(d->hDC,p);
        RoundRect(d->hDC,r.left,r.top,r.right,r.bottom,6,6);
        SelectObject(d->hDC,oldb); SelectObject(d->hDC,oldp); DeleteObject(b); DeleteObject(p);
    }
    SetBkMode(d->hDC,TRANSPARENT);
    HGDIOBJ oldfont=SelectObject(d->hDC,play?g_play_font:g_head);
    SetTextColor(d->hDC,disabled?RGB(107,133,111):play?RGB(8,29,9):RGB(235,252,237));
    if(stone) {
        int n=(int)d->CtlID-ID_STONE_BASE;
        static const char* names[4]={"Base Game","Update","Expansion Pass","Keys"};
        comic_gem(d->hDC,r.left+17,r.top+13,n,g_detect[n]);
        RECT label={r.left+59,r.top+10,r.right-10,r.top+30};
        DrawTextA(d->hDC,names[n],-1,&label,DT_LEFT|DT_SINGLELINE|DT_VCENTER);
        SelectObject(d->hDC,g_small_font); SetTextColor(d->hDC,RGB(167,194,173));
        label.top+=22;label.bottom+=22;
        DrawTextA(d->hDC,g_detect_text[n],-1,&label,DT_LEFT|DT_SINGLELINE|DT_VCENTER);
    } else {
        char label[100];GetWindowTextA(d->hwndItem,label,sizeof label);
        DrawTextA(d->hDC,label,-1,&r,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
    }
    SelectObject(d->hDC,oldfont);
    /* selected (keyboard or controller): a bright outline, easy to see from the couch; the old dotted mark otherwise */
    if((d->itemState&ODS_FOCUS)&&!(d->itemState&ODS_NOFOCUSRECT)){
        HPEN p=CreatePen(PS_SOLID,4,play?RGB(255,255,255):RGB(123,255,67));HGDIOBJ op=SelectObject(d->hDC,p),ob=SelectObject(d->hDC,GetStockObject(NULL_BRUSH));
        if(play){POINT q[5]={{r.left+14,r.top+2},{r.right-2,r.top+2},{r.right-14,r.bottom-2},{r.left+2,r.bottom-2},{r.left+14,r.top+2}};Polyline(d->hDC,q,5);}
        else RoundRect(d->hDC,r.left+2,r.top+2,r.right-2,r.bottom-2,6,6);
        SelectObject(d->hDC,op);SelectObject(d->hDC,ob);DeleteObject(p);
    }
    else if(d->itemState&ODS_FOCUS){RECT focus=r;InflateRect(&focus,-5,-5);DrawFocusRect(d->hDC,&focus);}
    RestoreDC(d->hDC,saved);
}
static void comic_paint(HDC dc) {
    RECT panel={0,490,1120,752};FillRect(dc,&panel,g_bg);
    for(int y=498;y<752;y+=7) for(int x=3;x<1120;x+=7) SetPixelV(dc,x,y,RGB(12,36,21));
    HBRUSH lime=CreateSolidBrush(RGB(123,255,67));RECT line={0,490,1120,493};FillRect(dc,&line,lime);
    DeleteObject(lime);
    SetBkMode(dc,TRANSPARENT);HGDIOBJ old=SelectObject(dc,g_title_font);SetTextColor(dc,RGB(240,255,241));
    RECT title={28,531,820,572};DrawTextA(dc,"FRAUDWARE'S ULTIMATE ALLIANCE 3",-1,&title,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
    SelectObject(dc,old);
}
static LRESULT CALLBACK settings_wnd(HWND h,UINT m,WPARAM w,LPARAM l) {
    if(m==WM_CTLCOLORSTATIC){SetBkColor((HDC)w,RGB(6,21,14));SetTextColor((HDC)w,RGB(218,240,221));return (LRESULT)g_bg;}
    if(popup_scroll(h,m,w))return 0;
    if(m==WM_CLOSE || (m==WM_COMMAND && LOWORD(w)==IDCANCEL)){ShowWindow(h,SW_HIDE);return 0;}
    if(m==WM_COMMAND && LOWORD(w)==ID_SAVE){if(save_all())ShowWindow(h,SW_HIDE);return 0;}
    return DefWindowProcA(h,m,w,l);
}
static void open_settings(int visible) {
    if(!g_settings) {
        WNDCLASSA wc={0};wc.lpfnWndProc=settings_wnd;wc.hInstance=GetModuleHandle(NULL);wc.hCursor=LoadCursor(NULL,IDC_ARROW);wc.hbrBackground=g_bg;wc.lpszClassName="FUA3ComicSettings";RegisterClassA(&wc);
        RECT owner;GetWindowRect(g_wnd,&owner);
        g_settings=CreateWindowA(wc.lpszClassName,"Display & Game Settings",WS_CAPTION|WS_SYSMENU,owner.left+320,owner.top+160,480,408,g_wnd,NULL,wc.hInstance,NULL);
        HWND main=g_wnd;g_wnd=g_settings;
        row("DISPLAY",ID_MODE,MODES,ini_get("fullscreen","1"),24);
        row("RESOLUTION",ID_GAMERES,GAMERES,gameres_current(),72);   /* (window size and drawing size in one) */
        row("V-SYNC",ID_VSYNC,VSYNCS,ini_get("vsync","fast"),120);
        row("MOVIES",ID_MOVIE,MOVIES,ini_get("launcher_movie_smoothing","1"),168);
        row("LANGUAGE",ID_LANG,LANGS,ini_get("language","1"),216);
        /* the name other players see in co-op rooms (FUA3.ini profile_name, UTF-8; the game caps it at 31 bytes) */
        make("STATIC","PROFILE NAME",SS_LEFT,24,269,142,20,0);
        { wchar_t wname[64]=L""; MultiByteToWideChar(CP_UTF8,0,ini_get("profile_name","Player"),-1,wname,64);
          g_profile=CreateWindowW(L"EDIT",wname,WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_BORDER|ES_AUTOHSCROLL,ui_px(176),ui_px(264),ui_px(260),ui_px(26),g_settings,(HMENU)(INT_PTR)ID_PROFILE,GetModuleHandle(NULL),NULL);
          SendMessageW(g_profile,WM_SETFONT,(WPARAM)g_font,TRUE); SendMessageW(g_profile,EM_LIMITTEXT,31,0); }
        g_save=make("BUTTON","SAVE SETTINGS",WS_TABSTOP,266,320,170,32,ID_SAVE);
        g_wnd=main;
    }
    if(visible){popup_fit(g_settings,460,372);ShowWindow(g_settings,SW_SHOW);SetForegroundWindow(g_settings);SetFocus(g_choices[0]);}
}
