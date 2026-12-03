/* Bounded local discovery. Only filenames/attributes are inspected, never keys. */
enum { DETECT_BASE, DETECT_UPDATE, DETECT_PASS, DETECT_KEYS, DETECT_FOLDER };
static int extracted_folder(const char* folder) {
    char path[MAX_PATH*3];
    snprintf(path,sizeof path,"%s\\exefs\\main",folder);if(!local_file(path))return 0;
    snprintf(path,sizeof path,"%s\\romfs",folder);DWORD attr=path_attr(path);
    return attr!=INVALID_FILE_ATTRIBUTES && (attr&FILE_ATTRIBUTE_DIRECTORY);
}
/* Which MUA3 title an NSP holds, from the file names inside it (its ticket is named after the title ID):
   1 base game, 2 update, 3 Expansion Pass, 0 unknown (no ticket inside: the file name decides). Reads only the
   NSP's file list at the start of the file; no key or game content. */
static int nsp_title(const char* path) {
    static unsigned char buf[65536];FILE* f=path_open(path);if(!f)return 0;
    size_t n=fread(buf,1,sizeof buf,f);fclose(f);
    if(n<16 || memcmp(buf,"PFS0",4))return 0;
    for(size_t i=0;i<n;i++)if(buf[i]>='A' && buf[i]<='Z')buf[i]+=32;
    static const char* const ids[3]={"010060700ac50000","010060700ac50800","010060700ac51001"};
    for(int k=2;k>=0;k--)for(size_t i=0;i+16<=n;i++)if(buf[i]=='0' && !memcmp(buf+i,ids[k],16))return k+1;
    return 0;
}
static int detected_name(const char* filename,const char* path,int kind) {
    char name[MAX_PATH*4];snprintf(name,sizeof name,"%s",filename);for(char* c=name;*c;c++)if(*c>='A' && *c<='Z')*c+=32;   /* (UTF-8: ASCII letters only) */
    if(kind==DETECT_KEYS)return !strcmp(name,"prod.keys");
    const char* ext=strrchr(name,'.');if(!ext)return 0;
    if(!strcmp(ext,".nsp") || !strcmp(ext,".ns0")) {   /* the title ID inside wins over the file name */
        int t=nsp_title(path);
        if(t)return kind==DETECT_BASE?t==1:kind==DETECT_UPDATE?t==2 && !strcmp(ext,".nsp"):t==3 && !strcmp(ext,".nsp");
    }
    int update=strstr(name,"update") || strstr(name,"[upd]") || strstr(name,"ac50800");
    int pass=strstr(name,"dlc") || strstr(name,"pass") || strstr(name,"ac51001");
    /* .xc0 / .ns0: the first part of a split dump (FAT32 cartridge dumps); the importer joins the parts */
    if(kind==DETECT_BASE)return !strcmp(ext,".xci") || !strcmp(ext,".xc0") || ((!strcmp(ext,".nsp") || !strcmp(ext,".ns0")) && !update && !pass);
    return !strcmp(ext,".nsp") && (kind==DETECT_UPDATE ? update : pass);
}
static void detection_candidate(const char* path,char* candidate,int* count) {
    if(strlen(path)>=MAX_PATH*2 || !strcmp(candidate,path))return;
    if(!*count)memcpy(candidate,path,strlen(path)+1);
    ++*count;
}
static void scan_local_folder(const char* dir,int kind,int depth,char* candidate,int* count) {
    if(extracted_folder(dir)) {
        if(kind==DETECT_FOLDER){detection_candidate(dir,candidate,count);return;}
        if(depth>0)return; /* Never descend into the extracted game's asset tree. */
    }
    /* wide calls: a file name can hold characters the ANSI code page lacks; paths handed on are UTF-8 */
    wchar_t wdir[MAX_PATH*2],pattern[MAX_PATH*2+4];if(!to_wide(dir,wdir,MAX_PATH*2))return;
    _snwprintf(pattern,MAX_PATH*2+4,L"%ls\\*",wdir);pattern[MAX_PATH*2+3]=0;
    WIN32_FIND_DATAW file;HANDLE search=FindFirstFileW(pattern,&file);if(search==INVALID_HANDLE_VALUE)return;
    do {
        if(!wcscmp(file.cFileName,L".") || !wcscmp(file.cFileName,L".."))continue;
        wchar_t wpath[MAX_PATH*3];_snwprintf(wpath,MAX_PATH*3,L"%ls\\%ls",wdir,file.cFileName);wpath[MAX_PATH*3-1]=0;
        char path[MAX_PATH*6],name[MAX_PATH*4];to_utf8(wpath,path,sizeof path);to_utf8(file.cFileName,name,sizeof name);
        if(!*path || strlen(path)>=MAX_PATH*2)continue;
        if(file.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            if(depth>0 && !(file.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))scan_local_folder(path,kind,depth-1,candidate,count);
        } else if(kind!=DETECT_FOLDER && detected_name(name,path,kind))detection_candidate(path,candidate,count);
    } while(FindNextFileW(search,&file));
    FindClose(search);
}
static int discover_local(int kind,char* out) {
    int count=0;char root[MAX_PATH*2],candidate[MAX_PATH*2]="";
    /* Root files and gamefiles (at most two subfolder levels), never whole drives. */
    snprintf(root,sizeof root,"%s",g_dir);scan_local_folder(root,kind,0,candidate,&count);
    snprintf(root,sizeof root,"%sgamefiles",g_dir);scan_local_folder(root,kind,2,candidate,&count);
    if(kind==DETECT_KEYS){snprintf(root,sizeof root,"%skeys",g_dir);scan_local_folder(root,kind,0,candidate,&count);}
    out[0]=0;if(count==1)memcpy(out,candidate,strlen(candidate)+1);
    return count;
}
