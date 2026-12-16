#pragma once
#include "audit.hpp"
#include <cstdint>
#include <stop_token>

namespace desktop {
inline constexpr unsigned icon_size=24;
inline constexpr unsigned icon_pixels=64;
using IconPixels=std::vector<std::uint8_t>;
IconPixels site_icon(const string& origin,const std::filesystem::path& cache,bool refresh,std::stop_token cancel);
}
