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
    auto address=root+path;
    if (!h || curl_easy_setopt(h,CURLOPT_URL,address.c_str()) ||
        curl_easy_setopt(h,CURLOPT_FOLLOWLOCATION,1L) || curl_easy_setopt(h,CURLOPT_MAXREDIRS,4L) ||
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
void launch(const fs::path& dir) {
    auto file=dir/L"site-audit-desktop.exe";
    auto cmd=win::quote(file.wstring());
    STARTUPINFOW si{};
    si.cb=sizeof si;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(file.c_str(),cmd.data(),nullptr,nullptr,FALSE,0,nullptr,dir.c_str(),&si,&process))
        throw std::runtime_error("Cannot launch Site Audit");
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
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
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) {
    try {
        if (sodium_init()<0) return 1;
        wchar_t path[32768];
        auto size=GetModuleFileNameW(nullptr,path,32768);
        if (!size || size>=32768) return 1;
        auto base=fs::path(path).parent_path();
        auto active=base;
        auto installed=updates::number(SITE_AUDIT_VERSION);
        auto versions=base/"updates";
        if (fs::is_directory(versions)) for (auto& folder:fs::directory_iterator(versions)) {
            try {
                auto dir=folder.path();
                auto release=updates::verify(archive::bytes(dir/feed,4096),
                    archive::bytes(dir/"windows-x64.txt.sig",64),SITE_AUDIT_KEY);
                if (release.number>installed && dir.filename()==fs::path("v"+release.version) && valid(dir,release)) {
                    installed=release.number;
                    active=dir;
                }
            } catch (const std::exception&) { continue; }
        }
        launch(active);
        if (!*SITE_AUDIT_KEY || fs::exists(base/"disable-updates") || curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK) return 0;
        try {
            fs::create_directories(versions);
            stage(versions,active,installed);
        } catch (const std::exception& e) { OutputDebugStringA(e.what()); }
        curl_global_cleanup();
        return 0;
    } catch (const std::exception& e) { MessageBoxA(nullptr,e.what(),"Site Audit",MB_ICONERROR); return 1; }
}
