#pragma once
#include "archive.hpp"
#include <array>
#include <sstream>
#include <regex>

namespace updates {
inline constexpr std::array names{"site-audit.exe","site-audit-desktop.exe","axe.min.js","axe-LICENSE","axe-SOURCE.txt","Microsoft.WindowsAppRuntime.Bootstrap.dll","resources.pri"};
struct Release {
    string version;
    std::array<unsigned,3> number{};
    std::array<string,names.size()> hashes;
};
inline auto number(const string& version) {
    std::smatch m;
    if (!std::regex_match(version,m,std::regex(R"(([0-9]{1,6})\.([0-9]{1,6})\.([0-9]{1,6}))")))
        throw std::runtime_error("Invalid release version");
    return std::array<unsigned,3>{static_cast<unsigned>(std::stoul(m[1].str())),
        static_cast<unsigned>(std::stoul(m[2].str())),static_cast<unsigned>(std::stoul(m[3].str()))};
}
inline Release verify(const string& payload,const string& signature,const string& key) {
    unsigned char pk[crypto_sign_PUBLICKEYBYTES];
    size_t length=0;
    if (signature.size()!=crypto_sign_BYTES || payload.size()>4096 ||
        sodium_base642bin(pk,sizeof pk,key.data(),key.size(),nullptr,&length,nullptr,sodium_base64_VARIANT_ORIGINAL)!=0 ||
        length!=sizeof pk || crypto_sign_verify_detached(reinterpret_cast<const unsigned char*>(signature.data()),
            reinterpret_cast<const unsigned char*>(payload.data()),payload.size(),pk)!=0)
        throw std::runtime_error("Invalid Windows release signature");
    std::istringstream input(payload);
    Release r;
    string name;
    if (!(input>>name>>r.version) || name!="site-audit-windows-x64-v1") throw std::runtime_error("Invalid release");
    r.number=number(r.version);
    for (size_t i=0;i<names.size();++i) {
        auto& hash=r.hashes[i];
        if (!(input>>name>>hash) || name!=names[i] || hash.size()!=64 ||
            hash.find_first_not_of("0123456789abcdef")!=string::npos) throw std::runtime_error("Invalid package");
    }
    if (input>>name) throw std::runtime_error("Unexpected package entry");
    return r;
}
}
