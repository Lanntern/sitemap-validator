#include "win_process.hpp"
#include "update.hpp"
#include <curl/curl.h>
#include <shellapi.h>

namespace {
namespace fs=std::filesystem;
constexpr size_t maximum=64u<<20;
constexpr auto root="https://github.com/Lanntern/sitemap-validator/releases/";
constexpr auto feed="windows-x64.txt";

size_t receive(char* data,size_t size,size_t n,void* context) noexcept {
    auto& out=*static_cast<string*>(context);
    if (!size || n>(maximum-out.size())/size) return 0;
    try { out.append(data,size*n); return size*n; } catch (...) { return 0; }
}
string download(const string& path) {
    string result;
    std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> curl(curl_easy_init(),curl_easy_cleanup);
    auto h=curl.get();
    string address=root+path;
#ifdef SITE_AUDIT_UPDATE_TEST
    char port[8]{};
    auto length=GetEnvironmentVariableA("SITE_AUDIT_UPDATE_TEST_PORT",port,sizeof port);
    if (length && length<sizeof port && string(port).find_first_not_of("0123456789")==string::npos)
        address=string("http://127.0.0.1:")+port+"/"+path;
#endif
    if (!h || curl_easy_setopt(h,CURLOPT_URL,address.c_str()) ||
        curl_easy_setopt(h,CURLOPT_PROTOCOLS_STR,
#ifdef SITE_AUDIT_UPDATE_TEST
                        "http,https"
#else
                        "https"
#endif
                        ) || curl_easy_setopt(h,CURLOPT_FOLLOWLOCATION,1L) || curl_easy_setopt(h,CURLOPT_MAXREDIRS,4L) ||
        curl_easy_setopt(h,CURLOPT_REDIR_PROTOCOLS_STR,"https") || curl_easy_setopt(h,CURLOPT_FAILONERROR,1L) ||
        curl_easy_setopt(h,CURLOPT_TIMEOUT,60L) || curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,8L) ||
        curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,receive) || curl_easy_setopt(h,CURLOPT_WRITEDATA,&result) ||
        curl_easy_perform(h)!=CURLE_OK) throw std::runtime_error("Update download failed");
    return result;
}
void save(const fs::path& path,const string& data) {
    std::ofstream out(path,std::ios::binary);
    out.exceptions(std::ios::failbit|std::ios::badbit);
    out.write(data.data(),static_cast<std::streamsize>(data.size()));
    out.close();
}
win::Handle launch(const fs::path& dir, std::wstring_view arguments = {}, std::wstring_view startup = {}) {
    auto file=dir/L"site-audit-desktop.exe";
    auto cmd=win::quote(file.wstring());
    if (!arguments.empty()) cmd+=L" "+std::wstring(arguments);
    if (!startup.empty()) cmd+=L" "+win::quote(startup);
    STARTUPINFOW si{};
    si.cb=sizeof si;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(file.c_str(),cmd.data(),nullptr,nullptr,FALSE,0,nullptr,dir.c_str(),&si,&process))
        throw std::runtime_error("Cannot launch Site Audit");
    CloseHandle(process.hThread);
    return win::Handle(process.hProcess);
}

bool launch_update(const fs::path& dir,std::wstring_view arguments) {
    auto eventName=L"Local\\SiteAuditReady-"+std::to_wstring(GetCurrentProcessId())+L"-"+
                   std::to_wstring(GetTickCount64());
    win::Handle ready(CreateEventW(nullptr,TRUE,FALSE,eventName.c_str()));
    if (!ready) win::fail("Cannot monitor update startup");
    win::Handle process;
    try { process=launch(dir,arguments,L"--startup-event="+eventName); }
    catch (const std::exception&) { return false; }
    HANDLE handles[]{ready.get(),process.get()};
    if (WaitForMultipleObjects(2,handles,FALSE,30000)==WAIT_OBJECT_0) return true;
    if (TerminateProcess(process.get(),2)) WaitForSingleObject(process.get(),5000);
    return false;
}
bool valid(const fs::path& dir,const updates::Release& release) {
    for (size_t i=0;i<updates::names.size();++i)
        if (archive::digest(archive::bytes(dir/updates::names[i],maximum))!=release.hashes[i]) return false;
    return true;
}
void stage(const fs::path& base,const fs::path& active,const std::array<unsigned,3>& installed) {
    win::Handle lock(CreateFileW((base/"update.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
    if (!lock) return;
    auto manifest=download(string("latest/download/")+feed);
    auto signature=download(string("latest/download/")+feed+".sig");
    auto next=updates::verify(manifest,signature,SITE_AUDIT_KEY);
    if (next.number<=installed) return;
    auto work=win::temporary_directory(base);
    try {
        save(work/feed,manifest);
        save(work/"windows-x64.txt.sig",signature);
        for (size_t i=0;i<updates::names.size();++i) {
            const auto name=updates::names[i];
            std::error_code ec;
            if (fs::exists(active/name) && archive::digest(archive::bytes(active/name,maximum))==next.hashes[i]) {
                fs::create_hard_link(active/name,work/name,ec);
                if (ec) fs::copy_file(active/name,work/name);
            } else save(work/name,download("download/v"+next.version+"/"+name));
        }
        if (!valid(work,next)) throw std::runtime_error("Update integrity check failed");
        fs::rename(work,base/("v"+next.version));
    } catch (...) { std::error_code ec; fs::remove_all(work,ec); throw; }
}
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR args,int) {
    try {
        if (sodium_init()<0) return 1;
        wchar_t path[32768];
        auto size=GetModuleFileNameW(nullptr,path,32768);
        if (!size || size>=32768) return 1;
        auto base=fs::path(path).parent_path();
        const bool scheduled=std::wstring_view(args)==L"--scheduled";
        auto active=base;
        auto installed=updates::number(SITE_AUDIT_VERSION);
        auto newest=installed;
        std::map<std::array<unsigned,3>,fs::path,std::greater<>> candidates;
        auto versions=base/"updates";
        if (fs::is_directory(versions)) for (auto& folder:fs::directory_iterator(versions)) {
            try {
                auto dir=folder.path();
                auto release=updates::verify(archive::bytes(dir/feed,4096),
                    archive::bytes(dir/"windows-x64.txt.sig",64),SITE_AUDIT_KEY);
                if (release.number<=installed || dir.filename()!=fs::path("v"+release.version) || !valid(dir,release))
                    continue;
                newest=std::max(newest,release.number);
                if (!fs::exists(dir/"startup-failed") && (!scheduled || fs::exists(dir/"startup-ok")))
                    candidates.emplace(release.number,dir);
            } catch (const std::exception&) { continue; }
        }
        if (scheduled) {
            if (!candidates.empty()) active=candidates.begin()->second;
            auto process=launch(active,L"--scheduled");
            if (WaitForSingleObject(process.get(),INFINITE)!=WAIT_OBJECT_0) win::fail("Cannot wait for scheduled scans");
            DWORD result=2;
            if (!GetExitCodeProcess(process.get(),&result)) win::fail("Cannot read scheduled scan status");
            return static_cast<int>(result);
        }
        for (const auto& candidate:candidates) {
            const auto& dir=candidate.second;
            if (launch_update(dir,args)) {
                active=dir;
                try { save(dir/"startup-ok","ok"); }
                catch (const std::exception& e) { OutputDebugStringA(e.what()); }
                break;
            }
            try { save(dir/"startup-failed","failed"); }
            catch (const std::exception& e) { OutputDebugStringA(e.what()); }
        }
        if (active==base) launch(base,args);
        if (!*SITE_AUDIT_KEY || fs::exists(base/"disable-updates") || curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK) return 0;
        try {
            fs::create_directories(versions);
            stage(versions,active,newest);
        } catch (const std::exception& e) { OutputDebugStringA(e.what()); }
        curl_global_cleanup();
        return 0;
    } catch (const std::exception& e) {
        if (std::wstring_view(args)==L"--scheduled") OutputDebugStringA(e.what());
        else MessageBoxA(nullptr,e.what(),"Site Audit",MB_ICONERROR);
        return 1;
    }
}
