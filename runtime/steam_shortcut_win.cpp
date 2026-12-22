// Windows-only native Steam shortcut registration. No external launcher binary, scripts or keys.
// Steam is shut down gracefully before shortcuts.vdf is modified; every edit is backed up and atomic.
#include "steam_shortcut_vdf.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <chrono>
#include <thread>
#include <algorithm>
namespace fs=std::filesystem;
namespace {
void say(char *out,size_t n,const std::string &s){if(!out||!n)return;size_t k=std::min(n-1,s.size());memcpy(out,s.data(),k);out[k]=0;}
std::wstring wide(const std::string& s){
  int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,nullptr,0);
  if(n<=0)return L"";std::wstring w(size_t(n),L'\0');
  if(!MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,&w[0],n))return L"";
  w.pop_back();return w;
}
std::string utf8(const std::wstring& w){
  int n=WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,nullptr,0,nullptr,nullptr);
  if(n<=0)return "";std::string s(size_t(n),'\0');
  if(!WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,&s[0],n,nullptr,nullptr))return "";
  s.pop_back();return s;
}
std::wstring reg_steam(){
  DWORD bytes=0;DWORD type=0;
  LONG err=RegGetValueW(HKEY_CURRENT_USER,L"SOFTWARE\\Valve\\Steam",L"SteamPath",
                        RRF_RT_REG_SZ,nullptr,nullptr,&bytes);
  if(err!=ERROR_SUCCESS||bytes<sizeof(wchar_t)||bytes>65536)return L"";
  std::wstring s(bytes/sizeof(wchar_t),0);
  err=RegGetValueW(HKEY_CURRENT_USER,L"SOFTWARE\\Valve\\Steam",L"SteamPath",
                   RRF_RT_REG_SZ,&type,&s[0],&bytes);
  if(err!=ERROR_SUCCESS)return L"";
  size_t real=0; while(real<s.size() && s[real]) ++real; s.resize(real);
  std::replace(s.begin(),s.end(),L'/',L'\\');
  if(s.find(L'"')!=std::wstring::npos)return L"";  // AUD01-027: it is quoted into a command line (start_steam)
  return s;
}
bool readbytes(const fs::path& path,std::vector<uint8_t>& bytes,std::string& e){
  std::error_code ec;
  if(!fs::exists(path,ec)){e="File not found: "+utf8(path.wstring());return false;}
  auto size=fs::file_size(path,ec);
  if(ec||size>32u*1024u*1024u){e="Steam shortcut database is too large or inaccessible";return false;}
  std::ifstream f(path,std::ios::binary);
  if(!f){e="Could not read Steam shortcut database";return false;}
  bytes.assign(std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>());
  if(f.bad()){e="Could not finish reading Steam shortcut database";return false;}
  return true;
}
bool active_account(const fs::path& steam,fs::path& folder,std::string& e){
  fs::path login=steam/L"config"/L"loginusers.vdf";
  std::vector<std::string> candidates;
  std::error_code size_ec;  // AUD01-027: the size checked before reading it all into memory
  auto login_size=fs::file_size(login,size_ec);
  if(!size_ec && login_size>2u*1024u*1024u){e="Steam account registry is unexpectedly large";return false;}
  std::ifstream f(login,std::ios::binary);
  if(f){
    std::string s(std::istreambuf_iterator<char>{f},std::istreambuf_iterator<char>{});
    if(s.size()>2u*1024u*1024u){e="Steam account registry is unexpectedly large";return false;}
    std::regex user(R"zzz("([0-9]{17})"\s*\{([^{}]*)\})zzz",std::regex::icase);
    std::regex recent(R"zzz("MostRecent"\s*"1")zzz",std::regex::icase);
    for(auto it=std::sregex_iterator(s.begin(),s.end(),user);it!=std::sregex_iterator();++it){
      std::string user_body=(*it)[2].str();
      if(std::regex_search(user_body,recent)){
        try {
          uint64_t sid=std::stoull((*it)[1].str());
          if(sid<76561197960265728ULL)continue;
          std::string account=std::to_string(sid-76561197960265728ULL);
          if(fs::is_directory(steam/L"userdata"/wide(account)/L"config"))candidates.push_back(account);
        }catch(...){}
      }
    }
  }
  // Only use fallback for a single Steam account; never guess among multiple profiles.
  if(candidates.empty()){
    std::error_code ec;fs::path ud=steam/L"userdata";
    if(fs::is_directory(ud,ec))for(const auto& ent:fs::directory_iterator(ud,ec)){
      if(ec)break;
      if(!ent.is_directory())continue;
      std::string id=utf8(ent.path().filename().wstring());
      if(!id.empty()&&id.find_first_not_of("0123456789")==std::string::npos&&
         fs::is_directory(ent.path()/L"config"))candidates.push_back(id);
    }
  }
  std::sort(candidates.begin(),candidates.end());
  candidates.erase(std::unique(candidates.begin(),candidates.end()),candidates.end());
  if(candidates.size()!=1){e="Cannot safely determine the active Steam user. Sign in to Steam and try again (or select one account).";return false;}
  folder=steam/L"userdata"/wide(candidates[0])/L"config";
  return true;
}
bool steam_running(){
  HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
  if(snap==INVALID_HANDLE_VALUE)return true; // fail closed: don't modify if process state unknown
  PROCESSENTRY32W e{};e.dwSize=sizeof(e);bool found=false;
  if(Process32FirstW(snap,&e))do{
    if(_wcsicmp(e.szExeFile,L"steam.exe")==0){found=true;break;}
  }while(Process32NextW(snap,&e));
  CloseHandle(snap);return found;
}
bool start_steam(const fs::path& exe,const std::wstring& args,bool hidden,std::string& e){
  std::wstring cmd=L"\""+exe.wstring()+L"\"";
  if(!args.empty())cmd+=L" "+args;
  STARTUPINFOW si{};si.cb=sizeof(si);PROCESS_INFORMATION pi{};
  std::vector<wchar_t> buf(cmd.begin(),cmd.end());buf.push_back(0);
  DWORD flags=hidden?CREATE_NO_WINDOW:0;
  std::wstring cwd=exe.parent_path().wstring();
  if(!CreateProcessW(exe.c_str(),buf.data(),nullptr,nullptr,FALSE,flags,nullptr,cwd.c_str(),&si,&pi)){
    e="Could not start Steam (Windows error "+std::to_string(GetLastError())+")";return false;
  }
  CloseHandle(pi.hThread);CloseHandle(pi.hProcess);return true;
}
bool stop_steam(const fs::path& exe,std::string& e){
  if(!steam_running())return true;
  if(!start_steam(exe,L"-shutdown",true,e))return false;
  auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(45);
  while(steam_running() && std::chrono::steady_clock::now()<deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
  if(steam_running()){
    e="Steam did not close within 45 seconds; no library files were modified. Exit Steam manually and retry.";
    return false;
  }
  // Let Steam's config writer finish after the main process exits.
  std::this_thread::sleep_for(std::chrono::milliseconds(650));return true;
}
std::wstring time_suffix(){
  SYSTEMTIME st{};GetLocalTime(&st);wchar_t b[48];
  swprintf(b,48,L"%04u%02u%02u-%02u%02u%02u-%u",st.wYear,st.wMonth,st.wDay,st.wHour,st.wMinute,st.wSecond,GetCurrentProcessId());
  return b;
}
bool atomicwrite(const fs::path& target,const std::vector<uint8_t>& bytes,std::string& e){
  fs::path temp=target.wstring()+L".za-temp-"+time_suffix();
  HANDLE h=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(h==INVALID_HANDLE_VALUE){e="Could not create temporary Steam shortcut file";return false;}
  bool ok=true;DWORD written=0;
  if(bytes.size()>0xffffffffULL || !WriteFile(h,bytes.data(),(DWORD)bytes.size(),&written,nullptr)||written!=bytes.size())ok=false;
  if(ok&&!FlushFileBuffers(h))ok=false;
  if(!CloseHandle(h))ok=false;
  if(!ok){DeleteFileW(temp.c_str());e="Could not safely write Steam shortcut file";return false;}
  if(!MoveFileExW(temp.c_str(),target.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){
    DeleteFileW(temp.c_str());e="Could not atomically replace Steam shortcut file (it may still be in use)";return false;
  }
  return true;
}
}
extern "C" int za_steam_register_self(char* message,size_t cap){
  try{
    wchar_t self[MAX_PATH*4]{};
    DWORD n=GetModuleFileNameW(nullptr,self,DWORD(sizeof(self)/sizeof(wchar_t)));
    if(!n||n>=sizeof(self)/sizeof(wchar_t)){say(message,cap,"Could not resolve the installed MP4ReCOMP program file");return -1;}
    fs::path thisExe=fs::absolute(fs::path(self));
    if(!fs::is_regular_file(thisExe)){say(message,cap,"Installed MP4ReCOMP program file not found");return -1;}
    std::wstring steamDir=reg_steam();
    if(steamDir.empty()){say(message,cap,"Steam installation not found in your Windows user registry");return -1;}
    fs::path steam=fs::path(steamDir),steamExe=steam/L"steam.exe";
    if(!fs::is_regular_file(steamExe)){say(message,cap,"Steam.exe not found at the registered Steam location");return -1;}
    fs::path userdata;std::string error;
    if(!active_account(steam,userdata,error)){say(message,cap,error);return -1;}
    fs::path vdf=userdata/L"shortcuts.vdf";
    const std::string quotedExe="\""+utf8(thisExe.wstring())+"\"";
    const std::string quotedDir="\""+utf8(thisExe.parent_path().wstring())+"\"";
    if(quotedExe=="\"\""||quotedDir=="\"\""){say(message,cap,"Could not encode the game path");return -1;}
    // Steam's in-memory shortcut list must be flushed by closing Steam first.
    if(!stop_steam(steamExe,error)){say(message,cap,error);return -1;}
    std::vector<uint8_t> existing,updated;
    const bool hadFile=fs::exists(vdf);
    if(hadFile&&!readbytes(vdf,existing,error)){
      std::string ignored;start_steam(steamExe,L"",false,ignored);
      say(message,cap,error);return -1;
    }
    bool duplicate=false,retargeted=false;
    // MP4-ID1: a shortcut to this folder's earlier program file (lasrecomp.exe) is pointed at this one instead of
    // adding a second entry; it keeps its appid, name and options (Steam's artwork and controller settings).
    const std::string legacyExe="\""+utf8((thisExe.parent_path()/L"lasrecomp.exe").wstring())+"\"";
    if(hadFile&&_wcsicmp(thisExe.filename().c_str(),L"lasrecomp.exe")!=0&&
       !za_steam_vdf_retarget(existing,legacyExe,quotedExe,quotedDir,updated,retargeted,duplicate,error)){
      std::string ignored;start_steam(steamExe,L"",false,ignored);
      say(message,cap,error);return -1;
    }
    if(!retargeted&&!duplicate&&!za_steam_vdf_insert(existing,quotedExe,quotedDir,"MP4ReCOMP",updated,duplicate,error)){
      std::string ignored;start_steam(steamExe,L"",false,ignored);
      say(message,cap,error);return -1;
    }
    if(!duplicate){
      // Preserve a timestamped byte-for-byte backup before modifying any Steam content.
      if(hadFile){
        fs::path backup=vdf.wstring()+L".za-backup-"+time_suffix();
        if(!CopyFileW(vdf.c_str(),backup.c_str(),TRUE)){
          std::string ignored;start_steam(steamExe,L"",false,ignored);
          say(message,cap,"Could not back up Steam shortcuts; original left untouched");return -1;
        }
      }
      if(!atomicwrite(vdf,updated,error)){
        std::string ignored;start_steam(steamExe,L"",false,ignored);
        say(message,cap,error);return -1;
      }
      // Re-read the saved bytes, not just the memory buffer, to confirm the shortcut was written.
      std::vector<uint8_t> check;
      if(!readbytes(vdf,check,error)||!za_steam_vdf_contains(check,quotedExe,error)){
        std::string ignored;start_steam(steamExe,L"",false,ignored);
        say(message,cap,"Steam shortcut file could not be verified. Backup is available beside shortcuts.vdf");return -1;
      }
    }
    if(!start_steam(steamExe,L"",false,error)){
      say(message,cap,"Shortcut is registered, but Steam could not restart automatically. Start it normally.");return -2;
    }
    say(message,cap,duplicate?"MP4ReCOMP was already registered in Steam. Steam has restarted.":
                     retargeted?("Your MP4ReCOMP Steam shortcut now starts "+utf8(thisExe.filename().wstring())+". Steam has restarted.").c_str():
                     "MP4ReCOMP was added to your Steam library. Steam has restarted.");
    return duplicate?1:0;
  }catch(const std::exception& e){say(message,cap,std::string("Steam integration failed: ")+e.what());return -1;}
   catch(...){say(message,cap,"Steam integration failed; unexpected Windows error");return -1;}
}
#else
extern "C" int za_steam_register_self(char* message,size_t cap){
  if(message&&cap){const char* s="Steam registration is currently Windows-only";std::snprintf(message,cap,"%s",s);}
  return -1;
}
#endif
