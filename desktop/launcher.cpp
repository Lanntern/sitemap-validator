#include "win_process.hpp"
#include "update_client.hpp"
#include "task_dialog.hpp"
#include "update_paths.hpp"
#include "profiles.hpp"
#include <curl/curl.h>
#include <shellapi.h>

namespace {
namespace fs=std::filesystem;
using updates::feed;
using updates::save;
using updates::valid;

win::Handle launch(const fs::path& dir, std::wstring_view arguments = {}, std::wstring_view startup = {}) {
    auto file=updates::payload_file(dir,"site-audit-desktop.exe");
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
    desktop::task_dialog(nullptr,L"Site Audit Updates",message,flags==MB_ICONWARNING?TD_WARNING_ICON:TD_INFORMATION_ICON);
}


}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR args,int) {
    try {
        SetEnvironmentVariableW(L"SITE_AUDIT_LAUNCHER_MANAGES_UPDATES",L"1");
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
        auto bundled=base;
        const auto runtime=base/updates::runtime_folder;
        if (sharedInstallation && fs::is_regular_file(updates::payload_file(runtime,"site-audit-desktop.exe")))
            bundled=runtime;
        auto active=bundled;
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
        if (!manual && active==bundled) launch(bundled,args);
        if (!overlayAllowed || (!manual && (fs::exists(base/"disable-updates") || !automatic_updates()))) return 0;
        if (!*SITE_AUDIT_KEY || curl_global_init(CURL_GLOBAL_DEFAULT)!=CURLE_OK) {
            if (manual) update_message(L"This build could not initialize signed updates.",MB_ICONWARNING);
            return 0;
        }
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        try {
            fs::create_directories(versions);
            if (manual && !candidates.empty()) active=candidates.begin()->second;
            auto staged=updates::stage(versions,active,newest,sharedInstallation);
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
        else desktop::task_dialog(nullptr,L"Unable to start Site Audit",win::wide(e.what()).c_str(),TD_ERROR_ICON);
        return 1;
    }
}
