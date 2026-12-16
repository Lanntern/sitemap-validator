#pragma once
#include "win_process.hpp"
#include <shlobj.h>
#include <memory>

namespace updates {
inline constexpr wchar_t runtime_folder[]=L"Runtime";

inline bool installed_runtime(const std::filesystem::path& directory) {
    return directory.filename()==runtime_folder &&
        std::filesystem::is_regular_file(directory.parent_path()/"installed-mode.txt");
}

// Signed feeds keep their existing asset names so older launchers can update.
inline std::filesystem::path payload_file(const std::filesystem::path& directory,std::string_view name) {
    if (installed_runtime(directory)) {
        if (name=="site-audit.exe") return directory/L"Site Audit CLI.exe";
        if (name=="site-audit-desktop.exe") return directory/L"Site Audit Desktop.exe";
    }
    return directory/name;
}

inline std::filesystem::path user_data() {
    wchar_t custom[32768]{};
    auto length=GetEnvironmentVariableW(L"SITE_AUDIT_DATA_DIR",custom,32768);
    if (length && length<32768) return std::filesystem::absolute(custom);
    PWSTR local=nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&local)))
        throw std::runtime_error("Cannot find Local AppData");
    std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(local,CoTaskMemFree);
    return std::filesystem::path(local)/L"Site Audit";
}

inline bool may_use_installed_overlay() {
#ifdef SITE_AUDIT_UPDATE_TEST
    if (GetEnvironmentVariableA("SITE_AUDIT_UPDATE_TEST_PORT",nullptr,0)) return true;
#endif
    // An elevated process must never load binaries or DLLs from a standard user's cache.
    HANDLE raw=nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&raw)) return false;
    win::Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD count=0;
    return GetTokenInformation(token.get(),TokenElevation,&elevation,sizeof elevation,&count) &&
           !elevation.TokenIsElevated;
}
}
