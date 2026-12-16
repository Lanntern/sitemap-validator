#pragma once
#include "win_process.hpp"
#include "update.hpp"
#include "update_paths.hpp"
#include <curl/curl.h>
#include <chrono>
#include <stop_token>
#include <thread>

namespace updates {
namespace fs=std::filesystem;
inline constexpr auto maximum=maximum_bytes;
inline constexpr auto root="https://github.com/Lanntern/sitemap-validator/releases/";
inline constexpr auto feed="windows-x64.txt";
inline constexpr auto stable_feed="windows-x64.channel";
inline constexpr auto feed_root="https://raw.githubusercontent.com/Lanntern/sitemap-validator/update-feeds/";

inline size_t receive(char* data,size_t size,size_t n,void* context) noexcept {
    auto& out=*static_cast<string*>(context);
    if (!size || n>(maximum-out.size())/size) return 0;
    try { out.append(data,size*n); return size*n; } catch (...) { return 0; }
}
inline string download(const string& path,std::stop_token cancel={},bool allow_missing=false) {
    if (cancel.stop_requested()) throw std::runtime_error("Update check cancelled.");
    string result;
    std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> curl(curl_easy_init(),curl_easy_cleanup);
    auto h=curl.get();
    string address=(path==stable_feed?feed_root:root)+path;
#ifdef SITE_AUDIT_UPDATE_TEST
    char port[8]{};
    auto length=GetEnvironmentVariableA("SITE_AUDIT_UPDATE_TEST_PORT",port,sizeof port);
    if (length && length<sizeof port && string(port).find_first_not_of("0123456789")==string::npos)
        address=string("http://127.0.0.1:")+port+"/"+path;
#endif
    if (!h || curl_easy_setopt(h,CURLOPT_URL,address.c_str()) ||
        curl_easy_setopt(h,CURLOPT_PROTOCOLS_STR,
#ifdef SITE_AUDIT_UPDATE_TEST
                        "http,https"
#else
                        "https"
#endif
                        ) || curl_easy_setopt(h,CURLOPT_FOLLOWLOCATION,1L) || curl_easy_setopt(h,CURLOPT_MAXREDIRS,4L) ||
        curl_easy_setopt(h,CURLOPT_REDIR_PROTOCOLS_STR,"https") || curl_easy_setopt(h,CURLOPT_FAILONERROR,1L) ||
        curl_easy_setopt(h,CURLOPT_TIMEOUT,60L) || curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,8L) ||
        curl_easy_setopt(h,CURLOPT_NOPROGRESS,0L) ||
        curl_easy_setopt(h,CURLOPT_XFERINFOFUNCTION,+[](void* context,curl_off_t,curl_off_t,curl_off_t,curl_off_t) -> int {
            return static_cast<std::stop_token*>(context)->stop_requested()?1:0;
        }) || curl_easy_setopt(h,CURLOPT_XFERINFODATA,&cancel) ||
        curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,receive) || curl_easy_setopt(h,CURLOPT_WRITEDATA,&result)) throw std::runtime_error("Cannot configure the update download");
    const auto status=curl_easy_perform(h);
    long response=0;
    curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&response);
    if (allow_missing && response==404) return {};
    if (status!=CURLE_OK) throw std::runtime_error("Update download failed");
    return result;
}
inline void save(const fs::path& path,const string& data) {
    std::ofstream out(path,std::ios::binary);
    out.exceptions(std::ios::failbit|std::ios::badbit);
    out.write(data.data(),static_cast<std::streamsize>(data.size()));
    out.close();
}
inline bool valid(const fs::path& dir,const updates::Release& release) {
    for (size_t i=0;i<updates::names.size();++i)
        if (archive::digest(archive::bytes(dir/updates::names[i],maximum))!=release.hashes[i]) return false;
    return true;
}
inline bool stage(const fs::path& base,const fs::path& active,const std::array<unsigned,3>& installed,
                  bool sharedInstallation,std::stop_token cancel={}) {
    win::Handle lock;
    for (unsigned attempt=0;!cancel.stop_requested();++attempt) {
        lock=win::Handle(CreateFileW((base/"update.lock").c_str(),GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr));
        if (lock) break;
        if (GetLastError()!=ERROR_SHARING_VIOLATION || !cancel.stop_possible() || attempt==119)
            throw std::runtime_error("Could not open the update cache. Another update check may be running.");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (cancel.stop_requested()) return false;
    auto channel=download(stable_feed,cancel,true);
    string manifest,signature;
    if (channel.empty()) {
        manifest=download(string("latest/download/")+feed,cancel);
        signature=download(string("latest/download/")+feed+".sig",cancel);
    } else {
        const auto newline=channel.find('\n');
        size_t decoded=0;
        signature.resize(crypto_sign_BYTES);
        if (newline==string::npos || channel.size()>4224 ||
            sodium_base642bin(reinterpret_cast<unsigned char*>(signature.data()),signature.size(),
                channel.data(),newline,nullptr,&decoded,nullptr,sodium_base64_VARIANT_ORIGINAL)!=0 ||
            decoded!=signature.size()) throw std::runtime_error("Invalid Windows update channel");
        manifest=channel.substr(newline+1);
    }
    auto next=updates::verify(manifest,signature,SITE_AUDIT_KEY);
    if (next.number<=installed) return false;
    auto destination=base/("v"+next.version);
    if (fs::exists(destination/"startup-failed"))
        throw std::runtime_error("The latest update could not start. Site Audit kept the working version.");
    if (fs::is_directory(destination) && valid(destination,next)) return true;
    auto work=win::temporary_directory(base);
    try {
        save(work/feed,manifest);
        save(work/"windows-x64.txt.sig",signature);
        for (size_t i=0;i<updates::names.size();++i) {
            const auto name=updates::names[i];
            const auto directory="download/v"+next.version+"/";
            const auto source=payload_file(active,name);
            const auto output=work/name;
            bool patched=false;
            if (fs::is_regular_file(source)) {
                const auto old=archive::bytes(source,maximum);
                const auto hash=archive::digest(old);
                if (hash==next.hashes[i]) {
                    std::error_code ec;
                    if (!sharedInstallation) fs::create_hard_link(source,output,ec);
                    if (sharedInstallation || ec) fs::copy_file(source,output);
                    continue;
                }
                try {
                    const auto id="win-delta-"+std::to_string(i)+"-"+hash+".patch";
                    auto changed=updates::apply_delta(old,download(directory+id,cancel));
                    if (archive::digest(changed)==next.hashes[i]) {
                        save(output,changed);
                        patched=true;
                    }
                } catch (const std::exception&) {
                    // A missing or invalid patch falls back to this file, not the package.
                }
            }
            if (!patched) save(output,download(directory+name,cancel));
        }
        if (!valid(work,next)) throw std::runtime_error("Update integrity check failed");
        if (cancel.stop_requested()) throw std::runtime_error("Update check cancelled.");
        fs::rename(work,destination);
    } catch (...) { std::error_code ec; fs::remove_all(work,ec); throw; }
    return true;
}
}
