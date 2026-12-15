#include "audit.hpp"
#include "shell.hpp"
#include "archive.hpp"
#include "profiles.hpp"
#include "win_process.hpp"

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
        for (const auto* subpath : {L"Google\\Chrome\\Application\\chrome.exe", L"Microsoft\\Edge\\Application\\msedge.exe"}) {
            auto path = fs::path(value) / subpath;
            std::error_code error;
            if (fs::is_regular_file(path, error)) return path;
        }
    }
    return std::nullopt;
}

struct ScanStamp {
    std::wstring display;
    std::uint64_t ticks;
};

ScanStamp now_utc() {
    FILETIME precise{};
    GetSystemTimePreciseAsFileTime(&precise);
    SYSTEMTIME time{};
    if (!FileTimeToSystemTime(&precise, &time)) win::fail("Cannot read the scan timestamp");
    wchar_t result[48] = {};
    swprintf_s(result, L"%04u-%02u-%02u %02u:%02u", static_cast<unsigned>(time.wYear),
               static_cast<unsigned>(time.wMonth), static_cast<unsigned>(time.wDay),
               static_cast<unsigned>(time.wHour), static_cast<unsigned>(time.wMinute));
    return {result, (static_cast<std::uint64_t>(precise.dwHighDateTime) << 32) | precise.dwLowDateTime};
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
    std::wstring address;
    int mode = 0;
    std::uintmax_t offset = 0;
    Value lastProgress;
    HWND window = nullptr;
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
                                  meta["started_ticks"].isUInt64() ? meta["started_ticks"].asUInt64() : 0});
            } catch (const std::exception&) {
                // Incomplete or unreadable directories cannot become history rows.
            }
        }
        scans.replace(std::move(values), selected);
        if (modern) return;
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
            ListView_SetItemText(control(history), static_cast<int>(i), 1, const_cast<wchar_t*>(row.time.c_str()));
            ListView_SetItemText(control(history), static_cast<int>(i), 2, const_cast<wchar_t*>(row.findings.c_str()));
        }
        if (auto index = scans.selected_index()) {
            ListView_SetItemState(control(history), static_cast<int>(*index), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(control(history), static_cast<int>(*index), FALSE);
        }
    }

    void notify(const std::wstring& text) {
        NOTIFYICONDATAW icon{};
        icon.cbSize=sizeof icon;
        icon.hWnd=window;
        icon.uID=1;
        icon.uFlags=NIF_ICON;
        icon.hIcon=LoadIconW(nullptr,IDI_INFORMATION);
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

    void due() {
        if (!idle()) return;
        const auto config=profiles::settings(data);
        if (!config["sites"].isObject()) return;
        for (auto& site:config["sites"].getMemberNames()) {
            auto frequency=config["sites"][site]["schedule"].asString();
            if (frequency!="daily" && frequency!="weekly") continue;
            auto parsed=parse_url(site);
            if (!parsed || parsed->absolute!=site || parsed->fragment || site.size()>2047) continue;
            auto prefix=data/archive::digest(site);
            win::Handle lock(CreateFileW((prefix.wstring()+L".lock").c_str(),GENERIC_WRITE,0,nullptr,
                                         OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
            if (!lock) continue;
            const auto file=prefix.wstring()+L".schedule.json";
            auto info=fs::exists(file)?read_json(file):Value();
            const auto now=now_utc().ticks;
            const auto day=864000000000ULL;
            if (info["attempt"].asUInt64()+day/24>now ||
                info["complete"].asUInt64()+(frequency=="daily"?day:7*day)>now) continue;
            info["attempt"]=static_cast<Json::UInt64>(now);
            write_json_atomic(file,info);
            try { start(site,std::move(lock)); }
            catch (...) { notify(L"Scheduled scan could not start: "+win::wide(site)); throw; }
            break;
        }
    }

    void start(string scheduled={},win::Handle lock={}) {
        if (!idle()) return;
        auto length = modern ? 0 : GetWindowTextLengthW(control(url));
        std::wstring input(static_cast<size_t>(length) + 1, L'\0');
        if (modern) input=address;
        else input.resize(GetWindowTextW(control(url), input.data(), length + 1));
        auto text = scheduled.empty()?trim(win::utf8(input)):scheduled;
        if (!text.empty() && text.find("://") == string::npos) text = "https://" + text;
        auto target = parse_url(text);
        if (!target || target->fragment || text.size() > 2047) {
            notice = L"Enter an HTTP or HTTPS URL.";
            refresh_controls();
            if (!modern) SetFocus(control(url));
            return;
        }
        auto directory = PendingDirectory(pending);
        const auto& path = directory.get();
        std::vector<std::wstring> args{(executable_directory() / L"site-audit.exe").wstring(),
            win::wide(target->absolute), L"--json", (path / L"report.json").wstring(),
            L"--cache-dir", (data / L"cache").wstring(), L"--diagnose"};
        const auto config=profiles::settings(data);
        auto opts=profiles::options(config,target->absolute);
        if (modern) {
            args.push_back(L"--progress");
            offset=0;
            lastProgress=Value();
            if (scheduled.empty() && mode>0) {
                opts["browser"]=mode>=2;
                opts["quality"]=mode>=3;
                opts["deep"]=mode>=4;
                opts["experiments"]=mode==5;
            }
        }
        const bool useBrowser=opts["quality"].asBool() || opts["deep"].asBool() || opts["experiments"].asBool() ||
            opts["browser"].asBool() || (!modern && scheduled.empty() && SendMessageW(control(browser),BM_GETCHECK,0,0)==BST_CHECKED);
        if (useBrowser && !chromium) throw std::runtime_error("Install Chrome or Edge for browser scans.");
        profiles::arguments(args,opts,useBrowser,executable_directory());
        if (useBrowser)
            args.insert(args.end(), {L"--browser", chromium->wstring()});
        auto input_stream = win::file(L"NUL", GENERIC_READ, OPEN_EXISTING);
        auto output_stream = win::file(path / L"execution.log", GENERIC_WRITE, CREATE_NEW);
        auto worker = win::Process::launch(args, input_stream, output_stream, output_stream);
        auto job = Running{std::move(directory), std::move(worker), now_utc(),std::move(scheduled),std::move(lock)};
        if (!SetTimer(window, poll_scan, 100, nullptr)) win::fail("Cannot monitor the scan");
        state.emplace<Running>(std::move(job));
        refresh_controls();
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
        KillTimer(window, poll_scan);
        try {
            DWORD result = current.worker.wait();
            if (stopped) notice = L"Scan cancelled.";
            else if (result > 1) {
                std::ifstream log(current.files.get() / L"execution.log");
                string message;
                while (std::getline(log,message) && message.starts_with("{")) message.clear();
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
                fs::path prior;
                for (auto& row:scans.rows()) if (row.target==metadata["target"].asString()) {
                    prior=reports/row.id;
                    break;
                }
                archive::seal(directory,prior);
                fs::remove(directory / "execution.log");
                json_file(directory / L"scan.json", metadata);
                auto id = directory.filename().wstring();
                current.files.publish(reports / id);
                auto selected=scans.selected();
                auto selection=current.scheduled.empty() || !selected ? id : selected->id;
                load_history(selection);
                if (!current.scheduled.empty() && report["coverage_complete"].asBool()) {
                    auto file=data/(archive::digest(current.scheduled)+".schedule.json");
                    auto info=read_json(file);
                    info["complete"]=static_cast<Json::UInt64>(now_utc().ticks);
                    write_json_atomic(file,info);
                }
                notice = std::to_wstring(metadata["findings"].asUInt()) + (metadata["findings"].asUInt()==1?L" finding":L" findings");
                if (!report["coverage_complete"].asBool()) notice += L" (limited coverage)";
            }
        } catch (const std::exception& error) {
            notice = win::wide(error.what());
        }
        if (!stopped && !current.scheduled.empty() && notice!=L"0 findings")
            notify(notice+L" — "+win::wide(current.scheduled));
        const bool close_window = stopped && stopped->close_window;
        state.emplace<Idle>();
        if (close_window) DestroyWindow(window);
        else refresh_controls();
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
        const wchar_t* headers[] = {L"URL", L"Scanned (UTC)", L"Findings"};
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
    bool busy() const override { return !idle(); }
    std::wstring statusText() const override { return notice; }
    fs::path storage() const override { return data; }
    void begin(string text,int preset) override {
        address=win::wide(text);
        mode=preset;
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

    Window() : data(report_directory()), reports(data / L"reports"), pending(data / L"pending") {
        fs::create_directories(reports);
        fs::create_directories(pending);
    }
    ~Window() { if (font) DeleteObject(font); }

    static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            self->window = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);
        try {
            switch (message) {
                case WM_CREATE: self->setup(); return 0;
                case WM_SIZE: if (!self->modern) self->arrange(); return 0;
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
                    if (wparam==poll_scan) self->finish();
                    else if (wparam==2) self->due();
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

    int run(HINSTANCE instance) {
        INITCOMMONCONTROLSEX init{sizeof(init), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
        if (!InitCommonControlsEx(&init)) win::fail("Cannot initialize native controls");
        WNDCLASSW type{};
        type.lpfnWndProc = procedure;
        type.hInstance = instance;
        type.lpszClassName = window_class;
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        if (!RegisterClassW(&type)) win::fail("Cannot register Site Audit window");
#ifdef SITE_AUDIT_WINUI
        if (!GetEnvironmentVariableW(L"SITE_AUDIT_CLASSIC",nullptr,0)) {
            modern=true;
            if (!CreateWindowExW(0,window_class,L"Scan controller",0,0,0,0,0,HWND_MESSAGE,nullptr,instance,this))
                win::fail("Cannot start scan controller");
            const bool ran=runFluent(*this);
            if (!idle()) cancel();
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

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    try {
        if (sodium_init()<0) throw std::runtime_error("Cannot initialize archive integrity checks");
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("Cannot initialize HTTP");
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        return Window().run(instance);
    } catch (const std::exception& error) {
        MessageBoxA(nullptr, error.what(), "Site Audit", MB_OK | MB_ICONERROR);
        return 2;
    }
}
