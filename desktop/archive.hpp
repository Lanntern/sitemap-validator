#pragma once
#include "audit.hpp"
#include <sodium.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace archive {
namespace fs = std::filesystem;
constexpr size_t limit = 256u << 20;
inline string bytes(const fs::path& file, size_t maximum) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() < 0 || static_cast<size_t>(in.tellg()) > maximum)
        throw std::runtime_error("Missing or oversized report data");
    string data(static_cast<size_t>(in.tellg()), '\0');
    in.seekg(0);
    if (!in.read(data.data(), static_cast<std::streamsize>(data.size())))
        throw std::runtime_error("Cannot read report data");
    return data;
}
inline string digest(std::string_view data) {
    unsigned char hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(hash, reinterpret_cast<const unsigned char*>(data.data()), data.size());
    char hex[65];
    return sodium_bin2hex(hex, sizeof hex, hash, sizeof hash);
}
inline Value restore(const fs::path& folder) {
    if (!fs::exists(folder / "archive.json")) return read_json(folder / "report.json");
    if (fs::file_size(folder / "archive.json") > (8u << 20)) throw std::runtime_error("Oversized scan index");
    const auto manifest = read_json(folder / "archive.json");
    const auto& chunks = manifest["chunks"];
    if (manifest["version"] != 1 || !chunks.isArray() || chunks.empty() || chunks.size() > 65536)
        throw std::runtime_error("Invalid scan index");
    string data;
    for (const auto& entry : chunks) {
        const auto key = entry.asString();
        if (key.size()!=64 || key.find_first_not_of("0123456789abcdef")!=string::npos)
            throw std::runtime_error("Invalid scan chunk identifier");
        auto part = bytes(folder / "chunks" / key, 65536);
        if (data.size()+part.size()>limit || digest(part)!=key) throw std::runtime_error("Damaged scan chunk");
        data += part;
    }
    if (digest(data)!=manifest["digest"].asString()) throw std::runtime_error("Damaged scan archive");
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
inline void seal(const fs::path& folder, const fs::path& previous) {
    const auto source = folder / "report.json";
    const auto data = bytes(source,limit);
    const auto store = folder / "chunks";
    fs::create_directory(store);
    Value manifest;
    manifest["version"]=1;
    manifest["digest"]=digest(data);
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
            if (!previous.empty()) {
                std::error_code ec;
                auto old=previous/"chunks"/key;
                if (fs::is_regular_file(fs::symlink_status(old,ec)) && fs::file_size(old,ec)==size) {
                    fs::create_hard_link(old,dest,ec);
                    if (!ec && bytes(dest,65536)!=part) fs::remove(dest);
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
    fs::remove(source);
}
}
