// Request framing shared by desktop, daemon and local worker clients.
#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace chudware_ipc {

// Serialize each value with the usual strict JSON encoder. In particular,
// avoid cloning a large operations array into a temporary request tree
// that would otherwise stay alive while the worker runs.
inline std::string encodeRequest(int id, const std::string& method, const nlohmann::json& params,
                                 const nlohmann::json* ctx = nullptr) {
    using nlohmann::json;
    json header = {{"id", id}, {"method", method}};
    if (ctx) header["ctx"] = *ctx;
    std::string prefix = header.dump();
    prefix.pop_back();  // The last member of this object is always params.
    prefix += ",\"params\":";
    std::string frame = params.dump();
    frame.insert(0, prefix);
    frame.push_back('}');
    return frame;
}

}  // namespace chudware_ipc
