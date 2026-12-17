#pragma once
#include "audit.hpp"

namespace archive {
namespace fs=std::filesystem;
inline constexpr size_t limit=256u<<20;
string bytes(const fs::path& file,size_t maximum);
string digest(std::string_view data);
string restore_bytes(const fs::path& folder);
// Writes to a caller-owned temporary path; publish only after validation succeeds.
void restore_file(const fs::path& folder,const fs::path& temporary);
Value restore(const fs::path& folder);
void seal(const fs::path& folder,const std::vector<fs::path>& previous,const Value& snapshot);
inline void seal(const fs::path& folder,const fs::path& previous) {
    seal(folder,previous.empty()?std::vector<fs::path>{}:std::vector<fs::path>{previous},Value{});
}
}
