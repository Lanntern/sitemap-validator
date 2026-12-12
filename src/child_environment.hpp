#pragma once

#ifndef _WIN32
#include <string_view>
#include <vector>

extern char** environ;

inline std::vector<char*> child_environment() {
    std::vector<char*> result;
    for (auto item = environ; item && *item; ++item) {
        const std::string_view value(*item);
        if (!value.starts_with("SITE_AUDIT_GSC_TOKEN=") && !value.starts_with("SITE_AUDIT_CRUX_KEY=") &&
            !value.starts_with("SITE_AUDIT_PAGESPEED_KEY="))
            result.push_back(*item);
    }
    result.push_back(nullptr);
    return result;
}
#endif
