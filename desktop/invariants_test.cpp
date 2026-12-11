#include "model.hpp"

#include <cstdlib>

namespace {
void require(bool condition) { if (!condition) std::abort(); }
}

int main() {
    using namespace desktop;
    for (unsigned dpi = 48; dpi <= 960; ++dpi) {
        for (int extra_width : {0, 1, 25, 490, 4096}) {
            for (int extra_height : {0, 1, 120, 2048}) {
                int width = px(minimum_width, dpi) + extra_width;
                int height = px(minimum_height, dpi) + extra_height;
                auto result = layout(width, height, dpi);
                require(result.has_value());
                for (size_t i = 0; i < result->size(); ++i) {
                    const auto& a = (*result)[i];
                    require(a.left >= 0 && a.top >= 0 && a.right <= width && a.bottom <= height);
                    require(a.left < a.right && a.top < a.bottom);
                    for (size_t j = i + 1; j < result->size(); ++j) {
                        const auto& b = (*result)[j];
                        require(a.right <= b.left || b.right <= a.left || a.bottom <= b.top || b.bottom <= a.top);
                    }
                }
            }
        }
        require(!layout(px(minimum_width, dpi) - 1, px(minimum_height, dpi), dpi));
        require(!layout(px(minimum_width, dpi), px(minimum_height, dpi) - 1, dpi));
    }
    History list;
    require(!list.selected() && !list.previous());
    list.replace({{L"old", "a", L"1", {}}, {L"other", "b", L"2", {}}, {L"new", "a", L"3", {}}});
    require(list.selected()->id == L"new" && list.previous()->id == L"old");
    list.select(1);
    require(list.selected()->id == L"other" && !list.previous());
    list.select(100);
    require(!list.selected() && !list.previous());
    list.replace({{L"one", "a", L"1", {}}}, L"absent");
    require(list.selected()->id == L"one" && !list.previous());
    list.replace({});
    require(!list.selected() && !list.previous());
}
