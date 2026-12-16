#pragma once

#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <string>

namespace desktop {
inline std::wstring local_scan_time(const std::wstring& utc,std::uint64_t ticks=0) {
    SYSTEMTIME source{},local{};
    if (ticks) {
        const FILETIME time{static_cast<DWORD>(ticks),static_cast<DWORD>(ticks>>32)};
        if (!FileTimeToSystemTime(&time,&source)) return utc;
    } else if (swscanf_s(utc.c_str(),L"%hu-%hu-%hu %hu:%hu",&source.wYear,&source.wMonth,&source.wDay,
                         &source.wHour,&source.wMinute)!=5) return utc;
    if (!SystemTimeToTzSpecificLocalTimeEx(nullptr,&source,&local)) return utc;
    wchar_t date[128]{},time[128]{};
    if (!GetDateFormatEx(LOCALE_NAME_USER_DEFAULT,DATE_SHORTDATE,&local,nullptr,date,128,nullptr) ||
        !GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT,TIME_NOSECONDS,&local,nullptr,time,128)) return utc;
    return std::wstring(date)+L" · "+time;
}
}
