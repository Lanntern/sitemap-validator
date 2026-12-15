#pragma once
#include "win_process.hpp"
#include <wincred.h>
#include <memory>

namespace desktop::credentials {
struct Secret {
    const wchar_t* target;
    const wchar_t* environment;
    const wchar_t* label;
    bool api_key;
};
inline constexpr Secret search_console{L"Lanntern.SiteAudit.SearchConsole",L"SITE_AUDIT_GSC_TOKEN",L"Search Console access token",false};
inline constexpr Secret crux{L"Lanntern.SiteAudit.CrUX",L"SITE_AUDIT_CRUX_KEY",L"CrUX API key",true};
inline constexpr Secret page_speed{L"Lanntern.SiteAudit.PageSpeed",L"SITE_AUDIT_PAGESPEED_KEY",L"PageSpeed API key",true};
inline constexpr Secret all[]{search_console,crux,page_speed};

inline std::wstring read(const Secret& secret) {
    PCREDENTIALW item=nullptr;
    if (!CredReadW(secret.target,CRED_TYPE_GENERIC,0,&item)) {
        if (GetLastError()==ERROR_NOT_FOUND) return {};
        win::fail("Cannot read Windows Credential Manager");
    }
    std::unique_ptr<CREDENTIALW,decltype(&CredFree)> owned(item,CredFree);
    if (!item->CredentialBlobSize || item->CredentialBlobSize%sizeof(wchar_t)!=0)
        throw std::runtime_error("Invalid Site Audit credential.");
    const auto* begin=reinterpret_cast<const wchar_t*>(item->CredentialBlob);
    return {begin,begin+item->CredentialBlobSize/sizeof(wchar_t)};
}
inline void save(const Secret& secret,const std::wstring& value) {
    if (value.empty() || value.size()>CRED_MAX_CREDENTIAL_BLOB_SIZE/sizeof(wchar_t))
        throw std::runtime_error("The credential is empty or too long.");
    for (auto ch:value) {
        const bool api=(ch>=L'a'&&ch<=L'z') || (ch>=L'A'&&ch<=L'Z') || (ch>=L'0'&&ch<=L'9') || ch==L'-' || ch==L'_';
        if (ch<33 || ch>126 || (secret.api_key && !api))
            throw std::runtime_error("The credential contains unsupported characters.");
    }
    CREDENTIALW item{};
    item.Type=CRED_TYPE_GENERIC;
    item.TargetName=const_cast<wchar_t*>(secret.target);
    item.CredentialBlobSize=static_cast<DWORD>(value.size()*sizeof(wchar_t));
    item.CredentialBlob=reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(value.data()));
    item.Persist=CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&item,0)) win::fail("Cannot save the credential");
}
inline void remove(const Secret& secret) {
    if (!CredDeleteW(secret.target,CRED_TYPE_GENERIC,0) && GetLastError()!=ERROR_NOT_FOUND)
        win::fail("Cannot remove the credential");
}
}
