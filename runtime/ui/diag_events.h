// Included inside mp4diag. Input text never becomes output, even for known messages.
static bool starts(const char *s, const char *prefix) { return !strncmp(s,prefix,strlen(prefix)); }
static const char *choice(const char *s, const char *list, char *out, size_t capacity) {
    while (*list) {
        size_t n = strcspn(list,"|");
        if (n && n < capacity && !strncmp(s,list,n) && (!s[n] || strchr(" ,:(",s[n]))) {
            memcpy(out,list,n);
            out[n] = 0;
            return out;
        }
        list += n;
        if (*list) ++list;
    }
    return nullptr;
}
static const char *const failures =
    "NEED_GAME_FOLDER|PROD_KEYS_NOT_FOUND|NO_GAME_PACKAGES|COMPRESSED_PACKAGES|NEED_ONE_XCI_ONE_NSP_AND_PROD_KEYS|"
    "ROMFS_IMPORTER_MISSING|ROMFS_IMPORT_FAILED|ROMFS_IMPORT_INCOMPLETE|EXEFS_EXTRACTOR_NOT_INSTALLED|"
    "EXEFS_EXTRACTION_FAILED|EXEFS_EXTRACTION_INCOMPLETE|GENERATOR_FAILED|GENERATED_CODE_NOT_VERIFIED|"
    "NATIVE_COMPILE_FAILED|MSYS2_TOOLCHAIN_MISSING|PYTHON_MISSING|GAME_FOLDER_NOT_FOUND|UNSAFE_GAME_FOLDER_LOCATION|"
    "WORKSPACE_NOT_READY|PREPARE_FILES_DAMAGED|PYTHON_PACKAGES_MISSING|CPU_NEEDS_AVX2|PREPARE_ALREADY_RUNNING|"
    "PREPARE_START_FAILED|INCOMPLETE_STATUS|PREPARE_HELPER_FAILED|INTERNAL_IO_ERROR|"
    "NEED_UPDATED_FOLDER|INPUT_MISMATCH|TOOLS_DAMAGED|LOW_SPACE|INPUT_ENCRYPTED|MISSING_UPDATE|MISSING_BASE_GAME|"
    "NEED_ONE_GAME_ONE_UPDATE|WRONG_GAME|WRONG_GAME_VERSION|PACKAGE_DAMAGED|PACKAGE_LAYOUT_UNSUPPORTED|"
    "KEYS_INVALID|KEYS_OUTDATED|TITLE_KEY_MISSING|PERSONALIZED_TICKET|INSTALL_NOT_WRITABLE|GAME_DATA_DAMAGED|"
    "DLL_IN_USE|CANCELLED|ABI_LINK_FAILED|ABI_VALIDATION_FAILED";
static const char *const providers = "native|dlaa|fsr2|fsr3.1|fsr3|passthrough";
static bool launcher_event(const char *s, int kind, char *out) {
    char word[64];
    const char *p = s;
    if (kind == Prep && strlen(p) >= 21 && p[4]=='-' && p[7]=='-' && p[10]==' ' &&
        p[13]==':' && p[16]==':' && p[19]==' ' && p[20]==' ') p += 21;
    if (kind == Status) {
        if (starts(p,"stage=") && choice(p+6,"SELECTING_FILES|EXTRACTING_EXEFS|IMPORTING_ROMFS|GENERATING_CODE|COMPILING_NATIVE|LINKING_ABI|LINKING|VALIDATING|READY|BLOCKED",word,sizeof word))
            return snprintf(out,256,"stage=%s",word)>0;
        unsigned n;
        char more;
        if (sscanf(p,"units_done=%7u%c",&n,&more)==1 && n<=1000000) return snprintf(out,256,"units_done=%u",n)>0;
        if (sscanf(p,"units_total=%7u%c",&n,&more)==1 && n<=1000000) return snprintf(out,256,"units_total=%u",n)>0;
        if (!starts(p,"category=") || !strcmp(p,"category=NONE")) return false;
        p += 9;
    } else if (kind == Prep) {
        if (starts(p,"Prepare started")) return strcpy(out,"Prepare started")!=nullptr;
        if (!strcmp(p,"READY")) return strcpy(out,"Prepare ready")!=nullptr;
        if (starts(p,"Compiling and linking -O1 game DLL")) return strcpy(out,"Compile and link started")!=nullptr;
        if (!starts(p,"STOPPED: ")) return false;
        p += 9;
    } else if (kind == Helper) {
        if (starts(p,"Traceback (most recent call last):") || starts(p,"ModuleNotFoundError:"))
            return strcpy(out,"Prepare helper exception")!=nullptr;
        return false;
    } else {
        if (starts(p,"[launcher] prepare: started (")) return strcpy(out,"Prepare started")!=nullptr;
        if (starts(p,"[launcher] prepare: READY ")) return strcpy(out,"Prepare ready")!=nullptr;
        if (starts(p,"[launcher] prepare: could not start ")) return strcpy(out,"Helper start failed")!=nullptr;
        if (starts(p,"[launcher] game code: ")) return strcpy(out,"Game code check message")!=nullptr;
        if (starts(p,"[main] REJECTED mp4-game.txt game DLL")) return strcpy(out,"Game DLL rejected")!=nullptr;
        if (!starts(p,"[launcher] prepare: BLOCKED ")) return false;
        p += strlen("[launcher] prepare: BLOCKED ");
    }
    return snprintf(out,256,"Prepare blocked: %s",choice(p,failures,word,sizeof word) ? word : "unknown category")>0;
}
// DIAG-02: a decimal "123" or "123.4" as tenths. Nine integer digits at most; a second decimal is refused.
static const char *tenths(const char *p,unsigned long long *v) {
    unsigned long long n=0;
    int digits=0;
    while (*p>='0' && *p<='9') {
        if (++digits>9) return nullptr;
        n=n*10+(unsigned)(*p++-'0');
    }
    if (!digits) return nullptr;
    n*=10;
    if (*p=='.') {
        ++p;
        if (*p<'0' || *p>'9') return nullptr;
        n+=(unsigned)(*p++-'0');
        if (*p>='0' && *p<='9') return nullptr;
    }
    *v=n;
    return p;
}
// The number after key, followed by " ms" (a part of a [slow] line).
static bool ms_after(const char *b,const char *key,unsigned long long *v) {
    const char *k=strstr(b,key);
    if (!k) return false;
    const char *e=tenths(k+strlen(key),v);
    return e && starts(e," ms");
}
static bool add_tenths(char *out,int &n,const char *label,unsigned long long v) {
    if (n<0 || n>=256) return false;
    n+=snprintf(out+n,256-n," %s=%llu.%llu",label,v/10,v%10);
    return n<256;
}
// [slow] frame N M ms in <level>: <parts>. Only numbers pass; the level and the render thread's text never do.
static bool slow_event(const char *p,Observation &a,char *out) {
    unsigned f,ms;
    int end=0;
    if (sscanf(p,"[slow] frame %9u %7u ms in %n",&f,&ms,&end)!=2 || !end || ms>3600000) return false;
    const char *colon=strchr(p+end,':');
    if (!colon) return false;
    char b[4097];
    snprintf(b,sizeof b,"%s",colon+1);
    if (char *cut=strstr(b,", render thread longest:")) *cut=0;
    if (!strstr(b,"gpu wait ")) return false;
    ++a.slow;
    if (ms>a.slow_worst) a.slow_worst=ms;
    if (ms>100) ++a.slow_over[0];
    if (ms>250) ++a.slow_over[1];
    int n=snprintf(out,256,"slow frame=%u gap_ms=%u",f,ms);
    unsigned long long v;
    if (const char *k=strstr(b," texture upload")) {
        const char *d=k;
        while (d>b && d[-1]>='0' && d[-1]<='9' && k-d<9) --d;
        if (d<k) n+=snprintf(out+n,256-n," uploads=%u",(unsigned)strtoul(d,nullptr,10));
    }
    static const char *const keys[SubCount]={", unpack "," full texture hash"," built ("," compiled ("," translated ("};
    static const char *const labels[SubCount]={"unpack_ms","tex_hash_ms","pipeline_ms","program_ms","translate_ms"};
    for (int i=0;i<SubCount;i++) {
        bool ok;
        if (i==SubHash) {
            const char *k=strstr(b,keys[i]);
            const char *q=k?strchr(k,'('):nullptr;
            const char *e=q?tenths(q+1,&v):nullptr;
            ok=e && starts(e," ms");
        } else ok=ms_after(b,keys[i],&v);
        if (!ok) continue;
        ++a.sub_frames[i];
        a.sub_t10[i]+=v;
        if (!add_tenths(out,n,labels[i],v)) return false;
    }
    if (ms_after(b,"gpu wait ",&v)) { a.gpu_wait_t10+=v; if (!add_tenths(out,n,"gpu_wait_ms",v)) return false; }
    if (ms_after(b,", present ",&v)) { a.present_t10+=v; if (!add_tenths(out,n,"present_ms",v)) return false; }
    if (ms_after(b,"game cpu ",&v) && !add_tenths(out,n,"game_cpu_ms",v)) return false;
    return n>0 && n<256;
}
// One event per line, with interval counters retained separately for each source.
static bool runtime_event(const char *p, Observation &a, char *out) {
    unsigned t,frac,f,fps,tenth,ms,draw,skip,x,y,n;
    char mode[32],effective[32];
    int end=0;
    if (sscanf(p,"[vk] t=%7u.%1u frame %9u %4u.%1u fps max %7ums level %*64s (%9u draws, %9u skipped,%n",
               &t,&frac,&f,&fps,&tenth,&ms,&draw,&skip,&end)==8 && end && t<=9999999 && frac<=9 &&
        f<=999999999 && fps<=1000 && tenth<=9 && ms<=3600000 && draw<=999999999 && skip<=999999999) {
        if (!a.intervals) a.first_t10=t*10+frac;
        ++a.intervals;
        a.last_t10=t*10+frac;
        a.frame=f; a.fps10=fps*10+tenth; a.max_ms=ms; a.skipped=skip;
        if (ms>a.worst_ms) a.worst_ms=ms;
        for (int i=0;i<4;i++) if (ms>Gates[i]) ++a.over[i];
        if (a.print_rows<4) {  // (in memory only: which files hold the same session)
            const unsigned row[7]={t,frac,f,fps,tenth,ms,draw};
            unsigned long long h=a.print_rows?a.print:1469598103934665603ull;
            for (unsigned v : row) for (int k=0;k<4;k++) h=(h^((v>>(8*k))&255))*1099511628211ull;
            a.print=h;
            ++a.print_rows;
        }
        return snprintf(out,256,"t=%u.%u frame=%u fps=%u.%u interval_max_ms=%u draws=%u skipped=%u",
                        t,frac,f,fps,tenth,ms,draw,skip)>0;
    }
    end=0;
    if (sscanf(p,"[hitch] t=%7u.%2u frame %9u gap %7u ms%n",&t,&frac,&f,&ms,&end)==4 &&
        end && !p[end] && t<=9999999 && frac<=99 && f<=999999999 && ms<=3600000) {
        ++a.hitches;
        if (ms>a.hitch_worst) a.hitch_worst=ms;
        return snprintf(out,256,"t=%u.%02u frame=%u hitch_ms=%u",t,frac,f,ms)>0;
    }
    if (starts(p,"[slow] frame ")) return slow_event(p,a,out);
    unsigned u[5];
    end=0;
    if (sscanf(p,"[slow] %9u more slow frame%n",&n,&end)==1 && end) {
        const char *q=strstr(p+end," in the last minute, not logged (");
        if (!q || !n) return false;
        q+=strlen(" in the last minute, not logged (");
        unsigned past=0,load=0;
        int e=0;
        if (sscanf(q,"%9u past the limit of %4u lines%n",&past,&x,&e)==2 && e) { q+=e; if (starts(q,", ")) q+=2; }
        else past=0;
        e=0;
        if (sscanf(q,"%9u during loads%n",&load,&e)==1 && e) q+=e;
        else load=0;
        if (strcmp(q,")") || past+load!=n) return false;
        a.slow_past+=past;
        a.slow_load+=load;
        return snprintf(out,256,"slow_not_itemized past_line_limit=%u during_loads=%u",past,load)>0;
    }
    end=0;
    if (sscanf(p,"[slow] at exit: %9u slow frames over %7u ms: %9u logged, %9u past the line limit, %9u during loads%n",
               &u[0],&u[1],&u[2],&u[3],&u[4],&end)==5 && end && !p[end] && u[0]==u[2]+u[3]+u[4]) {
        a.totals=true;
        a.tot_frames=u[0]; a.tot_limit=u[1]; a.tot_logged=u[2]; a.tot_past=u[3]; a.tot_load=u[4];
        return snprintf(out,256,"slow_totals over_ms=%u total=%u itemized=%u past_line_limit=%u during_loads=%u",
                        u[1],u[0],u[2],u[3],u[4])>0;
    }
    end=0;
    if (sscanf(p,"[telemetry] present: fps_interval_s=%5u.%1u hitch_ms=%7u frame_log=%1u black_probe=%1u%n",
               &u[0],&u[1],&u[2],&u[3],&u[4],&end)==5 && end && !p[end] && u[3]<=1 && u[4]<=1) {
        a.cfg_present=true;
        a.cfg_interval10=u[0]*10+u[1]; a.cfg_hitch_ms=u[2]; a.cfg_frame_log=u[3]; a.cfg_black=u[4];
        return snprintf(out,256,"telemetry fps_interval_s=%u.%u hitch_ms=%u frame_log=%u black_probe=%u",
                        u[0],u[1],u[2],u[3],u[4])>0;
    }
    end=0;
    if (sscanf(p,"[telemetry] slow frames: slow_frame_ms=%7u slow_lines_per_min=%4u slow_all=%1u%n",
               &u[0],&u[1],&u[2],&end)==3 && end && !p[end] && u[2]<=1) {
        a.cfg_slow=true;
        a.cfg_slow_ms=u[0]; a.cfg_slow_lines=u[1]; a.cfg_slow_all=u[2];
        return snprintf(out,256,"telemetry slow_frame_ms=%u slow_lines_per_min=%u slow_all=%u",u[0],u[1],u[2])>0;
    }
    end=0;
    if (sscanf(p,"[mp4-dlaa] feature %5ux%5u made in %n",&x,&y,&end)==2 && end && x && y && x<=32768 && y<=32768) {
        unsigned long long v;
        const char *e=tenths(p+end,&v);
        if (!e || !starts(e," ms") || v>36000000) return false;
        ++a.dlaa;
        a.dlaa_t10+=v;
        return snprintf(out,256,"dlaa_feature_created size=%ux%u create_ms=%llu.%llu",x,y,v/10,v%10)>0;
    }
    end=0;
    if (sscanf(p,"[black] frame %9u presented a black image (mean %n",&f,&end)==1 && end) {
        ++a.black;
        return snprintf(out,256,"black_frame frame=%u",f)>0;
    }
    if (sscanf(p,"[shader] prepared %7u + %7u seen before, not found %7u",&x,&y,&n)==3 &&
        x<10000000 && y<10000000 && n<10000000)
        return snprintf(out,256,"shader prepared=%u seen=%u missing=%u",x,y,n)>0;
    end=0;
    if (sscanf(p,"[vk] swapchain %5ux%5u, %2u images, %n",&x,&y,&n,&end)==3 && end &&
        x && y && x<=32768 && y<=32768 && choice(p+end,"fifo|fifo-relaxed|mailbox|immediate",mode,sizeof mode)) {
        const char *rest=p+end+strlen(mode);
        const char *hdr=starts(rest,", HDR10")?"HDR10":starts(rest,", HDR scRGB")?"scRGB":
                        !*rest || !strcmp(rest," (HDR available)")?"off":"unknown";
        return snprintf(out,256,"swapchain=%ux%u pacing=%s hdr=%s",x,y,mode,hdr)>0;
    }
    end=0;
    if (sscanf(p,"[vk] samplers: mip bias %*12[-.0123456789], anisotropic filtering %n",&end)==0 && end) {
        if (choice(p+end,"game default|2x|4x|8x|16x",mode,sizeof mode))
            return snprintf(out,256,"af=%s",mode)>0;
    }
    if (starts(p,"[mp4-upscale] ")) {
        const char *q=p+strlen("[mp4-upscale] ");
        const char *stats=starts(q,"stats: ")?q+7:starts(q,"at exit: ")?q+9:nullptr;
        if (stats && choice(stats,providers,mode,sizeof mode)) {
            const char *counts=stats+strlen(mode);
            if (starts(counts," (fell back)")) counts+=12;
            if (sscanf(counts,", %9u frames, %9u evaluated, %9u resets, %9u missed",&f,&n,&x,&y)==4 &&
                f<1000000000 && n<=f && x<1000000000 && y<1000000000)
                return snprintf(out,256,"effective=%s frames=%u evaluated=%u resets=%u missed=%u",mode,f,n,x,y)>0;
        }
        if (!strcmp(q,"switched -> native")) return strcpy(out,"effective=native")!=nullptr;
        const char *r=starts(q,"requested ")?q+10:starts(q,"switched to ")?q+12:nullptr;
        if (r && choice(r,providers,mode,sizeof mode) && starts(r+strlen(mode),", effective ") &&
            choice(r+strlen(mode)+12,providers,effective,sizeof effective))
            return snprintf(out,256,"requested=%s effective=%s",mode,effective)>0;
        end=0;
        const char *dim=strstr(q,"(render ");
        if (dim && choice(q,providers,mode,sizeof mode) &&
            sscanf(dim,"(render %5ux%5u -> output %5ux%5u)%n",&x,&y,&t,&f,&end)==4 &&
            end && x && y && t && f && x<=32768 && y<=32768 && t<=32768 && f<=32768)
            return snprintf(out,256,"provider=%s render=%ux%u output=%ux%u",mode,x,y,t,f)>0;
    }
    const char *event=nullptr;
    if (starts(p,"[crash] ")) { a.crash=true; event="Crash marker"; }
    else if (starts(p,"[rq] render thread on ")) event="Render thread on";
    else if (starts(p,"[rq] render thread off ")) event="Render thread off";
    else if (starts(p,"[main] Metroid Prime 4 1.1.0:")) event="Game identified 1.1.0";
    else if (starts(p,"[mp4] MP4_DEV_BOOT: booting ")) event="Boot started";
    else if (starts(p,"[reboot] game torn down in ")) event="Game teardown observed";
    else if (!strcmp(p,"window closed") || !strcmp(p,"ExitProcess") || !strcmp(p,"[am] application requested exit"))
        { a.exit_seen=true; event="Exit requested"; }
    else if (starts(p,"FATAL: ")) event="Fatal error";
    else if (starts(p,"[vk] ") && strstr(p,"VK_ERROR_DEVICE_LOST")) event="Vulkan device loss marker";
    else if (starts(p,"[shader] preparation: no variant list")) event="No shader variant list";
    else if (starts(p,"[system] MP4ReCOMP " LARECOMP_VERSION " |")) event="System header " LARECOMP_VERSION;
    else if (starts(p,"[session] mp4recomp-backup-")) event="GUI session header";
    if (!event) return false;
    strcpy(out,event);
    return true;
}
