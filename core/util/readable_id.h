#pragma once

#include <mutex>
#include <set>
#include <string>

namespace chudware::util {

// The id of an open document: `prefix` and its name in plain lower-case letters and digits,
// "doc-camera-eye" for a part named "Camera Eye". People and agents read these, and a running
// number told neither of them which part was meant. An id is given out once per process, so one
// that names a closed document can never come to mean another: the next one gets "-2".
inline std::string readable_id(const std::string& prefix, const std::string& name) {
    constexpr std::size_t kMaxName = 40;
    std::string word;
    for (const unsigned char c : name) {
        if (word.size() >= kMaxName) break;
        if (c >= 'A' && c <= 'Z') word += static_cast<char>(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) word += static_cast<char>(c);
        else if (!word.empty() && word.back() != '-') word += '-';
    }
    while (!word.empty() && word.back() == '-') word.pop_back();
    if (word.empty()) word = "untitled";

    static std::mutex mutex;
    static std::set<std::string> given;
    const std::lock_guard<std::mutex> lock(mutex);
    std::string id = prefix + "-" + word;
    for (int n = 2; !given.insert(id).second; ++n) id = prefix + "-" + word + "-" + std::to_string(n);
    return id;
}

}  // namespace chudware::util
