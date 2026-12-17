#pragma once
#include "model.hpp"
#include "windows_shell.hpp"
#include "audit.hpp"
#include <set>
#include <future>
#include <stop_token>

namespace desktop {
struct BrowserUnavailable : std::runtime_error { using std::runtime_error::runtime_error; };
// UI thread only. Win32 continues to host timers, the job object and notifications.
struct Shell {
    virtual const History& historyModel() const = 0;
    virtual void choose(size_t) = 0;
    virtual void refreshHistory(const std::wstring&) = 0;
    virtual bool busy() const = 0;
    virtual std::wstring statusText() const = 0;
    virtual Value progress() = 0;
    virtual std::filesystem::path storage() const = 0;
    virtual std::filesystem::path installLocation() const = 0;
    virtual std::future<string> testBrowser(const string& path) const = 0;
    virtual void begin(string,int,Value options={}) = 0;
    virtual void stop() = 0;
    virtual void view(bool) = 0;
    virtual void startupReady() = 0;
    virtual void attachShell(HWND handle) = 0;
    virtual void refreshTray() = 0;
    virtual void updateShell() = 0;
    virtual bool wantsExit() const = 0;
    virtual bool hasRecovery() const = 0;
    virtual void recoverScan() = 0;
    virtual void runSchedule(const string& target) = 0;
    virtual system_ui::Action takeAction() = 0;
    virtual void reportFor(const std::wstring& key) = 0;
    virtual std::future<bool> checkForUpdates(std::stop_token) = 0;
    virtual void restartAfterUpdate() = 0;
    virtual void configureSchedules(bool enabled) = 0;
    virtual std::wstring scheduleStatus(const string& target) = 0;
    virtual void retest(const string& rule, const std::set<string>& urls) = 0;
    virtual void retestGroup(string id,const string& rule,const std::set<string>& urls,bool sample) = 0;
    virtual Value takeGroupRetest() = 0;
    virtual ~Shell() = default;
};
bool runFluent(Shell& controller);
}
