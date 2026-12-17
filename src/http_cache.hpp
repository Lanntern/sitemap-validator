#pragma once

#include "audit.hpp"
#include <fstream>

struct CachedResponse {
    std::filesystem::path path;
    std::optional<Response> stored;
    std::ifstream input;
    size_t body_size{};
    size_t payload_size{};
    bool compressed{};

    bool load_body();
};

CachedResponse read_cache(const Url& url, size_t limit, const HttpCache& cache);
void save_cache(const Url& url, size_t limit, const CachedResponse& entry, const Response& response);
bool update_cached_headers(Response& stored, const Response& conditional);
