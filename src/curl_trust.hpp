#pragma once

#include <curl/curl.h>
#include <cstdlib>

inline void configure_system_trust(CURL* handle) {
#ifdef __APPLE__
    if (!std::getenv("SITE_AUDIT_MAC_SYSTEM_CA")) return;
    // The distributed libcurl may have been built with a Homebrew CA path.
    curl_easy_setopt(handle, CURLOPT_CAINFO, "/etc/ssl/cert.pem");
#ifdef CURLSSLOPT_NATIVE_CA
    curl_easy_setopt(handle, CURLOPT_SSL_OPTIONS, static_cast<long>(CURLSSLOPT_NATIVE_CA));
#endif
#else
    (void)handle;
#endif
}
