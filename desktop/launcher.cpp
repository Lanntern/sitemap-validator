#include "win_process.hpp"
#include "update.hpp"
#include "update_paths.hpp"
#include "profiles.hpp"
#include <curl/curl.h>
#include <shellapi.h>

namespace {
namespace fs=std::filesystem;
constexpr auto maximum=updates::maximum_bytes;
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
bool automatic_updates() {
    try {
        const auto config=profiles::settings(updates::user_data());
        return config["desktop"].get("automatic_updates",true).asBool();
    } catch (const std::exception&) { return true; }
}

void update_message(const wchar_t* message,UINT flags=MB_ICONINFORMATION) {
#ifdef SITE_AUDIT_UPDATE_TEST
    if (GetEnvironmentVariableA("SITE_AUDIT_UPDATE_TEST_PORT",nullptr,0)) return;
#endif
    MessageBoxW(nullptr,message,L"Site Audit Updates",MB_OK|flags);
}

bool stage(const fs::path& base,const fs::path& active,const std::array<unsigned,3>& installed,bool sharedInstallation) {
    win::Handle lock(CreateFileW((base/"update.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
    if (!lock) throw std::runtime_error("An update check is already running.");
    auto manifest=download(string("latest/download/")+feed);
    auto signature=download(string("latest/download/")+feed+".sig");
    auto next=updates::verify(manifest,signature,SITE_AUDIT_KEY);
    if (next.number<=installed) return false;
    auto work=win::temporary_directory(base);
    try {
        save(work/feed,manifest);
        save(work/"windows-x64.txt.sig",signature);
        for (size_t i=0;i<updates::names.size();++i) {
            const auto name=updates::names[i];
            const auto directory="download/v"+next.version+"/";
            const auto source=active/name;
            const auto output=work/name;
            bool patched=false;
            if (fs::is_regular_file(source)) {
                const auto old=archive::bytes(source,maximum);
                const auto hash=archive::digest(old);
                if (hash==next.hashes[i]) {
                    std::error_code ec;
                    if (!sharedInstallation) fs::create_hard_link(source,output,ec);
                    if (sharedInstallation || ec) fs::copy_file(source,output);
                    continue;
                }
                try {
                    const auto id="win-delta-"+std::to_string(i)+"-"+hash+".patch";
                    auto changed=updates::apply_delta(old,download(directory+id));
                    if (archive::digest(changed)==next.hashes[i]) {
                        save(output,changed);
                        patched=true;
                    }
                } catch (const std::exception&) {
                    // A missing or invalid patch falls back to this file, not the package.
                }
            }
            if (!patched) save(output,download(directory+name));
        }
        if (!valid(work,next)) throw std::runtime_error("Update integrity check failed");
        fs::rename(work,base/("v"+next.version));
    } catch (...) { std::error_code ec; fs::remove_all(work,ec); throw; }
    return true;
}
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR args,int) {
    try {
        if (sodium_init()<0) return 1;
        wchar_t path[32768];
        auto size=GetModuleFileNameW(nullptr,path,32768);
        if (!size || size>=32768) return 1;
        auto base=fs::path(path).parent_path();
        const auto command=std::wstring_view(args);
        const bool scheduled=command==L"--scheduled";
        constexpr std::wstring_view withVersion=L"--check-updates=";
        const bool manual=command==L"--check-updates" || command.starts_with(withVersion);
        const bool sharedInstallation=fs::exists(base/"installed-mode.txt");
        const bool overlayAllowed=!sharedInstallation || updates::may_use_installed_overlay();
        if (manual && !overlayAllowed) {
            update_message(L"Open Site Audit without administrator elevation to check for updates.");
            return 0;
        }
        auto active=base;
        auto installed=updates::number(SITE_AUDIT_VERSION);
        auto newest=installed;
        std::map<std::array<unsigned,3>,fs::path,std::greater<>> candidates;
        auto versions=sharedInstallation && overlayAllowed?updates::user_data()/"installed-updates":base/"updates";
        if (overlayAllowed && fs::is_directory(versions)) for (auto& folder:fs::directory_iterator(versions)) {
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
        if (!manual) for (const auto& candidate:candidates) {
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
        if (!manual && active==base) launch(base,args);
        if (!overlayAllowed || (!manual && (fs::exists(base/"disable-updates") || !automatic_updates()))) return 0;
        if (!*SITE_AUDIT_KEY || curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK) {
            if (manual) update_message(L"This build could not initialize signed updates.",MB_ICONWARNING);
            return 0;
        }
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        try {
            fs::create_directories(versions);
            if (manual && !candidates.empty()) active=candidates.begin()->second;
            auto staged=stage(versions,active,newest,sharedInstallation);
            if (manual) {
                const auto running=command.starts_with(withVersion)?updates::number(win::utf8(command.substr(withVersion.size()))):installed;
                if (staged || (!candidates.empty() && candidates.begin()->first>running))
                    update_message(L"An update is ready. Restart Site Audit to apply it.");
                else if (newest>installed && candidates.empty()) update_message(L"The latest update could not start. Site Audit kept the working version.",MB_ICONWARNING);
                else update_message(L"Site Audit is up to date.");
            }
        } catch (const std::exception& e) {
            if (manual) { update_message(win::wide(e.what()).c_str(),MB_ICONWARNING); return 1; }
            OutputDebugStringA(e.what());
        }
        return 0;
    } catch (const std::exception& e) {
        if (std::wstring_view(args)==L"--scheduled") OutputDebugStringA(e.what());
        else MessageBoxA(nullptr,e.what(),"Site Audit",MB_ICONERROR);
        return 1;
    }
}
