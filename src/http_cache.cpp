#include "http_cache.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <zlib.h>
#include "win_process.hpp"
#ifdef _WIN32
#include <fstream>
#else
#include <unistd.h>
#endif

namespace {
constexpr size_t metadata_limit = 128 * 1024;
constexpr size_t compression_threshold = 4096;

bool supported_vary(const Response& response) {
    auto vary = response.headers.find("vary");
    if (vary == response.headers.end()) return true;
    for (const auto& value : vary->second) {
        std::istringstream input(lower(value));
        string part;
        while (std::getline(input, part, ',')) {
            auto field = trim(part);
            if (!field.empty() && field != "accept-encoding" && field != "user-agent") return false;
        }
    }
    return true;
}

bool storable(const Response& response) {
    if (response.status != 200 || !response.error.empty() || !response.redirects.empty() ||
        !supported_vary(response) || response.headers.contains("set-cookie")) return false;
    auto cache_control = response.headers.find("cache-control");
    if (cache_control != response.headers.end()) {
        for (const auto& value : cache_control->second) {
            std::istringstream input(lower(value));
            string part;
            while (std::getline(input, part, ',')) {
                auto directive = trim(std::string_view(part).substr(0, part.find('=')));
                if (directive == "no-store" || directive == "private") return false;
            }
        }
    }
    return !response.header("etag").empty() || !response.header("last-modified").empty();
}

bool safe_header(const string& header) {
    return header.size() <= 8192 && std::ranges::all_of(header, [](unsigned char ch) {
        return ch >= 32 && ch != 127;
    });
}

const std::set<string> relevant_headers{
    "cache-control", "content-encoding", "content-security-policy", "content-type", "etag",
    "last-modified", "link", "set-cookie", "vary", "x-robots-tag"
};
}

CachedResponse read_cache(const Url& url, size_t limit, const HttpCache& cache) {
    if (cache.directory.empty()) return {};
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char ch : url.absolute + "\n" + std::to_string(limit)) {
        hash ^= ch;
        hash *= 1099511628211ull;
    }
    char key[16];
    const auto [end, ignored] = std::to_chars(key, key + sizeof(key), hash, 16);
    (void)ignored;
    CachedResponse entry;
    entry.path = cache.directory / (string(key, end) + ".http");
    if (cache.refresh) return entry;
    std::ifstream input(entry.path, std::ios::binary);
    if (!input) return entry;
    string metadata;
    char ch;
    while (metadata.size() < metadata_limit && input.get(ch) && ch != '\n') metadata += ch;
    if (metadata.size() == metadata_limit || !input || ch != '\n') return entry;
    Json::CharReaderBuilder builder;
    builder["collectComments"] = false;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value value;
    string errors;
    if (!reader->parse(metadata.data(), metadata.data() + metadata.size(), &value, &errors) ||
        !value.isObject() || !value["version"].isInt() || (value["version"].asInt() != 1 && value["version"].asInt() != 2) ||
        !value["url"].isString() || value["url"].asString() != url.absolute ||
        !value["limit"].isUInt64() || value["limit"].asUInt64() != limit ||
        !value["size"].isUInt64() || value["size"].asUInt64() > limit ||
        !value["headers"].isObject() || !value["truncated"].isBool()) return entry;
    Response response;
    response.status = 200;
    response.final_url = url.absolute;
    response.truncated = value["truncated"].asBool();
    for (const auto& name : value["headers"].getMemberNames()) {
        if (!relevant_headers.contains(name) || !value["headers"][name].isArray()) continue;
        for (const auto& member : value["headers"][name]) {
            if (!member.isString() || !safe_header(member.asString())) return entry;
            response.headers[name].push_back(member.asString());
        }
    }
    if (!storable(response)) return entry;
    entry.body_size = static_cast<size_t>(value["size"].asUInt64());
    entry.compressed = value["version"].asInt() == 2;
    if (entry.compressed) {
        if (!value["payload_size"].isUInt64() || value["payload_size"].asUInt64() == 0 ||
            value["payload_size"].asUInt64() >= entry.body_size) return entry;
        entry.payload_size = static_cast<size_t>(value["payload_size"].asUInt64());
    } else {
        entry.payload_size = entry.body_size;
    }
    entry.input = std::move(input);
    entry.stored = std::move(response);
    return entry;
}

bool CachedResponse::load_body() {
    // Defer reading/decompressing until a 304. A changed response should not
    // cost a full cache read. Use the same open stream as the validator metadata.
    if (!stored || !input) return false;
    auto& body = stored->body;
    body.resize(body_size);
    bool ok = false;
    if (compressed) {
        string payload(payload_size, '\0');
        if (input.read(payload.data(), static_cast<std::streamsize>(payload.size())) &&
            input.peek() == std::char_traits<char>::eof()) {
            auto unpacked = static_cast<uLongf>(body.size());
            auto consumed = static_cast<uLong>(payload.size());
            const auto code = uncompress2(reinterpret_cast<Bytef*>(body.data()), &unpacked,
                                          reinterpret_cast<const Bytef*>(payload.data()), &consumed);
            ok = code == Z_OK && unpacked == body.size() && consumed == payload.size();
        }
    } else {
        ok = !!input.read(body.data(), static_cast<std::streamsize>(body.size())) &&
             input.peek() == std::char_traits<char>::eof();
    }
    input.close();
    if (!ok) body.clear();
    return ok;
}

void save_cache(const Url& url, size_t limit, const CachedResponse& entry, const Response& response) {
    if (entry.path.empty()) return;
    if (!storable(response) || (response.truncated && limit > 96 * 1024)) {
        // Preserve the previous validator across transient network and server errors.
        if (response.error.empty() && (response.status == 200 || response.status == 404 ||
            response.status == 410 || !response.redirects.empty())) {
            std::error_code error;
            std::filesystem::remove(entry.path, error);
        }
        return;
    }
    Value value;
    // A small fixed header or incompressible payload keeps the v1 layout.
    std::string_view payload = response.body;
    string compressed;
    if (payload.size() >= compression_threshold) {
        const auto plain = static_cast<uLong>(payload.size());
        auto bytes = compressBound(plain);
        compressed.resize(bytes);
        if (compress2(reinterpret_cast<Bytef*>(compressed.data()), &bytes,
                      reinterpret_cast<const Bytef*>(payload.data()), plain, Z_BEST_SPEED) == Z_OK &&
            bytes <= plain - plain / 8) {
            compressed.resize(bytes);
            payload = compressed;
            value["payload_size"] = static_cast<Json::UInt64>(payload.size());
        }
    }
    value["version"] = value.isMember("payload_size") ? 2 : 1;
    value["url"] = url.absolute;
    value["limit"] = static_cast<Json::UInt64>(limit);
    value["size"] = static_cast<Json::UInt64>(response.body.size());
    value["truncated"] = response.truncated;
    value["headers"] = Value(Json::objectValue);
    for (const auto& [name, values] : response.headers) {
        if (!relevant_headers.contains(name) || name == "set-cookie") continue;
        for (const auto& member : values) {
            if (!safe_header(member)) return;
            value["headers"][name].append(member);
        }
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    auto metadata = Json::writeString(writer, value);
    if (metadata.size() >= metadata_limit) return;
    metadata += '\n';
#ifdef _WIN32
    try {
        auto temporary = win::temporary_directory(entry.path.parent_path());
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
        } cleanup{temporary};
        auto staging = temporary / L"response";
        std::ofstream output(staging, std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.write(metadata.data(), metadata.size());
        output.write(payload.data(), payload.size());
        output.close();
        MoveFileExW(staging.c_str(), entry.path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } catch (const std::exception&) {
        // A cache write failure must not change the audit result.
    }
#else
    string temporary = entry.path.string() + ".XXXXXX";
    int descriptor = mkstemp(temporary.data());
    if (descriptor < 0) return;
    auto* output = fdopen(descriptor, "wb");
    if (!output) {
        close(descriptor);
        unlink(temporary.c_str());
        return;
    }
    bool written = fwrite(metadata.data(), 1, metadata.size(), output) == metadata.size() &&
                   fwrite(payload.data(), 1, payload.size(), output) == payload.size();
    if (fclose(output) != 0) written = false;
    if (!written || rename(temporary.c_str(), entry.path.c_str()) != 0) unlink(temporary.c_str());
#endif
}

bool update_cached_headers(Response& stored, const Response& conditional) {
    bool changed = false;
    for (const auto& [name, values] : conditional.headers) {
        if (!relevant_headers.contains(name)) continue;
        auto found = stored.headers.find(name);
        if (found != stored.headers.end() && found->second == values) continue;
        stored.headers[name] = values;
        changed = true;
    }
    return changed;
}
