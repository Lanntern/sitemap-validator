#pragma once

#include <optional>
#include <string>
#include <vector>

struct RobotsRule {
    std::string pattern;
    unsigned line;
    bool allow;
};

class RobotsRules {
    std::vector<RobotsRule> entries;
    friend RobotsRules crawler_rules(const std::string&, const std::string&);
    friend std::optional<RobotsRule> blocking_rule(const RobotsRules&, const std::string&);
};

RobotsRules crawler_rules(const std::string& body, const std::string& agent = "googlebot");
std::optional<RobotsRule> blocking_rule(const RobotsRules& rules, const std::string& path);
