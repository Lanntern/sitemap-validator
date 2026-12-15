#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace desktop {
enum Control { url, scan, browser, status, history, open, compare, count };
struct Rect { int left, top, right, bottom; };
using Layout = std::array<Rect, count>;

// Scale boundaries rather than widths so adjacent boxes use the same rounding.
constexpr int px(int dip, unsigned dpi) { return static_cast<int>((dip * static_cast<long long>(dpi) + 48) / 96); }
constexpr int minimum_width = 400, minimum_height = 280;
constexpr std::optional<Layout> layout(int width, int height, unsigned dpi) {
    if (dpi < 48 || dpi > 960 || width < px(minimum_width, dpi) || height < px(minimum_height, dpi)) return std::nullopt;
    const auto unit = [dpi](int dip) { return px(dip, dpi); };
    const int left = unit(24), right = width - unit(24), bottom = height - unit(24), gap = unit(10);
    const int scan_width = unit(106), compare_width = unit(144), open_width = unit(112);
    return Layout{{
        {left, unit(24), right - scan_width - gap, unit(60)},
        {right - scan_width, unit(24), right, unit(60)},
        {left, unit(68), left + unit(200), unit(96)},
        {left, unit(108), right, unit(134)},
        {left, unit(146), right, bottom - unit(48)},
        {left, bottom - unit(36), left + open_width, bottom},
        {left + open_width + gap, bottom - unit(36), left + open_width + gap + compare_width, bottom},
    }};
}

struct StoredScan {
    std::wstring id;
    std::string target;
    std::wstring time;
    std::wstring findings;
    std::uint64_t started = 0;
    bool focused = false;
    std::string note;
    bool imported = false;
};

// A selected scan can reference only an existing row. A comparison can only
// choose an earlier scan of the same normalized target.
class History {
    std::vector<StoredScan> entries;
    std::optional<size_t> selection;
public:
    void replace(std::vector<StoredScan> values, const std::wstring& select = {}) {
        std::ranges::sort(values, [](const auto& a, const auto& b) {
            if (a.started != b.started) return a.started > b.started;
            return a.time == b.time ? a.id > b.id : a.time > b.time;
        });
        entries = std::move(values);
        selection.reset();
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].id == select) { selection = i; break; }
        }
        if (!selection && !entries.empty()) selection = 0;
    }
    void select(std::optional<size_t> index) {
        selection = index && *index < entries.size() ? index : std::nullopt;
    }
    const auto& rows() const { return entries; }
    auto selected_index() const { return selection; }
    const StoredScan* selected() const {
        return selection ? &entries[*selection] : nullptr;
    }
    const StoredScan* previous() const {
        if (!selection || selected()->focused) return nullptr;
        const auto& target = entries[*selection].target;
        for (size_t i = *selection + 1; i < entries.size(); ++i)
            if (!entries[i].focused && entries[i].target == target &&
                (entries[i].started < selected()->started ||
                 (!selected()->started && entries[i].time < selected()->time))) return &entries[i];
        return nullptr;
    }
};
}
