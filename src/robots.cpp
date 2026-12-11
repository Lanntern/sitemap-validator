#include "audit.hpp"
#include "robots.hpp"

#include <algorithm>
#include <sstream>

namespace {
int hex_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + ch - 'a';
    if (ch >= 'A' && ch <= 'F') return 10 + ch - 'A';
    return -1;
}

bool unreserved(unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_' || ch == '~';
}

string normalize(std::string_view input) {
    constexpr auto hex = "0123456789ABCDEF";
    string result;
    for (size_t i = 0; i < input.size(); ++i) {
        auto ch = static_cast<unsigned char>(input[i]);
        if (ch == '%' && i + 2 < input.size()) {
            int high = hex_value(input[i + 1]), low = hex_value(input[i + 2]);
            if (high >= 0 && low >= 0) {
                ch = static_cast<unsigned char>(high * 16 + low);
                if (unreserved(ch)) result += static_cast<char>(ch);
                else {
                    result += '%';
                    result += hex[high];
                    result += hex[low];
                }
                i += 2;
                continue;
            }
        }
        if (ch > 127) {
            result += '%';
            result += hex[ch >> 4];
            result += hex[ch & 15];
        } else {
            result += static_cast<char>(ch);
        }
    }
    return result;
}

bool matches(std::string_view path, std::string_view pattern) {
    const bool anchored = pattern.ends_with('$');
    if (anchored) pattern.remove_suffix(1);
    auto star = pattern.find('*');
    if (star == pattern.npos) return anchored ? path == pattern : path.starts_with(pattern);
    if (!path.starts_with(pattern.substr(0, star))) return false;
    path.remove_prefix(star);
    pattern.remove_prefix(star + 1);
    while ((star = pattern.find('*')) != pattern.npos) {
        auto segment = pattern.substr(0, star);
        auto at = path.find(segment);
        if (at == path.npos) return false;
        path.remove_prefix(at + segment.size());
        pattern.remove_prefix(star + 1);
    }
    return anchored ? path.ends_with(pattern) : path.find(pattern) != path.npos;
}
}

std::vector<RobotsRule> crawler_rules(const string& body, const string& agent) {
    std::string_view raw(body);
    if (raw.starts_with("\xef\xbb\xbf")) raw.remove_prefix(3);
    const auto product = lower(agent);
    std::vector<RobotsRule> generic, exact;
    std::set<string> group;
    bool group_has_rules = false, found_exact = false;
    unsigned number = 0;
    while (!raw.empty()) {
        auto end = raw.find_first_of("\r\n");
        string line(raw.substr(0, end));
        if (end == raw.npos) raw = {};
        else raw.remove_prefix(end + (raw.substr(end).starts_with("\r\n") ? 2 : 1));
        ++number;
        if (auto comment = line.find('#'); comment != line.npos) line.resize(comment);
        auto colon = line.find(':');
        if (colon == string::npos) continue;
        auto key = lower(trim(std::string_view(line).substr(0, colon)));
        auto value = trim(std::string_view(line).substr(colon + 1));
        if (key == "user-agent") {
            if (group_has_rules) group.clear();
            group_has_rules = false;
            group.insert(lower(value));
            if (lower(value) == product) found_exact = true;
        } else if (key == "allow" || key == "disallow") {
            group_has_rules = true;
            if (!value.starts_with('/')) continue;
            RobotsRule rule{normalize(value), number, key == "allow"};
            if (group.contains("*")) generic.push_back(rule);
            if (group.contains(product)) exact.push_back(std::move(rule));
        }
    }
    return found_exact ? exact : generic;
}

std::optional<RobotsRule> blocking_rule(const std::vector<RobotsRule>& rules, const string& path) {
    auto normalized = normalize(path);
    const RobotsRule* selected = nullptr;
    for (const auto& rule : rules) {
        if (!matches(normalized, rule.pattern)) continue;
        if (!selected || rule.pattern.size() > selected->pattern.size() ||
            (rule.pattern.size() == selected->pattern.size() && rule.allow)) selected = &rule;
    }
    if (selected && !selected->allow) return *selected;
    return std::nullopt;
}
