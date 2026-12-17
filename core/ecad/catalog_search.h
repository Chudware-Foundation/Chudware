#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <vector>

namespace chudware::ecad::catalog_search {

// Build once per query so locale changes between searches remain visible.
// Calling the C locale machinery for each byte dominates scans on Windows.
class Lowercase {
    std::array<char, 256> chars_;
public:
    Lowercase() {
        for (int c = 0; c < 256; ++c) chars_[c] = static_cast<char>(std::tolower(c));
    }

    std::string operator()(std::string value) const {
        for (char& c : value) c = chars_[static_cast<unsigned char>(c)];
        return value;
    }
};

template<class Hit, class Higher>
void rank(std::vector<Hit>& hits, int limit, Higher higher) {
    if (limit > 0 && hits.size() > static_cast<std::size_t>(limit)) {
        std::partial_sort(hits.begin(), hits.begin() + limit, hits.end(), higher);
        hits.resize(static_cast<std::size_t>(limit));
    } else {
        std::sort(hits.begin(), hits.end(), higher);
    }
}

}  // namespace chudware::ecad::catalog_search
