#include "text_ops.hpp"
#include "audit.hpp"
#include "curl_trust.hpp"
#include "http_cache.hpp"

#include <mutex>
#include <curl/curl.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

string trim(std::string_view text) {
    constexpr std::string_view whitespace = " \t\r\n";
    auto first = text.find_first_not_of(whitespace);
    if (first == text.npos) return {};
    return string(text.substr(first, text.find_last_not_of(whitespace) - first + 1));
}

string lower(string text) {
    text_ops::lowercase(text);
    return text;
}

std::optional<Url> parse_url(const string& raw, const string& base) {
    if (!text_ops::valid_url_bytes(raw)) return std::nullopt;
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
    if (!url) throw std::runtime_error("Cannot allocate URL parser");
    if (!base.empty() && curl_url_set(url.get(), CURLUPART_URL, base.c_str(), 0)) return std::nullopt;
    if (curl_url_set(url.get(), CURLUPART_URL, raw.c_str(), CURLU_DISALLOW_USER)) return std::nullopt;
    auto part = [&](CURLUPart key, unsigned flags = 0) {
        char* value = nullptr;
        curl_url_get(url.get(), key, &value, flags);
        std::unique_ptr<char, decltype(&curl_free)> owned(value, curl_free);
        return value ? string(value) : string();
    };
    const auto scheme = lower(part(CURLUPART_SCHEME));
    const auto host = lower(part(CURLUPART_HOST));
    if ((scheme != "http" && scheme != "https") || host.empty()) return std::nullopt;
    const auto port = part(CURLUPART_PORT, CURLU_NO_DEFAULT_PORT);
    string origin = scheme + "://" + host + (port.empty() ? "" : ":" + port);
    auto path = part(CURLUPART_PATH);
    auto query = part(CURLUPART_QUERY);
    bool fragment = raw.find('#') != string::npos;
    return Url{origin + path + (query.empty() ? "" : "?" + query), origin, path, query, fragment};
}

string Response::header(const string& key) const {
    auto entry = headers.find(key);
    return entry == headers.end() ? string() : entry->second.front();
}

namespace {
struct Transfer {
    Response& response;
    size_t limit;
};

size_t body_callback(char* buffer, size_t size, size_t count, void* opaque) noexcept {
    auto& transfer = *static_cast<Transfer*>(opaque);
    const auto bytes = size * count;
    auto& response = transfer.response;
    try {
        auto accepted = std::min(bytes, transfer.limit - response.body.size());
        response.body.append(buffer, accepted);
        response.truncated = accepted < bytes;
        return response.truncated ? 0 : bytes;
    } catch (...) {
        return 0;
    }
}

size_t header_callback(char* buffer, size_t size, size_t count, void* opaque) noexcept {
    auto& response = *static_cast<Response*>(opaque);
    const std::string_view line(buffer, size * count);
    try {
        if (line.starts_with("HTTP/")) response.headers.clear();
        else if (auto pos = line.find(':'); pos != line.npos) {
            response.headers[lower(trim(line.substr(0, pos)))].push_back(trim(line.substr(pos + 1)));
        }
        return line.size();
    } catch (...) {
        return 0;
    }
}

using CurlHandle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

Response fetch_with_handle(const CurlHandle& handle, const Url& url, const std::set<string>& origins, unsigned timeout,
                           size_t limit, const HttpCache& cache, long ip_family, const string& user_agent,
                           const Response* validate) {
    if (!handle) throw std::runtime_error("Cannot allocate HTTP client");
    // Reset transfer callbacks, headers and request options while retaining libcurl's connection cache.
    curl_easy_reset(handle.get());
    Response response;
    std::set<string> visited;
    Url next = url;
    configure_system_trust(handle.get());
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(timeout);

    auto entry = origins.contains(url.origin) && !validate ? read_cache(url, limit, cache) : CachedResponse{};
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> validators(nullptr, curl_slist_free_all);
    const Response* stored = validate ? validate : entry.stored ? &*entry.stored : nullptr;
    if (stored) {
        auto tag = stored->header("etag");
        auto last_modified = stored->header("last-modified");
        auto value = std::string_view(tag);
        if (value.starts_with("W/")) value.remove_prefix(2);
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"' &&
            std::ranges::all_of(value.substr(1, value.size() - 2), [](unsigned char ch) {
                return ch >= 33 && ch != 34 && ch != 127;
            })) {
            validators.reset(curl_slist_append(nullptr, ("If-None-Match: " + tag).c_str()));
        } else if (!last_modified.empty() && last_modified.find_first_of("\r\n") == string::npos &&
                   curl_getdate(last_modified.c_str(), nullptr) != -1) {
            validators.reset(curl_slist_append(nullptr, ("If-Modified-Since: " + last_modified).c_str()));
        }
    }

    for (;;) {
        response.final_url = next.absolute;
        if (!origins.contains(next.origin)) {
            response.error = "Origin outside audit scope";
            return response;
        }
        if (!visited.insert(next.absolute).second || visited.size() > 10) {
            response.error = "Redirect loop or hop limit reached";
            return response;
        }
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            end - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            response.error = "Request timed out";
            return response;
        }
        response.status = 0;
        response.headers.clear();
        response.body.clear();
        response.truncated = false;
        Transfer transfer{response, limit};
        curl_easy_setopt(handle.get(), CURLOPT_URL, next.absolute.c_str());
        curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(handle.get(), CURLOPT_USERAGENT, user_agent.empty() ? "site-audit/0.1" : user_agent.c_str());
        curl_easy_setopt(handle.get(), CURLOPT_IPRESOLVE, ip_family);
        curl_easy_setopt(handle.get(), CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(remaining));
        curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, response.redirects.empty() ? validators.get() : nullptr);
        curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, body_callback);
        curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &transfer);
        curl_easy_setopt(handle.get(), CURLOPT_HEADERFUNCTION, header_callback);
        curl_easy_setopt(handle.get(), CURLOPT_HEADERDATA, &response);
        auto result = curl_easy_perform(handle.get());
        double seconds=0;
        if (curl_easy_getinfo(handle.get(),CURLINFO_TOTAL_TIME,&seconds)==CURLE_OK)
            response.total_ms+=seconds*1000;
        response.transport_code = result;
        char* peer = nullptr;
        if (curl_easy_getinfo(handle.get(), CURLINFO_PRIMARY_IP, &peer) == CURLE_OK && peer)
            response.peer_ip = peer;
        curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &response.status);
        if (result != CURLE_OK && !(result == CURLE_WRITE_ERROR && response.truncated)) {
            response.error = curl_easy_strerror(result);
            return response;
        }
        if (response.status == 304 && response.redirects.empty() && validators && entry.stored && !validate) {
            if (!entry.load_body()) {
                // A missing or corrupt cached payload cannot stand in for HTTP 200.
                // Retry unconditionally, once, within the original time limit.
                validators.reset();
                visited.erase(next.absolute);
                continue;
            }
            const auto total_ms = response.total_ms;
            const bool headers_changed = update_cached_headers(*entry.stored, response);
            auto peer_ip = std::move(response.peer_ip);
            response = std::move(*entry.stored);
            response.peer_ip = std::move(peer_ip);
            response.revalidated = true;
            response.total_ms = total_ms;
            if (headers_changed) save_cache(url, limit, entry, response);
            return response;
        }
        // On Windows an open stream can prevent replacing the cache file.
        if (entry.input.is_open()) entry.input.close();
        auto redirect = response.header("location");
        if ((response.status != 301 && response.status != 302 && response.status != 303 &&
             response.status != 307 && response.status != 308) || redirect.empty()) {
            save_cache(url, limit, entry, response);
            return response;
        }
        auto destination = parse_url(redirect, next.absolute);
        if (!destination) {
            response.error = "Invalid redirect Location";
            return response;
        }
        response.redirect_statuses.push_back(response.status);
        response.redirects.push_back(destination->absolute);
        if (!entry.path.empty()) {
            std::error_code ignored;
            std::filesystem::remove(entry.path, ignored);
            entry.path.clear();
        }
        next = *destination;
    }
}

}

Response fetch(const Url& url, const std::set<string>& origins, unsigned timeout, size_t limit,
               const HttpCache& cache, long ip_family, const string& user_agent, const Response* validate) {
    const CurlHandle handle(curl_easy_init(), curl_easy_cleanup);
    return fetch_with_handle(handle, url, origins, timeout, limit, cache, ip_family, user_agent, validate);
}

string gunzip(const string& input, size_t limit) {
    z_stream stream{};
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) throw std::runtime_error("Cannot initialize gzip");
    struct Cleanup {
        z_stream& stream;
        ~Cleanup() { inflateEnd(&stream); }
    } cleanup{stream};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    std::array<char, 32768> buffer{};
    string result;
    for (;;) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        const int status = inflate(&stream, Z_NO_FLUSH);
        const auto bytes = buffer.size() - stream.avail_out;
        if (bytes > limit - result.size()) throw std::runtime_error("Uncompressed sitemap exceeds 50 MiB");
        result.append(buffer.data(), bytes);
        if (status == Z_STREAM_END) {
            if (stream.avail_in == 0) return result;
            if (inflateReset(&stream) != Z_OK) throw std::runtime_error("Invalid gzip member");
        } else if (status != Z_OK) {
            throw std::runtime_error("Invalid or truncated gzip");
        }
    }
}

Value response_evidence(const Response& response) {
    Value value(Json::objectValue);
    value["status"] = static_cast<Json::Int64>(response.status);
    value["final_url"] = response.final_url;
    if (response.revalidated) {
        value["http_status"] = 304;
        value["revalidated"] = true;
    }
    value["content_type"] = response.header("content-type");
    if (!response.peer_ip.empty()) value["peer_ip"] = response.peer_ip;
    if (!response.error.empty() && response.transport_code) value["transport_code"] = static_cast<Json::Int64>(response.transport_code);
    Value headers(Json::objectValue);
    for (const auto* key : {"last-modified", "etag", "content-encoding", "x-robots-tag", "link",
                            "content-security-policy", "cache-control"}) {
        if (auto match = response.headers.find(key); match != response.headers.end()) {
            headers[key] = Value(Json::arrayValue);
            for (const auto& member : match->second) headers[key].append(member);
        }
    }
    value["headers"] = std::move(headers);
    value["redirects"] = Value(Json::arrayValue);
    for (const auto& hop : response.redirects) value["redirects"].append(hop);
    if (!response.redirect_statuses.empty()) {
        value["redirect_statuses"] = Value(Json::arrayValue);
        for (auto status : response.redirect_statuses) value["redirect_statuses"].append(static_cast<Json::Int64>(status));
    }
    if (!response.error.empty()) value["error"] = response.error;
    return value;
}


struct FetchSession::State {
    std::vector<CurlHandle> handles;
};

FetchSession::FetchSession() : state_(std::make_unique<State>()) {}
FetchSession::~FetchSession() = default;

std::vector<Response> FetchSession::batch(const std::vector<Url>& urls, const std::set<string>& origins,
                                           unsigned timeout, size_t limit, unsigned jobs, bool retain_body,
                                           const HttpCache& cache, const std::function<void(size_t)>& progress) {
    std::vector<Response> results(urls.size());
    const auto workers_count = std::min<size_t>(jobs, urls.size());
    auto& handles = state_->handles;
    while (handles.size() < workers_count) handles.emplace_back(curl_easy_init(), curl_easy_cleanup);
    std::atomic_size_t position{workers_count};
    std::mutex progress_lock;
    size_t completed = 0;
    auto worker = [&](size_t i) {
        const auto& handle = handles[i];
        // Reserve one URL per handle before threads start, so a quickly
        // scheduled worker cannot take another handle's first request.
        for (size_t index = i; index < urls.size(); index = position++) {
            try {
                results[index] = fetch_with_handle(handle, urls[index], origins, timeout, limit, cache, 0, {}, nullptr);
                if (!retain_body) string().swap(results[index].body);
            } catch (const std::exception& error) {
                results[index].error = error.what();
            }
            if (progress) {
                std::lock_guard lock(progress_lock);
                progress(++completed);
            }
        }
    };
    if (workers_count == 1) {
        // A narrow crawl frontier is frequently just one page. Run it on
        // the calling thread instead of creating and joining a new thread.
        worker(0);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(workers_count);
        struct JoinWorkers {
            std::vector<std::thread>& workers;
            ~JoinWorkers() {
                for (auto& worker : workers) worker.join();
            }
        } join{workers};
        for (size_t i = 0; i < workers_count; ++i) workers.emplace_back(worker, i);
    }
    return results;
}

std::vector<Response> fetch_batch(const std::vector<Url>& urls, const std::set<string>& origins,
                                  unsigned timeout, size_t limit, unsigned jobs, bool retain_body, const HttpCache& cache,
                                  const std::function<void(size_t)>& progress) {
    return FetchSession().batch(urls, origins, timeout, limit, jobs, retain_body, cache, progress);
}
