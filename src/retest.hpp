#pragma once
#include "lab_metrics.hpp"
#include <string_view>

namespace retests {
inline const lab::Metric* metric(std::string_view rule) {
    constexpr std::string_view prefix="performance.";
    if (!rule.starts_with(prefix)) return nullptr;
    for (const auto& candidate:lab::metrics)
        if (rule.substr(prefix.size())==candidate.key) return &candidate;
    return nullptr;
}

inline bool axe_rule(std::string_view rule) {
    if (!rule.starts_with("a11y.")) return false;
    const auto id=rule.substr(5);
    return !id.empty() && id.size()<=80 &&
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")==std::string_view::npos;
}
}
