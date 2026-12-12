#pragma once

#include <optional>
#include <string>
#include <vector>

struct RobotsRule {
    std::string pattern;
    unsigned line;
    bool allow;
};

std::vector<RobotsRule> crawler_rules(const std::string& body, const std::string& agent = "googlebot");
std::optional<RobotsRule> blocking_rule(const std::vector<RobotsRule>& rules, const std::string& path);
