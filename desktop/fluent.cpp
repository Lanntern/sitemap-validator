// Keep the Windows App SDK outside the portable audit engine.
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.Xaml.Interop.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>
#include <deque>
#include <thread>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.XamlTypeInfo.h>
#include <windows.h>
#include <dwmapi.h>
#include <robuffer.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <cmath>
#include <memory>
#include "resource.h"
#include "update_paths.hpp"
#include <future>
#include <chrono>
#include <iomanip>
#include "archive.hpp"
#include "profiles.hpp"
#include <winrt/Microsoft.Web.WebView2.Core.h>
#include <charconv>
#include "shell.hpp"
#include "markup.hpp"
#include "site_icon.hpp"
#include "report_files.hpp"
#include "scan_diagnostics.hpp"
#include "credentials.hpp"
#include "time_label.hpp"

namespace desktop {
namespace {
namespace x=winrt::Microsoft::UI::Xaml;
namespace c=x::Controls;
namespace fs=std::filesystem;
namespace web=winrt::Microsoft::Web::WebView2::Core;
using winrt::hstring;
using winrt::to_hstring;
using winrt::to_string;
using namespace std::chrono_literals;
constexpr auto hidden=x::Visibility::Collapsed, shown=x::Visibility::Visible;

hstring label(const string& s) { return to_hstring(s); }
string siteName(string target) {
    auto split=target.find("://");
    if (split!=string::npos) target.erase(0,split+3);
    if (target.ends_with('/')) target.pop_back();
    return target;
}
c::TextBlock text(hstring const& content,double size=14,double opacity=1) {
    c::TextBlock t;
    t.Text(content);
    t.FontSize(size);
    t.Opacity(opacity);
    t.TextWrapping(x::TextWrapping::Wrap);
    return t;
}
using Color=winrt::Windows::UI::Color;
bool highContrast() {
    HIGHCONTRASTW settings{};
    settings.cbSize=sizeof settings;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof settings,&settings,0) &&
        (settings.dwFlags&HCF_HIGHCONTRASTON)!=0;
}
void trace(const std::string& stage) {
    if (!GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0)) return;
    wchar_t path[32768];
    auto length=GetEnvironmentVariableW(L"SITE_AUDIT_DATA_DIR",path,32768);
    if (length && length<32768) std::ofstream(fs::path(path)/"winui.log",std::ios::app)<<stage<<'\n';
}
struct Workspace {
    Shell& engine;
    x::Window window{nullptr};
    x::FrameworkElement root{nullptr};
    x::FrameworkElement settings{nullptr};
    x::FrameworkElement reportView{nullptr};
    bool customCaption=false;
    double sidebarWidth=236, sidebarDragWidth=236;
    x::DispatcherTimer timer{nullptr};
    std::vector<size_t> visible;
    std::vector<std::wstring> baselines;
    std::vector<string> scheduledSites;
    std::vector<string> savedSites;
    Value draftOptions;
    std::future<string> browserTest;
    hstring testedPath;
    bool syncingSites=false;
    struct PendingIcon { string origin; std::future<IconPixels> result; std::jthread worker; };
    std::map<string,x::Media::Imaging::WriteableBitmap> icons;
    std::set<string> requestedIcons;
    std::map<string,std::vector<winrt::weak_ref<c::Image>>> iconViews;
    std::deque<std::pair<string,bool>> iconQueue;
    std::vector<PendingIcon> activeIcons;

    struct ReportView {
        fs::path file;
        ReportRetests retests;
    };
    using ReportKey=std::pair<std::wstring,std::wstring>;
    std::optional<ReportView> report;
    ReportKey reportViewKey;
    std::deque<std::pair<ReportKey,ReportView>> recentReports;
    std::future<ReportView> pending;
    struct FileResult { std::wstring imported; string clipboard; };
    std::future<FileResult> reportFile;
    struct TrendSample { std::wstring time; string note; unsigned errors,warnings; bool complete; std::optional<double> lcp; };
    std::future<std::vector<TrendSample>> trendSamples;
    std::wstring trendRequest;
    winrt::Windows::Foundation::IAsyncOperation<c::ContentDialogResult> dialog{nullptr};
    std::function<void()> confirmDialog;
    int reportZoom=100;
    winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Foundation::Collections::IVectorView<winrt::Windows::Storage::IStorageItem>> droppedFiles{nullptr};
    winrt::Windows::Foundation::IAsyncOperation<winrt::Windows::Foundation::Uri> droppedUri{nullptr};
    std::future<bool> updateCheck;
    std::stop_source updateCancel;
    bool updateReady=false,interactiveUpdate=false;
    const bool manageUpdates=!GetEnvironmentVariableW(L"SITE_AUDIT_LAUNCHER_MANAGES_UPDATES",nullptr,0) &&
        !GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0);
    std::chrono::steady_clock::time_point nextUpdate=std::chrono::steady_clock::now()+15s;
    c::WebView2 browser{nullptr};
    winrt::Microsoft::UI::Composition::CompositionRoundedRectangleGeometry reportClip{nullptr};
    winrt::Windows::Foundation::IAsyncAction initializing{nullptr};
    fs::path reportDirectory, webRuntimeDirectory;
    HMODULE webLoader=nullptr, webCore=nullptr;
    std::wstring reportUri;
    std::wstring requested,loading,requestedBaseline,loadingBaseline;
    std::chrono::steady_clock::time_point reportRequestedAt{};
    uint64_t navigationId=0;
    unsigned generated=0;
    bool browserReady=false,browserFailed=false,reportReady=false;
    bool syncing=false,settingBaseline=false,running=false,compact=false;
    bool opened=false;
    bool settingsOpen=false;
#ifdef SITE_AUDIT_UI_SMOKE
    unsigned smokeStep=0;
    winrt::Windows::Foundation::IAsyncOperation<hstring> probe{nullptr};
#endif
    std::chrono::steady_clock::time_point started;
    explicit Workspace(Shell& controller):engine(controller){}
    ~Workspace() {
        updateCancel.request_stop();
        for (auto& pendingIcon:activeIcons) pendingIcon.worker.request_stop();
        if (updateCheck.valid()) updateCheck.wait();
        if (pending.valid()) pending.wait();
        if (reportFile.valid()) reportFile.wait();
        if (trendSamples.valid()) trendSamples.wait();
        closeBrowser();
        if (webCore) FreeLibrary(webCore);
        if (webLoader) FreeLibrary(webLoader);
        if (!webRuntimeDirectory.empty()) {
            std::error_code ec;
            fs::remove_all(webRuntimeDirectory,ec);
        }
        if (!reportDirectory.empty()) {
            std::error_code ec;
            fs::remove_all(reportDirectory,ec);
        }
    }
    void closeBrowser() {
        if (browser) {
            try { browser.Close(); } catch (...) {}
            browser=nullptr;
        }
        initializing=nullptr;
    }
    template<typename T> T get(const wchar_t* name) const {
        auto element=root.FindName(name);
        if (!element && settings) element=settings.FindName(name);
        if (!element && reportView) element=reportView.FindName(name);
        return element.as<T>();
    }
    c::TextBox address() const { return get<c::TextBox>(L"Address"); }
    c::ComboBox combo(const wchar_t* name) const { return get<c::ComboBox>(name); }
    c::Button button(const wchar_t* name) const { return get<c::Button>(name); }
    void display(const wchar_t* name,bool show) { get<x::UIElement>(name).Visibility(show?shown:hidden); }
    void notice(hstring const& message) {
        if (settingsOpen) {
            get<c::TextBlock>(L"SettingsStatus").Text(message);
            return;
        }
        get<c::TextBlock>(L"Notice").Text(message);
        display(L"Notice",!message.empty());
    }
    template<typename F> void guard(F action) noexcept {
        try { action(); }
        catch (winrt::hresult_error const& e) {
            trace(std::to_string(e.code().value)+" "+to_string(e.message()));
            if (GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0)) fwprintf(stderr,L"UI error: %08X %ls\n",static_cast<unsigned>(e.code().value),e.message().c_str());
            notice(e.message());
        }
        catch (const std::exception& e) { trace(e.what()); notice(to_hstring(e.what())); }
    }
    template<typename F> void click(const wchar_t* name,F action) {
        button(name).Click([this,action](auto&&,auto&&){ guard(action); });
    }
    template<typename F> void keyboard(winrt::Windows::System::VirtualKey key,F action) {
        x::Input::KeyboardAccelerator binding;
        binding.Key(key);
        binding.Modifiers(winrt::Windows::System::VirtualKeyModifiers::Control);
        binding.Invoked([this,action](auto&&,auto const& event) { event.Handled(true); guard(action); });
        root.KeyboardAccelerators().Append(binding);
    }
    void findIssues() {
        if (!reportReady) return;
        browser.Focus(x::FocusState::Programmatic);
        browser.CoreWebView2().ExecuteScriptAsync(L"(()=>{const e=document.getElementById('search');if(e){window.auditShowView?.('findings');e.focus({preventScroll:true});e.scrollIntoView({block:'center'});e.select()}})()");
    }
    void zoom(int delta) {
        reportZoom=delta?std::clamp(reportZoom+delta,75,175):100;
        auto settingsValue=profiles::settings(engine.storage());
        settingsValue["desktop"]["report_zoom"]=reportZoom;
        write_json_atomic(engine.storage()/"settings.json",settingsValue);
        if (reportReady)
            browser.CoreWebView2().ExecuteScriptAsync(to_hstring("document.documentElement.style.zoom='"+std::to_string(reportZoom)+"%'"));
    }
    void applyTheme(const string& value) {
        root.RequestedTheme(value=="dark"?x::ElementTheme::Dark:value=="light"?x::ElementTheme::Light:x::ElementTheme::Default);
    }
    void captionColors() {
        if (!customCaption) return;
        auto bar=window.AppWindow().TitleBar();
        const auto transparent=winrt::box_value(Color{0,0,0,0}).as<winrt::Windows::Foundation::IReference<Color>>();
        bar.ButtonBackgroundColor(transparent);
        bar.ButtonInactiveBackgroundColor(transparent);
        if (highContrast()) {
            bar.ButtonForegroundColor(nullptr);
            bar.ButtonInactiveForegroundColor(nullptr);
            return;
        }
        const bool dark=root.ActualTheme()==x::ElementTheme::Dark;
        auto caption=winrt::box_value(dark?Color{255,243,243,243}:Color{255,29,29,29})
            .as<winrt::Windows::Foundation::IReference<Color>>();
        auto inactive=winrt::box_value(dark?Color{255,168,168,168}:Color{255,97,97,97})
            .as<winrt::Windows::Foundation::IReference<Color>>();
        bar.ButtonForegroundColor(caption);
        bar.ButtonInactiveForegroundColor(inactive);
    }
    void showSettings(bool show) {
        if (show && compact) showSidebar(false);
        settingsOpen=show;
        for (auto name:{L"ScanControls",L"ScanBody"}) display(name,!show);
        display(L"SettingsHost",show);
        get<c::ListView>(L"History").IsEnabled(!running);
        button(L"New").IsEnabled(!running);
        const auto previous=show?L"CloseSettings":get<c::Grid>(L"Side").Visibility()==shown?L"OpenSettings":L"Menu";
        button(previous).Focus(x::FocusState::Programmatic);
    }
    void orderScanLimits() {
        const std::map<std::string_view,c::NumberBox> controls{
            {"max_pages",get<c::NumberBox>(L"DefaultMaxPages")},
            {"browser_jobs",get<c::NumberBox>(L"DefaultBrowserJobs")},
            {"quality_pages",get<c::NumberBox>(L"DefaultQualityPages")}
        };
        int row=0;
        for (const auto key:scan_profiles::desktop_limits) c::Grid::SetRow(controls.at(key),row++);
    }
    void showScanLimit(const wchar_t* name,const char* key,const Value& defaults) {
        const auto& field=scan_profiles::setting(key);
        auto box=get<c::NumberBox>(name);
        box.Header(winrt::box_value(to_hstring(field.label)));
        box.Minimum(field.low);
        box.Maximum(field.high);
        box.Value(defaults.get(key,scan_profiles::default_value(key)).asDouble());
    }
    void openSettings() {
        const auto config=profiles::settings(engine.storage());
        const auto& prefs=config["desktop"];
        const auto& defaults=config["defaults"];
        auto theme=prefs.get("theme","system").asString();
        combo(L"Theme").SelectedIndex(theme=="light"?1:theme=="dark"?2:0);
        get<c::TextBox>(L"BrowserPath").Text(label(prefs.get("browser_path","").asString()));
        get<c::ToggleSwitch>(L"ScheduledAlerts").IsOn(prefs.get("notifications",true).asBool());
        get<c::ToggleSwitch>(L"TrayOption").IsOn(prefs.get("tray",false).asBool());
        get<c::ToggleSwitch>(L"AutoUpdate").IsOn(prefs.get("automatic_updates",true).asBool());
        get<c::ToggleSwitch>(L"PauseSchedules").IsOn(prefs.get("schedules_paused",false).asBool());
        auto picker=combo(L"ScheduledSites");
        picker.Items().Clear();
        scheduledSites.clear();
        const auto& sites=config["sites"];
        if (sites.isObject()) for (const auto& site:sites.getMemberNames()) {
            const auto frequency=sites[site]["schedule"].asString();
            if (frequency!="daily" && frequency!="weekly") continue;
            scheduledSites.push_back(site);
            picker.Items().Append(winrt::box_value(label(site)));
        }
        picker.SelectedIndex(scheduledSites.empty()?-1:0);
        showScheduleStatus();
        button(L"RecoverScan").IsEnabled(engine.hasRecovery() && !engine.busy());
        get<c::ToggleSwitch>(L"DefaultBrowser").IsOn(defaults.get("browser",false).asBool());
        showScanLimit(L"DefaultMaxPages","max_pages",defaults);
        showScanLimit(L"DefaultBrowserJobs","browser_jobs",defaults);
        showScanLimit(L"DefaultQualityPages","quality_pages",defaults);
        get<c::TextBlock>(L"InstallationPath").Text(hstring(engine.installLocation().wstring()));
        get<c::TextBlock>(L"AppVersion").Text(to_hstring("Version " SITE_AUDIT_VERSION));
        get<c::ScrollViewer>(L"SettingsScroll").ScrollToVerticalOffset(0);
        showSettings(true);
        notice(L"");
    }
    void saveSettings() {
        auto data=engine.storage();
        auto config=profiles::settings(data);
        auto& defaults=config["defaults"];
        auto& prefs=config["desktop"];
        const auto browser=trim(to_string(get<c::TextBox>(L"BrowserPath").Text()));
        if (!browser.empty()) {
            auto path=utf8_path(browser);
            if (!path.is_absolute() || lower(path.extension().string())!=".exe" || !fs::is_regular_file(path))
                throw std::runtime_error("Choose an existing Chromium browser executable.");
        }
        auto number=[&](const wchar_t* name,const scan_profiles::Field& field) {
            double value=get<c::NumberBox>(name).Value();
            if (!(value>=field.low && value<=field.high) || std::floor(value)!=value)
                throw std::runtime_error("Enter whole numbers for scan limits and browser workers.");
            return static_cast<unsigned>(value);
        };
        defaults["max_pages"]=number(L"DefaultMaxPages",scan_profiles::setting("max_pages"));
        defaults["browser_jobs"]=number(L"DefaultBrowserJobs",scan_profiles::setting("browser_jobs"));
        defaults["quality_pages"]=number(L"DefaultQualityPages",scan_profiles::setting("quality_pages"));
        defaults["browser"]=get<c::ToggleSwitch>(L"DefaultBrowser").IsOn();
        prefs["notifications"]=get<c::ToggleSwitch>(L"ScheduledAlerts").IsOn();
        prefs["tray"]=get<c::ToggleSwitch>(L"TrayOption").IsOn();
        prefs["automatic_updates"]=get<c::ToggleSwitch>(L"AutoUpdate").IsOn();
        prefs["schedules_paused"]=get<c::ToggleSwitch>(L"PauseSchedules").IsOn();
        prefs["browser_path"]=browser;
        auto theme=combo(L"Theme").SelectedIndex();
        prefs["theme"]=theme==1?"light":theme==2?"dark":"system";
        write_json_atomic(data/"settings.json",config);
        applyTheme(prefs["theme"].asString());
        engine.refreshTray();
        refreshPreset();
        notice(L"Settings saved.");
    }
    string selectedSchedule() const {
        auto index=combo(L"ScheduledSites").SelectedIndex();
        return index>=0 && static_cast<size_t>(index)<scheduledSites.size()?scheduledSites[index]:string{};
    }
    void showScheduleStatus() {
        auto site=selectedSchedule();
        get<c::TextBlock>(L"SelectedScheduleStatus").Text(site.empty()?hstring(L"No scheduled sites"):
            hstring(engine.scheduleStatus(site)));
        button(L"RunScheduleNow").IsEnabled(!site.empty() && !engine.busy());
    }
    void saveProject() {
        auto url=target();
        if (url.empty()) throw std::runtime_error("Enter a website URL before saving a project.");
        winrt::com_ptr<IFileSaveDialog> picker;
        winrt::check_hresult(CoCreateInstance(CLSID_FileSaveDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(picker.put())));
        const COMDLG_FILTERSPEC format{L"Site Audit projects",L"*.siteaudit"};
        winrt::check_hresult(picker->SetFileTypes(1,&format));
        winrt::check_hresult(picker->SetDefaultExtension(L"siteaudit"));
        winrt::check_hresult(picker->SetFileName(L"Site Audit.siteaudit"));
        auto hwnd=winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id());
        const auto result=picker->Show(hwnd);
        if (result==HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
        winrt::check_hresult(result);
        winrt::com_ptr<IShellItem> selection;
        winrt::check_hresult(picker->GetResult(selection.put()));
        PWSTR path=nullptr;
        winrt::check_hresult(selection->GetDisplayName(SIGDN_FILESYSPATH,&path));
        std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(path,CoTaskMemFree);
        Value project;
        project["url"]=url;
        write_json_atomic(fs::path(path),project);
        notice(L"Site Audit project saved.");
    }
    void copyHandoff() {
        auto url=target();
        if (url.empty()) throw std::runtime_error("Enter a website URL before copying a handoff link.");
        string link="site-audit://scan?url=";
        for (unsigned char ch:url) {
            if ((ch>='a' && ch<='z') || (ch>='A' && ch<='Z') || (ch>='0' && ch<='9') ||
                ch=='-' || ch=='_' || ch=='.' || ch=='~') link+=static_cast<char>(ch);
            else { link+='%'; link+="0123456789ABCDEF"[ch>>4]; link+="0123456789ABCDEF"[ch&15]; }
        }
        winrt::Windows::ApplicationModel::DataTransfer::DataPackage data;
        data.SetText(label(link));
        winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(data);
        notice(L"Browser handoff link copied.");
    }
    void act(system_ui::Action request) {
        using Kind=system_ui::Action::Kind;
        switch (request.kind) {
            case Kind::new_scan: engine.choose(SIZE_MAX); historyList(); select(); break;
            case Kind::settings: openSettings(); break;
            case Kind::last: case Kind::report: engine.reportFor(request.value); historyList(); select(); break;
            case Kind::recover: engine.recoverScan(); break;
            case Kind::import_report: importReport(fs::path(request.value)); break;
            case Kind::open_url: engine.choose(SIZE_MAX); historyList(); select(); address().Text(hstring(request.value)); break;
            default: break;
        }
    }
    void startBrowserTest() {
        if (browserTest.valid()) return;
        testedPath=get<c::TextBox>(L"BrowserPath").Text();
        browserTest=engine.testBrowser(trim(to_string(testedPath)));
        button(L"TestBrowser").IsEnabled(false);
        get<c::TextBlock>(L"BrowserTestStatus").Text(L"Testing browser…");
        display(L"BrowserTestStatus",true);
    }
    void advanceBrowserTest() {
        if (!browserTest.valid() || browserTest.wait_for(0s)!=std::future_status::ready) return;
        button(L"TestBrowser").IsEnabled(true);
        string result;
        try { result=browserTest.get(); }
        catch (const std::exception& e) { result=e.what(); }
        if (testedPath!=get<c::TextBox>(L"BrowserPath").Text()) return;
        get<c::TextBlock>(L"BrowserTestStatus").Text(label(result));
        display(L"BrowserTestStatus",true);
    }
    void browseBrowser() {
        winrt::com_ptr<IFileOpenDialog> picker;
        winrt::check_hresult(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(picker.put())));
        const COMDLG_FILTERSPEC executable{L"Windows applications",L"*.exe"};
        winrt::check_hresult(picker->SetFileTypes(1,&executable));
        auto hwnd=winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id());
        const auto result=picker->Show(hwnd);
        if (result==HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
        winrt::check_hresult(result);
        winrt::com_ptr<IShellItem> selection;
        winrt::check_hresult(picker->GetResult(selection.put()));
        PWSTR path=nullptr;
        winrt::check_hresult(selection->GetDisplayName(SIGDN_FILESYSPATH,&path));
        std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(path,CoTaskMemFree);
        get<c::TextBox>(L"BrowserPath").Text(path);
    }
    void openLocation(const wchar_t* path) {
        auto hwnd=winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id());
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd,L"open",path,nullptr,nullptr,SW_SHOWNORMAL))<=32)
            throw std::runtime_error("Windows could not open this location.");
    }
    string target() {
        auto raw=trim(to_string(address().Text()));
        if (raw.empty()) return {};
        if (raw.find("://")==string::npos) raw="https://"+raw;
        auto parsed=parse_url(raw);
        return parsed && !parsed->fragment?parsed->absolute:string{};
    }
    void refreshPreset() {
        auto mode=get<c::DropDownButton>(L"Mode");
        auto options=currentScanOptions();
        auto title=profiles::preset_title(options);
        auto verify=get<c::TextBox>(L"VerifyPaths");
        const auto paths=label(options.get("changes","").asString());
        const bool inlinePaths=options.get("verify_routes",false).asBool() &&
            options.get("focused_rule","").asString().empty() && !profiles::policy_only(options);
        display(L"VerifyPaths",inlinePaths);
        if (inlinePaths && verify.Text()!=paths) verify.Text(paths);
        get<c::TextBlock>(L"ScanScope").Text(label(profiles::scope_summary(options)));
        mode.Content(winrt::box_value(label(title)));
        x::Automation::AutomationProperties::SetName(mode,label("Scan scope: "+title));
    }
    void setupScanMenus() {
        c::MenuFlyout presets;
        c::MenuFlyoutSubItem advanced;
        advanced.Text(L"Advanced");
        using P=profiles::Preset;
        auto add=[this,&presets,&advanced](const wchar_t* name,P preset,bool extra=false) {
            c::MenuFlyoutItem item;
            item.Text(name);
            item.Click([this,preset](auto&&,auto&&) {guard([this,preset]{
                auto options=currentScanOptions();
                profiles::apply_preset(options,preset);
                draftOptions=std::move(options);
                refreshPreset();
                if (preset==P::verify) get<c::TextBox>(L"VerifyPaths").Focus(x::FocusState::Programmatic);
            });});
            (extra?advanced.Items():presets.Items()).Append(item);
        };
        add(L"Quick check",P::quick);
        add(L"Verify a fix",P::verify);
        add(L"Full audit",P::full);
        add(L"Browser checks",P::browser,true);
        add(L"Quality",P::quality,true);
        add(L"Deep",P::deep,true);
        add(L"Experiments",P::experiments,true);
        presets.Items().Append(advanced);
        presets.Items().Append(c::MenuFlyoutSeparator());
        add(L"Restore scan settings",P::restore);
        get<c::TextBox>(L"VerifyPaths").TextChanged([this](auto&&,auto&&){guard([this]{
            auto options=currentScanOptions();
            if (!options.get("verify_routes",false).asBool() ||
                !options.get("focused_rule","").asString().empty()) return;
            auto routes=to_string(get<c::TextBox>(L"VerifyPaths").Text());
            if (routes==options.get("changes","").asString()) return;
            options["changes"]=std::move(routes);
            draftOptions=std::move(options);
            get<c::TextBlock>(L"ScanScope").Text(label(profiles::scope_summary(draftOptions)));
        });});
        c::MenuFlyoutItem customize;
        customize.Text(L"Customize scan…");
        customize.Click([this](auto&&,auto&&){guard([this]{editScanOptions(false);});});
        presets.Items().Append(customize);
        get<c::DropDownButton>(L"Mode").Flyout(presets);
        c::MenuFlyout site;
        c::MenuFlyoutItem saveItem,removeItem;
        saveItem.Text(L"Save and schedule…");
        saveItem.Click([this](auto&&,auto&&){guard([this]{nameSavedSite();});});
        removeItem.Text(L"Remove saved site…");
        removeItem.Click([this](auto&&,auto&&){guard([this]{removeSavedSite();});});
        site.Items().Append(saveItem);
        site.Items().Append(removeItem);
        site.Opening([this,saveItem,removeItem](auto&&,auto&&){guard([&]{
            const auto url=target();
            const auto config=profiles::settings(engine.storage());
            saveItem.IsEnabled(!url.empty());
            removeItem.IsEnabled(!url.empty() && config["sites"].isMember(url));
        });});
        get<c::DropDownButton>(L"SiteMenu").Flyout(site);
    }
    void resetOptions() {
        draftOptions=Value{};
        refreshPreset();
        auto url=target();
        scheduleStatus(url);
        auto row=engine.historyModel().selected();
        if (!engine.busy()) button(L"Run").Content(winrt::box_value(hstring(row && url==row->target?L"Run again":L"Run scan")));
    }
    void scheduleStatus(const string& url) {
        auto status=engine.scheduleStatus(url);
        get<c::TextBlock>(L"ScheduleStatus").Text(hstring(status));
        display(L"ScheduleStatus",!status.empty());
    }
    void save(string name,int frequency) {
        auto url=target();
        if (url.empty()) { notice(L"Enter a website URL first."); return; }
        auto data=engine.storage();
        auto config=profiles::settings(data);
        auto& site=config["sites"][url];
        const bool hadSchedule=site.isMember("schedule");
        if (draftOptions.isObject()) {
            auto schedule=site["schedule"];
            auto previousName=site["name"];
            site=draftOptions;
            if (schedule.isString()) site["schedule"]=schedule;
            if (previousName.isString()) site["name"]=previousName;
        }
        if (!name.empty()) site["name"]=name;
        if (frequency>0) site["schedule"]=frequency==1?"daily":"weekly";
        else site.removeMember("schedule");
        const auto& sites=static_cast<const Value&>(config)["sites"];
        bool enabled=false;
        for (const auto& entry:sites) {
            auto schedule=entry["schedule"].asString();
            enabled|=schedule=="daily" || schedule=="weekly";
        }
        if (frequency>0) engine.configureSchedules(true);
        write_json_atomic(data/"settings.json",config);
        if (!enabled && hadSchedule) engine.configureSchedules(false);
        scheduleStatus(url);
        savedSiteList();
        notice(frequency>0?L"Saved. Scans can run while Site Audit is closed and you are signed in.":L"Site settings saved.");
    }
    c::Grid favicon(const string& target,bool refresh=true) {
        c::Grid badge;
        badge.Width(icon_size);
        badge.Height(icon_size);
        c::FontIcon fallback;
        fallback.Glyph(L"\xE774");
        fallback.FontSize(16);
        badge.Children().Append(fallback);
        auto site=parse_url(target);
        if (!site) return badge;
        c::ToolTipService::SetToolTip(badge,winrt::box_value(label(site->origin)));
        x::Automation::AutomationProperties::SetName(badge,label(site->origin));
        c::Image image;
        image.Stretch(x::Media::Stretch::Uniform);
        badge.Children().Append(image);
        if (auto match=icons.find(site->origin);match!=icons.end()) {
            image.Source(match->second);
            fallback.Visibility(hidden);
        } else {
            auto& views=iconViews[site->origin];
            std::erase_if(views,[](const auto& view){return !view.get();});
            views.push_back(winrt::make_weak(image));
            if (requestedIcons.insert(site->origin).second) iconQueue.emplace_back(site->origin,refresh);
        }
        return badge;
    }
    HWND hwnd() const { return winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id()); }
    std::optional<fs::path> reportPicker(const wchar_t* extension=nullptr) {
        winrt::com_ptr<IFileDialog> picker;
        winrt::check_hresult(CoCreateInstance(extension?CLSID_FileSaveDialog:CLSID_FileOpenDialog,nullptr,
                                               CLSCTX_INPROC_SERVER,__uuidof(IFileDialog),picker.put_void()));
        COMDLG_FILTERSPEC types[]{{L"Site Audit reports",L"*.siteaudit;*.json"},
                                   {L"HTML report",L"*.html"},{L"Findings CSV",L"*.csv"},
                                   {L"Redacted diagnostics",L"*.json"}};
        if (extension) {
            const size_t index=std::wstring_view(extension)==L"html"?1:std::wstring_view(extension)==L"csv"?2:
                               std::wstring_view(extension)==L"json"?3:0;
            const COMDLG_FILTERSPEC format{types[index].pszName,index?types[index].pszSpec:L"*.siteaudit"};
            winrt::check_hresult(picker->SetFileTypes(1,&format));
            winrt::check_hresult(picker->SetDefaultExtension(extension));
            winrt::check_hresult(picker->SetFileName(index==3?L"Site Audit Diagnostics":L"Site Audit Report"));
        } else winrt::check_hresult(picker->SetFileTypes(1,types));
        const auto result=picker->Show(hwnd());
        if (result==HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
        winrt::check_hresult(result);
        winrt::com_ptr<IShellItem> item;
        winrt::check_hresult(picker->GetResult(item.put()));
        PWSTR path=nullptr;
        winrt::check_hresult(item->GetDisplayName(SIGDN_FILESYSPATH,&path));
        std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(path,CoTaskMemFree);
        return fs::path(path);
    }
    void importReport(const fs::path& file) {
        if (engine.busy() || reportFile.valid()) return;
        auto data=engine.storage();
        reportFile=std::async(std::launch::async,[data,file]{
            return FileResult{report_files::import_file(data,data/"reports",file),{}};
        });
        notice(L"Importing report…");
    }
    void reportCommand(std::wstring_view command) {
        const auto row=engine.historyModel().selected();
        if (!row || engine.busy() || reportFile.valid()) return;
        const auto folder=engine.storage()/"reports";
        const auto id=row->id;
        const auto baseline=requestedBaseline;
        if (command==L"reveal") { openLocation((folder/row->id).c_str()); return; }
        std::optional<fs::path> destination;
        if (command!=L"copy") {
            destination=reportPicker(command==L"diagnostics"?L"json":command.data());
            if (!destination || engine.busy() || reportFile.valid()) return;
        }
        reportFile=std::async(std::launch::async,[folder,id,baseline,
                                               destination,kind=std::wstring(command)] {
            auto payload=archive::restore(folder/id);
            if (kind==L"siteaudit") { write_json_atomic(*destination,payload); return FileResult{}; }
            auto report=report_from_json(std::move(payload));
            if (kind==L"diagnostics") {
                write_json_atomic(*destination,diagnostic_summary(report,SITE_AUDIT_VERSION));
                return FileResult{};
            }
            if (!baseline.empty()) report.compare(archive::restore(folder/baseline));
            if (kind==L"copy") return FileResult{{},agent_findings(report)};
            auto temp=win::temporary_directory(destination->parent_path());
            try {
                auto source=temp/L"report";
                if (kind==L"csv") write_csv(source,report,{});
                else write_html(source,report);
                if (!MoveFileExW(source.c_str(),destination->c_str(),MOVEFILE_REPLACE_EXISTING))
                    win::fail("Cannot save the report export");
                fs::remove(temp);
            } catch (...) {
                std::error_code ec;
                fs::remove_all(temp,ec);
                throw;
            }
            return FileResult{};
        });
        notice(command==L"copy"?L"Preparing findings…":L"Exporting report…");
    }
    void showDialog(const hstring& title,x::UIElement const& body,const hstring& primary,
                    std::function<void()> action={}) {
        if (dialog) return;
        c::ContentDialog prompt;
        prompt.XamlRoot(root.XamlRoot());
        prompt.Title(winrt::box_value(title));
        prompt.Content(body);
        prompt.CloseButtonText(action?L"Cancel":L"Done");
        if (action) prompt.PrimaryButtonText(primary);
        prompt.DefaultButton(action?c::ContentDialogButton::Primary:c::ContentDialogButton::Close);
        confirmDialog=std::move(action);
        dialog=prompt.ShowAsync();
    }
    void showReportDetails() {
        const auto row=engine.historyModel().selected();
        if (!row) return;
        c::StackPanel details;
        details.Spacing(8);
        details.Children().Append(text(label(row->target),16));
        details.Children().Append(text(hstring(local_scan_time(row->time,row->started))));
        const auto metadata=read_json(engine.storage()/"reports"/row->id/"scan.json");
        const auto& summary=metadata["summary"];
        if (summary.isObject()) {
            details.Children().Append(text(label(std::to_string(summary["page_http_checks"].asUInt())+" HTTP checks · "+
                std::to_string(summary["browser_checks"].asUInt())+" browser checks")));
            const auto& counts=summary["severity_counts"];
            details.Children().Append(text(label(std::to_string(counts["error"].asUInt())+" errors · "+
                std::to_string(counts["warning"].asUInt())+" warnings · "+
                std::to_string(counts["info"].asUInt())+" informational")));
            if (!metadata["coverage_complete"].asBool()) details.Children().Append(text(L"Limited coverage"));
            if (summary["worst_lcp_ms"].isNumeric())
                details.Children().Append(text(label("Slowest median LCP: "+
                    std::to_string(std::llround(summary["worst_lcp_ms"].asDouble()))+" ms")));
        } else details.Children().Append(text(hstring(row->findings+L" findings")));
        if (!row->note.empty()) details.Children().Append(text(label(row->note)));
        showDialog(L"Report details",details,L"");
    }
    void editNote() {
        auto row=engine.historyModel().selected();
        if (!row || engine.busy()) return;
        c::TextBox note;
        note.Header(winrt::box_value(L"Note"));
        note.Text(label(row->note));
        note.AcceptsReturn(true);
        note.TextWrapping(x::TextWrapping::Wrap);
        note.MaxLength(4096);
        note.MinHeight(100);
        showDialog(L"Report note",note,L"Save",[this,note,id=row->id]{
            auto path=engine.storage()/"reports"/id/"scan.json";
            auto metadata=read_json(path);
            metadata["note"]=to_string(note.Text());
            write_json_atomic(path,metadata);
            engine.refreshHistory(id);
            historyList();
            notice(L"Note saved.");
        });
    }
    void recycleReport() {
        auto row=engine.historyModel().selected();
        if (!row || engine.busy() || reportFile.valid()) return;
        showDialog(L"Move report to Recycle Bin?",text(label(row->target)),L"Move to Recycle Bin",[this,id=row->id]{
            if (engine.busy()) return;
            auto path=engine.storage()/"reports"/id;
            winrt::com_ptr<IFileOperation> operation;
            winrt::check_hresult(CoCreateInstance(CLSID_FileOperation,nullptr,CLSCTX_INPROC_SERVER,
                                                  __uuidof(IFileOperation),operation.put_void()));
            winrt::check_hresult(operation->SetOwnerWindow(hwnd()));
            winrt::check_hresult(operation->SetOperationFlags(FOF_SILENT | FOF_NOERRORUI | FOF_NOCONFIRMATION | FOFX_RECYCLEONDELETE));
            winrt::com_ptr<IShellItem> entry;
            winrt::check_hresult(SHCreateItemFromParsingName(path.c_str(),nullptr,__uuidof(IShellItem),entry.put_void()));
            winrt::check_hresult(operation->DeleteItem(entry.get(),nullptr));
            winrt::check_hresult(operation->PerformOperations());
            BOOL aborted=FALSE;
            winrt::check_hresult(operation->GetAnyOperationsAborted(&aborted));
            if (aborted || fs::exists(path)) throw std::runtime_error("Could not move the report to the Recycle Bin.");
            engine.refreshHistory({});
            historyList();
            select();
            notice(L"Report moved to the Recycle Bin.");
        });
    }
    void showTrends() {
        const auto row=engine.historyModel().selected();
        if (!row || trendSamples.valid()) return;
        const auto folder=engine.storage()/"reports";
        std::vector<StoredScan> scans;
        for (const auto& scan:engine.historyModel().rows())
            if (scan.target==row->target && !scan.focused) scans.push_back(scan);
        trendRequest=row->id;
        trendSamples=std::async(std::launch::async,[folder,current=row->id,scans=std::move(scans)] {
            const auto selected=read_json(folder/current/"scan.json");
            std::vector<TrendSample> samples;
            for (const auto& scan:scans) {
                try {
                    const auto meta=read_json(folder/scan.id/"scan.json");
                    if (meta["options"]!=selected["options"]) continue;
                    auto summary=meta["summary"];
                    bool complete=meta["coverage_complete"].asBool();
                    if (!summary.isObject()) {
                        const auto report=archive::restore(folder/scan.id);
                        summary=report["summary"];
                        complete=report["coverage_complete"].asBool();
                    }
                    const auto& counts=summary["severity_counts"];
                    const auto& lcp=summary["worst_lcp_ms"];
                    samples.push_back({local_scan_time(scan.time,scan.started),scan.note,counts["error"].asUInt(),counts["warning"].asUInt(),complete,
                        lcp.isNumeric()?std::optional(lcp.asDouble()):std::nullopt});
                } catch (const std::exception&) {
                    // Damaged or unavailable reports cannot supply a trend point.
                }
            }
            return samples;
        });
        notice(L"Loading scan history…");
    }
    void renderTrends(std::vector<TrendSample> samples) {
        auto data=std::make_shared<std::vector<TrendSample>>(std::move(samples));
        c::StackPanel items;
        items.Spacing(8);
        c::ComboBox metric;
        metric.Items().Append(winrt::box_value(L"Errors and warnings"));
        metric.Items().Append(winrt::box_value(L"Slowest median LCP"));
        metric.SelectedIndex(0);
        c::StackPanel content;
        content.Spacing(7);
        auto draw=[content,data](bool speed) {
            content.Children().Clear();
            std::vector<double> points;
            for (auto scan=data->rbegin();scan!=data->rend();++scan)
                if (scan->complete && (!speed || scan->lcp)) points.push_back(speed?*scan->lcp:scan->errors+scan->warnings);
            if (points.empty()) content.Children().Append(text(L"No complete measurements"));
            else {
                constexpr float width=345,height=130,gutter=9;
                c::Canvas chart;
                chart.Width(width);
                chart.Height(height);
                chart.HorizontalAlignment(x::HorizontalAlignment::Left);
                x::Automation::AutomationProperties::SetName(chart,speed?L"Largest contentful paint trend":L"Findings trend");
                const auto max=std::max(1.0,*std::ranges::max_element(points));
                const auto color=x::Media::SolidColorBrush(winrt::Windows::UI::Color{255,86,165,240});
                x::Shapes::Polyline line;
                line.Stroke(color);
                line.StrokeThickness(2);
                chart.Children().Append(line);
                for (size_t i=0;i<points.size();++i) {
                    auto left=points.size()==1?width/2:gutter+(width-2*gutter)*i/(points.size()-1);
                    auto top=height-gutter-(height-2*gutter)*points[i]/max;
                    line.Points().Append({static_cast<float>(left),static_cast<float>(top)});
                    x::Shapes::Ellipse dot;
                    dot.Width(6);
                    dot.Height(6);
                    dot.Fill(color);
                    c::Canvas::SetLeft(dot,left-3);
                    c::Canvas::SetTop(dot,top-3);
                    chart.Children().Append(dot);
                }
                content.Children().Append(chart);
            }
            for (const auto& sample:*data) {
                auto line=sample.time+L" · ";
                if (speed) line+=sample.lcp?std::to_wstring(std::llround(*sample.lcp))+L" ms":L"—";
                else line+=std::to_wstring(sample.errors)+L" errors, "+std::to_wstring(sample.warnings)+L" warnings";
                if (!sample.complete) line+=L"  ·  Partial";
                if (!sample.note.empty()) line+=L"  ·  "+std::wstring(label(sample.note).c_str());
                content.Children().Append(text(hstring(line),13));
            }
        };
        draw(false);
        metric.SelectionChanged([draw](auto const& sender,auto&&) {draw(sender.as<c::ComboBox>().SelectedIndex()==1);});
        items.Children().Append(metric);
        items.Children().Append(content);
        c::ScrollViewer list;
        list.MaxHeight(440);
        list.Content(items);
        showDialog(L"Scan history",list,L"");
    }
    void advanceReportFiles() {
        if (dialog && dialog.Status()!=winrt::Windows::Foundation::AsyncStatus::Started) {
            auto closed=std::exchange(dialog,nullptr);
            auto action=std::exchange(confirmDialog,{});
            if (closed.GetResults()==c::ContentDialogResult::Primary && action) action();
        }
        if (trendSamples.valid() && trendSamples.wait_for(0ms)==std::future_status::ready) {
            auto samples=trendSamples.get();
            if (requested==trendRequest && !dialog) {
                notice(L"");
                renderTrends(std::move(samples));
            }
        }
        if (droppedFiles && droppedFiles.Status()!=winrt::Windows::Foundation::AsyncStatus::Started) {
            auto files=std::exchange(droppedFiles,nullptr).GetResults();
            if (files.Size() && !engine.busy()) importReport(fs::path(files.GetAt(0).Path().c_str()));
        }
        if (droppedUri && droppedUri.Status()!=winrt::Windows::Foundation::AsyncStatus::Started) {
            auto uri=std::exchange(droppedUri,nullptr).GetResults();
            if (!engine.busy()) {
                auto parsed=parse_url(to_string(uri.AbsoluteUri()));
                if (parsed && !parsed->fragment) {
                    if (settingsOpen) showSettings(false);
                    engine.choose(SIZE_MAX);
                    historyList();
                    select();
                    address().Text(label(parsed->absolute));
                }
            }
        }
        if (!reportFile.valid() || reportFile.wait_for(0ms)!=std::future_status::ready) return;
        auto result=reportFile.get();
        if (!result.imported.empty()) {
            if (settingsOpen) showSettings(false);
            engine.refreshHistory(result.imported);
            get<c::TextBox>(L"Search").Text(L"");
            historyList();
            select();
            notice(L"Report imported.");
        } else if (!result.clipboard.empty()) {
            winrt::Windows::ApplicationModel::DataTransfer::DataPackage data;
            data.SetText(label(result.clipboard));
            winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(data);
            notice(L"Findings copied.");
        } else notice(L"Report exported.");
    }
    void advanceIcons() {
        for (auto work=activeIcons.begin();work!=activeIcons.end();) {
            if (work->result.wait_for(0ms)!=std::future_status::ready) { ++work; continue; }
            IconPixels pixels;
            try { pixels=work->result.get(); } catch (const std::exception&) {}
            auto views=iconViews.extract(work->origin);
            auto origin=work->origin;
            work=activeIcons.erase(work);
            if (pixels.empty()) continue;
            x::Media::Imaging::WriteableBitmap bitmap(icon_pixels,icon_pixels);
            auto buffer=bitmap.PixelBuffer();
            auto access=buffer.as<::Windows::Storage::Streams::IBufferByteAccess>();
            BYTE* bytes=nullptr;
            winrt::check_hresult(access->Buffer(&bytes));
            std::copy(pixels.begin(),pixels.end(),bytes);
            bitmap.Invalidate();
            icons.emplace(origin,bitmap);
            trace("site icon displayed");
            if (!views.empty()) for (auto& weak:views.mapped()) if (auto image=weak.get()) {
                image.Source(bitmap);
                auto badge=x::Media::VisualTreeHelper::GetParent(image).try_as<c::Grid>();
                if (badge) badge.Children().GetAt(0).as<c::FontIcon>().Visibility(hidden);
            }
        }
        while (activeIcons.size()<3 && !iconQueue.empty()) {
            auto [origin,refresh]=std::move(iconQueue.front());
            iconQueue.pop_front();
            auto cache=engine.storage()/L"favicons";
            std::packaged_task<IconPixels(std::stop_token)> work(
                [cache,origin,refresh](std::stop_token cancel){return site_icon(origin,cache,refresh,cancel);});
            auto result=work.get_future();
            std::jthread thread([work=std::move(work)](std::stop_token cancel) mutable {work(cancel);});
            activeIcons.push_back({std::move(origin),std::move(result),std::move(thread)});
        }
    }
    Value currentScanOptions() {
        if (draftOptions.isObject()) return draftOptions;
        auto url=target();
        const auto row=engine.historyModel().selected();
        if (row && row->target==url) {
            const auto meta=read_json(engine.storage()/"reports"/row->id/"scan.json");
            if (meta["options"].isObject()) return meta["options"];
        }
        return profiles::options(profiles::settings(engine.storage()),url);
    }
    void editCredentials() {
        c::StackPanel form;
        form.Spacing(10);
        std::vector<std::tuple<credentials::Secret,c::PasswordBox,c::CheckBox>> fields;
        for (const auto& secret:credentials::all) {
            c::PasswordBox input;
            input.Header(winrt::box_value(secret.label));
            auto current=credentials::read(secret);
            input.PlaceholderText(current.empty()?L"No credential saved":L"Saved. Leave empty to keep it.");
            if (!current.empty()) SecureZeroMemory(current.data(),current.size()*sizeof(wchar_t));
            input.MaxLength(CRED_MAX_CREDENTIAL_BLOB_SIZE/sizeof(wchar_t));
            c::CheckBox remove;
            remove.Content(winrt::box_value(L"Remove this credential"));
            form.Children().Append(input);
            form.Children().Append(remove);
            fields.emplace_back(secret,input,remove);
        }
        showDialog(L"Service credentials",form,L"Save",[this,fields]{
            for (const auto& [secret,input,remove]:fields) {
                auto selected=remove.IsChecked();
                auto value=std::wstring(input.Password().c_str());
                if (selected && selected.Value()) credentials::remove(secret);
                else if (!value.empty()) credentials::save(secret,value);
                if (!value.empty()) SecureZeroMemory(value.data(),value.size()*sizeof(wchar_t));
                input.Password(L"");
            }
            notice(L"Credentials updated.");
        });
    }
    void editScanOptions(bool defaults) {
        if (dialog || engine.busy()) return;
        const auto config=profiles::settings(engine.storage());
        Value initial=defaults?config.get("defaults",Value(Json::objectValue)):currentScanOptions();
        c::StackPanel form;
        form.Spacing(10);
        form.MinWidth(390);
        auto selectField=[](const wchar_t* name,std::initializer_list<const wchar_t*> choices) {
            c::ComboBox p;
            p.Header(winrt::box_value(name));
            for (auto value:choices) p.Items().Append(winrt::box_value(value));
            p.SelectedIndex(0);
            return p;
        };
        auto scanKind=selectField(L"Scan scope",{L"Standard",L"Full audit",L"Sitemap only",L"Robots.txt only",L"llms.txt only"});
        form.Children().Append(scanKind);
        auto speed=selectField(L"Google PageSpeed",{L"Off",L"Mobile",L"Desktop",L"Mobile and desktop"});
        form.Children().Append(speed);
        c::TextBox focusedRule;
        focusedRule.Header(winrt::box_value(L"Rule to retest"));
        focusedRule.PlaceholderText(L"Optional. Add Changed routes below.");
        focusedRule.MaxLength(150);
        form.Children().Append(focusedRule);
        using Field=profiles::Field;
        using Kind=profiles::FieldKind;
        using Inputs=std::vector<std::pair<Field,c::Control>>;
        auto inputs=std::make_shared<Inputs>();
        auto group=[&](const wchar_t* title,auto const& fields) {
            c::Expander section;
            section.Header(winrt::box_value(title));
            section.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            c::StackPanel controls;
            controls.Spacing(8);
            for (auto field:fields) {
                if (field.kind==Kind::toggle) {
                    c::CheckBox check;
                    check.Content(winrt::box_value(to_hstring(field.label)));
                    controls.Children().Append(check);
                    inputs->emplace_back(field,check);
                } else if (field.kind==Kind::whole) {
                    c::NumberBox number;
                    number.Header(winrt::box_value(to_hstring(field.label)));
                    number.PlaceholderText(L"Default");
                    number.Minimum(field.low);
                    number.Maximum(field.high);
                    number.SpinButtonPlacementMode(c::NumberBoxSpinButtonPlacementMode::Inline);
                    number.Width(140);
                    number.HorizontalAlignment(x::HorizontalAlignment::Left);
                    controls.Children().Append(number);
                    inputs->emplace_back(field,number);
                } else {
                    c::TextBox edit;
                    edit.Header(winrt::box_value(to_hstring(field.label)));
                    edit.MaxLength(field.kind==Kind::lines?12000:2048);
                    if (field.kind==Kind::lines) {
                        edit.AcceptsReturn(true);
                        edit.TextWrapping(x::TextWrapping::Wrap);
                        edit.PlaceholderText(L"One entry per line");
                    }
                    if (field.kind==Kind::file || field.kind==Kind::folder) {
                        c::StackPanel row;
                        row.Orientation(c::Orientation::Horizontal);
                        row.Spacing(6);
                        edit.MinWidth(285);
                        c::Button choose;
                        choose.Content(winrt::box_value(L"Browse…"));
                        choose.VerticalAlignment(x::VerticalAlignment::Bottom);
                        choose.Click([this,edit,field](auto&&,auto&&) {guard([&]{
                            winrt::com_ptr<IFileOpenDialog> picker;
                            winrt::check_hresult(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,
                                __uuidof(IFileOpenDialog),picker.put_void()));
                            if (field.kind==Kind::folder)
                                winrt::check_hresult(picker->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM));
                            auto result=picker->Show(hwnd());
                            if (result==HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
                            winrt::check_hresult(result);
                            winrt::com_ptr<IShellItem> item;
                            winrt::check_hresult(picker->GetResult(item.put()));
                            PWSTR raw=nullptr;
                            winrt::check_hresult(item->GetDisplayName(SIGDN_FILESYSPATH,&raw));
                            std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> path(raw,CoTaskMemFree);
                            edit.Text(raw);
                        });});
                        row.Children().Append(edit);
                        row.Children().Append(choose);
                        controls.Children().Append(row);
                    } else controls.Children().Append(edit);
                    inputs->emplace_back(field,edit);
                }
            }
            section.Content(controls);
            form.Children().Append(section);
        };
        group(L"Checks and scope",profiles::checks);
        group(L"Browser, quality and accessibility",profiles::browserFields);
        group(L"Routes, search evidence and integrations",profiles::reporting);
        static constexpr std::array kinds{"","full","sitemap","robots","llms"};
        static constexpr std::array speeds{"","mobile","desktop","both"};
        auto apply=[inputs,scanKind,speed,focusedRule](const Value& value) {
            for (size_t i=0;i<kinds.size();++i)
                if (value.get("kind","").asString()==kinds[i]) scanKind.SelectedIndex(static_cast<int>(i));
            for (size_t i=0;i<speeds.size();++i)
                if (value.get("pagespeed","").asString()==speeds[i]) speed.SelectedIndex(static_cast<int>(i));
            focusedRule.Text(label(value.get("focused_rule","").asString()));
            for (const auto& [field,control]:*inputs) {
                const auto& item=value[field.key];
                if (field.kind==Kind::toggle) control.as<c::CheckBox>().IsChecked(winrt::box_value(item.isNull() && std::string_view(field.key)=="diagnostics"?true:item.asBool()).as<winrt::Windows::Foundation::IReference<bool>>());
                else if (field.kind==Kind::whole) control.as<c::NumberBox>().Value(item.isNumeric()?item.asDouble():NAN);
                else control.as<c::TextBox>().Text(label(item.asString()));
            }
        };
        auto collect=[inputs,scanKind,speed,focusedRule,initial] {
            Value value(Json::objectValue);
            value["kind"]=kinds[static_cast<size_t>(std::max(0,scanKind.SelectedIndex()))];
            value["pagespeed"]=speeds[static_cast<size_t>(std::max(0,speed.SelectedIndex()))];
            value["focused_rule"]=trim(to_string(focusedRule.Text()));
            if (initial.get("verify_routes",false).asBool() && value["kind"].asString().empty())
                value["verify_routes"]=true;
            for (const auto& [field,control]:*inputs) {
                if (field.kind==Kind::toggle) {
                    auto checked=control.as<c::CheckBox>().IsChecked();
                    value[field.key]=checked && checked.Value();
                } else if (field.kind==Kind::whole) {
                    const auto n=control.as<c::NumberBox>().Value();
                    if (std::isnan(n)) continue;
                    if (!(n>=field.low && n<=field.high) || std::floor(n)!=n)
                        throw std::runtime_error("Enter whole numbers within the displayed scan limits.");
                    value[field.key]=static_cast<unsigned>(n);
                } else {
                    auto raw=trim(to_string(control.as<c::TextBox>().Text()));
                    if (!raw.empty()) value[field.key]=std::move(raw);
                }
            }
            return value;
        };
        apply(initial);
        auto presetNames=std::make_shared<std::vector<string>>();
        c::ComboBox presets;
        presets.Header(winrt::box_value(L"Saved presets"));
        presets.PlaceholderText(L"Choose a preset");
        c::TextBox name;
        name.PlaceholderText(L"Preset name");
        name.MaxLength(80);
        c::TextBlock feedback;
        feedback.TextWrapping(x::TextWrapping::Wrap);
        auto refreshPresets=[this,presets,presetNames]{
            presets.Items().Clear();
            presetNames->clear();
            const auto config=profiles::settings(engine.storage());
            const auto& saved=config["profiles"];
            if (saved.isObject()) for (const auto& labelText:saved.getMemberNames()) {
                presetNames->push_back(labelText);
                presets.Items().Append(winrt::box_value(label(labelText)));
            }
        };
        refreshPresets();
        presets.SelectionChanged([this,presetNames,name,apply](auto const& sender,auto&&) {guard([&]{
            auto i=sender.as<c::ComboBox>().SelectedIndex();
            if (i<0 || static_cast<size_t>(i)>=presetNames->size()) return;
            const auto& key=(*presetNames)[i];
            const auto config=profiles::settings(engine.storage());
            apply(config["profiles"][key]);
            name.Text(label(key));
        });});
        c::StackPanel presetActions;
        presetActions.Orientation(c::Orientation::Horizontal);
        presetActions.Spacing(6);
        for (auto title:{L"Save preset",L"Remove preset"}) {
            c::Button action;
            action.Content(winrt::box_value(title));
            action.Click([this,name,feedback,collect,refreshPresets,isSave=std::wstring_view(title)==L"Save preset"](auto&&,auto&&) {guard([&]{
                auto key=trim(to_string(name.Text()));
                if (key.empty()) {feedback.Text(L"Enter a preset name.");return;}
                auto config=profiles::settings(engine.storage());
                if (isSave) config["profiles"][key]=collect();
                else {
                    // Older Windows installations can still reference named profiles in settings.json.
                    const auto& sites=static_cast<const Value&>(config)["sites"];
                    for (const auto& site:sites) if (site.get("profile","").asString()==key) {
                        feedback.Text(L"This preset is used by a saved site.");
                        return;
                    }
                    config["profiles"].removeMember(key);
                }
                write_json_atomic(engine.storage()/"settings.json",config);
                refreshPresets();
                feedback.Text(isSave?L"Preset saved.":L"Preset removed.");
            });});
            presetActions.Children().Append(action);
        }
        form.Children().InsertAt(0,presetActions);
        form.Children().InsertAt(0,name);
        form.Children().InsertAt(0,presets);
        form.Children().Append(feedback);
        c::ScrollViewer body;
        body.MaxHeight(480);
        body.VerticalScrollBarVisibility(c::ScrollBarVisibility::Auto);
        body.Content(form);
        showDialog(defaults?L"Default scan options":L"Scan options",body,L"Apply",[this,collect,defaults]{
            auto value=collect();
            if (defaults) {
                auto config=profiles::settings(engine.storage());
                config["defaults"]=value;
                write_json_atomic(engine.storage()/"settings.json",config);
                get<c::ToggleSwitch>(L"DefaultBrowser").IsOn(value.get("browser",false).asBool());
                showScanLimit(L"DefaultMaxPages","max_pages",value);
                showScanLimit(L"DefaultBrowserJobs","browser_jobs",value);
                showScanLimit(L"DefaultQualityPages","quality_pages",value);
            } else {
                draftOptions=std::move(value);
                refreshPreset();
            }
            notice(defaults?L"Scan defaults saved.":L"Scan options applied.");
        });
    }
    void savedSiteList() {
        auto list=get<c::ListView>(L"SavedSites");
        syncingSites=true;
        list.Items().Clear();
        savedSites.clear();
        const auto config=profiles::settings(engine.storage());
        const auto& sites=config["sites"];
        const auto query=lower(to_string(get<c::TextBox>(L"Search").Text()));
        if (sites.isObject()) for (const auto& address:sites.getMemberNames()) {
            const auto name=sites[address].get("name",siteName(address)).asString();
            if (!query.empty() && !lower(name+" "+address).contains(query)) continue;
            const auto parsed=parse_url(address);
            if (!parsed) continue;
            c::StackPanel item;
            item.Spacing(6);
            item.Orientation(c::Orientation::Horizontal);
            item.Children().Append(favicon(address));
            auto title=text(label(name));
            title.TextTrimming(x::TextTrimming::CharacterEllipsis);
            title.TextWrapping(x::TextWrapping::NoWrap);
            title.MaxWidth(135);
            item.Children().Append(title);
            list.Items().Append(item);
            savedSites.push_back(address);
        }
        list.SelectedIndex(-1);
        display(L"SavedSitesSection",!savedSites.empty());
        syncingSites=false;
    }
    void nameSavedSite() {
        auto url=target();
        if (url.empty()) {notice(L"Enter a website URL first.");return;}
        c::TextBox name;
        name.Header(winrt::box_value(L"Site name"));
        const auto config=profiles::settings(engine.storage());
        name.Text(label(config["sites"][url].get("name",siteName(url)).asString()));
        name.MaxLength(100);
        c::StackPanel form;
        form.Spacing(10);
        form.Children().Append(name);
        c::ComboBox frequency;
        frequency.Header(winrt::box_value(L"Schedule"));
        for (auto item:{L"Off",L"Daily",L"Weekly"}) frequency.Items().Append(winrt::box_value(item));
        auto schedule=config["sites"][url]["schedule"].asString();
        frequency.SelectedIndex(schedule=="daily"?1:schedule=="weekly"?2:0);
        form.Children().Append(frequency);
        showDialog(L"Save site",form,L"Save",[this,name,frequency]{
            auto title=trim(to_string(name.Text()));
            if (title.empty()) throw std::runtime_error("Enter a name for the saved site.");
            save(title,frequency.SelectedIndex());
        });
    }
    void removeSavedSite() {
        const auto url=target();
        auto config=profiles::settings(engine.storage());
        if (!config["sites"].isObject() || !config["sites"].isMember(url)) {
            notice(L"This site is not saved.");
            return;
        }
        showDialog(L"Remove saved site?",text(label(url)),L"Remove",[this,url]{
            auto updated=profiles::settings(engine.storage());
            updated["sites"].removeMember(url);
            write_json_atomic(engine.storage()/"settings.json",updated);
            const auto& sites=static_cast<const Value&>(updated)["sites"];
            bool hasSchedules=false;
            for (const auto& site:sites) hasSchedules|=site["schedule"].isString();
            if (!hasSchedules) engine.configureSchedules(false);
            savedSiteList();
            resetOptions();
            notice(L"Saved site removed.");
        });
    }
    void historyList() {
        auto list=get<c::ListView>(L"History");
        auto query=lower(to_string(get<c::TextBox>(L"Search").Text()));
        syncing=true;
        struct Reset { bool& value; ~Reset(){ value=false; } } reset{syncing};
        list.Items().Clear();
        visible.clear();
        int selectedIndex=-1;
        const auto& model=engine.historyModel();
        std::vector<string> origins;
        std::map<string,std::vector<size_t>> groups;
        for (size_t i=0;i<model.rows().size();++i) {
            const auto& row=model.rows()[i];
            if (!query.empty() && !lower(row.target+" "+row.note).contains(query)) continue;
            const auto site=parse_url(row.target);
            const auto origin=site?site->origin:row.target;
            if (!groups.contains(origin)) origins.push_back(origin);
            groups[origin].push_back(i);
        }
        for (const auto& origin:origins) {
            const auto& scans=groups.at(origin);
            c::StackPanel heading;
            heading.Orientation(c::Orientation::Horizontal);
            heading.Spacing(6);
            heading.Children().Append(favicon(origin,!model.rows()[scans.front()].imported));
            auto site=text(label(siteName(origin)),13);
            site.TextWrapping(x::TextWrapping::NoWrap);
            site.TextTrimming(x::TextTrimming::CharacterEllipsis);
            site.MaxWidth(125);
            site.VerticalAlignment(x::VerticalAlignment::Center);
            site.FontWeight(winrt::Windows::UI::Text::FontWeights::SemiBold());
            heading.Children().Append(site);
            auto count=text(to_hstring(scans.size()),11,.72);
            count.VerticalAlignment(x::VerticalAlignment::Center);
            heading.Children().Append(count);
            c::ListViewItem header;
            header.Content(heading);
            header.IsEnabled(false);
            header.IsTabStop(false);
            list.Items().Append(header);
            visible.push_back(SIZE_MAX);
            for (auto index:scans) {
                const auto& row=model.rows()[index];
                c::StackPanel entry;
                entry.Padding({26,4,0,4});
                entry.Spacing(2);
                auto route=row.target.starts_with(origin)?row.target.substr(origin.size()):row.target;
                auto title=text(hstring(local_scan_time(row.time,row.started)),12);
                title.TextTrimming(x::TextTrimming::CharacterEllipsis);
                title.TextWrapping(x::TextWrapping::NoWrap);
                entry.Children().Append(title);
                auto detail=row.findings+(row.findings==L"1"?L" finding":L" findings");
                if (!route.empty() && route!="/") detail=L" · "+std::wstring(label(route).c_str())+L"  ·  "+detail;
                if (!row.note.empty()) detail+=L"  ·  "+std::wstring(label(row.note).c_str());
                auto metadata=text(hstring(detail),11,.72);
                metadata.TextTrimming(x::TextTrimming::CharacterEllipsis);
                metadata.TextWrapping(x::TextWrapping::NoWrap);
                entry.Children().Append(metadata);
                list.Items().Append(entry);
                if (model.selected_index()==index) selectedIndex=static_cast<int>(visible.size());
                visible.push_back(index);
            }
        }
        list.SelectedIndex(selectedIndex);
    }
    void select() {
        auto row=engine.historyModel().selected();
        requested=row?row->id:L"";
        requestedBaseline.clear();
        settingBaseline=true;
        auto picker=combo(L"Baseline");
        picker.Items().Clear();
        picker.Items().Append(winrt::box_value(L"No baseline"));
        baselines.clear();
        if (row && !row->focused) {
            const auto& model=engine.historyModel();
            for (size_t i=*model.selected_index()+1;i<model.rows().size();++i) {
                const auto& prior=model.rows()[i];
                if (prior.target!=row->target || prior.focused) continue;
                baselines.push_back(prior.id);
                picker.Items().Append(winrt::box_value(hstring(local_scan_time(prior.time,prior.started)+L" · "+prior.findings+L" findings")));
            }
        }
        picker.Visibility(baselines.empty()?hidden:shown);
        picker.SelectedIndex(0);
        settingBaseline=false;
        if (!pending.valid()) loading.clear();
        resetReport();
        display(L"ReportHost",row!=nullptr);
        auto badge=get<c::StackPanel>(L"ReportBadge");
        badge.Children().Clear();
        if (row) badge.Children().Append(favicon(row->target,!row->imported));
        address().Text(row?label(row->target):hstring{});
        resetOptions();
        notice(L"");
        if (compact) showSidebar(false);
        if (!row) address().Focus(x::FocusState::Programmatic);
    }
    void reportStatus(const wchar_t* status) {
        get<c::TextBlock>(L"ReportStatus").Text(status);
        display(L"ReportStatus",*status!=L'\0');
    }
    void showReportView(ReportKey key,ReportView view) {
        reportViewKey=std::move(key);
        report=std::move(view);
        prepareBrowser();
    }
    void resetReport() {
        if (report) {
            recentReports.emplace_front(std::move(reportViewKey),std::move(*report));
            report.reset();
            if (recentReports.size()>=scan_profiles::desktop_report_cache_entries) {
                std::error_code ec;
                fs::remove(recentReports.back().second.file,ec);
                recentReports.pop_back();
            }
        }
        reportUri.clear();
        reportReady=false;
        if (browser) browser.Visibility(hidden);
        reportRequestedAt=std::chrono::steady_clock::now();
        reportStatus(L"");
    }
    void updateReportLoadingLabel() {
        if (requested.empty() || reportReady) return;
        auto label=get<c::TextBlock>(L"ReportStatus").Text();
        const auto elapsed=std::chrono::steady_clock::now()-reportRequestedAt;
        if (label.empty() && elapsed>=300ms)
            reportStatus(requestedBaseline.empty()?L"Opening scan…":L"Loading comparison…");
        if (elapsed>=30s && (label==L"Opening scan…" || label==L"Loading comparison…"))
            reportStatus(report?L"The report is taking longer than usual. Use Open in browser to read it."
                               :L"The report is taking longer than usual.");
    }
    void unavailable() {
        browserFailed=true;
        if (browser) browser.Visibility(hidden);
        reportStatus(L"The report viewer is unavailable. Use Open in browser to read this report.");
        trace("WebView2 unavailable");
        if (GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0))
            window.Title(L"Site Audit report viewer unavailable");
    }
    bool isReportUri(std::wstring_view uri) const {
        return !reportUri.empty() && (uri==reportUri ||
            (uri.starts_with(reportUri) && uri.size()>reportUri.size() && uri[reportUri.size()]==L'#'));
    }
    void externalLink(const hstring& uri) {
        constexpr std::wstring_view local=L"https://site-audit-reports.invalid/";
        if (!std::wstring_view(uri.c_str()).starts_with(local) && parse_url(to_string(uri)))
            openLocation(uri.c_str());
    }
    void reportTheme() {
        if (!browserReady) return;
        auto profile=browser.CoreWebView2().Profile();
        profile.PreferredColorScheme(root.ActualTheme()==x::ElementTheme::Dark?
            web::CoreWebView2PreferredColorScheme::Dark:web::CoreWebView2PreferredColorScheme::Light);
    }
    void navigateReport() {
        if (!report || !browserReady) return;
        reportUri=L"https://site-audit-reports.invalid/"+report->file.filename().wstring();
        navigationId=0;
        trace("report navigation requested");
        browser.CoreWebView2().Navigate(hstring(reportUri));
    }
    void onMessage(web::CoreWebView2WebMessageReceivedEventArgs const& event) {
        if (!reportReady || !report || !isReportUri(event.Source().c_str())) return;
        const auto message=to_string(event.TryGetWebMessageAsString());
        std::string_view value=message;
        constexpr std::string_view groupPrefix="group-retest:";
        if (value.starts_with(groupPrefix)) {
            value.remove_prefix(groupPrefix.size());
            const bool sample=value.starts_with("sample:");
            if (!sample && !value.starts_with("all:")) return;
            value.remove_prefix(sample?7:4);
            const auto delim=value.find(':');
            if (delim==value.npos) return;
            const auto key=value.substr(0,delim), id=value.substr(delim+1);
            size_t index=0;
            const auto [end,error]=std::from_chars(key.data(),key.data()+key.size(),index);
            if (error!=std::errc{} || end!=key.data()+key.size() || index>=report->retests.size() ||
                !id.starts_with("finding-") || id.size()<=8 || id.size()>24 ||
                id.substr(8).find_first_not_of("0123456789")!=id.npos) return;
            if (engine.busy()) {
                browser.CoreWebView2().ExecuteScriptAsync(label(
                    "window.auditGroupRetestResult?.('"+string(id)+"',{},'Wait for the other scan to finish.')"));
                return;
            }
            const auto& [code,urls]=report->retests[index];
            groupResultReport=reportUri;
            engine.retestGroup(string(id),code,urls,sample);
            tick();
            return;
        }
        if (engine.busy()) return;
        constexpr std::string_view prefix="retest:";
        if (!value.starts_with(prefix)) return;
        value.remove_prefix(prefix.size());
        size_t index=0;
        auto [end,error]=std::from_chars(value.data(),value.data()+value.size(),index);
        if (error!=std::errc{} || end!=value.data()+value.size() || index>=report->retests.size()) return;
        const auto& [code,urls]=report->retests[index];
        c::StackPanel details;
        details.Spacing(7);
        details.Children().Append(text(label(code),15));
        details.Children().Append(text(label(std::to_string(urls.size())+(urls.size()==1?" affected URL":" affected URLs"))));
        const auto selected=requested;
        showDialog(L"Retest this finding?",details,L"Run retest",[this,selected,code,urls]{
            if (requested!=selected || engine.busy()) return;
            engine.retest(code,urls);
            tick();
        });
    }
    void configureBrowser() {
        trace("WebView2 initialized");
        auto core=browser.CoreWebView2();
        core.SetVirtualHostNameToFolderMapping(L"site-audit-reports.invalid",hstring(reportDirectory.wstring()),
                                               web::CoreWebView2HostResourceAccessKind::Deny);
        core.Settings().AreHostObjectsAllowed(false);
        core.Settings().AreDevToolsEnabled(false);
        core.Settings().AreDefaultScriptDialogsEnabled(false);
        core.NavigationStarting([this](auto&&,auto const& args) {
            if (isReportUri(args.Uri().c_str())) { navigationId=args.NavigationId(); return; }
            args.Cancel(true);
            if (args.IsUserInitiated()) guard([&]{externalLink(args.Uri());});
        });
        core.NewWindowRequested([this](auto&&,auto const& args) {
            args.Handled(true);
            if (args.IsUserInitiated()) guard([&]{externalLink(args.Uri());});
        });
        core.WebMessageReceived([this](auto&&,auto const& args) {guard([&]{onMessage(args);});});
        core.NavigationCompleted([this](auto&&,auto const& args) {
            if (!report || args.NavigationId()!=navigationId || navigationId==0) return;
            if (!args.IsSuccess()) {
                reportStatus(L"The report could not be displayed. Use Open in browser to read this report.");
                if (GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0))
                    window.Title(L"Site Audit report viewer unavailable");
                return;
            }
            reportReady=true;
                if (reportZoom!=100) {
                    const auto zoom=to_hstring("document.documentElement.style.zoom='"+std::to_string(reportZoom)+"%'");
                    browser.CoreWebView2().ExecuteScriptAsync(zoom);
                }
            reportStatus(L"");
            browser.Visibility(shown);
            if (GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_TEST",nullptr,0)) {
                trace("HTML report loaded");
                trace("comparison baselines available: "+std::to_string(baselines.size()));
                window.Title(L"Site Audit report ready");
            }
        });
        browserReady=true;
        reportTheme();
        navigateReport();
    }
    void loadWebRuntime() {
#ifndef SITE_AUDIT_UI_SMOKE
        if (!updates::may_use_installed_overlay())
            throw std::runtime_error("Run Site Audit without administrator privileges to use the embedded viewer.");
#endif
        auto parent=engine.storage()/L"webview-components";
        fs::create_directories(parent);
        webRuntimeDirectory=win::temporary_directory(parent);
        auto write=[&](int resource,const wchar_t* name) {
            auto module=GetModuleHandleW(nullptr);
            auto entry=FindResourceW(module,MAKEINTRESOURCEW(resource),MAKEINTRESOURCEW(10));
            auto bytes=entry?LoadResource(module,entry):nullptr;
            auto size=entry?SizeofResource(module,entry):0;
            auto data=bytes?static_cast<const char*>(LockResource(bytes)):nullptr;
            if (!data || !size) throw std::runtime_error("A bundled WebView2 component is missing");
            std::ofstream out(webRuntimeDirectory/name,std::ios::binary);
            out.exceptions(std::ios::badbit|std::ios::failbit);
            out.write(data,size);
        };
        write(IDR_WEBVIEW2_LOADER,L"WebView2Loader.dll");
        write(IDR_WEBVIEW2_CORE,L"Microsoft.Web.WebView2.Core.dll");
        auto load=[&](const wchar_t* name) {
            auto module=LoadLibraryExW((webRuntimeDirectory/name).c_str(),nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!module) win::fail("Cannot load bundled WebView2 component");
            return module;
        };
        webLoader=load(L"WebView2Loader.dll");
        webCore=load(L"Microsoft.Web.WebView2.Core.dll");
    }
    void clipReportSurface(const c::Grid& surface, winrt::Windows::Foundation::Size size) {
        if (size.Width <= 0 || size.Height <= 0) return;
        if (!reportClip) {
            const auto frame = get<c::Border>(L"ReportFrame");
            const auto radius = static_cast<float>(std::max(0.0, frame.CornerRadius().TopLeft -
                                                               frame.BorderThickness().Left));
            const auto visual = x::Hosting::ElementCompositionPreview::GetElementVisual(surface);
            const auto compositor = visual.Compositor();
            reportClip = compositor.CreateRoundedRectangleGeometry();
            reportClip.CornerRadius({radius, radius});
            visual.Clip(compositor.CreateGeometricClip(reportClip));
        }
        reportClip.Size({size.Width, size.Height});
    }
    void prepareBrowser() {
        if (browserReady) { navigateReport(); return; }
        if (browserFailed) { unavailable(); return; }
        if (initializing) return;
        try {
            loadWebRuntime();
            auto profile=engine.storage()/L"report-browser";
            if (!SetEnvironmentVariableW(L"WEBVIEW2_USER_DATA_FOLDER",profile.c_str()))
                throw std::runtime_error("Cannot configure the report viewer profile");
            browser=c::WebView2();
            browser.DefaultBackgroundColor(Color{0,0,0,0});
            get<c::Grid>(L"ReportSurface").Children().InsertAt(0,browser);
            trace("initializing WebView2");
            initializing=browser.EnsureCoreWebView2Async();
        } catch (const std::exception& e) { trace(e.what()); unavailable(); }
        catch (const winrt::hresult_error& e) { trace(to_string(e.message())); unavailable(); }
    }
    void openReportInBrowser() {
        if (!report) return;
        auto views=engine.storage()/L"views";
        fs::create_directories(views);
        auto file=views/(requested+(requestedBaseline.empty()?L"":L"-"+requestedBaseline)+L".html");
        fs::copy_file(report->file,file,fs::copy_options::overwrite_existing);
        openLocation(file.c_str());
    }
    void busy(bool active) {
        running=active;
        display(L"Activity",active);
        for (auto name:{L"History",L"New",L"Address",L"Mode",L"SiteMenu",L"Baseline",L"SavedSites",L"ImportReport"})
            get<c::Control>(name).IsEnabled(!active && !settingsOpen);
        button(L"OpenSettings").IsEnabled(!active);
        if (active) {
            started=std::chrono::steady_clock::now();
            notice(L"");
            button(L"Run").Content(winrt::box_value(L"Cancel"));
        } else {
            button(L"Run").Content(winrt::box_value(L"Run scan"));
            if (engine.statusText().find(L" finding")!=std::wstring::npos) {
                historyList();
                select();
            } else notice(hstring(engine.statusText()));
        }
    }
    void updateStatus(const hstring& message,bool active=false,bool cancellable=false) {
        get<c::TextBlock>(L"UpdateStatus").Text(message);
        display(L"UpdateBanner",!message.empty());
        display(L"UpdateProgress",active);
        display(L"CancelUpdate",cancellable);
        button(L"ReleasePage").IsEnabled(!active);
    }
    void checkForUpdates(bool interactive=true) {
        if (updateReady) return;
        if (!interactive && updateCheck.valid()) return;
        if (interactive) {
            interactiveUpdate=true;
            updateStatus(L"Checking for updates and downloading signed changes…",true,true);
        }
        if (updateCheck.valid()) return;
        try {
            updateCancel=std::stop_source{};
            updateCheck=engine.checkForUpdates(updateCancel.get_token());
        } catch (const std::exception& e) {
            if (interactive) updateStatus(label(e.what()));
        }
    }
    void advanceUpdate() {
        if (manageUpdates && std::chrono::steady_clock::now()>=nextUpdate) {
            nextUpdate=std::chrono::steady_clock::now()+6h;
            const auto settings=profiles::settings(engine.storage());
            if (settings["desktop"].get("automatic_updates",true).asBool() &&
                !fs::exists(engine.installLocation()/"disable-updates")) checkForUpdates(false);
        }
        if (updateCheck.valid() && updateCheck.wait_for(0ms)==std::future_status::ready) {
            try {
                const auto staged=updateCheck.get();
                if (interactiveUpdate) {
                    updateReady=staged && !updateCancel.stop_requested();
                    if (!updateReady)
                        updateStatus(updateCancel.stop_requested()?L"Update check cancelled.":L"Site Audit is up to date.");
                }
            } catch (const std::exception& e) {
                if (interactiveUpdate)
                    updateStatus(updateCancel.stop_requested()?hstring(L"Update check cancelled."):label(e.what()));
            }
            interactiveUpdate=false;
        }
        if (!updateReady) return;
        if (engine.busy() || reportFile.valid() || trendSamples.valid() || dialog) {
            updateStatus(L"Update ready. Waiting for the current task to finish…",true,true);
            return;
        }
        updateReady=false;
        try {
            updateStatus(L"Restarting Site Audit…",true);
            engine.restartAfterUpdate();
        } catch (const std::exception& e) {
            updateStatus(label(e.what()));
        }
    }
    std::wstring groupResultReport;

    void deliverGroupRetest() {
        auto result=engine.takeGroupRetest();
        if (result.isNull() || !reportReady || groupResultReport!=reportUri) return;
        Json::StreamWriterBuilder writer;
        writer["indentation"]="";
        const auto script="window.auditGroupRetestResult?.("+Json::writeString(writer,result["id"])+","+
            Json::writeString(writer,result["results"])+","+Json::writeString(writer,result["note"])+")";
        browser.CoreWebView2().ExecuteScriptAsync(label(script));
    }

    void tick() {
        if (engine.wantsExit()) { window.Close(); return; }
        engine.updateShell();
        deliverGroupRetest();
        advanceUpdate();
        if (engine.wantsExit()) { window.Close(); return; }
        advanceIcons();
        advanceReportFiles();
        advanceBrowserTest();
        if (engine.busy()!=running) {
            busy(engine.busy());
            if (settingsOpen) showScheduleStatus();
        }
        if (running) {
            auto event=engine.progress();
            auto stage=event.get("message","Preparing scan").asString();
            auto done=event["completed"].asUInt64(),total=event["total"].asUInt64();
            auto bar=get<c::ProgressBar>(L"Bar");
            bar.IsIndeterminate(!total);
            if (total) bar.Value(100.0*done/total);
            auto seconds=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now()-started).count();
            if (total) stage+="   "+std::to_string(done)+" / "+std::to_string(total);
            get<c::TextBlock>(L"Stage").Text(label(stage+"    "+std::to_string(seconds)+" s"));
            get<c::TextBlock>(L"Item").Text(label(event["item"].asString()));
        }
        if (pending.valid() && pending.wait_for(0ms)==std::future_status::ready) {
            const bool wanted=!report && loading==requested && loadingBaseline==requestedBaseline;
            try {
                auto result=pending.get();
                if (wanted) {
                    showReportView({loading,loadingBaseline},std::move(result));
                } else {
                    std::error_code ec;
                    fs::remove(result.file,ec);
                }
            } catch (...) {
                if (wanted) reportStatus(L"The report could not be opened.");
            }
        }
        if (!requested.empty() && !report) {
            ReportKey key{requested,requestedBaseline};
            auto cached=std::ranges::find(recentReports,key,&std::pair<ReportKey,ReportView>::first);
            if (cached!=recentReports.end()) {
                auto view=std::move(cached->second);
                recentReports.erase(cached);
                showReportView(std::move(key),std::move(view));
            }
        }
        if (!requested.empty() && !pending.valid() && !report &&
            (loading!=requested || loadingBaseline!=requestedBaseline)) {
            loading=requested;
            loadingBaseline=requestedBaseline;
            if (reportDirectory.empty()) {
                auto parent=engine.storage()/L"embedded-reports";
                fs::create_directories(parent);
                reportDirectory=win::temporary_directory(parent);
            }
            auto folder=engine.storage()/"reports";
            auto file=reportDirectory/(std::to_wstring(++generated)+L".html");
            pending=std::async(std::launch::async,[folder,file,id=loading,baseline=loadingBaseline]{
                auto current=report_from_json(archive::restore(folder/id));
                if (!baseline.empty()) current.compare(archive::restore(folder/baseline));
                ReportView result{file,{}};
                write_html(result.file,current,&result.retests);
                return result;
            });
        }
        if (requested.empty() && !pending.valid()) loading.clear();
        if (initializing && initializing.Status()!=winrt::Windows::Foundation::AsyncStatus::Started) {
            auto completed=std::exchange(initializing,nullptr);
            try { completed.GetResults(); configureBrowser(); }
            catch (const winrt::hresult_error& e) { trace(to_string(e.message())); unavailable(); }
        }
        updateReportLoadingLabel();
#ifdef SITE_AUDIT_UI_SMOKE
        driveSmokeTest();
#endif
    }
#ifdef SITE_AUDIT_UI_SMOKE
    void driveSmokeTest() {
        wchar_t target[2048]{};
        auto length=GetEnvironmentVariableW(L"SITE_AUDIT_WINUI_SMOKE_TARGET",target,2048);
        if (!length || length>=2048) return;
        try {
            if (smokeStep==0 && reportReady && !baselines.empty()) {
                auto composition=window.SystemBackdrop().try_as<x::Media::MicaBackdrop>();
                if (!composition || composition.Kind()!=winrt::Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt)
                    throw std::runtime_error("Mica workspace backdrop is missing");
                if (customCaption && (!window.ExtendsContentIntoTitleBar() ||
                    get<c::Grid>(L"TitleBar").Visibility()!=shown))
                    throw std::runtime_error("Integrated title bar is missing");
                if (get<c::Grid>(L"ReportHost").Visibility()!=shown)
                    throw std::runtime_error("Report surface is missing");
                if (root.KeyboardAcceleratorPlacementMode()!=x::Input::KeyboardAcceleratorPlacementMode::Hidden ||
                    root.KeyboardAccelerators().Size()==0 ||
                    !c::ToolTipService::GetToolTip(button(L"ImportReport")))
                    throw std::runtime_error("Workspace shortcuts need control-specific hints");
                if (!reportClip || reportClip.Size().x<=0 || reportClip.Size().y<=0 ||
                    reportClip.CornerRadius().x<=0)
                    throw std::runtime_error("Report surface has no rounded clip");
                if (!get<c::TextBlock>(L"ReportStatus").Text().empty() || !get<c::TextBlock>(L"Notice").Text().empty())
                    throw std::runtime_error("Report loading remained visible after navigation");
                const auto wasCompact=compact;
                compact=false;
                showSidebar(true);
                resizeSidebar(312);
                if (get<c::Grid>(L"Side").Width()!=std::clamp(root.ActualWidth()-400,184.0,312.0))
                    throw std::runtime_error("History sidebar did not resize");
                if (!get<c::DropDownButton>(L"Mode").Flyout() ||
                    !get<c::DropDownButton>(L"SiteMenu").Flyout() ||
                    !get<c::DropDownButton>(L"ShareReport").Flyout() ||
                    !button(L"TestBrowser").IsEnabled())
                    throw std::runtime_error("Scan, site, share or browser-test controls unavailable");
                compact=true;
                showSidebar(true);
                if (get<c::Grid>(L"Main").Visibility()!=hidden ||
                    get<c::Grid>(L"Side").Visibility()!=shown ||
                    !button(L"CloseSidebar").IsEnabled())
                    throw std::runtime_error("Narrow layout does not switch to a single pane");
                showSidebar(false);
                if (get<c::Grid>(L"Main").Visibility()!=shown ||
                    get<c::Grid>(L"Side").Visibility()!=hidden)
                    throw std::runtime_error("Closing the sidebar did not restore the workspace");
                compact=wasCompact;
                showSidebar(!compact);
                trace("testing settings and baseline selection");
                smokeStep=1;
                window.AppWindow().Resize({730,680});
                openSettings();
                if (to_string(get<c::TextBlock>(L"AppVersion").Text())!="Version " SITE_AUDIT_VERSION)
                    throw std::runtime_error("Settings does not show the running version");
                combo(L"Theme").SelectedIndex(2);
                get<c::NumberBox>(L"DefaultMaxPages").Value(77);
                saveSettings();
                const auto config=profiles::settings(engine.storage());
                if (config["defaults"]["max_pages"].asUInt()!=77 ||
                    root.RequestedTheme()!=x::ElementTheme::Dark || !config["sites"].isObject())
                    throw std::runtime_error("Settings were not saved or existing profiles were lost");
                showSettings(false);
                combo(L"Baseline").SelectedIndex(1);
                trace("baseline selected");
            } else if (smokeStep==1 && reportReady && !requestedBaseline.empty()) {
                trace("testing comparison findings");
                smokeStep=2;
                probe=browser.ExecuteScriptAsync(L"!!document.querySelector('#findings')");
            } else if (smokeStep==2) {
                if (probe.Status()==winrt::Windows::Foundation::AsyncStatus::Started) return;
                if (probe.GetResults()!=L"true") throw std::runtime_error("HTML findings did not load");
                smokeStep=3;
                address().Text(hstring(target));
                engine.begin(to_string(address().Text()),0);
                if (!engine.busy()) throw std::runtime_error("WinUI scan did not start");
            } else if (smokeStep==3 && running) {
                smokeStep=4;
                engine.stop();
            } else if (smokeStep==4 && !running) {
                smokeStep=5;
                if (engine.statusText()!=L"Scan cancelled.") throw std::runtime_error("WinUI scan did not cancel");
                window.Title(L"Site Audit interactions ready");
            }
        } catch (const std::exception& e) {
            smokeStep=5;
            trace(e.what());
            window.Title(L"Site Audit interaction test failed");
        }
    }
#endif
    void run() {
        if (engine.busy()) engine.stop();
        else {
            const auto website=to_string(address().Text());
            auto options=currentScanOptions();
            // Report validation errors before proposing a browser fallback.
            scan_profiles::arguments(options,profiles::wants_browser(options));
            try {
                engine.begin(website,0,options);
                if (!engine.busy()) notice(hstring(engine.statusText()));
            } catch (const BrowserUnavailable& failure) {
                if (!profiles::wants_browser(options)) throw;
                auto body=text(label(string(failure.what())+
                    " Continue with HTTP and crawler-file checks only? Rendered text, accessibility, and browser performance will not be checked."));
                body.TextWrapping(x::TextWrapping::Wrap);
                showDialog(L"Browser checks unavailable",body,L"Continue without browser",
                    [this,website,options=std::move(options)]() mutable {
                        profiles::skip_browser(options);
                        engine.begin(website,0,std::move(options));
                        notice(engine.busy()?hstring(L"Continuing without browser checks."):hstring(engine.statusText()));
                        tick();
                    });
            }
        }
        tick();
    }
    void showSidebar(bool visible) {
        display(L"Side",visible);
        display(L"SideGrip",visible && !compact);
        display(L"CloseSidebar",visible && compact);
        display(L"Main",!(visible && compact));
        resizeSidebar(sidebarWidth);
    }
    void resizeSidebar(double width) {
        sidebarWidth=std::clamp(width,184.0,420.0);
        const auto limit=std::max(184.0,root.ActualWidth()-400);
        get<c::Grid>(L"Side").Width(compact ? std::max(0.0,root.ActualWidth()) : std::min(sidebarWidth,limit));
    }
    void saveSidebarWidth() {
        auto config=profiles::settings(engine.storage());
        config["desktop"]["sidebar_width"]=sidebarWidth;
        write_json_atomic(engine.storage()/"settings.json",config);
    }
    void layout() {
        auto narrow=root.ActualWidth()<860;
        if (narrow!=compact) { compact=narrow; showSidebar(!compact); }
        resizeSidebar(sidebarWidth);
        auto margin=root.ActualWidth()<620?10.f:18.f;
        get<c::Grid>(L"Main").Padding({margin,12,margin+4,18});
        if (customCaption) {
            auto bar=window.AppWindow().TitleBar();
            const auto context=root.XamlRoot();
            const auto scale=context?context.RasterizationScale():1.0;
            auto header=get<c::Grid>(L"TitleBar");
            header.Height(std::max(32.0,bar.Height()/scale));
            header.Padding({16+bar.LeftInset()/scale,0,8+bar.RightInset()/scale,0});
        }
    }
    void open() {
        trace("window");
        window=x::Window();
        window.Title(L"Site Audit");
        auto icon=LoadIconW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDI_SITE_AUDIT));
        if (icon) window.AppWindow().SetIcon(winrt::Microsoft::UI::GetIconIdFromIcon(icon));
        x::Media::MicaBackdrop backdrop;
        backdrop.Kind(winrt::Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
        window.SystemBackdrop(backdrop);
        trace("XAML");
        root=x::Markup::XamlReader::Load(to_hstring(workspace_xaml)).as<x::FrameworkElement>();
        trace("content");
        settings=x::Markup::XamlReader::Load(to_hstring(settings_xaml)).as<x::FrameworkElement>();
        reportView=x::Markup::XamlReader::Load(to_hstring(report_xaml)).as<x::FrameworkElement>();
        get<c::Grid>(L"SettingsHost").Children().Append(settings);
        orderScanLimits();
        get<c::Grid>(L"ReportHost").Children().Append(reportView);
        window.Content(root);
        get<c::Grid>(L"ReportSurface").SizeChanged([this](auto const& sender, x::SizeChangedEventArgs const& event) {
            guard([&]{ clipReportSurface(sender.template as<c::Grid>(), event.NewSize()); });
        });
        using namespace winrt::Windows::ApplicationModel::DataTransfer;
        root.AllowDrop(true);
        root.DragOver([this](auto&&,x::DragEventArgs const& event) {
            const auto data=event.DataView();
            if (!engine.busy() && !reportFile.valid() &&
                (data.Contains(StandardDataFormats::StorageItems()) || data.Contains(StandardDataFormats::WebLink())))
                event.AcceptedOperation(DataPackageOperation::Copy);
        });
        root.Drop([this](auto&&,x::DragEventArgs const& event) {
            const auto data=event.DataView();
            if (engine.busy() || reportFile.valid() || droppedFiles || droppedUri) return;
            if (data.Contains(StandardDataFormats::StorageItems())) droppedFiles=data.GetStorageItemsAsync();
            else if (data.Contains(StandardDataFormats::WebLink())) droppedUri=data.GetWebLinkAsync();
        });
        customCaption=winrt::Microsoft::UI::Windowing::AppWindowTitleBar::IsCustomizationSupported();
        display(L"TitleBar",customCaption);
        if (customCaption) {
            window.ExtendsContentIntoTitleBar(true);
            window.SetTitleBar(get<c::Grid>(L"TitleBar"));
        }
        const auto hwnd = winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id());
        const auto corners = DWMWCP_ROUND;
        // The compositor keeps standard maximized and snapped window behavior.
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
        captionColors();
        root.ActualThemeChanged([this](auto&&,auto&&) {
            guard([this]{captionColors();reportTheme();});
        });
        guard([this]{
            const auto config=profiles::settings(engine.storage());
            applyTheme(config["desktop"].get("theme","system").asString());
            resizeSidebar(config["desktop"].get("sidebar_width",236).asDouble());
            reportZoom=std::clamp(config["desktop"].get("report_zoom",100).asInt(),75,175);
        });
        window.AppWindow().Resize({1180,820});
        click(L"OpenSettings",[this]{ openSettings(); });
        click(L"CloseSettings",[this]{ showSettings(false); });
        click(L"SaveSettings",[this]{ saveSettings(); });
        click(L"RunScheduleNow",[this]{ engine.runSchedule(selectedSchedule()); showScheduleStatus(); });
        click(L"RecoverScan",[this]{ showSettings(false); engine.recoverScan(); });
        click(L"SaveProject",[this]{ saveProject(); });
        click(L"CopyHandoff",[this]{ copyHandoff(); });
        combo(L"ScheduledSites").SelectionChanged([this](auto&&,auto&&){ guard([this]{showScheduleStatus();}); });
        click(L"BrowseBrowser",[this]{ browseBrowser(); });
        click(L"TestBrowser",[this]{ startBrowserTest(); });
        get<c::TextBox>(L"BrowserPath").TextChanged([this](auto&&,auto&&){
            guard([this]{display(L"BrowserTestStatus",false);});
        });
        click(L"ReportsFolder",[this]{ openLocation((engine.storage()/L"reports").c_str()); });
        click(L"ReleasePage",[this]{ checkForUpdates(); });
        click(L"CancelUpdate",[this]{
            updateCancel.request_stop();
            updateReady=false;
            updateStatus(updateCheck.valid()?L"Cancelling update check…":L"Restart cancelled.",updateCheck.valid());
        });
        keyboard(winrt::Windows::System::VirtualKey::O,[this]{if (!engine.busy() && !reportFile.valid()) if (auto file=reportPicker()) importReport(*file);});
        keyboard(winrt::Windows::System::VirtualKey::N,[this]{if (!engine.busy()) {
            if (settingsOpen) showSettings(false);
            engine.choose(SIZE_MAX); historyList(); select();
        }});
        keyboard(winrt::Windows::System::VirtualKey::F,[this]{ findIssues(); });
        keyboard(winrt::Windows::System::VirtualKey::Add,[this]{ zoom(25); });
        keyboard(winrt::Windows::System::VirtualKey::Subtract,[this]{ zoom(-25); });
        keyboard(winrt::Windows::System::VirtualKey::Number0,[this]{ zoom(0); });
        click(L"Menu",[this]{
            const bool show=get<c::Grid>(L"Side").Visibility()==hidden;
            showSidebar(show);
            if (show && compact) button(L"CloseSidebar").Focus(x::FocusState::Programmatic);
        });
        click(L"CloseSidebar",[this]{
            showSidebar(false);
            button(L"Menu").Focus(x::FocusState::Programmatic);
        });
        auto grip=get<c::Primitives::Thumb>(L"SideGrip");
        grip.DragStarted([this](auto&&,auto&&){sidebarDragWidth=get<c::Grid>(L"Side").ActualWidth();});
        grip.DragDelta([this](auto&&,auto const& event){
            sidebarDragWidth+=event.HorizontalChange();
            resizeSidebar(sidebarDragWidth);
        });
        grip.DragCompleted([this](auto&&,auto&&){guard([this]{saveSidebarWidth();});});
        grip.KeyDown([this](auto&&,auto const& event){
            using Key=winrt::Windows::System::VirtualKey;
            if (event.Key()!=Key::Left && event.Key()!=Key::Right) return;
            event.Handled(true);
            const auto change=event.Key()==Key::Left?-16:16;
            guard([this,change]{
                resizeSidebar(get<c::Grid>(L"Side").ActualWidth()+change);
                saveSidebarWidth();
            });
        });
        click(L"New",[this]{ if (settingsOpen) showSettings(false); engine.choose(SIZE_MAX); historyList(); select(); });
        click(L"Run",[this]{ run(); });
        setupScanMenus();
        click(L"EditDefaults",[this]{ editScanOptions(true); });
        click(L"EditCredentials",[this]{ editCredentials(); });
        click(L"InstallationFolder",[this]{ openLocation(engine.installLocation().c_str()); });
        click(L"RestoreDefaults",[this]{
            showDialog(L"Restore scan defaults?",text(L"Saved sites and presets keep their settings."),L"Restore",[this]{
                auto config=profiles::settings(engine.storage());
                config["defaults"]=Value(Json::objectValue);
                write_json_atomic(engine.storage()/"settings.json",config);
                openSettings();
                notice(L"Scan defaults restored.");
            });
        });
        get<c::ListView>(L"SavedSites").SelectionChanged([this](auto&&,auto&&) {
            if (syncingSites || engine.busy()) return;
            guard([this]{
                auto list=get<c::ListView>(L"SavedSites");
                auto index=list.SelectedIndex();
                if (index<0 || static_cast<size_t>(index)>=savedSites.size()) return;
                const auto url=savedSites[index];
                list.SelectedIndex(-1);
                if (settingsOpen) showSettings(false);
                const auto& rows=engine.historyModel().rows();
                size_t latest=SIZE_MAX;
                for (size_t i=0;i<rows.size();++i)
                    if (rows[i].target==url && !rows[i].focused) { latest=i; break; }
                engine.choose(latest);
                historyList();
                select();
                if (latest==SIZE_MAX) address().Text(label(url));
            });
        });
        click(L"ImportReport",[this]{ if (!engine.busy() && !reportFile.valid()) if (auto file=reportPicker()) importReport(*file); });
        click(L"FindIssues",[this]{findIssues();});
        auto tools=get<c::DropDownButton>(L"ReportTools");
        c::MenuFlyout shareMenu,reportMenu;
        for (const auto& [title,command]:std::initializer_list<std::pair<const wchar_t*,const wchar_t*>>{
                {L"Copy all findings for AI",L"copy"},{L"Export Site Audit report…",L"siteaudit"},
                {L"Export HTML…",L"html"},{L"Export findings as CSV…",L"csv"},{L"Export redacted diagnostics…",L"diagnostics"},{L"Open report folder",L"reveal"}}) {
            c::MenuFlyoutItem item;
            item.Text(title);
            item.Click([this,command](auto&&,auto&&){guard([&]{reportCommand(command);});});
            if (std::wstring_view(command)==L"copy") {
                shareMenu.Opening([this,item](auto&&,auto&&) {
                    guard([&]{item.Text(requestedBaseline.empty()?L"Copy all findings for AI":L"Copy changes for AI");});
                });
            }
            if (std::wstring_view(command)==L"reveal") reportMenu.Items().Append(item);
            else shareMenu.Items().Append(item);
        }
        c::MenuFlyoutItem open;
        open.Text(L"Open in browser");
        open.Click([this](auto&&,auto&&){guard([this]{openReportInBrowser();});});
        shareMenu.Items().Append(c::MenuFlyoutSeparator());
        shareMenu.Items().Append(open);
        shareMenu.Opening([this,open](auto&&,auto&&){open.IsEnabled(report.has_value());});
        get<c::DropDownButton>(L"ShareReport").Flyout(shareMenu);
        auto reportAction=[this,&reportMenu](const wchar_t* title,auto handler) {
            c::MenuFlyoutItem item;
            item.Text(title);
            item.Click([this,handler](auto&&,auto&&){guard([this,handler]{(this->*handler)();});});
            reportMenu.Items().Append(item);
        };
        reportMenu.Items().Append(c::MenuFlyoutSeparator());
        reportAction(L"Report details", &Workspace::showReportDetails);
        reportAction(L"Scan history", &Workspace::showTrends);
        reportAction(L"Edit note…", &Workspace::editNote);
        reportAction(L"Move to Recycle Bin…", &Workspace::recycleReport);
        tools.Flyout(reportMenu);
        address().TextChanged([this](auto&&,auto&&){ guard([this]{resetOptions();}); });
        address().KeyDown([this](auto&&,auto const& event){
            if (event.Key()==winrt::Windows::System::VirtualKey::Enter && !engine.busy()) {
                event.Handled(true);
                guard([this]{run();});
            }
        });
        get<c::TextBox>(L"Search").TextChanged([this](auto&&,auto&&){guard([this]{savedSiteList();historyList();});});
        get<c::ListView>(L"History").SelectionChanged([this](auto&&,auto&&){
            if (syncing || engine.busy()) return;
            guard([this]{
                int index=get<c::ListView>(L"History").SelectedIndex();
                if (index<0 || static_cast<size_t>(index)>=visible.size() || visible[index]==SIZE_MAX ||
                    engine.historyModel().selected_index()==visible[index]) return;
                if (settingsOpen) showSettings(false);
                engine.choose(visible[index]);
                select();
            });
        });
        combo(L"Baseline").SelectionChanged([this](auto&&,auto&&) {
            if (settingBaseline) return;
            guard([this]{
                auto index=combo(L"Baseline").SelectedIndex();
                if (index<0 || static_cast<size_t>(index)>baselines.size()) return;
                auto baseline=index?baselines[index-1]:std::wstring{};
                if (requestedBaseline==baseline) return;
                requestedBaseline=std::move(baseline);
                resetReport();
                if (!pending.valid()) loading.clear();
                notice(L"");
            });
        });
        root.SizeChanged([this](auto&&,auto&&){guard([this]{ layout(); });});
        timer=x::DispatcherTimer();
        timer.Interval(200ms);
        timer.Tick([this](auto&&,auto&&){guard([this]{tick();});});
        window.Closed([this](auto&&,auto&&){timer.Stop();updateCancel.request_stop();closeBrowser();});
        trace("history");
        savedSiteList();
        historyList();
        select();
        timer.Start();
        trace("activate");
        window.Activate();
        opened=true;
        engine.attachShell(winrt::Microsoft::UI::GetWindowFromWindowId(window.AppWindow().Id()));
        engine.startupReady();
        guard([this]{ act(engine.takeAction()); });
        trace("activated");
    }
};
struct App : x::ApplicationT<App,x::Markup::IXamlMetadataProvider> {
    x::XamlTypeInfo::XamlControlsXamlMetaDataProvider metadata;
    Workspace& shell;
    explicit App(Workspace& workspace):shell(workspace) {}
    template<typename T> x::Markup::IXamlType GetXamlType(T const& type) { return metadata.GetXamlType(type); }
    auto GetXmlnsDefinitions() { return metadata.GetXmlnsDefinitions(); }
    void OnLaunched(x::LaunchActivatedEventArgs const&) {
        try {
            // XAML can query our metadata provider only after App construction.
            trace("resources");
            Resources().MergedDictionaries().Append(c::XamlControlsResources());
            shell.open();
        }
        catch (winrt::hresult_error const& e) {
            trace(std::to_string(e.code().value)+" "+to_string(e.message()));
            fwprintf(stderr,L"WinUI initialization failed: %08X %ls\n",static_cast<unsigned>(e.code().value),e.message().c_str());
            Exit();
        } catch (const std::exception& e) { trace(e.what());
            fprintf(stderr,"WinUI initialization failed: %s\n",e.what());
            Exit();
        }
    }
};
}
bool runFluent(Shell& controller) {
    trace("bootstrap");
        wchar_t file[32768];
    auto length=GetModuleFileNameW(nullptr,file,32768);
    if (!length || length>=32768) return false;
    auto path=fs::path(file).parent_path()/"Microsoft.WindowsAppRuntime.Bootstrap.dll";
    auto dll=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) { trace("DLL error "+std::to_string(GetLastError())); fprintf(stderr,"Bootstrap DLL unavailable %lu\n",GetLastError()); return false; }
    using Bootstrap=HRESULT(WINAPI*)(UINT32,PCWSTR,UINT64);
    auto init=reinterpret_cast<Bootstrap>(GetProcAddress(dll,"MddBootstrapInitialize"));
    auto result=init?init(0x00010008,nullptr,0):E_NOINTERFACE;
    if (FAILED(result)) { trace("bootstrap error "+std::to_string(result)); fprintf(stderr,"Runtime unavailable %08lX\n",result); return false; }
    trace("apartment");
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    Workspace workspace(controller);
    trace("start");
        x::Application app{nullptr};
    x::Application::Start([&](auto&&){
        try { app=winrt::make<App>(workspace); }
        catch (winrt::hresult_error const& e) { trace(to_string(e.message())); throw; }
    });
    return workspace.opened;
}
}
