// core/util/config_secrets.cpp — see config_secrets.h. Twin of services/config_secrets.py.
#include "util/config_secrets.h"

#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#endif

namespace chudware::config_secrets {
namespace {

using nlohmann::json;

const std::string kPrefix = "dpapi:v1:";

bool isSealed(const std::string& value) { return value.compare(0, kPrefix.size(), kPrefix) == 0; }

bool isSecret(const std::string& key, bool secret, bool root) {
    static const char* const kKeys[] = {
        "api_key", "legacy_api_key", "access_token", "refresh_token", "id_token",
        "developer_token", "client_secret", "password", "accesskey", "secretkey",
        "email", "display_name"};  // whose sign-in it is
    if (secret || (root && key == "keys")) return true;  // "keys": provider -> API key(s)
    for (const char* name : kKeys)
        if (key == name) return true;
    return false;
}

std::string encrypt(const std::string& value) {
#ifdef _WIN32
    if (isSealed(value)) return value;
    DATA_BLOB in{static_cast<DWORD>(value.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(value.data()))};
    DATA_BLOB out{};
    if (CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        constexpr DWORD kFormat = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
        DWORD size = 0;
        std::string text;
        if (CryptBinaryToStringA(out.pbData, out.cbData, kFormat, nullptr, &size)) {
            text.resize(size);  // counts the terminator; the second call does not
            if (CryptBinaryToStringA(out.pbData, out.cbData, kFormat, text.data(), &size))
                text.resize(size);
            else
                text.clear();
        }
        LocalFree(out.pbData);
        if (!text.empty()) return kPrefix + text;
    }
    // Losing a rotated sign-in would lock the user out; the next save tries again.
    std::fprintf(stderr, "[chudware] Windows could not encrypt a saved credential; "
                         "it was stored unencrypted\n");
#endif
    return value;
}

// The credential, or nullopt when this user on this machine cannot decrypt it.
std::optional<std::string> decrypt(const std::string& value) {
    if (!isSealed(value)) return value;
#ifdef _WIN32
    const char* text = value.c_str() + kPrefix.size();
    const DWORD length = static_cast<DWORD>(value.size() - kPrefix.size());
    DWORD size = 0;
    if (length == 0 || !CryptStringToBinaryA(text, length, CRYPT_STRING_BASE64, nullptr, &size,
                                             nullptr, nullptr))
        return std::nullopt;
    std::vector<BYTE> blob(size);
    if (!CryptStringToBinaryA(text, length, CRYPT_STRING_BASE64, blob.data(), &size, nullptr,
                              nullptr))
        return std::nullopt;
    DATA_BLOB in{size, blob.data()};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &out))
        return std::nullopt;
    std::string plain(reinterpret_cast<const char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
#else
    return std::nullopt;
#endif
}

bool unreadable(const json* stored) {
    return stored && stored->is_string() && !decrypt(stored->get_ref<const std::string&>());
}

void revealNode(json& node, bool secret, bool root) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            revealNode(it.value(), isSecret(it.key(), secret, root), false);
    } else if (node.is_array()) {
        for (json& item : node) revealNode(item, secret, false);
    } else if (secret && node.is_string()) {
        node = decrypt(node.get_ref<const std::string&>()).value_or(std::string());
    }
}

void sealNode(json& node, const json* stored, bool secret, bool root) {
    if (node.is_object()) {
        const bool paired = stored && stored->is_object();
        for (auto it = node.begin(); it != node.end(); ++it) {
            const json* old = nullptr;
            if (paired)
                if (const auto found = stored->find(it.key()); found != stored->end()) old = &*found;
            sealNode(it.value(), old, isSecret(it.key(), secret, root), false);
        }
        if (paired)
            for (auto it = stored->begin(); it != stored->end(); ++it)
                if (!node.contains(it.key()) && isSecret(it.key(), secret, root) &&
                    unreadable(&it.value()))
                    node[it.key()] = it.value();
    } else if (node.is_array()) {
        for (size_t i = 0; i < node.size(); ++i)
            sealNode(node[i],
                     stored && stored->is_array() && i < stored->size() ? &(*stored)[i] : nullptr,
                     secret, false);
    } else if (secret && (node.is_null() || node == "")) {
        if (unreadable(stored)) node = *stored;
    } else if (secret && node.is_string()) {
        node = encrypt(node.get_ref<const std::string&>());
    }
}

#ifdef _WIN32
bool scan(const json& node, bool secret, bool root) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            if (scan(it.value(), isSecret(it.key(), secret, root), false)) return true;
        return false;
    }
    if (node.is_array()) {
        for (const json& item : node)
            if (scan(item, secret, false)) return true;
        return false;
    }
    return secret && node.is_string() && node != "" &&
           !isSealed(node.get_ref<const std::string&>());
}
#endif

}  // namespace

json reveal(json stored) {
    revealNode(stored, false, true);
    return stored;
}

json seal(json config, const json& stored) {
    sealNode(config, &stored, false, true);
    return config;
}

bool hasPlaintext(const json& stored) {
#ifdef _WIN32
    return scan(stored, false, true);
#else
    (void)stored;
    return false;
#endif
}

}  // namespace chudware::config_secrets
