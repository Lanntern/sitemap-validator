#pragma once

#include "audit.hpp"

struct CachedResponse {
    std::filesystem::path path;
    std::optional<Response> stored;
};

CachedResponse read_cache(const Url& url, size_t limit, const HttpCache& cache);
void save_cache(const Url& url, size_t limit, const CachedResponse& entry, const Response& response);
bool update_cached_headers(Response& stored, const Response& conditional);
