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

// Exact text that must precede the first wildcard or final anchor.
static constexpr int linear_limit = 16;
static std::string_view literal(const RobotsRule& rule) {
    std::string_view text = rule.pattern;
    if (text.ends_with('$')) text.remove_suffix(1);
    return text.substr(0, text.find('*'));
}

RobotsRules crawler_rules(const string& body, const string& agent) {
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
    RobotsRules result;
    result.entries = found_exact ? std::move(exact) : std::move(generic);
    if (result.entries.size() > linear_limit)
        std::ranges::sort(result.entries, {}, literal);
    return result;
}

std::optional<RobotsRule> blocking_rule(const RobotsRules& rules, const string& path) {
    if (rules.entries.empty()) return std::nullopt;
    const auto normalized = normalize(path);
    const RobotsRule* selected = nullptr;
    auto consider = [&](const RobotsRule& rule) {
        if (!matches(normalized, rule.pattern)) return;
        // Sorting must preserve allow-on-tie and the first disallow line.
        if (!selected || rule.pattern.size() > selected->pattern.size() ||
            (rule.pattern.size() == selected->pattern.size() &&
             (rule.allow || (!selected->allow && rule.line < selected->line)))) selected = &rule;
    };
    auto first = rules.entries.begin(), last = rules.entries.end();
    // In each sorted range all literal prefixes agree up to depth.
    // Test terminal rules, then follow only the matching next byte.
    for (size_t depth = 0; last - first > linear_limit; ++depth) {
        while (first != last && literal(*first).size() == depth) consider(*first++);
        if (depth == normalized.size()) { last = first; break; }
        if (last - first <= linear_limit) break;
        auto next = [depth](const RobotsRule& r) { return static_cast<unsigned char>(r.pattern[depth]); };
        const auto range = std::ranges::equal_range(first, last,
            static_cast<unsigned char>(normalized[depth]), {}, next);
        first = range.begin();
        last = range.end();
    }
    for (; first != last; ++first) consider(*first);
    if (selected && !selected->allow) return *selected;
    return std::nullopt;
}
