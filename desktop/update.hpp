#pragma once
#include "archive.hpp"
#include <array>
#include <sstream>
#include <regex>
#include <zlib.h>

namespace updates {
inline constexpr std::array names{"site-audit.exe","site-audit-desktop.exe","axe.min.js","axe-LICENSE","axe-SOURCE.txt","Microsoft.WindowsAppRuntime.Bootstrap.dll","resources.pri"};
inline constexpr size_t maximum_bytes=64u<<20;

inline string apply_delta(std::string_view old, std::string_view patch) {
    auto bad=[] { return std::runtime_error("Invalid Windows binary update"); };
    auto read=[&](std::string_view bytes,size_t& pos) {
        if (pos+4>bytes.size()) throw bad();
        std::uint32_t value=0;
        for (unsigned shift=0;shift<32;shift+=8)
            value|=static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[pos++]))<<shift;
        return value;
    };
    if (!patch.starts_with("SAD1")) throw bad();
    size_t cursor=4;
    const auto size=read(patch,cursor),commands=read(patch,cursor);
    if (!size || !commands || size>maximum_bytes || commands>maximum_bytes || patch.size()<=cursor)
        throw bad();
    string steps(commands,'\0');
    uLongf expanded=commands;
    if (uncompress(reinterpret_cast<Bytef*>(steps.data()),&expanded,
                   reinterpret_cast<const Bytef*>(patch.data()+cursor),static_cast<uLong>(patch.size()-cursor))!=Z_OK ||
        expanded!=commands) throw bad();
    string result;
    result.reserve(size);
    for (size_t pos=0;pos<steps.size();) {
        const auto opcode=steps[pos++];
        if (opcode!=0 && opcode!=1) throw bad();
        const auto offset=opcode==1?read(steps,pos):0;
        const auto count=read(steps,pos);
        if (!count || count>size-result.size()) throw bad();
        if (opcode==1) {
            if (offset>old.size() || count>old.size()-offset) throw bad();
            result.append(old.substr(offset,count));
        } else {
            if (count>steps.size()-pos) throw bad();
            result.append(steps,pos,count);
            pos+=count;
        }
    }
    if (result.size()!=size) throw bad();
    return result;
}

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
