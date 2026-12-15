#pragma once
#include "model.hpp"
#include "audit.hpp"
#include <set>

namespace desktop {
// UI thread only. Win32 continues to host timers, the job object and notifications.
struct Shell {
    virtual const History& historyModel() const = 0;
    virtual void choose(size_t) = 0;
    virtual bool busy() const = 0;
    virtual std::wstring statusText() const = 0;
    virtual Value progress() = 0;
    virtual std::filesystem::path storage() const = 0;
    virtual void begin(string,int) = 0;
    virtual void stop() = 0;
    virtual void view(bool) = 0;
    virtual void startupReady() = 0;
    virtual void configureSchedules(bool enabled) = 0;
    virtual std::wstring scheduleStatus(const string& target) = 0;
    virtual void retest(const string& rule, const std::set<string>& urls) = 0;
    virtual ~Shell() = default;
};
bool runFluent(Shell& controller);
}
