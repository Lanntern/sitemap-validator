// Standalone correctness check. Pass --bench to time the original and new paths.
#include "../src/text_ops.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <iostream>
#include <random>
#include <stdexcept>

using std::string;
using std::string_view;

static string old_lower(string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

static string new_lower(string s) {
    text_ops::lowercase(s);
    return s;
}

static bool old_valid(string_view s) {
    return !s.empty() && s.find_first_of("\r\n\t \\") == s.npos && s.find('\0') == s.npos;
}

static string old_escape(string_view input) {
    string output;
    for (char c : input) {
        switch (c) {
            case '&': output += "&amp;"; break;
            case '<': output += "&lt;"; break;
            case '>': output += "&gt;"; break;
            case '"': output += "&quot;"; break;
            case '\'': output += "&#39;"; break;
            default: output += c;
        }
    }
    return output;
}

static void check(string_view input) {
    if (new_lower(string(input)) != old_lower(string(input)) ||
        text_ops::valid_url_bytes(input) != old_valid(input) ||
        text_ops::escape_html(input) != old_escape(input))
        throw std::runtime_error("Text conversion mismatch");
}

static void verify() {
    string s(49, 'A');
    for (size_t i = 0; i < s.size(); ++i) {
        for (int c = 0; c < 256; ++c) {
            s[i] = static_cast<char>(c);
            check(s);
        }
        s[i] = 'A';
    }
    std::mt19937 rng(1701);
    s.resize(4096);
    for (char& c : s) c = static_cast<char>(rng());
    for (size_t start = 0; start < 32; ++start)
        for (size_t n = 0; n <= 96; ++n) check(string_view(s).substr(start, n));
    check(s);
    check(string(8192, '&'));
    for (size_t i = 1016; i <= 1025; ++i)
        check("<" + string(i, 'a') + "&<>\"'");
    check("Gr\xc3\xbc\xc3\x9f" "e \xe6\x9d\xb1\xe4\xba\xac");
}

static size_t consume(const string& s) { return s.size() + static_cast<unsigned char>(s.back()); }
static size_t consume(bool b) { return b; }

template<class Function>
static void bench(const char* label, const string& input, Function before, Function after) {
    std::array<double, 9> old{}, current{};
    const size_t count = 4 * 1024 * 1024 / input.size();
    size_t checksum = 0;
    auto time = [&](Function fn) {
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < count; ++i) checksum += consume(fn(input));
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    for (size_t i = 0; i < old.size(); ++i) {
        if (i % 2) { old[i] = time(before); current[i] = time(after); }
        else { current[i] = time(after); old[i] = time(before); }
    }
    std::ranges::sort(old);
    std::ranges::sort(current);
    std::cout << label << "  " << old[4] << " -> " << current[4] << " ms  "
              << old[4] / current[4] << "x  checksum " << checksum << '\n';
}

int main(int argc, char** argv) {
    verify();
    if (argc != 2 || string_view(argv[1]) != "--bench") return 0;
    string html, text;
    while (html.size() < 96 * 1024) html += "<div class=\"Item\"><a href=\"/Top\">Example &amp; More</a></div>";
    while (text.size() < 96 * 1024) text += "Audit report for an asset with an expired cache policy. ";
    const string url = "https://example.org/assets/responsive/image.20f8a853.avif?v=1234";
    bench("lower body", html, old_lower, new_lower);
    bench("lower header", "Content-Type", old_lower, new_lower);
    bench("validate URL bytes", url, old_valid, text_ops::valid_url_bytes);
    bench("escape URL", url, old_escape, text_ops::escape_html);
    bench("escape prose", text, old_escape, text_ops::escape_html);
    bench("escape markup", html, old_escape, text_ops::escape_html);
    bench("escape dense", string(4096, '&'), old_escape, text_ops::escape_html);
}
