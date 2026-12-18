#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace chudware::ecad::kicad_libs {

struct Install {
    bool found = false;
    std::string version;
    std::string cli;
    std::string kicad;
    std::string eeschema;
    std::string pcbnew;
    std::string symbol_dir;
    std::string footprint_dir;
    std::string model_dir;
    std::string template_dir;
};

Install detect();
void set_project_dir(const std::string& dir);
std::optional<nlohmann::json> symbol_sexpr(const std::string& libid);
std::optional<nlohmann::json> footprint_sexpr(const std::string& fpid);
nlohmann::json search_symbols(const std::string& query, int limit);
nlohmann::json search_footprints(const std::string& query, int limit);
nlohmann::json libraries();

// Pass installed matches to the built-in catalog merger before sorting or
// converting rows to JSON. Library-only callers use search_footprints.
struct FootprintMatch {
    int score;
    std::string id, description;
    std::size_t pads;
};
std::vector<FootprintMatch> footprint_matches(const std::string& query);
nlohmann::json ranked_footprints(std::vector<FootprintMatch>& hits, int limit);

// A search pins only the immutable index of each selected file. The same
// file may have different nicknames in two projects.
struct SymbolSummary {
    std::string name, description;
    std::vector<std::string> keywords;
    std::string prefix;
    std::size_t pin_count;
    std::string footprint;
    bool power;
};
struct SymbolLibrary {
    std::string nickname;
    std::shared_ptr<const std::vector<SymbolSummary>> symbols;
};
std::vector<SymbolLibrary> symbol_libraries();
nlohmann::json symbol_catalog();

}  // namespace chudware::ecad::kicad_libs
