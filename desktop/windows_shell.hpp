#pragma once
#include "win_process.hpp"
#include <shobjidl.h>
#include <optional>

namespace desktop::system_ui {
inline constexpr wchar_t app_id[]=L"Lanntern.SiteAudit";
inline constexpr UINT tray_message=WM_APP+10;

struct Action {
    enum class Kind { none, new_scan, settings, last, recover, report, open_url, import_report } kind=Kind::none;
    std::wstring value;
};

Action parse_action(std::wstring_view argument);
std::filesystem::path launch_path(const std::filesystem::path& directory);
void jump_list(const std::filesystem::path& launcher,bool can_recover);
bool toast(const std::wstring& text,const std::wstring& report_key);

class Tray {
    HWND owner=nullptr;
    bool added=false;
public:
    bool show(HWND window);
    void hide();
    void explorer_restarted() { added=false; }
    ~Tray() { hide(); }
};
}
