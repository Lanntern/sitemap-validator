#include "retest.hpp"
#include "audit.hpp"
#include "shell.hpp"
#include "resource.h"
#include "windows_shell.hpp"
#include "archive.hpp"
#include "profiles.hpp"
#include "win_process.hpp"
#include "update_client.hpp"
#include "update_paths.hpp"
#include "task_dialog.hpp"
#include "credentials.hpp"
#include "time_label.hpp"

#include <commctrl.h>
#include <curl/curl.h>
#include <memory>
#include <cwchar>
#include <shellapi.h>
#include <shlobj.h>

#include <filesystem>
#include <fstream>
#include <variant>
#include <type_traits>

namespace {
using namespace desktop;
namespace fs = std::filesystem;
constexpr auto window_class = L"SiteAuditWindow";
constexpr UINT_PTR poll_scan = 1;
constexpr int first_control = 200;

fs::path report_directory() {
    DWORD count = GetEnvironmentVariableW(L"SITE_AUDIT_DATA_DIR", nullptr, 0);
    if (count > 1) {
        std::wstring value(count, L'\0');
        auto written = GetEnvironmentVariableW(L"SITE_AUDIT_DATA_DIR", value.data(), count);
        if (written == 0 || written >= count) throw std::runtime_error("Cannot read the local report directory");
        value.resize(written);
        return fs::absolute(value);
    }
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)))
        throw std::runtime_error("Cannot find Local AppData");
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(local, CoTaskMemFree);
    return fs::path(local) / L"Site Audit";
}

fs::path executable_directory() {
    std::wstring path(32768, L'\0');
    auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) win::fail("Cannot locate Site Audit");
    path.resize(count);
    return fs::path(path).parent_path();
}

std::optional<fs::path> find_browser() {
    for (const auto* variable : {L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA"}) {
        std::wstring value(32768, L'\0');
        auto count = GetEnvironmentVariableW(variable, value.data(), static_cast<DWORD>(value.size()));
        if (!count || count >= value.size()) continue;
        value.resize(count);
        for (const auto* subpath : {L"Google\\Chrome for Testing\\Application\\chrome.exe",L"Google\\Chrome\\Application\\chrome.exe",
                 L"Microsoft\\Edge\\Application\\msedge.exe",L"BraveSoftware\\Brave-Browser\\Application\\brave.exe",
                 L"Chromium\\Application\\chrome.exe",L"Vivaldi\\Application\\vivaldi.exe"}) {
            auto path = fs::path(value) / subpath;
            std::error_code error;
            if (fs::is_regular_file(path, error)) return path;
        }
    }
    return std::nullopt;
}

constexpr std::uint64_t ticks_per_hour=36000000000ULL;

fs::path schedule_file(const fs::path& data, const string& site) {
    return data/(archive::digest(site)+".schedule.json");
}

std::wstring utc_display(std::uint64_t ticks) {
    FILETIME precise{static_cast<DWORD>(ticks),static_cast<DWORD>(ticks>>32)};
    SYSTEMTIME time{};
    if (!FileTimeToSystemTime(&precise,&time)) win::fail("Cannot read the scan timestamp");
    wchar_t result[48] = {};
    swprintf_s(result,L"%04u-%02u-%02u %02u:%02u",static_cast<unsigned>(time.wYear),
               static_cast<unsigned>(time.wMonth),static_cast<unsigned>(time.wDay),
               static_cast<unsigned>(time.wHour),static_cast<unsigned>(time.wMinute));
    return result;
}

struct ScanStamp {
    std::wstring display;
    std::uint64_t ticks;
};

ScanStamp now_utc() {
    FILETIME precise{};
    GetSystemTimePreciseAsFileTime(&precise);
    const auto ticks=(static_cast<std::uint64_t>(precise.dwHighDateTime)<<32)|precise.dwLowDateTime;
    return {utc_display(ticks),ticks};
}

void json_file(const fs::path& path, const Value& value) {
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    output << Json::writeString(writer, value);
    output.close();
}


class PendingDirectory {
    fs::path path;
public:
    explicit PendingDirectory(const fs::path& parent) : path(win::temporary_directory(parent)) {}
    PendingDirectory(PendingDirectory&& other) noexcept : path(std::exchange(other.path, {})) {}
    PendingDirectory& operator=(PendingDirectory&&) = delete;
    ~PendingDirectory() {
        if (path.empty()) return;
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    const fs::path& get() const { return path; }
    void publish(const fs::path& destination) {
        fs::rename(path, destination);
        path.clear();
    }
};

struct Idle {};
struct Running {
    PendingDirectory files;
    win::Process worker;
    ScanStamp started;
    string scheduled;
    win::Handle lock;
    bool focused;
    bool recoverable;
    Value options;
};
struct Stopping {
    Running scan;
    bool close_window;
};
using State = std::variant<Idle, Running, Stopping>;
static_assert(std::is_nothrow_move_constructible_v<Running>);
static_assert(std::is_nothrow_move_constructible_v<Stopping>);

class Window final : public desktop::Shell {
    bool modern = false;
    bool headless = false;
    bool scheduledError = false;
    win::Handle readyEvent;
    std::wstring address;
    int mode = 0;
    Value interactiveOptions;
    std::uintmax_t offset = 0;
    Value lastProgress;
    HWND window = nullptr;
    HWND visibleWindow=nullptr;
    UINT taskbarCreated=RegisterWindowMessageW(L"TaskbarCreated");
    system_ui::Tray tray;
    ITaskbarList3* taskbar=nullptr;
    system_ui::Action pendingAction;
    bool exitRequested=false;
    bool trayAvailable=false;
    bool wasMinimized=false;
    HWND explorerTray=nullptr;
    std::array<HWND, count> controls{};
    HFONT font = nullptr;
    fs::path data, reports, pending;
    History scans;
    State state{Idle{}};
    std::optional<fs::path> chromium = find_browser();
    std::wstring notice;
    bool updating_list = false;

    bool idle() const { return std::holds_alternative<Idle>(state); }
    HWND control(Control which) const { return controls[which]; }

    HWND add(Control which, const wchar_t* type, const wchar_t* label, DWORD style, DWORD extended = 0) {
        auto hwnd = CreateWindowExW(extended, type, label, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
                                    window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(first_control + which)),
                                    GetModuleHandleW(nullptr), nullptr);
        if (!hwnd) win::fail("Cannot create desktop control");
        controls[which] = hwnd;
        return hwnd;
    }

    void font_and_layout() {
        auto dpi = GetDpiForWindow(window);
        auto next = CreateFontW(-px(15, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                DEFAULT_PITCH, L"Segoe UI");
        if (next) {
            for (auto hwnd : controls) if (hwnd) SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(next), TRUE);
            if (font) DeleteObject(font);
            font = next;
        }
        arrange();
    }

    void arrange() {
        if (!control(history)) return;
        RECT client;
        if (!GetClientRect(window, &client)) return;
        auto dpi = GetDpiForWindow(window);
        auto boxes = layout(client.right, client.bottom, dpi);
        for (size_t i = 0; i < controls.size(); ++i) {
            auto hwnd = controls[i];
            if (!hwnd) continue;
            bool show = boxes.has_value() && (i != browser || chromium.has_value());
            if (!show) { ShowWindow(hwnd, SW_HIDE); continue; }
            const auto& box = (*boxes)[i];
            SetWindowPos(hwnd, nullptr, box.left, box.top, box.right - box.left, box.bottom - box.top,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (boxes) {
            RECT table{};
            GetClientRect(control(history), &table);
            int time = std::clamp(static_cast<int>(table.right) / 3, px(136, dpi), px(182, dpi));
            int result = px(88, dpi);
            int scrollbar = GetSystemMetricsForDpi(SM_CXVSCROLL, dpi);
            ListView_SetColumnWidth(control(history), 0, std::max(px(72, dpi), static_cast<int>(table.right) - time - result - scrollbar));
            ListView_SetColumnWidth(control(history), 1, time);
            ListView_SetColumnWidth(control(history), 2, result);
        }
    }

    void refresh_controls() {
        if (modern) return;
        EnableWindow(control(url), idle());
        EnableWindow(control(browser), idle());
        const bool stopping = std::holds_alternative<Stopping>(state);
        SetWindowTextW(control(scan), idle() ? L"Scan" : L"Cancel");
        EnableWindow(control(scan), !stopping);
        EnableWindow(control(open), idle() && scans.selected());
        EnableWindow(control(compare), idle() && scans.previous());
        SetWindowTextW(control(status), stopping ? L"Cancelling…" : idle() ? notice.c_str() : L"Scanning…");
    }

    void load_history(const std::wstring& selected = {}) {
        std::vector<StoredScan> values;
        for (const auto& folder : fs::directory_iterator(reports)) {
            if (!folder.is_directory()) continue;
            try {
                auto meta = read_json(folder.path() / L"scan.json");
                if (!meta["target"].isString() || !meta["created"].isString() || !meta["findings"].isUInt()) continue;
                if (!fs::is_regular_file(folder.path() / L"archive.json") && !fs::is_regular_file(folder.path() / L"report.json")) continue;
                values.push_back({folder.path().filename().wstring(), meta["target"].asString(),
                                  win::wide(meta["created"].asString()), std::to_wstring(meta["findings"].asUInt()),
                                  meta["started_ticks"].isUInt64() ? meta["started_ticks"].asUInt64() : 0,
                                  meta["retest"].isString(), meta.get("note","").asString(),
                                  meta.get("imported",false).asBool()});
            } catch (const std::exception&) {
                // Incomplete or unreadable directories cannot become history rows.
            }
        }
        scans.replace(std::move(values), selected);
        if (modern || headless) return;
        updating_list = true;
        const auto list = control(history);
        const bool freeze = (GetWindowLongPtrW(list, GWL_STYLE) & WS_VISIBLE) != 0;
        if (freeze) SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        struct Refresh {
            HWND list;
            bool& updating;
            bool frozen;
            ~Refresh() {
                updating = false;
                if (frozen) {
                    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
                    RedrawWindow(list, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                }
            }
        } refresh{list, updating_list, freeze};
        ListView_DeleteAllItems(list);
        for (size_t i = 0; i < scans.rows().size(); ++i) {
            const auto& row = scans.rows()[i];
            auto target = win::wide(row.target);
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = static_cast<int>(i);
            item.pszText = target.data();
            ListView_InsertItem(control(history), &item);
            auto local=local_scan_time(row.time,row.started);
            ListView_SetItemText(control(history), static_cast<int>(i), 1, local.data());
            ListView_SetItemText(control(history), static_cast<int>(i), 2, const_cast<wchar_t*>(row.findings.c_str()));
        }
        if (auto index = scans.selected_index()) {
            ListView_SetItemState(control(history), static_cast<int>(*index), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(control(history), static_cast<int>(*index), FALSE);
        }
    }

    void notify(const std::wstring& text, const std::wstring& reportKey={}) {
        try {
            const auto config=profiles::settings(data);
            if (!config["desktop"].get("notifications",true).asBool()) return;
        } catch (const std::exception&) {
            return;
        }
        NOTIFYICONDATAW icon{};
        icon.cbSize=sizeof icon;
        icon.hWnd=window;
        icon.uID=1;
        if (system_ui::toast(text,reportKey) || headless) return;
        icon.uFlags=NIF_ICON;
        icon.hIcon=LoadIconW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDI_SITE_AUDIT));
        Shell_NotifyIconW(NIM_ADD,&icon);
        icon.uFlags=NIF_INFO;
        icon.dwInfoFlags=NIIF_WARNING;
        wcscpy_s(icon.szInfoTitle,L"Site Audit");
        wcsncpy_s(icon.szInfo,text.c_str(),_TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY,&icon);
        SetTimer(window,3,30000,nullptr);
    }

    void clear_notification() {
        KillTimer(window,3);
        NOTIFYICONDATAW icon{};
        icon.cbSize=sizeof icon;
        icon.hWnd=window;
        icon.uID=1;
        Shell_NotifyIconW(NIM_DELETE,&icon);
    }

    void due(const string& only={},bool forced=false,bool manual=false) {
        if (!idle()) return;
        const auto config=profiles::settings(data);
        if (!config["sites"].isObject() ||
            (!forced && !manual && config["desktop"].get("schedules_paused",false).asBool())) return;
        for (auto& site:config["sites"].getMemberNames()) {
            if (!only.empty() && site!=only) continue;
            auto frequency=config["sites"][site]["schedule"].asString();
            if (frequency!="daily" && frequency!="weekly") continue;
            auto parsed=parse_url(site);
            if (!parsed || parsed->absolute!=site || parsed->fragment || site.size()>2047) continue;
            auto prefix=data/archive::digest(site);
            win::Handle lock(CreateFileW((prefix.wstring()+L".lock").c_str(),GENERIC_WRITE,0,nullptr,
                                         OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
            if (!lock) continue;
            const auto file=schedule_file(data,site);
            auto info=fs::exists(file)?read_json(file):Value();
            const auto now=now_utc().ticks;
            const auto interval=(frequency=="daily"?24:168)*ticks_per_hour;
            if (!forced && (info["attempt"].asUInt64()+ticks_per_hour>now || info["complete"].asUInt64()+interval>now)) continue;
            info["attempt"]=static_cast<Json::UInt64>(now);
            info["result"]="Started";
            write_json_atomic(file,info);
            try { start(site,std::move(lock)); }
            catch (const std::exception& e) {
                info["result"]=string("Could not start: ")+e.what();
                write_json_atomic(file,info);
                notify(L"Scheduled scan could not start: "+win::wide(site));
                if (!headless) throw;
                scheduledError=true;
                continue;
            }
            break;
        }
    }

    struct GroupRetest {
        string id,rule,target;
        std::vector<string> routes;
        size_t next=0;
        Value results{Json::objectValue};
    };
    std::optional<GroupRetest> groupRetest;
    Value groupRetestResult;

    void completeGroupRetest(const string& note={}) {
        if (!groupRetest) return;
        groupRetestResult["id"]=groupRetest->id;
        groupRetestResult["results"]=std::move(groupRetest->results);
        groupRetestResult["note"]=note;
        groupRetest.reset();
    }

    void startGroupBatch() {
        auto& current=*groupRetest;
        const auto begin=current.next;
        current.next=std::min(begin+5,current.routes.size());
        const std::vector<string> routes(current.routes.begin()+begin,current.routes.begin()+current.next);
        start({}, {}, current.rule, routes, current.target);
        if (idle()) throw std::runtime_error("The verification scan did not start.");
    }

    void start(string scheduled={},win::Handle lock={},const string& rule={},
               const std::vector<string>& routes={},const string& groupTarget={}) {
        if (!idle()) return;
        auto length = modern ? 0 : GetWindowTextLengthW(control(url));
        std::wstring input(static_cast<size_t>(length) + 1, L'\0');
        if (modern) input=address;
        else input.resize(GetWindowTextW(control(url), input.data(), length + 1));
        auto text = !groupTarget.empty()?groupTarget:scheduled.empty()?trim(win::utf8(input)):scheduled;
        if (!text.empty() && text.find("://") == string::npos) text = "https://" + text;
        auto target = parse_url(text);
        if (!target || target->fragment || text.size() > 2047) {
            notice = L"Enter an HTTP or HTTPS URL.";
            refresh_controls();
            if (!modern) SetFocus(control(url));
            return;
        }
        if (scheduled.empty() && !headless && !lock) {
            lock=win::Handle(CreateFileW((data/"interactive-scan.lock").c_str(),GENERIC_WRITE,0,nullptr,
                                        OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
            if (!lock) throw std::runtime_error("Another Site Audit window is already scanning.");
        }
        auto directory = PendingDirectory(pending);
        const auto& path = directory.get();
        std::vector<std::wstring> args{updates::payload_file(executable_directory(),"site-audit.exe").wstring(),
            win::wide(target->absolute), L"--json", (path / L"report.json").wstring(),
            L"--cache-dir", (data / L"cache").wstring()};
        if (!rule.empty()) {
            args.insert(args.end(),{L"--retest",win::wide(rule)});
            if (!routes.empty()) {
                args.push_back(L"--changed-only");
                for (const auto& route:routes) args.insert(args.end(),{L"--changed",win::wide(route)});
            }
        }
        const auto config=profiles::settings(data);
        auto opts=scheduled.empty() && modern && interactiveOptions.isObject()
            ? std::exchange(interactiveOptions,Value{}) : profiles::options(config,target->absolute);
        if (!groupTarget.empty()) {
            opts=Value(Json::objectValue);
            opts["browser"]=rule!="page.redirect" && rule!="page.fetch";
            opts["quality"]=rule.starts_with("a11y.") || rule.starts_with("performance.");
            opts["diagnostics"]=false;
        }
        if (!rule.empty()) opts.removeMember("focused_rule");
        if (!opts.isMember("diagnostics")) opts["diagnostics"]=true;
        if (!headless) {
            args.push_back(L"--progress");
            offset=0;
            lastProgress=Value();
            if (groupTarget.empty() && modern && scheduled.empty() && mode>0) {
                opts["browser"]=mode>=2;
                opts["quality"]=mode>=3;
                opts["deep"]=mode>=4;
                opts["experiments"]=mode==5;
            }
        }
        const bool useBrowser=profiles::wants_browser(opts) ||
            (!profiles::policy_only(opts) && !modern && scheduled.empty() &&
             SendMessageW(control(browser),BM_GETCHECK,0,0)==BST_CHECKED);
        auto selectedBrowser=chromium;
        if (useBrowser) {
            const auto browserPath=config["desktop"].get("browser_path","").asString();
            if (!browserPath.empty()) {
                auto selected=fs::path(win::wide(browserPath));
                if (!selected.is_absolute() || !fs::is_regular_file(selected))
                    throw desktop::BrowserUnavailable("The Chromium browser selected in Settings is unavailable.");
                selectedBrowser=std::move(selected);
            }
            if (!selectedBrowser) throw desktop::BrowserUnavailable("Install Chrome or Edge, or choose another Chromium browser in Settings.");
        }
        opts["browser"]=useBrowser;
        opts["schema_version"]=1;
        const auto profile=path/"scan-profile.json";
        write_json_atomic(profile,opts);
        args.insert(args.end(),{L"--scan-profile",profile.wstring()});
        if (useBrowser && (opts["quality"].asBool() || opts["deep"].asBool() || opts["experiments"].asBool())) {
            const auto script=executable_directory()/"axe.min.js";
            if (fs::is_regular_file(script)) args.insert(args.end(),{L"--axe-script",script.wstring()});
            else if (!groupTarget.empty() && retests::axe_rule(rule))
                throw std::runtime_error("The accessibility checker is unavailable.");
        }
        if (useBrowser) {
            args.insert(args.end(), {L"--browser", selectedBrowser->wstring()});
            for (const auto& route:routes) args.insert(args.end(),{L"--browser-url",win::wide(route)});
        }
        auto input_stream = win::file(L"NUL", GENERIC_READ, OPEN_EXISTING);
        auto output_stream = win::file(path / L"execution.log", GENERIC_WRITE, CREATE_NEW);
        const bool recoverable=groupTarget.empty() && scheduled.empty() && !headless;
        if (recoverable) {
            Value checkpoint;
            checkpoint["target"]=target->absolute;
            checkpoint["preset"]=modern?mode:
                (SendMessageW(control(browser),BM_GETCHECK,0,0)==BST_CHECKED?2:0);
            checkpoint["rule"]=rule;
            checkpoint["options"]=opts;
            for (const auto& route:routes) checkpoint["routes"].append(route);
            write_json_atomic(data/"interrupted-scan.json",checkpoint);
        }
        struct ScanSecrets {
            std::vector<std::pair<std::wstring,std::wstring>> values;
            ~ScanSecrets() {
                for (auto& entry:values) SecureZeroMemory(entry.second.data(),entry.second.size()*sizeof(wchar_t));
            }
        } secrets;
        auto credential=[&](const credentials::Secret& secret,bool required) {
            auto value=credentials::read(secret);
            if (!value.empty()) secrets.values.emplace_back(secret.environment,std::move(value));
            else if (required) throw std::runtime_error("Add the Search Console token in Settings before running this scan.");
        };
        if (!profiles::policy_only(opts)) {
            if (!opts.get("gsc_property","").asString().empty()) credential(credentials::search_console,true);
            if (!opts.get("pagespeed","").asString().empty()) credential(credentials::page_speed,false);
            if (useBrowser && opts.get("deep",false).asBool() && opts.get("crux",false).asBool())
                credential(credentials::crux,false);
        }
        auto worker=win::Process::launch(args,input_stream,output_stream,output_stream,{},secrets.values);
        auto job = Running{std::move(directory),std::move(worker),now_utc(),std::move(scheduled),std::move(lock),
                           !rule.empty() || !opts.get("focused_rule","").asString().empty(),recoverable,std::move(opts)};
        if (!headless && !SetTimer(window, poll_scan, 100, nullptr)) win::fail("Cannot monitor the scan");
        state.emplace<Running>(std::move(job));
        if (!headless) refresh_controls();
    }

    void cancel(bool close_window = false) {
        if (auto* stopped = std::get_if<Stopping>(&state)) {
            stopped->close_window = stopped->close_window || close_window;
            return;
        }
        auto* scan = std::get_if<Running>(&state);
        if (!scan) return;
        scan->worker.cancel();
        Running stopping = std::move(*scan);
        state.emplace<Stopping>(Stopping{std::move(stopping), close_window});
        refresh_controls();
    }

    void finish() {
        auto* active = std::get_if<Running>(&state);
        auto* stopped = std::get_if<Stopping>(&state);
        if (!active && !stopped) return;
        auto& current = active ? *active : stopped->scan;
        if (!current.worker.finished()) return;
        if (!headless) KillTimer(window,poll_scan);
        if (groupRetest) {
            const bool closing=stopped && stopped->close_window;
            string note;
            try {
                const auto status=current.worker.wait();
                if (stopped) note="Verification cancelled";
                else if (status>3 || status==2) note="A verification batch could not run";
                else {
                    const auto output=read_json(current.files.get()/"report.json");
                    const auto& pages=output["diagnostics"]["retest_pages"];
                    if (!pages.isNull() && !pages.isObject())
                        throw std::runtime_error("Invalid verification result.");
                    if (pages.isObject()) for (auto it=pages.begin();it!=pages.end();++it) {
                        if (*it=="verified fixed" || *it=="still failing") groupRetest->results[it.name()]=*it;
                    }
                }
            } catch (const std::exception& e) { note=e.what(); }
            state.emplace<Idle>();
            if (note.empty() && groupRetest->next<groupRetest->routes.size()) {
                try { startGroupBatch(); return; }
                catch (const std::exception& e) { note=e.what(); }
            }
            completeGroupRetest(note);
            if (closing) DestroyWindow(window);
            else { refresh_controls(); updateShell(); }
            return;
        }
        bool successful=false;
        std::wstring reportKey;
        try {
            DWORD result = current.worker.wait();
            if (stopped) notice = L"Scan cancelled.";
            else if (result>1 && !(current.focused && result==3)) {
                std::ifstream log(current.files.get() / L"execution.log",std::ios::binary|std::ios::ate);
                const auto length=log.tellg();
                if (length>=0) log.seekg(length>65536?length-std::streamoff(65536):std::streampos(0));
                string line,message,detail;
                Json::CharReaderBuilder builder;
                std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
                while (std::getline(log,line)) {
                    if (line.starts_with("site-audit: ")) message=line.substr(12);
                    if (!line.starts_with("{")) continue;
                    Value event;
                    if (reader->parse(line.data(),line.data()+line.size(),&event,nullptr) &&
                        event["stage"]=="failed" && event["error"].isObject()) {
                        const auto& failure=event["error"];
                        detail=failure["detail"].asString()+"\n"+failure["remedy"].asString();
                    }
                }
                if (!detail.empty()) message=std::move(detail);
                notice = message.empty() ? L"Scan failed." : win::wide(message.substr(0, 500));
            } else {
                const auto& directory = current.files.get();
                auto report = read_json(directory / L"report.json");
                if (!report["target"].isString() || !report["findings"].isArray()) throw std::runtime_error("The scan produced an incomplete report");
                Value metadata;
                metadata["created"] = win::utf8(current.started.display);
                metadata["started_ticks"] = static_cast<Json::UInt64>(current.started.ticks);
                metadata["target"] = report["target"];
                metadata["findings"] = report["findings"].size();
                metadata["options"]=current.options;
                metadata["summary"]=report["summary"];
                metadata["coverage_complete"]=report["coverage_complete"];
                if (current.focused) metadata["retest"]=report["diagnostics"]["retest_status"];
                fs::path prior;
                for (auto& row:scans.rows()) if (row.target==metadata["target"].asString()) {
                    prior=reports/row.id;
                    break;
                }
                archive::seal(directory,prior);
                fs::remove(directory / "execution.log");
                fs::remove(directory / "scan-profile.json");
                json_file(directory / L"scan.json", metadata);
                auto id = directory.filename().wstring();
                current.files.publish(reports / id);
                reportKey=id;
                auto selected=scans.selected();
                auto selection=current.scheduled.empty() || !selected ? id : selected->id;
                load_history(selection);
                successful=report["coverage_complete"].asBool();
                notice = std::to_wstring(metadata["findings"].asUInt()) + (metadata["findings"].asUInt()==1?L" finding":L" findings");
                if (!successful) notice += L" (limited coverage)";
            }
        } catch (const std::exception& error) {
            notice = win::wide(error.what());
        }
        if (current.recoverable && (!reportKey.empty() || (stopped && !stopped->close_window))) {
            std::error_code ec;
            fs::remove(data/"interrupted-scan.json",ec);
        }
        if (!current.scheduled.empty()) {
            try {
                const auto file=schedule_file(data,current.scheduled);
                auto info=read_json(file);
                if (successful) info["complete"]=static_cast<Json::UInt64>(now_utc().ticks);
                info["result"]=win::utf8(notice);
                write_json_atomic(file,info);
            } catch (const std::exception& e) {
                notice=win::wide(e.what());
                successful=false;
            }
            scheduledError|=!successful;
            if (!stopped) {
                auto site=parse_url(current.scheduled);
                notify(notice+(site?L" — "+win::wide(site->origin):std::wstring{}),reportKey);
            }
        } else if (!stopped && !reportKey.empty() && visibleWindow && GetForegroundWindow()!=visibleWindow) {
            notify(L"Scan complete · "+notice,reportKey);
        }
        const bool close_window = stopped && stopped->close_window;
        state.emplace<Idle>();
        if (close_window) DestroyWindow(window);
        else if (!headless) {
            refresh_controls();
            updateShell();
            system_ui::jump_list(system_ui::launch_path(executable_directory()),hasRecovery());
        }
    }

    void show_report(bool compare_previous) {
        if (!idle()) return;
        auto* selected = scans.selected();
        if (!selected) return;
        auto path = reports / selected->id / L"report.html";
        if (!compare_previous && !fs::exists(path)) {
            auto current=report_from_json(archive::restore(reports/selected->id));
            auto views=data/"views";
            fs::create_directories(views);
            path=views/(selected->id+L".html");
            write_html(path,current);
        }
        if (compare_previous) {
            auto* prior = scans.previous();
            if (!prior) return;
            auto current = report_from_json(archive::restore(reports/selected->id));
            current.compare(archive::restore(reports/prior->id));
            auto comparisons = data / L"comparisons";
            fs::create_directories(comparisons);
            auto folder = PendingDirectory(pending);
            write_html(folder.get() / L"comparison.html", current);
            auto destination = comparisons / folder.get().filename();
            folder.publish(destination);
            path = destination / L"comparison.html";
        }
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            throw std::runtime_error("Cannot open the local HTML report");
    }

    void setup() {
        if (modern) {
            load_history();
            SetTimer(window,2,60000,nullptr);
            PostMessageW(window,WM_TIMER,2,0);
            return;
        }
        auto edit = add(url, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE);
        SendMessageW(edit, EM_SETLIMITTEXT, 2047, 0);
        SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Website URL"));
        add(scan, L"BUTTON", L"Scan", WS_TABSTOP | BS_DEFPUSHBUTTON);
        add(browser, L"BUTTON", L"Browser checks", WS_TABSTOP | BS_AUTOCHECKBOX);
        add(status, L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX);
        auto list = add(history, WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, WS_EX_CLIENTEDGE);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        const wchar_t* headers[] = {L"URL", L"Scanned", L"Findings"};
        for (int i = 0; i < 3; ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
            column.pszText = const_cast<wchar_t*>(headers[i]);
            column.cx = 100;
            column.fmt = i == 2 ? LVCFMT_RIGHT : LVCFMT_LEFT;
            ListView_InsertColumn(list, i, &column);
        }
        add(open, L"BUTTON", L"Open report", WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED);
        add(compare, L"BUTTON", L"Compare previous", WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED);
        font_and_layout();
        load_history();
        refresh_controls();
        if (fs::exists(data/"last.json")) {
            auto last=read_json(data/"last.json");
            if (last["browser"].asBool() && chromium) SendMessageW(control(browser),BM_SETCHECK,BST_CHECKED,0);
        }
        SetTimer(window,2,60000,nullptr);
        PostMessageW(window,WM_TIMER,2,0);
        SetFocus(edit);
    }

public:
    const History& historyModel() const override { return scans; }
    void choose(size_t i) override { scans.select(i); notice.clear(); }
    void refreshHistory(const std::wstring& key) override { load_history(key); }
    bool busy() const override { return !idle(); }
    std::wstring statusText() const override { return notice; }
    fs::path storage() const override { return data; }
    fs::path installLocation() const override { return system_ui::launch_path(executable_directory()).parent_path(); }
    std::future<string> testBrowser(const string& userPath) const override {
        auto executable = updates::payload_file(executable_directory(),"site-audit.exe");
        auto selected = userPath.empty() ? chromium.value_or(fs::path{}) : utf8_path(userPath);
        return std::async(std::launch::async,[selected,executable,parent=pending]() -> string {
            if (selected.empty()) return "No browser detected. Choose a Chromium executable.";
            if (!selected.is_absolute() || lower(selected.extension().string())!=".exe" || !fs::is_regular_file(selected))
                return "Choose an existing Chromium browser executable.";
            PendingDirectory scratch(parent);
            const auto log=scratch.get()/L"browser.log";
            auto input=win::file(L"NUL", GENERIC_READ, OPEN_EXISTING);
            auto output=win::file(log, GENERIC_WRITE, CREATE_NEW);
            auto process=win::Process::launch({executable.wstring(),L"browser-test",L"--browser",selected.wstring()},
                                             input,output,output);
            output.reset();
            const auto status=process.wait();
            std::ifstream stream(log);
            string line;
            while (std::getline(stream,line)) {
                line=trim(line);
                if (!line.empty()) return line;
            }
            return status ? "Browser test failed. Choose another browser." : "Browser ready.";
        });
    }
    void begin(string text,int preset,Value options={}) override {
        address=win::wide(text);
        mode=preset;
        interactiveOptions=std::move(options);
        notice.clear();
        start();
    }
    void stop() override { cancel(); }
    void view(bool comparePrior) override { show_report(comparePrior); }
    Value progress() override {
        auto* task=std::get_if<Running>(&state);
        if (!task) {
            Value event;
            event["stage"]="cancelling";
            event["message"]="Cancelling scan";
            return event;
        }
        auto file=task->files.get()/"execution.log";
        std::error_code ec;
        auto length=fs::file_size(file,ec);
        if (ec || length<=offset) return lastProgress;
        std::ifstream log(file,std::ios::binary);
        log.seekg(static_cast<std::streamoff>(std::max(offset,length>65536?length-65536:0)));
        string line;
        Json::CharReaderBuilder builder;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        while (std::getline(log,line) && !log.eof()) {
            offset=static_cast<std::uintmax_t>(log.tellg());
            Value event;
            string errors;
            if (reader->parse(line.data(),line.data()+line.size(),&event,&errors) && event.isObject() &&
                event["stage"].isString()) lastProgress=std::move(event);
        }
        return lastProgress;
    }

    explicit Window(win::Handle ready={}) : readyEvent(std::move(ready)),data(report_directory()),
        reports(data/L"reports"),pending(data/L"pending") {
        fs::create_directories(reports);
        fs::create_directories(pending);
    }
    ~Window() {
        tray.hide();
        if (taskbar) taskbar->Release();
        if (font) DeleteObject(font);
    }

    bool hasRecovery() const override {
        std::error_code ec;
        return fs::is_regular_file(data/"interrupted-scan.json",ec);
    }

    void recoverScan() override {
        if (!idle() || !hasRecovery()) return;
        auto checkpoint=read_json(data/"interrupted-scan.json");
        auto parsed=parse_url(checkpoint["target"].asString());
        if (!parsed || parsed->fragment || parsed->absolute.size()>2047)
            throw std::runtime_error("The interrupted scan has an invalid target.");
        address=win::wide(parsed->absolute);
        mode=std::clamp(checkpoint["preset"].asInt(),0,5);
        if (modern && checkpoint["options"].isObject()) interactiveOptions=checkpoint["options"];
        if (!modern) {
            SetWindowTextW(control(url),address.c_str());
            SendMessageW(control(browser),BM_SETCHECK,mode>=2?BST_CHECKED:BST_UNCHECKED,0);
        }
        std::vector<string> routes;
        for (const auto& route:checkpoint["routes"]) {
            auto candidate=parse_url(route.asString());
            if (!candidate || candidate->origin!=parsed->origin || candidate->fragment ||
                routes.size()==5 || candidate->absolute.size()>2047)
                throw std::runtime_error("The interrupted scan has invalid retest routes.");
            routes.push_back(candidate->absolute);
        }
        start({}, {}, checkpoint["rule"].asString(),routes);
    }

    void runSchedule(const string& target) override { if (!target.empty()) due(target,true); }

    system_ui::Action takeAction() override { return std::exchange(pendingAction,{}); }

    bool wantsExit() const override { return exitRequested; }

    void reportFor(const std::wstring& key) override {
        if (!idle()) return;
        load_history(key);
        if (!modern && (key.empty() || (scans.selected() && scans.selected()->id==key))) show_report(false);
    }

    void attachShell(HWND handle) override {
        visibleWindow=handle;
        explorerTray=FindWindowW(L"Shell_TrayWnd",nullptr);
        if (!taskbar && SUCCEEDED(CoCreateInstance(CLSID_TaskbarList,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&taskbar)))) {
            if (FAILED(taskbar->HrInit())) { taskbar->Release(); taskbar=nullptr; }
        }
        refreshTray();
        system_ui::jump_list(system_ui::launch_path(executable_directory()),hasRecovery());
    }

    void refreshTray() override {
        bool enabled=false;
        try {
            const auto config=profiles::settings(data);
            enabled=config["desktop"].get("tray",false).asBool();
        } catch (const std::exception&) {}
        trayAvailable=enabled && window && tray.show(window);
        if (!enabled) tray.hide();
    }

    void updateShell() override {
        if (!visibleWindow) return;
        const auto explorer=FindWindowW(L"Shell_TrayWnd",nullptr);
        if (explorer!=explorerTray) {
            explorerTray=explorer;
            tray.explorer_restarted();
            refreshTray();
            if (!trayAvailable && wasMinimized) showWindow();
        }
        if (trayAvailable && IsIconic(visibleWindow) && !wasMinimized) {
            ShowWindow(visibleWindow,SW_HIDE);
            wasMinimized=true;
        }
        if (taskbar) {
            const Value event=progress();
            const auto total=event["total"].asUInt64();
            if (idle()) taskbar->SetProgressState(visibleWindow,TBPF_NOPROGRESS);
            else if (!total) taskbar->SetProgressState(visibleWindow,TBPF_INDETERMINATE);
            else taskbar->SetProgressValue(visibleWindow,std::min(event["completed"].asUInt64(),total),total);
        }
    }

    void showWindow() {
        if (!visibleWindow) return;
        ShowWindow(visibleWindow,SW_RESTORE);
        SetForegroundWindow(visibleWindow);
        wasMinimized=false;
    }

    void trayAction(LPARAM message) {
        const auto kind=LOWORD(message);
        if (kind==WM_LBUTTONUP || kind==NIN_KEYSELECT || kind==NIN_SELECT) {
            showWindow();
        } else if (kind==WM_CONTEXTMENU || kind==WM_RBUTTONUP) {
            auto menu=CreatePopupMenu();
            if (!menu) return;
            AppendMenuW(menu,MF_STRING,1,L"Open Site Audit");
            const auto config=profiles::settings(data);
            const bool paused=config["desktop"].get("schedules_paused",false).asBool();
            AppendMenuW(menu,MF_STRING,2,paused?L"Resume scheduled scans":L"Pause scheduled scans");
            AppendMenuW(menu,MF_STRING|(idle()?0:MF_GRAYED),3,L"Run due scans");
            AppendMenuW(menu,MF_STRING,4,L"Exit Site Audit");
            POINT cursor{};
            GetCursorPos(&cursor);
            SetForegroundWindow(visibleWindow);
            auto choice=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_RIGHTBUTTON,cursor.x,cursor.y,0,visibleWindow,nullptr);
            DestroyMenu(menu);
            if (choice==1) showWindow();
            else if (choice==2) {
                auto updated=config;
                updated["desktop"]["schedules_paused"]=!paused;
                write_json_atomic(data/"settings.json",updated);
            } else if (choice==3) due({},false,true);
            else if (choice==4) {
                if (modern) exitRequested=true;
                else PostMessageW(window,WM_CLOSE,0,0);
            }
        }
    }

    void startupReady() override {
        if (readyEvent) SetEvent(readyEvent.get());
    }

    std::future<bool> checkForUpdates(std::stop_token cancel) override {
        auto directory=executable_directory();
        auto launcher=system_ui::launch_path(directory);
        if (launcher.filename()!=L"Site Audit.exe") throw std::runtime_error("This build has no update launcher.");
        if (!*SITE_AUDIT_KEY) throw std::runtime_error("This build has no signed update channel.");
        auto root=launcher.parent_path();
        const bool sharedInstallation=fs::exists(root/"installed-mode.txt");
        if (sharedInstallation && !updates::may_use_installed_overlay())
            throw std::runtime_error("Open Site Audit without administrator elevation to check for updates.");
        auto cache=sharedInstallation?updates::user_data()/"installed-updates":root/"updates";
        return std::async(std::launch::async,[directory,cache,sharedInstallation,cancel] {
            fs::create_directories(cache);
            return updates::stage(cache,directory,updates::number(SITE_AUDIT_VERSION),sharedInstallation,cancel);
        });
    }

    void restartAfterUpdate() override {
        if (!idle()) return;
        auto launcher=system_ui::launch_path(executable_directory());
        auto report=scans.selected();
        auto argument=report?L"site-audit://report/"+report->id:std::wstring(L"--new");
        if (launcher.filename()!=L"Site Audit.exe" ||
            reinterpret_cast<INT_PTR>(ShellExecuteW(visibleWindow,L"open",launcher.c_str(),
                         argument.c_str(),launcher.parent_path().c_str(),SW_SHOWNORMAL))<=32)
            throw std::runtime_error("Could not restart Site Audit. Use Check for updates to try again.");
        exitRequested=true;
    }

    void configureSchedules(bool enabled) override {
        auto launcher=system_ui::launch_path(executable_directory());
        if (enabled && launcher.filename()!=L"Site Audit.exe")
            throw std::runtime_error("Install the portable package to enable background scans.");
        wchar_t system[MAX_PATH]{};
        auto length=GetSystemDirectoryW(system,MAX_PATH);
        if (!length || length>=MAX_PATH) win::fail("Cannot find Task Scheduler");
        auto executable=(fs::path(system)/L"schtasks.exe").wstring();
        auto name=L"Site Audit "+win::wide(archive::digest(win::utf8(data.wstring())).substr(0,20));
        auto stream=win::file(L"NUL",GENERIC_READ|GENERIC_WRITE,OPEN_EXISTING);
        if (!enabled) {
            if (win::Process::launch({executable,L"/Query",L"/TN",name},stream,stream,stream).wait()!=0) return;
            if (win::Process::launch({executable,L"/Delete",L"/F",L"/TN",name},stream,stream,stream).wait()!=0)
                throw std::runtime_error("Could not remove the Site Audit task from Windows Task Scheduler.");
            return;
        }
        auto command=win::quote(launcher.wstring())+L" --scheduled";
        if (win::Process::launch({executable,L"/Create",L"/F",L"/TN",name,L"/SC",L"MINUTE",
                                 L"/MO",L"15",L"/IT",L"/RL",L"LIMITED",L"/TR",command},stream,stream,stream).wait()!=0)
            throw std::runtime_error("Could not register the background scan in Windows Task Scheduler.");
    }

    std::wstring scheduleStatus(const string& target) override {
        if (target.empty()) return {};
        const auto config=profiles::settings(data);
        const auto frequency=config["sites"][target]["schedule"].asString();
        if (frequency!="daily" && frequency!="weekly") return {};
        const auto file=schedule_file(data,target);
        if (!fs::exists(file)) return L"First scan pending";
        const auto info=read_json(file);
        const auto attempt=info["attempt"].asUInt64();
        const auto complete=info["complete"].asUInt64();
        const auto next=std::max(attempt+ticks_per_hour,complete+(frequency=="daily"?24:168)*ticks_per_hour);
        return win::wide(info.get("result","Last result unavailable").asString())+
            L"  ·  Next scan "+local_scan_time(utc_display(next),next);
    }

    void retest(const string& rule,const std::set<string>& urls) override {
        auto row=scans.selected();
        if (!row || !idle()) return;
        auto target=parse_url(row->target);
        if (!target) return;
        std::vector<string> routes;
        for (const auto& value:urls) {
            auto url=parse_url(value);
            if (!url || url->origin!=target->origin || url->fragment) continue;
            if (url->absolute.size()>2047 || routes.size()==5)
                throw std::runtime_error("Focused retests support up to five short URLs in a finding group.");
            routes.push_back(url->absolute);
        }
        const bool page=rule.starts_with("page.") || rule.starts_with("performance.") ||
            rule.starts_with("a11y.") || rule.starts_with("browser.") || rule.starts_with("html.");
        if (page && routes.empty()) throw std::runtime_error("This finding has no retestable same-site pages.");
        if (!page) routes.clear();
        address=win::wide(row->target);
        mode=rule.starts_with("performance.")?4:rule.starts_with("a11y.")?3:
             rule.starts_with("browser.") || rule.starts_with("html.")?2:0;
        notice.clear();
        start({}, {}, rule, routes);
    }

    void retestGroup(string id,const string& rule,const std::set<string>& urls,bool sample) override {
        groupRetestResult=Value();
        const auto selected=scans.selected();
        const auto target=selected?parse_url(selected->target):std::nullopt;
        if (!idle() || groupRetest || !target || !retests::supports_group(rule)) {
            groupRetestResult["id"]=id;
            groupRetestResult["note"]="Open the source report and wait for the other scan to finish.";
            return;
        }
        groupRetest=GroupRetest{std::move(id),rule,target->absolute,{}};
        for (const auto& address:urls) {
            auto parsed=parse_url(address);
            if (!parsed || parsed->origin!=target->origin || parsed->fragment || address.size()>2047) {
                completeGroupRetest("The report contains an unsupported page URL.");
                return;
            }
            groupRetest->routes.push_back(parsed->absolute);
            if (sample && groupRetest->routes.size()==3) break;
        }
        if (groupRetest->routes.empty()) { completeGroupRetest("No eligible pages."); return; }
        try { startGroupBatch(); }
        catch (const std::exception& e) { completeGroupRetest(e.what()); }
    }

    Value takeGroupRetest() override { return std::exchange(groupRetestResult,Value()); }

    int runScheduled() {
        headless=true;
        load_history();
        for (;;) {
            due();
            auto* active=std::get_if<Running>(&state);
            if (!active) return scheduledError?2:0;
            active->worker.wait();
            finish();
        }
    }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        try {
            if (message==self->taskbarCreated) {
                self->tray.explorer_restarted();
                self->refreshTray();
                return 0;
            }
            if (message==system_ui::tray_message) {
                self->trayAction(lparam);
                return 0;
            }
            switch (message) {
                case WM_CREATE: self->setup(); return 0;
                case WM_SIZE:
                    if (!self->modern) {
                        if (wparam==SIZE_MINIMIZED) self->updateShell();
                        else self->arrange();
                    }
                    return 0;
                case WM_DPICHANGED: {
                    auto& box = *reinterpret_cast<RECT*>(lparam);
                    SetWindowPos(hwnd, nullptr, box.left, box.top, box.right - box.left, box.bottom - box.top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    self->font_and_layout();
                    return 0;
                }
                case WM_GETMINMAXINFO: {
                    auto dpi = GetDpiForWindow(hwnd);
                    if (!dpi) dpi = 96;
                    RECT size{0, 0, px(minimum_width, dpi), px(minimum_height, dpi)};
                    AdjustWindowRectExForDpi(&size, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
                    auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
                    limits->ptMinTrackSize = {size.right - size.left, size.bottom - size.top};
                    return 0;
                }
                case WM_COMMAND:
                    if (LOWORD(wparam)==first_control+browser && HIWORD(wparam)==BN_CLICKED) {
                        Value last;
                        last["browser"]=SendMessageW(self->control(browser),BM_GETCHECK,0,0)==BST_CHECKED;
                        write_json_atomic(self->data/"last.json",last);
                        return 0;
                    }
                    if (LOWORD(wparam) == first_control + scan) {
                        if (self->idle()) self->start(); else self->cancel();
                    } else if (LOWORD(wparam) == first_control + open) self->show_report(false);
                    else if (LOWORD(wparam) == first_control + compare) self->show_report(true);
                    else return DefWindowProcW(hwnd, message, wparam, lparam);
                    return 0;
                case WM_NOTIFY: {
                    auto& info = *reinterpret_cast<NMHDR*>(lparam);
                    if (info.hwndFrom != self->control(history) || self->updating_list) return 0;
                    if (info.code == LVN_ITEMCHANGED) {
                        int selected = ListView_GetNextItem(self->control(history), -1, LVNI_SELECTED);
                        self->scans.select(selected < 0 ? std::nullopt : std::optional<size_t>(selected));
                        self->refresh_controls();
                    } else if (info.code == NM_DBLCLK) self->show_report(false);
                    return 0;
                }
                case WM_TIMER:
                    if (wparam==poll_scan) {
                        self->finish();
                        if (!self->modern) self->updateShell();
                    }
                    else if (wparam==2) {
                        self->due();
                        if (!self->modern) self->updateShell();
                    }
                    else if (wparam==3) self->clear_notification();
                    return 0;
                case WM_CLOSE:
                    if (self->idle()) DestroyWindow(hwnd);
                    else self->cancel(true);
                    return 0;
                case WM_DESTROY: self->clear_notification(); if (!self->modern) PostQuitMessage(0); return 0;
            }
        } catch (const std::exception& error) {
            if (message == WM_CREATE) return -1;
            self->notice = win::wide(error.what());
            self->refresh_controls();
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    int run(HINSTANCE instance,system_ui::Action action) {
        pendingAction=std::move(action);
        SetCurrentProcessExplicitAppUserModelID(system_ui::app_id);
        INITCOMMONCONTROLSEX init{sizeof(init), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
        if (!InitCommonControlsEx(&init)) win::fail("Cannot initialize native controls");
        WNDCLASSEXW type{};
        type.cbSize=sizeof type;
        type.lpfnWndProc = procedure;
        type.hInstance = instance;
        type.lpszClassName = window_class;
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        type.hIcon=LoadIconW(instance,MAKEINTRESOURCEW(IDI_SITE_AUDIT));
        type.hIconSm=static_cast<HICON>(LoadImageW(instance,MAKEINTRESOURCEW(IDI_SITE_AUDIT),IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),GetSystemMetrics(SM_CYSMICON),LR_SHARED));
        if (!RegisterClassExW(&type)) win::fail("Cannot register Site Audit window");
#ifdef SITE_AUDIT_WINUI
        if (!GetEnvironmentVariableW(L"SITE_AUDIT_CLASSIC",nullptr,0)) {
            modern=true;
            if (!CreateWindowExW(0,window_class,L"Scan controller",0,0,0,0,0,HWND_MESSAGE,nullptr,instance,this))
                win::fail("Cannot start scan controller");
            const bool ran=runFluent(*this);
            if (!idle()) cancel();
            tray.hide();
            visibleWindow=nullptr;
            DestroyWindow(window);
            window=nullptr;
            if (ran) return 0;
            modern=false;
        }
#endif
        auto dpi = GetDpiForSystem();
        RECT frame{0, 0, px(850, dpi), px(560, dpi)};
        AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
        if (!CreateWindowExW(0, window_class, L"Site Audit", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             frame.right - frame.left, frame.bottom - frame.top, nullptr, nullptr, instance, this))
            win::fail("Cannot open Site Audit");
        ShowWindow(window, SW_SHOWNORMAL);
        attachShell(window);
        startupReady();
        const auto actionForWindow=takeAction();
        using Kind=system_ui::Action::Kind;
        if (actionForWindow.kind==Kind::open_url) SetWindowTextW(control(url),actionForWindow.value.c_str());
        else if (actionForWindow.kind==Kind::settings) {
            auto path=data/"settings.json";
            if (!fs::exists(path)) write_json_atomic(path,Value(Json::objectValue));
            ShellExecuteW(window,L"open",path.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
        } else if (actionForWindow.kind==Kind::recover) recoverScan();
        else if (actionForWindow.kind==Kind::report || actionForWindow.kind==Kind::last) reportFor(actionForWindow.value);
        MSG message;
        int result;
        while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
            if (message.message == WM_KEYDOWN && message.wParam == VK_RETURN && GetFocus() == control(url)) {
                SendMessageW(window, WM_COMMAND, first_control + scan, 0);
            } else if (!IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
        return result < 0 ? 2 : static_cast<int>(message.wParam);
    }
};
}

int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR arguments,int) {
    const std::wstring_view command(arguments);
    const bool scheduled=command==L"--scheduled";
    try {
        if (sodium_init()<0) throw std::runtime_error("Cannot initialize archive integrity checks");
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("Cannot initialize HTTP");
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        const auto apartment=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
        struct ComCleanup { HRESULT result; ~ComCleanup() { if (SUCCEEDED(result)) CoUninitialize(); } } com{apartment};
        win::Handle ready;
        system_ui::Action action;
        int count=0;
        auto raw=CommandLineToArgvW(GetCommandLineW(),&count);
        std::unique_ptr<wchar_t*,decltype(&LocalFree)> owned(raw,LocalFree);
        constexpr std::wstring_view eventPrefix=L"--startup-event=";
        for (int i=1;i<count;++i) {
            const std::wstring_view arg(raw[i]);
            if (arg.starts_with(eventPrefix)) {
                auto name=arg.substr(eventPrefix.size());
                ready=win::Handle(OpenEventW(EVENT_MODIFY_STATE,FALSE,name.data()));
            } else if (arg!=L"--scheduled" && arg!=L"--open") action=system_ui::parse_action(arg);
        }
        Window window(std::move(ready));
        return scheduled?window.runScheduled():window.run(instance,std::move(action));
    } catch (const std::exception& error) {
        if (scheduled || !command.empty()) OutputDebugStringA(error.what());
        else task_dialog(nullptr,L"Unable to start Site Audit",win::wide(error.what()).c_str(),TD_ERROR_ICON);
        return 2;
    }
}
