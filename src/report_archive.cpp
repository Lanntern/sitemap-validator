#include "report_archive.hpp"
#include <fstream>
#include <limits>
#include <memory>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif

namespace archive {
string bytes(const fs::path& file, size_t maximum) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() < 0 || static_cast<size_t>(in.tellg()) > maximum)
        throw std::runtime_error("Missing or oversized report data");
    string data(static_cast<size_t>(in.tellg()), '\0');
    in.seekg(0);
    if (!in.read(data.data(), static_cast<std::streamsize>(data.size())))
        throw std::runtime_error("Cannot read report data");
    return data;
}
string digest(std::string_view data) {
    unsigned char hash[32];
    const auto* input=reinterpret_cast<const unsigned char*>(data.data());
#ifdef _WIN32
    static const auto algorithm=[] {
        BCRYPT_ALG_HANDLE handle=nullptr;
        if (BCryptOpenAlgorithmProvider(&handle,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)
            throw std::runtime_error("Cannot initialize SHA-256");
        return handle;
    }();
    if (data.size()>std::numeric_limits<ULONG>::max() ||
        BCryptHash(algorithm,nullptr,0,const_cast<PUCHAR>(input),static_cast<ULONG>(data.size()),hash,sizeof hash)<0)
        throw std::runtime_error("Cannot calculate report digest");
#elif defined(__APPLE__)
    if (data.size()>std::numeric_limits<CC_LONG>::max() ||
        !CC_SHA256(input,static_cast<CC_LONG>(data.size()),hash))
        throw std::runtime_error("Cannot calculate report digest");
#else
    if (!SHA256(input,data.size(),hash)) throw std::runtime_error("Cannot calculate report digest");
#endif
    constexpr auto alphabet="0123456789abcdef";
    string hex;
    hex.reserve(sizeof hash*2);
    for (auto byte:hash) { hex+=alphabet[byte>>4]; hex+=alphabet[byte&15]; }
    return hex;
}

string restore_bytes(const fs::path& folder) {
    const auto index=folder/"archive.json";
    if (!fs::exists(index)) return bytes(folder/"report.json",limit);
    if (fs::file_size(index)>(8u<<20)) throw std::runtime_error("Oversized scan index");
    const auto manifest=read_json(index);
    const auto& chunks=manifest["chunks"];
    if (manifest["version"]!=1 || !chunks.isArray() || chunks.empty() || chunks.size()>100000)
        throw std::runtime_error("Invalid scan index");
    const bool legacy_mac=!manifest.isMember("digest") && manifest["snapshot"].isObject() && manifest["size"].isUInt64();
    const auto store=folder/(legacy_mac?"Chunks":"chunks");
    string data;
    for (const auto& entry:chunks) {
        const auto key=entry.asString();
        if (key.size()!=64 || key.find_first_not_of("0123456789abcdef")!=string::npos)
            throw std::runtime_error("Invalid scan chunk identifier");
        const auto file=store/key;
        if (!fs::is_regular_file(fs::symlink_status(file))) throw std::runtime_error("Missing scan chunk");
        auto part=bytes(file,65536);
        if (part.empty() || data.size()+part.size()>limit || digest(part)!=key)
            throw std::runtime_error("Damaged scan chunk");
        data+=part;
    }
    const auto expected=manifest[legacy_mac?"contentDigest":"digest"];
    if ((legacy_mac && data.size()!=manifest["size"].asUInt64()) ||
        ((!legacy_mac || !expected.isNull()) && (!expected.isString() || digest(data)!=expected.asString())))
        throw std::runtime_error("Damaged scan archive");
    return data;
}

Value restore(const fs::path& folder) {
    const auto data=restore_bytes(folder);
    Json::CharReaderBuilder builder;
    builder["rejectDupKeys"]=true;
    builder["failIfExtra"]=true;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value value;
    string errors;
    if (!reader->parse(data.data(),data.data()+data.size(),&value,&errors))
        throw std::runtime_error("Invalid archived report");
    return value;
}

// Every scan owns its links. Removing an older scan never breaks its successors.
void seal(const fs::path& folder,const std::vector<fs::path>& previous,const Value& snapshot) {
    const auto source = folder / "report.json";
    const auto data = bytes(source,limit);
    const auto store = folder / "chunks";
    if (data.empty() || fs::exists(folder/"archive.json") || !fs::create_directory(store))
        throw std::runtime_error("Cannot create report archive");
    bool committed=false;
    struct Cleanup {
        const fs::path& store;
        const bool& committed;
        ~Cleanup() { if (!committed) { std::error_code ec; fs::remove_all(store,ec); } }
    } cleanup{store,committed};
    Value manifest;
    manifest["version"]=1;
    manifest["digest"]=digest(data);
    manifest["size"]=Json::UInt64(data.size());
    if (!snapshot.isNull()) manifest["snapshot"]=snapshot;
    size_t start=0;
    uint64_t rolling=0;
    for (size_t i=0;i<data.size();++i) {
        rolling=(rolling<<1) + (static_cast<unsigned char>(data[i])+1ULL)*0x9e3779b97f4a7c15ULL;
        const auto size=i-start+1;
        if (i+1<data.size() && size<65536 && (size<4096 || (rolling&8191)!=0)) continue;
        const auto part=std::string_view(data).substr(start,size);
        auto key=digest(part);
        manifest["chunks"].append(key);
        auto dest=store/key;
        if (!fs::exists(dest)) {
            for (const auto& peer:previous) {
                std::error_code ec;
                auto old=peer/"chunks"/key;
                if (fs::is_regular_file(fs::symlink_status(old,ec)) && fs::file_size(old,ec)==size) {
                    fs::create_hard_link(old,dest,ec);
                    if (!ec && bytes(dest,65536)==part) break;
                    if (!ec) fs::remove(dest);
                }
            }
            if (!fs::exists(dest)) {
                std::ofstream out(dest,std::ios::binary);
                out.exceptions(std::ios::badbit|std::ios::failbit);
                out.write(part.data(),static_cast<std::streamsize>(part.size()));
                out.close();
            }
        }
        start=i+1;
        rolling=0;
    }
    write_json_atomic(folder/"archive.json",manifest);
    committed=true;
    std::error_code ec;
    fs::remove(source,ec);
}
}
