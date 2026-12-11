#pragma once

#ifndef _WIN32
#include <string_view>
#include <vector>

extern char** environ;

inline std::vector<char*> child_environment() {
    std::vector<char*> result;
    for (auto item = environ; item && *item; ++item) {
        if (!std::string_view(*item).starts_with("SITE_AUDIT_GSC_TOKEN=")) result.push_back(*item);
    }
    result.push_back(nullptr);
    return result;
}
#endif
