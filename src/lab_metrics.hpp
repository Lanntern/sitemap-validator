#pragma once

namespace lab {
struct Metric {
    const char* key; const char* label;
    double warning, error;
    const char* guidance;
    constexpr int deduction(double value) const {
        return value > error ? 35 : value > warning ? 16 : 0;
    }
};
inline constexpr Metric metrics[] = {
    {"ttfb_ms", "Time to first byte", 500, 800, "Check origin latency, edge cache hits and redirect chains."},
    {"lcp_ms", "Largest contentful paint", 1800, 2500, "Make the main content discoverable in the initial response and prioritize its image or font."},
    {"cls", "Cumulative layout shift", .03, .10, "Reserve space for images, embeds and late-rendered content. Check font fallback sizing."},
    {"blocking_ms", "Observed main-thread blocking", 100, 200, "Use a browser performance trace to locate long tasks. Split or defer expensive JavaScript."},
};
} // namespace lab
