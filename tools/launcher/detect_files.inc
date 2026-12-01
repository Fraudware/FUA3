/* Bounded local discovery. Only filenames/attributes are inspected, never keys. */
enum { DETECT_BASE, DETECT_UPDATE, DETECT_PASS, DETECT_KEYS, DETECT_FOLDER };
static int extracted_folder(const char* folder) {
    char path[MAX_PATH*3];
    snprintf(path,sizeof path,"%s\\exefs\\main",folder);if(!local_file(path))return 0;
    snprintf(path,sizeof path,"%s\\romfs",folder);DWORD attr=GetFileAttributesA(path);
    return attr!=INVALID_FILE_ATTRIBUTES && (attr&FILE_ATTRIBUTE_DIRECTORY);
}
static int detected_name(const char* filename,int kind) {
    char name[MAX_PATH];snprintf(name,sizeof name,"%s",filename);CharLowerBuffA(name,(DWORD)strlen(name));
    if(kind==DETECT_KEYS)return !strcmp(name,"prod.keys");
    const char* ext=strrchr(name,'.');if(!ext)return 0;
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
    char pattern[MAX_PATH*3];snprintf(pattern,sizeof pattern,"%s\\*",dir);
    WIN32_FIND_DATAA file;HANDLE search=FindFirstFileA(pattern,&file);if(search==INVALID_HANDLE_VALUE)return;
    do {
        if(!strcmp(file.cFileName,".") || !strcmp(file.cFileName,".."))continue;
        char path[MAX_PATH*3];snprintf(path,sizeof path,"%s\\%s",dir,file.cFileName);
        if(strlen(path)>=MAX_PATH*2)continue;
        if(file.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            if(depth>0 && !(file.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))scan_local_folder(path,kind,depth-1,candidate,count);
        } else if(kind!=DETECT_FOLDER && detected_name(file.cFileName,kind))detection_candidate(path,candidate,count);
    } while(FindNextFileA(search,&file));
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
