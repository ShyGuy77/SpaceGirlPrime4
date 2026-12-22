// Small single-disk ZIP32 writer. STORE only, fixed ASCII names, no extra fields.
// Build the archive in bounded memory and read back every byte before publishing.
static void u16(unsigned char *&p,unsigned n) { *p++=(unsigned char)n; *p++=(unsigned char)(n>>8); }
static void u32(unsigned char *&p,unsigned n) { u16(p,n); u16(p,n>>16); }
static unsigned pack(const Snapshot *z,unsigned char *start) {
    unsigned char *p=start;
    unsigned offsets[MaxEntries],central=0;
    if (!z->count || z->count>MaxEntries || z->used>Total) return 0;
    for (int pass=0;pass<2;pass++) {
        if (pass) central=(unsigned)(p-start);
        for (unsigned i=0;i<z->count;++i) {
            const Member &m=z->members[i];
            unsigned len=(unsigned)strlen(m.name);
            if (pass) { u32(p,0x02014b50); u16(p,20); }
            else { offsets[i]=(unsigned)(p-start); u32(p,0x04034b50); }
            u16(p,20); u16(p,0); u16(p,0); u16(p,0); u16(p,33); // 1980-01-01
            u32(p,m.crc); u32(p,m.size); u32(p,m.size); u16(p,len); u16(p,0);
            if (pass) {
                u16(p,0); u16(p,0); u16(p,0); u32(p,0); u32(p,offsets[i]);
            }
            memcpy(p,m.name,len);
            p+=len;
            if (!pass) { memcpy(p,m.bytes,m.size); p+=m.size; }
        }
    }
    unsigned size=(unsigned)(p-start)-central;
    u32(p,0x06054b50); u16(p,0); u16(p,0); u16(p,z->count); u16(p,z->count);
    u32(p,size); u32(p,central); u16(p,0);
    return (unsigned)(p-start);
}
static Result commit_zip(HANDLE file,const wchar_t *dest,Control *c,unsigned char *bytes,unsigned n) {
    unsigned char verify[65536];
    for (int pass=0;pass<2;pass++) {
        LARGE_INTEGER zero={};
        if (pass && (!FlushFileBuffers(file) || !SetFilePointerEx(file,zero,nullptr,FILE_BEGIN))) return WriteError;
        for (unsigned i=0;i<n;) {
            if (check(c)!=Ok) return check(c);
            DWORD size=n-i>sizeof verify?sizeof verify:n-i,done=0;
#ifdef MP4_DIAG_TEST
            if (!pass && c->fault==1) { SetLastError(ERROR_DISK_FULL); return WriteError; }
            if (!pass && c->fault==2) InterlockedExchange(&c->cancel,1);
#endif
            if (pass) {
                if (!ReadFile(file,verify,size,&done,nullptr) || done!=size || memcmp(verify,bytes+i,size)) return VerifyError;
            } else {
                if (!WriteFile(file,bytes+i,size,&done,nullptr)) return WriteError;
#ifdef MP4_DIAG_TEST
                if (c->fault==3) --done;
                if (c->fault==4) bytes[i]^=1;
#endif
                if (done!=size) return WriteError;
            }
            i+=size;
        }
    }
    if (check(c)!=Ok) return check(c);
#ifdef MP4_DIAG_TEST
    if (c->fault==5) return RenameError;
#endif
    DWORD length=(DWORD)(wcslen(dest)*sizeof(wchar_t)),cap=sizeof(FILE_RENAME_INFO)+length;
    FILE_RENAME_INFO *rename=(FILE_RENAME_INFO*)calloc(1,cap);
    if (!rename) return NoMemory;
    rename->FileNameLength=length;
    memcpy(rename->FileName,dest,length);
    // ReplaceIfExists is FALSE. This handle is still exclusive.
    BOOL published=SetFileInformationByHandle(file,FileRenameInfo,rename,cap);
    free(rename);
    return published?Ok:RenameError;
}
struct ExportWork {
    Directory dir;
    wchar_t tmp[MaxPath],dest[MaxPath];
    unsigned char bytes[Total+MaxEntries*256+22];
};
static Result publish(const Snapshot *s,const wchar_t *folder,Control *c,Output *out,ExportWork *w) {
    if (!pin(&w->dir,folder,c)) return check(c)==Ok?Invalid:check(c);
    unsigned n=pack(s,w->bytes);
    if (!n) return Invalid;
    SYSTEMTIME t;
    GetSystemTime(&t);
    GUID nonce={};
    if (FAILED(CoCreateGuid(&nonce))) return Denied;
    unsigned random=nonce.Data1;
#ifdef MP4_DIAG_TEST
    if (c->fault==6) return Denied;
    if (c->fault==7) { t={}; random=0; }
#endif
    wchar_t leaf[100];
    swprintf(leaf,100,L"MP4ReCOMP-Diagnostics_%04u%02u%02uT%02u%02u%02uZ_%08x.zip",
             t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,random);
    if (!join(w->dest,w->dir.path,leaf)) return Invalid;
    wcscat(leaf,L".partial");
    if (!join(w->tmp,w->dir.path,leaf)) return Invalid;
    if (check(c)!=Ok) return check(c);
    HANDLE h=CreateFileW(w->tmp,GENERIC_READ|GENERIC_WRITE|DELETE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (h==INVALID_HANDLE_VALUE) { out->error=GetLastError(); return Denied; }
    Result result=canonical(&w->dir,h,w->tmp)?commit_zip(h,w->dest,c,w->bytes,n):Denied;
    if (result!=Ok) {
        out->error=GetLastError();
        FILE_DISPOSITION_INFO discard={TRUE};
        SetFileInformationByHandle(h,FileDispositionInfo,&discard,sizeof discard);
    }
    CloseHandle(h);
    if (result==Ok) wcscpy(out->path,w->dest+4);
    return result;
}
static __attribute__((used)) Result export_zip(const Snapshot *s,const wchar_t *folder,Control *c,Output *out) {
    if (!out) return Invalid;
    out->path[0]=0;
    out->error=0;
    if (!s || !c || !folder) return Invalid;
    if (check(c)!=Ok) return check(c);
    ExportWork *w=(ExportWork*)calloc(1,sizeof(ExportWork));
    if (!w) return NoMemory;
    Result result=publish(s,folder,c,out,w);
    unpin(&w->dir);
    free(w);
    return result;
}
