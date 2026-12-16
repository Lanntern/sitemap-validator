#include "windows_shell.hpp"
#include "audit.hpp"
#include "resource.h"
#include "update_paths.hpp"
#include <propkey.h>
#include <shlobj.h>
#include <shellapi.h>
#include <algorithm>
#include <memory>
#ifdef SITE_AUDIT_WINUI
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.UI.Notifications.h>
#endif

namespace desktop::system_ui {
namespace fs=std::filesystem;
namespace {
int hex(wchar_t ch) {
    if (ch>=L'0' && ch<=L'9') return ch-L'0';
    if (ch>=L'a' && ch<=L'f') return ch-L'a'+10;
    if (ch>=L'A' && ch<=L'F') return ch-L'A'+10;
    return -1;
}

std::wstring checked_url(std::string_view input) {
    if (input.size()>2047 || input.find_first_of("\r\n\t")!=input.npos || input.find('\0')!=input.npos) return {};
    auto url=parse_url(string(input));
    return url && !url->fragment?win::wide(url->absolute):std::wstring{};
}

std::wstring protocol_url(std::wstring_view input) {
    string decoded;
    for (size_t i=0;i<input.size();++i) {
        const auto ch=input[i];
        if (ch==L'%') {
            if (i+2>=input.size()) return {};
            const int a=hex(input[i+1]),b=hex(input[i+2]);
            if (a<0 || b<0) return {};
            decoded+=static_cast<char>(16*a+b);
            i+=2;
        } else {
            if (ch<32 || ch>126) return {};
            decoded+=static_cast<char>(ch);
        }
    }
    return checked_url(decoded);
}

template<typename T> struct Release {
    void operator()(T* ptr) const { if (ptr) ptr->Release(); }
};
template<typename T> using Com=std::unique_ptr<T,Release<T>>;

template<typename T> Com<T> create(REFCLSID clsid) {
    T* ptr=nullptr;
    CoCreateInstance(clsid,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&ptr));
    return Com<T>(ptr);
}

bool add_task(IObjectCollection& tasks,const fs::path& launcher,const wchar_t* title,const wchar_t* arg) {
    auto link=create<IShellLinkW>(CLSID_ShellLink);
    if (!link || FAILED(link->SetPath(launcher.c_str())) || FAILED(link->SetArguments(arg)) ||
        FAILED(link->SetIconLocation(launcher.c_str(),0))) return false;
    IPropertyStore* raw=nullptr;
    if (FAILED(link->QueryInterface(IID_PPV_ARGS(&raw)))) return false;
    Com<IPropertyStore> props(raw);
    PROPVARIANT value{};
    value.vt=VT_LPWSTR;
    value.pwszVal=const_cast<wchar_t*>(title);
    return SUCCEEDED(props->SetValue(PKEY_Title,value)) && SUCCEEDED(props->Commit()) &&
           SUCCEEDED(tasks.AddObject(link.get()));
}

NOTIFYICONDATAW tray_data(HWND window) {
    NOTIFYICONDATAW icon{};
    icon.cbSize=sizeof icon;
    icon.hWnd=window;
    icon.uID=2;
    return icon;
}

#ifdef SITE_AUDIT_WINUI
std::wstring xml_text(std::wstring_view input) {
    std::wstring value;
    for (wchar_t ch:input) {
        switch (ch) {
            case L'&': value+=L"&amp;"; break;
            case L'<': value+=L"&lt;"; break;
            case L'>': value+=L"&gt;"; break;
            case L'"': value+=L"&quot;"; break;
            default: if (ch>=32) value+=ch;
        }
    }
    return value;
}
#endif
}

Action parse_action(std::wstring_view argument) {
    using Kind=Action::Kind;
    if (argument==L"--new") return {Kind::new_scan,{}};
    if (argument==L"--settings") return {Kind::settings,{}};
    if (argument==L"--last") return {Kind::last,{}};
    if (argument==L"--recover") return {Kind::recover,{}};
    constexpr std::wstring_view report=L"site-audit://report/";
    constexpr std::wstring_view url=L"site-audit://scan?url=";
    if (argument.starts_with(report)) {
        auto key=argument.substr(report.size());
        if (!key.empty() && key.size()<128 && std::ranges::all_of(key,[](wchar_t ch) {
            return (ch>=L'0' && ch<=L'9') || (ch>=L'a' && ch<=L'z') || (ch>=L'A' && ch<=L'Z') || ch==L'-' || ch==L'_';
        })) return {Kind::report,std::wstring(key)};
        return {};
    }
    if (argument.starts_with(url) && argument.size()<=6200) {
        auto parsed=protocol_url(argument.substr(url.size()));
        if (!parsed.empty()) return {Kind::open_url,std::move(parsed)};
        return {};
    }
    if (argument.starts_with(L"https://") || argument.starts_with(L"http://")) {
        auto parsed=checked_url(win::utf8(argument));
        if (!parsed.empty()) return {Kind::open_url,std::move(parsed)};
        return {};
    }
    auto path=fs::path(argument);
    std::error_code ec;
    const auto extension=lower(win::utf8(path.extension().wstring()));
    if (path.is_absolute() && path.root_name().wstring().size()==2 && (extension==".siteaudit" || extension==".json")) {
        const auto size=fs::file_size(path,ec);
        if (!ec && size>0 && size<=(256u<<20)) {
            if (extension==".siteaudit" && size<=8192) {
                try {
                    const auto document=read_json(path);
                    if (document.isObject() && document["url"].isString() && !document.isMember("schema_version")) {
                        auto parsed=checked_url(document["url"].asString());
                        if (!parsed.empty()) return {Kind::open_url,std::move(parsed)};
                        return {};
                    }
                } catch (const std::exception&) {
                    // Let the report importer give this file a user-facing error.
                }
            }
            return {Kind::import_report,path.wstring()};
        }
    }
    return {};
}

fs::path launch_path(const fs::path& directory) {
    auto root=updates::installed_runtime(directory)?directory.parent_path():directory;
    if (root.parent_path().filename()==L"updates") root=root.parent_path().parent_path();
    if (root.parent_path().filename()==L"installed-updates") {
        wchar_t location[32768]{};
        DWORD bytes=sizeof location;
        if (RegGetValueW(HKEY_LOCAL_MACHINE,L"Software\\Lanntern\\Site Audit",L"InstallDirectory",
                         RRF_RT_REG_SZ|RRF_SUBKEY_WOW6464KEY,nullptr,location,&bytes)==ERROR_SUCCESS)
            root=location;
    }
    auto launcher=root/L"Site Audit.exe";
    return fs::is_regular_file(launcher)?launcher:updates::payload_file(directory,"site-audit-desktop.exe");
}

void jump_list(const fs::path& launcher,bool can_recover) {
    auto destinations=create<ICustomDestinationList>(CLSID_DestinationList);
    auto tasks=create<IObjectCollection>(CLSID_EnumerableObjectCollection);
    if (!destinations || !tasks || FAILED(destinations->SetAppID(app_id))) return;
    UINT slots=0;
    IObjectArray* removed=nullptr;
    if (FAILED(destinations->BeginList(&slots,IID_PPV_ARGS(&removed)))) return;
    Com<IObjectArray> discarded(removed);
    if (!add_task(*tasks,launcher,L"New scan",L"--new") ||
        !add_task(*tasks,launcher,L"Open latest report",L"--last") ||
        !add_task(*tasks,launcher,L"Settings",L"--settings") ||
        (can_recover && !add_task(*tasks,launcher,L"Recover interrupted scan",L"--recover")) ||
        FAILED(destinations->AddUserTasks(tasks.get())) || FAILED(destinations->CommitList()))
        destinations->AbortList();
}

bool toast(const std::wstring& text,const std::wstring& report_key) {
#ifdef SITE_AUDIT_WINUI
    DWORD length=0;
    if (RegGetValueW(HKEY_CLASSES_ROOT,L"site-audit\\shell\\open\\command",nullptr,
                     RRF_RT_REG_SZ,nullptr,nullptr,&length)!=ERROR_SUCCESS) return false;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
        namespace notifications=winrt::Windows::UI::Notifications;
        auto link=report_key.empty()?std::wstring(L"site-audit://history"):L"site-audit://report/"+xml_text(report_key);
        auto xml=L"<toast activationType=\"protocol\" launch=\""+link+
            L"\"><visual><binding template=\"ToastGeneric\"><text>Site Audit</text><text>"+
            xml_text(text)+L"</text></binding></visual><actions><action content=\""+
            (report_key.empty()?L"Open history":L"Open report")+L"\" activationType=\"protocol\" arguments=\""+
            link+L"\"/></actions></toast>";
        winrt::Windows::Data::Xml::Dom::XmlDocument document;
        document.LoadXml(winrt::hstring(xml));
        notifications::ToastNotificationManager::CreateToastNotifier(app_id).Show(notifications::ToastNotification(document));
        return true;
    } catch (const winrt::hresult_error&) {}
#endif
    return false;
}

bool Tray::show(HWND window) {
    if (added && window==owner) return true;
    hide();
    owner=window;
    auto icon=tray_data(owner);
    icon.uFlags=NIF_MESSAGE|NIF_ICON|NIF_TIP|NIF_SHOWTIP;
    icon.uCallbackMessage=tray_message;
    icon.hIcon=LoadIconW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDI_SITE_AUDIT));
    wcscpy_s(icon.szTip,L"Site Audit");
    added=Shell_NotifyIconW(NIM_ADD,&icon)!=FALSE;
    if (added) {
        icon.uVersion=NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION,&icon);
    }
    return added;
}

void Tray::hide() {
    if (added) {
        auto icon=tray_data(owner);
        Shell_NotifyIconW(NIM_DELETE,&icon);
    }
    added=false;
}
}
