#include "steam_shortcut_vdf.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>

namespace {
using Bytes = std::vector<uint8_t>;
constexpr size_t MAX_FILE = 32u * 1024u * 1024u;
constexpr int MAX_DEPTH = 18;

void add_string(Bytes& b, const std::string& s) { b.insert(b.end(),s.begin(),s.end()); b.push_back(0); }
void add_i32(Bytes& b, uint32_t v) {
    for (int i=0; i<4; ++i) b.push_back(uint8_t((v >> (8*i)) & 255));
}
void field_s(Bytes& b, const char* key, const std::string& val) {
    b.push_back(1); add_string(b,key); add_string(b,val);
}
void field_i(Bytes& b, const char* key, uint32_t v) {
    b.push_back(2); add_string(b,key); add_i32(b,v);
}
// AUD01-027: Steam writes key names in either case (exe/Exe, StartDir/startdir, icon/Icon): compared without case
bool key_is(const std::string& k,const char* want){
    size_t i=0;
    for(;i<k.size() && want[i];i++){
        char a=k[i],c=want[i];
        if(a>='A'&&a<='Z')a=char(a-'A'+'a');
        if(c>='A'&&c<='Z')c=char(c-'A'+'a');
        if(a!=c)return false;
    }
    return i==k.size() && !want[i];
}
std::string canon(std::string s) {
    while (!s.empty() && (s.back()==' ' || s.back()=='\t')) s.pop_back();
    while (!s.empty() && (s.front()==' ' || s.front()=='\t')) s.erase(s.begin());
    if (s.size()>1 && s.front()=='\"' && s.back()=='\"') s=s.substr(1,s.size()-2);
    std::replace(s.begin(),s.end(),'/','\\');
    std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return (char)std::tolower(c);});
    return s;
}
uint32_t crc32(const std::string& s) {
    uint32_t crc=0xffffffffu;
    for (unsigned char c:s) { crc ^= c; for (int j=0;j<8;++j) crc=(crc>>1)^((crc&1)?0xedb88320u:0); }
    return ~crc;
}
struct Reader {
    const Bytes &b; size_t at=0; std::string error;
    bool fail(const char *what) {error=what; return false;}
    bool byte(uint8_t& v) {if(at>=b.size())return fail("truncated Steam shortcut database");v=b[at++];return true;}
    size_t last_start=0; // MP4-ID1: where the last string read by zstr began (its bytes up to, not including, the NUL)
    bool zstr(std::string& s) {
        size_t start=at; last_start=start;
        while (at<b.size() && b[at]!=0 && (at-start)<(1u<<20)) ++at;
        if(at>=b.size() || b[at]!=0)return fail("invalid Steam shortcut string");
        s.assign((const char*)b.data()+start,at-start);++at;return true;
    }
    bool skip(size_t count) {if(count>b.size()-at)return fail("truncated Steam shortcut value");at+=count;return true;}
    bool value(uint8_t type, std::string* string_out, int depth) {
        if(depth>MAX_DEPTH)return fail("nested Steam shortcut data too deep");
        if(type==0) { // nested object: key has already been consumed
            for (;;) {
                uint8_t t;
                if(!byte(t))return false;
                if(t==8)return true;
                std::string k;
                if(!zstr(k) || !value(t,nullptr,depth+1))return false;
            }
        }
        if(type==1) {std::string s;if(!zstr(s))return false;if(string_out)*string_out=std::move(s);return true;}
        if(type==2 || type==3 || type==4 || type==6)return skip(4);
        if(type==7 || type==9)return skip(8);
        if(type==5) { // wide string, UTF-16LE NUL terminated
            for(;;){if(b.size()-at<2)return fail("invalid Steam wide string"); uint8_t lo=b[at],hi=b[at+1];at+=2;if(!lo&&!hi)return true;}
        }
        return fail("unrecognized Steam shortcut field type; database unchanged");
    }
};
// MP4-ID1: a string field's value bytes [at, at+len) in the file, for rewriting it in place
struct Span { std::string key; size_t at=0, len=0; std::string value; };
struct Parsed {
    size_t root_end=0; uint32_t next_index=0; bool duplicate=false;
    bool legacy=false; std::vector<Span> legacy_fields;  // the first entry whose Exe is legacy_exe (when one is given)
};
bool parse(const Bytes& b,const std::string& exe,Parsed& parsed,std::string& err,const std::string& legacy_exe="") {
    if(b.size()>MAX_FILE){err="Steam shortcut database is too large";return false;}
    Reader r{b, 0, ""};
    uint8_t t;
    std::string name;
    if(!r.byte(t)||t!=0||!r.zstr(name)||name!="shortcuts") {err="unrecognized Steam shortcuts.vdf format";return false;}
    for(;;) {
        if(!r.byte(t)){err=r.error;return false;}
        if(t==8) {parsed.root_end=r.at-1;break;}
        if(t!=0){err="unexpected top-level Steam shortcut field";return false;}
        std::string entry;
        if(!r.zstr(entry)){err=r.error;return false;}
        if(entry.empty() || entry.find_first_not_of("0123456789")!=std::string::npos) {err="invalid Steam shortcut index";return false;}
        try {
            unsigned long n=std::stoul(entry);
            if(n>=UINT32_MAX){err="Steam shortcut index overflow";return false;}
            parsed.next_index=std::max(parsed.next_index,uint32_t(n+1));
        } catch(...){err="invalid Steam shortcut index";return false;}
        std::string other_exe;
        std::vector<Span> strings;
        for(;;){
            if(!r.byte(t)){err=r.error;return false;}
            if(t==8)break;
            std::string key,value;
            if(!r.zstr(key) || !r.value(t,t==1?&value:nullptr,1)){
                err=r.error;return false;
            }
            if(t==1)strings.push_back(Span{key,r.last_start,value.size(),value});
            if(key_is(key,"exe"))other_exe=value;
        }
        if(canon(other_exe)==canon(exe))parsed.duplicate=true;
        if(!legacy_exe.empty() && !parsed.legacy && canon(other_exe)==canon(legacy_exe)){
            parsed.legacy=true; parsed.legacy_fields=std::move(strings);
        }
    }
    // Steam normally writes one more 0x08 to close the outer KeyValues map.
    // The previous parser expected only the `shortcuts` object terminator.
    // Accept that single outer terminator, but reject any other trailing data.
    if(r.at<b.size() && b[r.at]==8) ++r.at;
    if(r.at!=b.size()){err="unexpected bytes after Steam shortcuts root";return false;}
    return true;
}
Bytes empty_db(){Bytes b; b.push_back(0);add_string(b,"shortcuts");b.push_back(8);b.push_back(8);return b;}
}

bool za_steam_vdf_insert(const std::vector<uint8_t>& input,
                         const std::string& quoted_exe, const std::string& quoted_start_dir,
                         const std::string& app_name, std::vector<uint8_t>& output,
                         bool& already_present, std::string& error) {
    already_present=false;error.clear();
    if(quoted_exe.empty()||quoted_start_dir.empty()||app_name.empty()||
       quoted_exe.find('\0')!=std::string::npos||quoted_start_dir.find('\0')!=std::string::npos||
       app_name.find('\0')!=std::string::npos){error="invalid Steam shortcut fields";return false;}
    const Bytes b=input.empty()?empty_db():input;
    Parsed p;
    if(!parse(b,quoted_exe,p,error))return false;
    if(p.duplicate){already_present=true;output=b;return true;}
    Bytes item;item.push_back(0);add_string(item,std::to_string(p.next_index));
    uint32_t appid=(crc32(quoted_exe+app_name)|0x80000000u);
    field_i(item,"appid",appid);
    field_s(item,"AppName",app_name);
    field_s(item,"Exe",quoted_exe);
    field_s(item,"StartDir",quoted_start_dir);
    field_s(item,"icon",quoted_exe);
    field_s(item,"ShortcutPath","");
    field_s(item,"LaunchOptions","");
    field_i(item,"IsHidden",0);
    field_i(item,"AllowDesktopConfig",1);
    field_i(item,"AllowOverlay",1);
    field_i(item,"OpenVR",0);
    field_i(item,"Devkit",0);
    field_s(item,"DevkitGameID","");
    field_i(item,"LastPlayTime",0);
    field_s(item,"FlatpakAppID","");
    item.push_back(0);add_string(item,"tags");item.push_back(8);
    item.push_back(8);
    if(b.size()+item.size()>MAX_FILE){error="Steam shortcut database would be too large";return false;}
    Bytes temp;temp.reserve(b.size()+item.size());
    temp.insert(temp.end(),b.begin(),b.begin()+p.root_end);
    temp.insert(temp.end(),item.begin(),item.end());
    temp.insert(temp.end(),b.begin()+p.root_end,b.end());
    Parsed verify;
    if(!parse(temp,quoted_exe,verify,error) || !verify.duplicate){error="internal shortcut verification failed: "+error;return false;}
    output=std::move(temp);return true;
}
bool za_steam_vdf_contains(const std::vector<uint8_t>& input,
                           const std::string& quoted_exe,std::string& error){
    Parsed p;if(!parse(input,quoted_exe,p,error))return false;
    return p.duplicate;
}
// MP4-ID1: point an existing shortcut at the renamed program file. The entry whose Exe is legacy_quoted_exe gets the
// new Exe and StartDir (and icon, when it was the old program file); everything else - its appid, AppName, launch
// options, tags - stays, so Steam keeps the artwork and controller settings it filed under that shortcut.
bool za_steam_vdf_retarget(const std::vector<uint8_t>& input,
                           const std::string& legacy_quoted_exe, const std::string& quoted_exe,
                           const std::string& quoted_start_dir, std::vector<uint8_t>& output,
                           bool& retargeted, bool& already_present, std::string& error) {
    retargeted=false;already_present=false;error.clear();
    if(input.empty()||legacy_quoted_exe.empty()||quoted_exe.empty()||quoted_start_dir.empty()||
       quoted_exe.find('\0')!=std::string::npos||quoted_start_dir.find('\0')!=std::string::npos){
        error="invalid Steam shortcut fields";return false;
    }
    Parsed p;
    if(!parse(input,quoted_exe,p,error,legacy_quoted_exe))return false;
    if(p.duplicate){already_present=true;output=input;return true;}
    if(!p.legacy){output=input;return true;}  // (nothing to update: the caller adds a new shortcut)
    std::vector<std::pair<Span,std::string>> edits;
    for(const Span& f:p.legacy_fields){
        if(key_is(f.key,"exe"))edits.push_back({f,quoted_exe});
        else if(key_is(f.key,"StartDir"))edits.push_back({f,quoted_start_dir});
        else if(key_is(f.key,"icon")&&canon(f.value)==canon(legacy_quoted_exe))edits.push_back({f,quoted_exe});
    }
    std::sort(edits.begin(),edits.end(),[](const auto& a,const auto& b){return a.first.at>b.first.at;});
    Bytes temp=input;
    for(const auto& e:edits){
        temp.erase(temp.begin()+e.first.at,temp.begin()+e.first.at+e.first.len);
        temp.insert(temp.begin()+e.first.at,e.second.begin(),e.second.end());
    }
    if(temp.size()>MAX_FILE){error="Steam shortcut database would be too large";return false;}
    Parsed verify;
    if(!parse(temp,quoted_exe,verify,error,legacy_quoted_exe)||!verify.duplicate){
        error="internal shortcut verification failed: "+error;return false;
    }
    output=std::move(temp);retargeted=true;return true;
}
