// On-demand Windows diagnostics. Internal to launcher.mm, also compiled by the private headless tests.
#pragma once
#include <windows.h>
#include <dxgi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdarg.h>

namespace mp4diag {
namespace {
constexpr unsigned MaxPath=32768, MiB=1024*1024, LogCap=2*MiB, Total=10*MiB, MaxEntries=32, MaxSources=28;
enum Scope { Launcher=1, Gameplay=2, Both=3 };
enum Kind { Prep, Status, Helper, Gui, Backup, Play, Previous, Crash };
enum Result { Ok, Cancelled, TimedOut, Invalid, Limit, NoMemory, Denied, WriteError, VerifyError, RenameError };
static __attribute__((used)) const char *message(Result code) {
    static const char *const msgs[]={"Complete","Cancelled","Time limit reached","Invalid request or local folder",
        "Snapshot limit reached","Out of memory","Cannot open local destination","Could not write report",
        "Report verification failed","Could not publish report. Check permissions and existing files."};
    return (unsigned)code<sizeof msgs/sizeof *msgs ? msgs[code] : "Unknown error";
}
struct Request {
    wchar_t install[MaxPath],data[MaxPath],prepare[MaxPath];
    Scope scope;
    int aa,af,screen,hdr,fifo; // -1 for unavailable
};
struct Control {
    volatile LONG cancel;
    ULONGLONG deadline;
#ifdef MP4_DIAG_TEST
    int fault;
    void (*after_open)(const wchar_t *);
    bool mock;
#endif
};
static Result check(Control *c) {
    if (InterlockedCompareExchange(&c->cancel,0,0)) return Cancelled;
    return GetTickCount64()>=c->deadline ? TimedOut : Ok;
}
// Counters from recognized events of one source (DIAG-02). Sums of milliseconds are kept in tenths.
// Interval values are window maxima (one per reporting window), never frame counts. Frame-level values come
// only from the runtime's [slow] and [hitch] lines. The session fingerprint stays in memory and is never exported.
constexpr unsigned Gates[4]={34,50,100,250};
enum Sub { SubUnpack, SubHash, SubPipeline, SubProgram, SubTranslate, SubCount };
struct Observation {
    unsigned intervals,frame,fps10,max_ms,skipped,hitches;
    bool crash;
    unsigned worst_ms,over[4],first_t10,last_t10,print_rows;
    unsigned long long print;
    unsigned hitch_worst;
    unsigned slow,slow_worst,slow_over[2],slow_past,slow_load;      // itemized [slow] frames; per-minute counts
    bool totals;
    unsigned tot_frames,tot_limit,tot_logged,tot_past,tot_load;     // [slow] at exit (DIAG-02 runtime)
    unsigned sub_frames[SubCount];
    unsigned long long sub_t10[SubCount],gpu_wait_t10,present_t10,dlaa_t10;
    unsigned dlaa,black;
    bool cfg_present,cfg_slow,exit_seen;
    unsigned cfg_interval10,cfg_hitch_ms,cfg_frame_log,cfg_black,cfg_slow_ms,cfg_slow_lines,cfg_slow_all;
};
struct Source {
    Kind kind;
    Scope category;
    char name[72],utc[32];
    const char *status,*reason;
    unsigned omitted;
    Observation obs;
    bool head_cut;      // the bounded tail started after the start of the file
    unsigned session;   // 1-based exported ordinal (S1 = newest by file role), 0 = none
    int dup;            // index of the counted source of the same session, -1 = counted itself
};
struct Member { char name[72]; const char *bytes; unsigned size,crc; };
struct Snapshot {
    Member members[MaxEntries];
    Source sources[MaxSources];
    unsigned count,ns,used;
    bool limited;
    char stamp[32],payload[Total];
    char card[8192];    // gameplay session lines, literally the same text as in summary.txt (DIAG-02)
};
struct Output { wchar_t path[MaxPath]; DWORD error; };
struct Buffer { char *data; unsigned cap,len; };
static bool put(Buffer &b,const char *format,...) {
    va_list args;
    va_start(args,format);
    int n=vsnprintf(b.data+b.len,b.cap-b.len,format,args);
    va_end(args);
    if (n<0 || (unsigned)n>=b.cap-b.len) return false;
    b.len+=n;
    return true;
}
static unsigned crc32_zip(const char *s,unsigned size) {
    unsigned v=~0u;
    for (unsigned i=0;i<size;++i) {
        v^=(unsigned char)s[i];
        for (int j=0;j<8;++j) v=(v>>1)^((0u-(v&1))&0xedb88320u);
    }
    return ~v;
}
static bool add(Snapshot *z,const char *name,const char *bytes,unsigned size) {
    if (z->count>=MaxEntries || size>Total-z->used || !size || strlen(name)>=sizeof(Member::name) ||
        !*name || *name=='/' || strstr(name,"..") || strstr(name,"//") ||
        name[strspn(name,"abcdefghijklmnopqrstuvwxyz0123456789-./")]) return false;
    for (unsigned i=0;i<z->count;i++) if (!strcmp(z->members[i].name,name)) return false;
    Member &m=z->members[z->count++];
    strcpy(m.name,name);
    m.bytes=z->payload+z->used;
    memcpy(z->payload+z->used,bytes,size);
    z->used+=size;
    m.size=size;
    m.crc=crc32_zip(bytes,size);
    return true;
}
static void timestamp(const SYSTEMTIME &t,char out[32]) {
    snprintf(out,32,"%04u-%02u-%02uT%02u:%02u:%02uZ",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond);
}
#include "diag_events.h"

// Only local absolute directories. Pin each component until the final handle is open.
// Never open a reparse target or use a second path-based open to read a validated file.
struct Directory {
    wchar_t path[MaxPath],scratch[MaxPath];
    HANDLE handles[128];
    unsigned count;
};
static void unpin(Directory *d) {
    while (d->count) CloseHandle(d->handles[--d->count]);
}
static bool canonical(Directory *d,HANDLE h,const wchar_t *wanted) {
    DWORD n=GetFinalPathNameByHandleW(h,d->scratch,MaxPath,FILE_NAME_NORMALIZED|VOLUME_NAME_DOS);
    return n && n<MaxPath && CompareStringOrdinal(d->scratch,-1,wanted,-1,TRUE)==CSTR_EQUAL;
}
static bool pin(Directory *d,const wchar_t *path,Control *c) {
    unpin(d);
    SetLastError(ERROR_INVALID_NAME);
    if (!path || !*path || !wcschr(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ",path[0]) ||
        path[1]!=L':' || path[2]!=L'\\' || wcslen(path)>MaxPath-160 || wcspbrk(path+2,L"/*?:\"<>|")) return false;
    wchar_t drive[]={path[0],L':',L'\\',0};
    UINT type=GetDriveTypeW(drive);
    if (type!=DRIVE_FIXED && type!=DRIVE_REMOVABLE) return false;
    swprintf(d->path,MaxPath,L"\\\\?\\%ls",path);
    size_t len=wcslen(d->path);
    if (len>7 && d->path[len-1]==L'\\') d->path[--len]=0;
    for (wchar_t *p=d->path+7;*p;) {
        wchar_t *end=wcschr(p,L'\\');
        if (!end) end=d->path+len;
        if (p==end || end[-1]=='.' || end[-1]==' ' || d->count>=128 || check(c)!=Ok) return false;
        wchar_t saved=*end;
        *end=0;
        HANDLE h=CreateFileW(d->path,FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (h==INVALID_HANDLE_VALUE) return false;
        d->handles[d->count++]=h;
        BY_HANDLE_FILE_INFORMATION info={};
        if (!GetFileInformationByHandle(h,&info) || !(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) || !canonical(d,h,d->path)) {
            SetLastError(ERROR_CANT_ACCESS_FILE);
            return false;
        }
        *end=saved;
        if (!saved) break;
        p=end+1;
    }
    return true;
}
static bool join(wchar_t *out,const wchar_t *path,const wchar_t *leaf) {
    size_t n=wcslen(path);
    if (!n || n+wcslen(leaf)+2>=MaxPath) return false;
    swprintf(out,MaxPath,L"%ls%ls%ls",path,path[n-1]==L'\\'?L"":L"\\",leaf);
    return true;
}
static bool retained(const wchar_t *s,bool gui) {
    if (!gui) return wcslen(s)==25 && !wcsncmp(s,L"crash-",6) && wcsspn(s+6,L"0123456789")==8 &&
        s[14]=='-' && wcsspn(s+15,L"0123456789")==6 && !wcscmp(s+21,L".log");
    const wchar_t *prefix=L"mp4recomp-backup-";
    if (wcsncmp(s,prefix,wcslen(prefix))) return false;
    s+=wcslen(prefix);
    if (wcsspn(s,L"0123456789abcdef")!=16 || s[16]!='-') return false;
    size_t n=wcsspn(s+17,L"0123456789");
    return n && n<=10 && !wcscmp(s+17+n,L".log");
}
struct Input { Kind kind; wchar_t leaf[64]; const char *label; };
// Local folder action only. The UI owns this lease through the native folder
// action and releases it with unpin(). No raw filename, command line or URI.
static __attribute__((used)) Result locate(const Request *r,Kind kind,Control *c,Directory *lease) {
    if (!r || !c || !lease || (unsigned)kind>Crash) return Invalid;
    wchar_t logs[MaxPath]={};
    if (kind>=Play && !join(logs,r->data,L"logs")) return Invalid;
    const wchar_t *root=kind<Gui?r->prepare:kind<=Backup?r->install:logs;
    if (!pin(lease,root,c)) {
        unpin(lease);
        lease->path[0]=0;
        return check(c)==Ok?Denied:check(c);
    }
    return Ok;
}
struct Work {
    Directory dir;
    wchar_t path[MaxPath],logs[MaxPath];
    Input in[16];
    unsigned count;
    BY_HANDLE_FILE_INFORMATION gui;
    bool hasGui;
    unsigned rawSize;
    bool partialHead,changed;
    char raw[LogCap+1],log[LogCap+1];
};
static void discover(Work *w,const wchar_t *root,bool gui,Snapshot *z,Control *c) {
    if (!pin(&w->dir,root,c)) return;
    join(w->path,w->dir.path,gui?L"mp4recomp-backup-*.log":L"crash-*.log");
    WIN32_FIND_DATAW data;
    HANDLE find=FindFirstFileW(w->path,&data);
    if (find==INVALID_HANDLE_VALUE) {
        if (GetLastError()!=ERROR_FILE_NOT_FOUND) z->limited=true;
        return;
    }
    unsigned start=w->count,scanned=0;
    do {
        if (++scanned>64 || check(c)!=Ok) { z->limited=true; break; }
        if (!retained(data.cFileName,gui)) continue;
        unsigned pos=start;
        while (pos<w->count && wcscmp(w->in[pos].leaf,data.cFileName)>0) ++pos;
        if (w->count-start<(gui?5u:3u)) ++w->count;
        else z->limited=true;
        if (pos>=w->count) continue;
        for (unsigned i=w->count-1;i>pos;--i) w->in[i]=w->in[i-1];
        w->in[pos]={gui?Backup:Crash,L"",gui?"backup":"crash"};
        wcscpy(w->in[pos].leaf,data.cFileName);
    } while (FindNextFileW(find,&data));
    if (GetLastError()!=ERROR_NO_MORE_FILES) z->limited=true;
    FindClose(find);
}
static bool same(const BY_HANDLE_FILE_INFORMATION &a,const BY_HANDLE_FILE_INFORMATION &b) {
    return a.dwVolumeSerialNumber==b.dwVolumeSerialNumber && a.nFileIndexLow==b.nFileIndexLow && a.nFileIndexHigh==b.nFileIndexHigh;
}
static void state(Source &s,const char *status,const char *reason) { s.status=status; s.reason=reason; }
static void read_source(Work *w,const wchar_t *root,const Input &in,Source &s,Control *c) {
    w->rawSize=0;
    state(s,"withheld","unsafe or unavailable root");
    if (!*root) return;
    if (!pin(&w->dir,root,c) || !join(w->path,w->dir.path,in.leaf)) {
        if (GetLastError()==ERROR_PATH_NOT_FOUND || GetLastError()==ERROR_FILE_NOT_FOUND) state(s,"missing","folder absent");
        else state(s,"failed","folder unavailable or unsafe");
        return;
    }
    HANDLE h=CreateFileW(w->path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                         nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (h==INVALID_HANDLE_VALUE) {
        if (GetLastError()==ERROR_FILE_NOT_FOUND) state(s,"missing","no log");
        else state(s,"failed","locked or unreadable");
        return;
    }
    BY_HANDLE_FILE_INFORMATION info={};
    LARGE_INTEGER size={};
    bool ok=GetFileType(h)==FILE_TYPE_DISK && GetFileInformationByHandle(h,&info) &&
        !(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DEVICE|FILE_ATTRIBUTE_OFFLINE)) &&
        canonical(&w->dir,h,w->path) && GetFileSizeEx(h,&size);
    if (ok && in.kind==Gui) {
        w->gui=info;
        w->hasGui=true;
        // NTFS latest may have exactly one second name, which must be a known session here.
        if (info.nNumberOfLinks==2) {
            ok=false;
            for (unsigned i=0;i<w->count;++i) if (w->in[i].kind==Backup) {
                join(w->path,w->dir.path,w->in[i].leaf);
                HANDLE alias=CreateFileW(w->path,FILE_READ_ATTRIBUTES,7,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
                BY_HANDLE_FILE_INFORMATION other={};
                if (alias!=INVALID_HANDLE_VALUE) {
                    ok=GetFileInformationByHandle(alias,&other) && same(info,other) && canonical(&w->dir,alias,w->path);
                    CloseHandle(alias);
                    if (ok) break;
                }
            }
            join(w->path,w->dir.path,in.leaf);
        } else ok=info.nNumberOfLinks==1;
    } else if (ok && in.kind==Backup && w->hasGui && same(w->gui,info)) {
        state(s,"withheld","same file as GUI log");
        CloseHandle(h);
        return;
    } else ok=ok && info.nNumberOfLinks==1;
    if (!ok) { state(s,"withheld","unsafe file type or link"); CloseHandle(h); return; }
    SYSTEMTIME t;
    if (FileTimeToSystemTime(&info.ftLastWriteTime,&t)) timestamp(t,s.utc);
    if (size.QuadPart>64*MiB) { state(s,"withheld","input exceeds 64 MiB"); CloseHandle(h); return; }
    if (!size.QuadPart) { state(s,"missing","empty"); CloseHandle(h); return; }
#ifdef MP4_DIAG_TEST
    if (c->after_open) c->after_open(w->path);
#endif
    LARGE_INTEGER offset={};
    if (size.QuadPart>LogCap) offset.QuadPart=size.QuadPart-LogCap;
    unsigned want=(unsigned)(size.QuadPart-offset.QuadPart),n=0;
    ok=SetFilePointerEx(h,offset,nullptr,FILE_BEGIN);
    while (ok && n<want && check(c)==Ok) {
        DWORD got=0;
        ok=ReadFile(h,w->raw+n,want-n>65536?65536:want-n,&got,nullptr) && got;
        n+=got;
    }
    LARGE_INTEGER after={};
    ok=ok && GetFileSizeEx(h,&after) && after.QuadPart>=size.QuadPart;
    CloseHandle(h);
    if (!ok || n!=want) { state(s,"failed","read interrupted"); return; }
    w->rawSize=n;
    w->partialHead=offset.QuadPart!=0;
    w->changed=after.QuadPart!=size.QuadPart;
}
static void project(Work *w,Source &s,Snapshot *z,Control *c) {
    unsigned n=w->rawSize;
    s.head_cut=w->partialHead;
    Buffer b={w->log,LogCap+1,0};
    bool cut=w->partialHead || w->changed;
    for (unsigned i=0;i<n;) {
        if (check(c)!=Ok) return;
        char *p=w->raw+i,*end=(char*)memchr(p,'\n',n-i);
        if (!end) { cut=true; ++s.omitted; break; }
        bool partial=!i && w->partialHead;
        i=(unsigned)(end-w->raw)+1;
        if (end>p && end[-1]=='\r') --end;
        if (partial || end-p>4096) { ++s.omitted; cut=true; continue; }
        if (p==end) continue;
        char line[4097];
        memcpy(line,p,end-p);
        line[end-p]=0;
        end=line+(end-p);
        p=line;
        if (strspn(p," !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_" "\x60" "abcdefghijklmnopqrstuvwxyz{|}~")!=(size_t)(end-p)) {
            ++s.omitted; continue;
        }
        char event[256];
        bool recognized=s.category==Launcher ? launcher_event(p,s.kind,event) : runtime_event(p,s.obs,event);
        if (!recognized) { ++s.omitted; continue; }
        if (b.len+300>=b.cap) { cut=true; break; }
        put(b,"%s\n",event);
    }
    if (!b.len) { state(s,"withheld",cut?"no complete recognized events in bounded tail":"no recognized events"); return; }
    if (cut) put(b,"[limited to complete events in bounded window]\n");
    if (z->used+b.len>Total-131072 || !add(z,s.name,b.data,b.len)) { state(s,"withheld","payload limit"); return; }
    state(s,cut?"truncated":"included",cut?"bounded or changing input":s.omitted?"unrecognized lines omitted":"recognized events");
}

static bool model(char *s) {
    return *s && !s[strspn(s,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789()-+. @")];
}
static bool hardware(Snapshot *z, Control *c) {
    char cpu[128]="unknown",gpu[192]="unknown",driver[48]="unknown",os[64]="unknown";
    const char *vendor="unknown",*arch="unknown";
    unsigned cores=0;
    unsigned long long ram=0,dedicated=0,shared=0;
#ifdef MP4_DIAG_TEST
    if (c->mock) { shared=4096; }
    else
#endif
    {
        SYSTEM_INFO sys={};
        GetNativeSystemInfo(&sys);
        arch=sys.wProcessorArchitecture==PROCESSOR_ARCHITECTURE_AMD64?"x64":
             sys.wProcessorArchitecture==PROCESSOR_ARCHITECTURE_ARM64?"arm64":"unknown";
        cores=GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        MEMORYSTATUSEX m={};
        m.dwLength=sizeof m;
        if (GlobalMemoryStatusEx(&m)) ram=m.ullTotalPhys/MiB;
        OSVERSIONINFOW v={};
        v.dwOSVersionInfoSize=sizeof v;
        auto rtl=(LONG (WINAPI *)(OSVERSIONINFOW*))GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlGetVersion");
        if (rtl && rtl(&v)==0) snprintf(os,sizeof os,"Windows API %lu.%lu.%lu",v.dwMajorVersion,v.dwMinorVersion,v.dwBuildNumber);
        DWORD n=sizeof cpu;
        if (RegGetValueA(HKEY_LOCAL_MACHINE,"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0","ProcessorNameString",
                        RRF_RT_REG_SZ,nullptr,cpu,&n)!=ERROR_SUCCESS || !model(cpu)) strcpy(cpu,"unknown");
        HMODULE dx=LoadLibraryExW(L"dxgi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dx) {
            auto create=(HRESULT (WINAPI *)(REFIID,void**))GetProcAddress(dx,"CreateDXGIFactory1");
            static const GUID factoryId={0x770aae78,0xf26f,0x4dba,{0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87}};
            static const GUID deviceId={0x54ec77fa,0x1377,0x44e6,{0x8c,0x32,0x88,0xfd,0x5f,0x44,0xc8,0x4c}};
            IDXGIFactory1 *factory=nullptr;
            if (create && SUCCEEDED(create(factoryId,(void**)&factory))) {
                IDXGIAdapter1 *adapter=nullptr;
                for (unsigned i=0;i<16 && check(c)==Ok && SUCCEEDED(factory->EnumAdapters1(i,&adapter));++i) {
                    DXGI_ADAPTER_DESC1 desc={};
                    bool found=SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE);
                    if (found) {
                        desc.Description[127]=0;
                        if (!WideCharToMultiByte(CP_UTF8,0,desc.Description,-1,gpu,sizeof gpu,nullptr,nullptr) || !model(gpu))
                            strcpy(gpu,"unknown");
                        vendor=desc.VendorId==0x10de?"NVIDIA":desc.VendorId==0x1002?"AMD":desc.VendorId==0x8086?"Intel":"unknown";
                        dedicated=desc.DedicatedVideoMemory/MiB;
                        shared=desc.SharedSystemMemory/MiB;
                        LARGE_INTEGER ver={};
                        if (SUCCEEDED(adapter->CheckInterfaceSupport(deviceId,&ver)) && ver.QuadPart)
                            snprintf(driver,sizeof driver,"%u.%u.%u.%u",HIWORD(ver.HighPart),LOWORD(ver.HighPart),HIWORD(ver.LowPart),LOWORD(ver.LowPart));
                    }
                    adapter->Release();
                    if (found) break;
                }
                factory->Release();
            }
            FreeLibrary(dx);
        }
    }
    char text[2048],nums[4][32];
    unsigned long long values[]={cores,ram,dedicated,shared};
    for (int i=0;i<4;i++) {
        if (values[i]) snprintf(nums[i],32,"%llu",values[i]);
        else strcpy(nums[i],"null");
    }
    int n=snprintf(text,sizeof text,
        "{\n \"program\":\"" LARECOMP_VERSION "\",\"renderer_build\":\"Vulkan\",\"game_target\":\"1.1.0\","
        "\"proton\":null,\n \"os\":\"%s\",\"arch\":\"%s\",\"cpu\":\"%s\",\"logical_processors\":%s,\"ram_mib\":%s,\n"
        " \"adapter_source\":\"first DXGI hardware adapter, active adapter unknown\",\"gpu\":\"%s\",\"vendor\":\"%s\","
        "\"driver_dxgi\":\"%s\",\"dedicated_video_mib\":%s,\"shared_system_mib\":%s\n}\n",
        os,arch,cpu,nums[0],nums[1],gpu,vendor,driver,nums[2],nums[3]);
    return n>0 && n<(int)sizeof text && add(z,"system.json",text,n);
}
static bool metadata(const Request *r,Snapshot *z,Control *c) {
    if (!hardware(z,c)) return false;
    const char *aa[]={"native","dlaa","fsr2","fsr3.1"},*screen[]={"windowed","borderless","fullscreen"};
    char settings[768];
    int n=snprintf(settings,sizeof settings,
        "{\"source\":\"launcher settings at collection, overrides unknown\",\"requested_aa\":\"%s\","
        "\"af\":\"%s\",\"screen\":\"%s\",\"hdr\":\"%s\",\"pacing\":\"%s\","
        "\"effective_source\":\"per-log events only\",\"compatibility\":null,\"threads\":null,\"internal_size\":null,\"output_size\":null}\n",
        (unsigned)r->aa<4?aa[r->aa]:"unknown",r->af==0?"game":r->af==2?"2x":r->af==4?"4x":r->af==8?"8x":r->af==16?"16x":"unknown",
        (unsigned)r->screen<3?screen[r->screen]:"unknown",r->hdr==0?"off":r->hdr==1?"on":"unknown",
        r->fifo==0?"mailbox":r->fifo==1?"fifo":"unknown");
    return n>0 && n<(int)sizeof settings && add(z,"settings.json",settings,n);
}
// ---- DIAG-02 gameplay sessions: which sources hold the same session, and what each session measured.
static bool counted_status(const Source &s) { return !strcmp(s.status,"included") || !strcmp(s.status,"truncated"); }
static bool measured(const Observation &a) {
    return a.intervals || a.hitches || a.slow || a.slow_past || a.slow_load || a.totals || a.dlaa || a.black ||
           a.cfg_present || a.cfg_slow;
}
static bool cut(const Source &s) { return s.head_cut || !strcmp(s.status,"truncated"); }
// Which copy of one session is counted when they are equally long: the console logs, then the GUI log, then copies.
static int rank(Kind k) { return k==Play?0:k==Previous?1:k==Gui?2:k==Backup?3:4; }
// Group the gameplay sources into sessions. Two sources are one session when their first interval rows match
// (a rotated, copied or published log). The longer copy is counted; the other is listed as a duplicate.
// S1 is the newest by file role: the session holding play.log, else the current GUI log. Never by clock.
static unsigned sessions(Snapshot *z,int canon[MaxSources],bool *newest_known) {
    unsigned temp[MaxSources]={},n=0;
    for (unsigned i=0;i<z->ns;i++) { z->sources[i].session=0; z->sources[i].dup=-1; }
    for (unsigned i=0;i<z->ns;i++) {
        const Source &s=z->sources[i];
        if (s.category!=Gameplay || !counted_status(s) || !measured(s.obs)) continue;
        unsigned k=n;
        if (s.obs.print_rows)
            for (unsigned j=0;j<n;j++) {
                const Observation &c=z->sources[canon[j]].obs;
                if (c.print_rows==s.obs.print_rows && c.print==s.obs.print) { k=j; break; }
            }
        if (k==n) canon[n++]=(int)i;
        else {
            const Source &c=z->sources[canon[k]];
            const bool longer=s.obs.intervals>c.obs.intervals, same=s.obs.intervals==c.obs.intervals;
            if (longer || (same && cut(c) && !cut(s)) || (same && cut(c)==cut(s) && rank(s.kind)<rank(c.kind))) canon[k]=(int)i;
        }
        temp[i]=k+1;
    }
    int first=-1;
    const Kind roles[2]={Play,Gui};
    for (Kind want : roles) for (unsigned i=0;i<z->ns && first<0;i++)
        if (temp[i] && z->sources[i].kind==want) first=(int)temp[i]-1;
    *newest_known=first>=0;
    unsigned order[MaxSources],m=0;   // new ordinal -> old session
    if (first>=0) order[m++]=(unsigned)first;
    for (unsigned k=0;k<n;k++) if ((int)k!=first) order[m++]=k;
    int canon2[MaxSources];
    unsigned remap[MaxSources]={};
    for (unsigned j=0;j<m;j++) { canon2[j]=canon[order[j]]; remap[order[j]]=j+1; }
    for (unsigned j=0;j<m;j++) canon[j]=canon2[j];
    for (unsigned i=0;i<z->ns;i++) if (temp[i]) {
        Source &s=z->sources[i];
        s.session=remap[temp[i]-1];
        if ((int)i!=canon[s.session-1]) s.dup=canon[s.session-1];
    }
    return m;
}
static void dec(Buffer &b,unsigned long long t10) { put(b,"%llu.%llu",t10/10,t10%10); }
static void session_json(Buffer &b,const Source &s,unsigned ordinal,bool newest) {
    const Observation &a=s.obs;
    const bool c=cut(s);
    put(b,"  {\"session\":\"S%u\",\"role\":\"%s\",\"counted_source\":\"%s\",\n",ordinal,newest?"newest":"historical",s.name);
    put(b,"   \"coverage\":{\"head_cut\":%s,\"tail_changing_or_cut\":%s,\"end_marker\":\"%s\"},\n",
        s.head_cut?"true":"false",strcmp(s.status,"truncated")?"false":"true",
        a.exit_seen?"exit requested":a.crash?"crash marker":"none observed");
    put(b,"   \"telemetry\":{\"present_settings\":%s,\"slow_settings\":%s",a.cfg_present?"\"logged\"":"null",
        a.cfg_slow?"\"logged\"":"null");
    if (a.cfg_present) { put(b,",\"fps_interval_s\":"); dec(b,a.cfg_interval10); put(b,",\"hitch_ms\":%u,\"frame_log\":%s,\"black_probe\":%s",
        a.cfg_hitch_ms,a.cfg_frame_log?"true":"false",a.cfg_black?"true":"false"); }
    if (a.cfg_slow) put(b,",\"slow_frame_ms\":%u,\"slow_lines_per_min\":%u,\"slow_all\":%s",a.cfg_slow_ms,a.cfg_slow_lines,
        a.cfg_slow_all?"true":"false");
    put(b,"},\n");
    // Interval maxima: one per reporting window.
    if (a.intervals) {
        put(b,"   \"intervals\":{\"basis\":\"window maximum: the longest gap in each reporting window, not a frame count\","
              "\"status\":\"%s\",\"windows\":%u,\"window_s\":",c?"partial":"complete",a.intervals);
        if (a.cfg_present) dec(b,a.cfg_interval10); else put(b,"null");
        put(b,",\"first_report_t_s\":"); dec(b,a.first_t10);
        put(b,",\"last_report_t_s\":"); dec(b,a.last_t10);
        put(b,",\"worst_gap_ms\":%u,\"windows_with_gap_over_ms\":{\"34\":%u,\"50\":%u,\"100\":%u,\"250\":%u}},\n",
            a.worst_ms,a.over[0],a.over[1],a.over[2],a.over[3]);
    } else put(b,"   \"intervals\":{\"status\":\"unavailable\",\"windows\":null},\n");
    // Frame-level slow frames, measured by the runtime ([slow]).
    const bool any_slow=a.slow || a.slow_past || a.slow_load || a.totals;
    put(b,"   \"slow_frames\":{\"basis\":\"frame-level, measured: presents slower than the threshold\",");
    if (a.cfg_slow && !a.cfg_slow_ms) put(b,"\"status\":\"disabled\",\"total\":null},\n");
    else if (!a.cfg_slow && !any_slow) put(b,"\"status\":\"unavailable\",\"note\":\"log has no slow-frame settings or events\",\"total\":null},\n");
    else {
        unsigned threshold=a.totals?a.tot_limit:a.cfg_slow?a.cfg_slow_ms:0;
        put(b,"\"status\":\"%s\",\"threshold_ms\":",a.totals && !c?"complete":"partial");
        if (threshold) put(b,"%u",threshold); else put(b,"null,\"threshold_note\":\"not logged; runtime default 50\"");
        if (a.totals) put(b,",\"total\":%u,\"itemized_in_run\":%u,\"past_line_limit\":%u,\"during_loads\":%u",
                          a.tot_frames,a.tot_logged,a.tot_past,a.tot_load);
        else put(b,",\"total\":null,\"total_at_least\":%u,\"past_line_limit\":%u,\"during_loads\":%u",
                 a.slow+a.slow_past+a.slow_load,a.slow_past,a.slow_load);
        put(b,",\"itemized_in_log\":%u,\"itemized_over_ms\":{\"100\":%u,\"250\":%u},\"worst_itemized_ms\":%u},\n",
            a.slow,a.slow_over[0],a.slow_over[1],a.slow_worst);
    }
    // Detailed hitch log (LARECOMP_LOG_HITCH_MS): off in normal play.
    put(b,"   \"hitch_log\":{");
    if (a.cfg_present && !a.cfg_hitch_ms) put(b,"\"status\":\"disabled\",\"records\":null");
    else if (a.cfg_present) put(b,"\"status\":\"%s\",\"threshold_ms\":%u,\"records\":%u,\"worst_ms\":%u",c?"partial":"complete",
                                a.cfg_hitch_ms,a.hitches,a.hitch_worst);
    else if (a.hitches) put(b,"\"status\":\"partial\",\"threshold_ms\":null,\"records\":%u,\"worst_ms\":%u",a.hitches,a.hitch_worst);
    else put(b,"\"status\":\"unavailable\",\"note\":\"not proven on or off\",\"records\":null");
    put(b,"},\n");
    // What the itemized slow frames spent their time on (numbers only).
    if (a.slow) {
        static const char *const names[SubCount]={"texture_unpack","texture_hash","pipeline_build","program_compile","shader_translate"};
        put(b,"   \"slow_frame_subsystems\":{\"basis\":\"itemized slow frames in this log only; work on other threads can overlap\"");
        for (int i=0;i<SubCount;i++) { put(b,",\"%s\":{\"frames\":%u,\"ms\":",names[i],a.sub_frames[i]); dec(b,a.sub_t10[i]); put(b,"}"); }
        put(b,",\"gpu_wait_ms\":"); dec(b,a.gpu_wait_t10);
        put(b,",\"present_ms\":"); dec(b,a.present_t10);
        put(b,",\"movie_decoder\":null},\n");
    } else put(b,"   \"slow_frame_subsystems\":null,\n");
    put(b,"   \"upscaler\":{\"dlaa_feature_creates_logged\":%u,\"create_ms\":",a.dlaa); dec(b,a.dlaa_t10); put(b,"},\n");
    put(b,"   \"black_frames\":{\"basis\":\"whole-frame probe only: misses a dark scene under a bright HUD; fades and cuts can trip it\","
          "\"probe\":%s,\"full_frame_events\":%u,\"scene_region\":null}}",
        a.cfg_present?(a.cfg_black?"\"on\"":"\"off\""):"null",a.black);
}
// Plain lines for summary.txt and the Diagnostics card (the same text).
static void session_card(Buffer &b,const Source &s,unsigned ordinal,bool newest) {
    const Observation &a=s.obs;
    put(b,"S%u %s (%s)%s:\n",ordinal,newest?"newest":"historical",s.name,cut(s)?", log head or tail cut":"");
    if (a.intervals) {
        put(b,"  Windows: %u, reported t=",a.intervals); dec(b,a.first_t10); put(b," to "); dec(b,a.last_t10);
        put(b," s. Gap over 34/50/100/250 ms in %u/%u/%u/%u windows; worst %u ms.\n",a.over[0],a.over[1],a.over[2],a.over[3],a.worst_ms);
    } else put(b,"  Windows: none recorded.\n");
    if (a.cfg_slow && !a.cfg_slow_ms) put(b,"  Slow frames: not measured (slow-frame log off).\n");
    else if (a.totals) put(b,"  Slow frames over %u ms: %u (%u itemized, %u past the line limit, %u during loads); worst itemized %u ms.\n",
                           a.tot_limit,a.tot_frames,a.tot_logged,a.tot_past,a.tot_load,a.slow_worst);
    else if (a.slow || a.slow_past || a.slow_load) {
        char over[24];
        if (a.cfg_slow) snprintf(over,sizeof over,"%u ms",a.cfg_slow_ms);
        else snprintf(over,sizeof over,"50 ms (assumed)");
        put(b,"  Slow frames over %s: at least %u (%u itemized, %u past the line limit, %u during loads); worst itemized %u ms.\n",
            over,a.slow+a.slow_past+a.slow_load,a.slow,a.slow_past,a.slow_load,a.slow_worst);
    }
    else if (a.cfg_slow) put(b,"  Slow frames over %u ms: none itemized%s.\n",a.cfg_slow_ms,cut(s)?" in the read part":"");
    else put(b,"  Slow frames: unknown (no slow-frame settings or events in this log).\n");
    if (a.cfg_present && !a.cfg_hitch_ms) put(b,"  Hitch log: off.\n");
    else if (a.cfg_present) put(b,"  Hitch log: on over %u ms, %u records.\n",a.cfg_hitch_ms,a.hitches);
    else if (a.hitches) put(b,"  Hitch log: %u records (threshold not logged).\n",a.hitches);
    else put(b,"  Hitch log: unknown (not proven on or off).\n");
}
static bool finish(Work *w,Snapshot *z,Scope scope) {
    Buffer b={w->log,LogCap+1,0};
    Buffer card={z->card,sizeof z->card,0};
    int canon[MaxSources];
    bool newest_known=false;
    unsigned ns=(scope&Gameplay)?sessions(z,canon,&newest_known):0;
    if (scope&Gameplay) {
        put(b,"{\n \"schema\":2,\"units\":\"milliseconds unless named _s\",\n"
              " \"notes\":\"Window values are maxima per reporting window, not frame counts. Slow frames and hitch records are "
              "frame-level. Null means unknown or not measured. Sessions are matched by content; duplicates are listed once. "
              "S1 is the newest by file role (play.log, then the GUI log), not by clock.\",\n"
              " \"newest_known\":%s,\n \"sessions\":[\n",newest_known?"true":"false");
        for (unsigned k=0;k<ns;k++) {
            if (k) put(b,",\n");
            session_json(b,z->sources[canon[k]],k+1,k==0 && newest_known);
            Buffer one={w->raw,4096,0};   // (the raw tail is no longer needed here)
            session_card(one,z->sources[canon[k]],k+1,k==0 && newest_known);
            if (card.len+one.len+64<card.cap) put(card,"%.*s",(int)one.len,one.data);
            else if (!strstr(z->card,"More sessions")) put(card,"More sessions in gameplay/performance.json.\n");
        }
        put(b,"\n ],\n \"sources\":[\n");
        bool first=true;
        for (unsigned i=0;i<z->ns;i++) {
            const Source &s=z->sources[i];
            if (!s.session) continue;
            put(b,"%s  {\"source\":\"%s\",\"session\":\"S%u\",\"counted\":%s,\"head_cut\":%s}",first?"":",\n",s.name,s.session,
                s.dup<0?"true":"false",s.head_cut?"true":"false");
            first=false;
            if (s.dup>=0) put(card,"Not counted again: %s (same session as %s).\n",s.name,z->sources[s.dup].name);
        }
        if (!ns) put(card,"No gameplay timing found in the selected logs.\n");
        put(card,"Window figures are maxima per reporting window, not frame counts. Unknown is not zero.\n");
        if (!put(b,"\n ]\n}\n") || (ns && !add(z,"gameplay/performance.json",b.data,b.len))) return false;
    }
    const char *which=scope==Both?"Both":scope==Gameplay?"Gameplay":"Launcher";
    b.len=0;
    put(b,"MP4ReCOMP " LARECOMP_VERSION " / %s / %s\nLocal diagnostic snapshot. Review before sharing.\n"
          "Only recognized events. Files can overlap or cover multiple boots. Modification time is not session time.\n"
          "Exit requests do not prove clean exit. Missing counters mean unknown. Intervals can include loading.\n"
          "No extra profiling enabled by collection. No user-entered description.\n",which,z->stamp);
    for (unsigned i=0;i<z->ns;i++) put(b,"%s - %s (%s)\n",z->sources[i].name,z->sources[i].status,z->sources[i].reason);
    if (scope&Gameplay) put(b,"Gameplay sessions (newest by file role, not clock):\n%s",z->card);
    if (!add(z,"summary.txt",b.data,b.len)) return false;
    b.len=0;
    put(b,"{\n \"schema\":2,\"export_snapshot_utc\":\"%s\",\"program\":\"" LARECOMP_VERSION "\",\"scope\":\"%s\","
          "\"discovery_limited\":%s,\n \"limitations\":\"Last 2 MiB per file, recognized complete ASCII events only. "
          "Exit status unknown. Null means unknown. Member index excludes itself.\",\n \"sources\":[\n",z->stamp,which,z->limited?"true":"false");
    for (unsigned i=0;i<z->ns;i++) {
        const Source &s=z->sources[i];
        if (!put(b,"%s  {\"projection\":\"%s\",\"status\":\"%s\",\"reason\":\"%s\",\"modified_utc\":\"%s\","
                 "\"omitted_lines\":%u,\"crash_marker\":%s,\"exit_status\":null,\"head_cut\":%s,",i?",\n":"",s.name,s.status,s.reason,
                 *s.utc?s.utc:"unknown",s.omitted,s.obs.crash?"true":"false",s.head_cut?"true":"false")) return false;
        if (s.session) put(b,"\"session\":\"S%u\",",s.session); else put(b,"\"session\":null,");
        if (s.dup>=0) put(b,"\"duplicate_of\":\"%s\"}",z->sources[s.dup].name); else put(b,"\"duplicate_of\":null}");
    }
    put(b,"\n ],\n \"members\":[\n");
    for (unsigned i=0;i<z->count;i++) {
        const Member &m=z->members[i];
        if (!put(b,"%s  {\"name\":\"%s\",\"size\":%u,\"crc32\":\"%08x\"}",i?",\n":"",m.name,m.size,m.crc)) return false;
    }
    return put(b,"\n ]\n}\n") && add(z,"manifest.json",b.data,b.len);
}
static Result gather(const Request *r,Control *c,Snapshot *z,Work *w) {
    SYSTEMTIME now;
    GetSystemTime(&now);
    timestamp(now,z->stamp);
    if (!metadata(r,z,c)) return Limit;
    if (r->scope&Launcher) {
        w->in[w->count++]={Prep,L"prepare.log","prepare"};
        w->in[w->count++]={Status,L"launcher-status.txt","status"};
        w->in[w->count++]={Helper,L"prepare-helper.log","helper"};
    }
    w->in[w->count++]={Gui,L"mp4recomp.log","gui"};
    discover(w,r->install,true,z,c);
    join(w->logs,r->data,L"logs");
    w->in[w->count++]={Play,L"play.log","play"};
    w->in[w->count++]={Previous,L"play-anterior.log","previous"};
    discover(w,w->logs,false,z,c);
    for (unsigned i=0;i<w->count;i++) {
        const Input &input=w->in[i];
        unsigned categories=input.kind<Gui?Launcher:Both;
        Source info={};
        const wchar_t *root=input.kind<Gui?r->prepare:input.kind<=Backup?r->install:w->logs;
        read_source(w,root,input,info,c);
        unpin(&w->dir);
        for (unsigned cat=Launcher;cat<=Gameplay;cat*=2) if (cat&r->scope&categories) {
            if (check(c)!=Ok) return check(c);
            if (z->ns>=MaxSources) return Limit;
            Source &s=z->sources[z->ns++];
            s=info;
            s.kind=input.kind;
            s.category=(Scope)cat;
            const char *group=cat==Launcher?"launcher":"gameplay";
            if (input.kind==Backup || input.kind==Crash) snprintf(s.name,sizeof s.name,"%s/%s-%u.log",group,input.label,i);
            else snprintf(s.name,sizeof s.name,"%s/%s.log",group,input.label);
            if (w->rawSize) project(w,s,z,c);
        }
    }
    if (check(c)!=Ok) return check(c);
    return finish(w,z,r->scope)?check(c):Limit;
}
static __attribute__((used)) Result collect(const Request *r,Control *c,const Snapshot **out) {
    if (!out) return Invalid;
    *out=nullptr;
    if (!r || !c || (unsigned)r->scope<Launcher || (unsigned)r->scope>Both) return Invalid;
    if (check(c)!=Ok) return check(c);
    Snapshot *z=(Snapshot*)calloc(1,sizeof(Snapshot));
    Work *w=(Work*)calloc(1,sizeof(Work));
    Result result=z && w?gather(r,c,z,w):NoMemory;
    if (w) unpin(&w->dir);
    free(w);
    if (result==Ok) *out=z;
    else free(z);
    return result;
}
static __attribute__((used)) void release(const Snapshot *s) { free((void*)s); }
#include "diag_zip.h"
} // internal linkage
} // namespace mp4diag
