// core/util/config_secrets.cpp — see config_secrets.h. Twin of services/config_secrets.py.
#include "util/config_secrets.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <stdexcept>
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
const std::string kSessionPrefix = "session:v1:";
// One block. Anything else came from another sign-in.
const std::string kSessionMagic = "chudware-session";

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.compare(0, prefix.size(), prefix) == 0;
}
bool isSealed(const std::string& value) { return startsWith(value, kPrefix); }
bool isSessionOnly(const std::string& value) { return startsWith(value, kSessionPrefix); }

#ifdef _WIN32
std::string toBase64(const BYTE* data, DWORD length) {
    constexpr DWORD kFormat = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    DWORD size = 0;
    if (!CryptBinaryToStringA(data, length, kFormat, nullptr, &size)) return {};
    std::string text(size, '\0');  // counts the terminator; the second call does not
    if (!CryptBinaryToStringA(data, length, kFormat, text.data(), &size)) return {};
    text.resize(size);
    return text;
}

std::vector<BYTE> fromBase64(const std::string& value, size_t start) {
    const char* text = value.c_str() + start;
    const DWORD length = static_cast<DWORD>(value.size() - start);
    DWORD size = 0;
    if (length == 0 || !CryptStringToBinaryA(text, length, CRYPT_STRING_BASE64, nullptr, &size,
                                             nullptr, nullptr))
        return {};
    std::vector<BYTE> blob(size);
    if (!CryptStringToBinaryA(text, length, CRYPT_STRING_BASE64, blob.data(), &size, nullptr,
                              nullptr))
        return {};
    blob.resize(size);
    return blob;
}

std::optional<std::string> openForSession(const std::string& value) {
    std::vector<BYTE> blob = fromBase64(value, kSessionPrefix.size());
    const size_t start = kSessionMagic.size() + 4;
    if (blob.size() < start || blob.size() % CRYPTPROTECTMEMORY_BLOCK_SIZE ||
        !CryptUnprotectMemory(blob.data(), static_cast<DWORD>(blob.size()),
                              CRYPTPROTECTMEMORY_SAME_LOGON) ||
        !std::equal(kSessionMagic.begin(), kSessionMagic.end(), blob.begin()))
        return std::nullopt;
    size_t length = 0;
    for (int i = 3; i >= 0; --i) length = length << 8 | blob[kSessionMagic.size() + i];
    if (length > blob.size() - start) return std::nullopt;
    return std::string(blob.begin() + start, blob.begin() + start + length);
}
#endif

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
    if (isSealed(value) || isSessionOnly(value)) return value;
    DATA_BLOB in{static_cast<DWORD>(value.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(value.data()))};
    DATA_BLOB out{};
    if (CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        const std::string text = toBase64(out.pbData, out.cbData);
        LocalFree(out.pbData);
        if (!text.empty()) return kPrefix + text;
    }
    // The next start or save tries again.
    const std::string kept = sealForSession(value);
    if (kept.empty())
        throw std::runtime_error("Windows could not encrypt a credential; nothing was saved");
    std::fprintf(stderr, "[chudware] Windows could not encrypt a saved credential permanently; "
                         "it is kept only until you sign out of Windows\n");
    return kept;
#else
    return value;
#endif
}

// The credential, or nullopt when this user on this machine cannot decrypt it.
std::optional<std::string> decrypt(const std::string& value) {
    if (!isSealed(value) && !isSessionOnly(value)) return value;
#ifdef _WIN32
    if (isSessionOnly(value)) return openForSession(value);
    std::vector<BYTE> blob = fromBase64(value, kPrefix.size());
    if (blob.empty()) return std::nullopt;
    DATA_BLOB in{static_cast<DWORD>(blob.size()), blob.data()};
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
        const std::string& value = node.get_ref<const std::string&>();
        // Unchanged: do not depend on Windows encrypting it again.
        if (stored && stored->is_string() && isSealed(stored->get_ref<const std::string&>()) &&
            decrypt(stored->get_ref<const std::string&>()) == value)
            node = *stored;
        else
            node = encrypt(value);
    }
}

// Whether `test` holds for any stored credential in `node`.
template <typename Test>
bool scan(const json& node, bool secret, bool root, const Test& test) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            if (scan(it.value(), isSecret(it.key(), secret, root), false, test)) return true;
        return false;
    }
    if (node.is_array()) {
        for (const json& item : node)
            if (scan(item, secret, false, test)) return true;
        return false;
    }
    return secret && node.is_string() && node != "" && test(node.get_ref<const std::string&>());
}

bool readableSessionOnly(const std::string& value) {
    return isSessionOnly(value) && decrypt(value).has_value();
}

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
    return scan(stored, false, true, [](const std::string& value) {
        return (!isSealed(value) && !isSessionOnly(value)) || readableSessionOnly(value);
    });
#else
    (void)stored;
    return false;
#endif
}

bool hasSessionOnly(const json& stored) { return scan(stored, false, true, readableSessionOnly); }

std::string sealForSession(const std::string& value) {
#ifdef _WIN32
    std::string plain = kSessionMagic;
    for (int i = 0; i < 4; ++i) plain += static_cast<char>(value.size() >> (8 * i) & 0xff);
    plain += value;
    plain.resize((plain.size() + CRYPTPROTECTMEMORY_BLOCK_SIZE - 1) /
                 CRYPTPROTECTMEMORY_BLOCK_SIZE * CRYPTPROTECTMEMORY_BLOCK_SIZE);
    if (!CryptProtectMemory(plain.data(), static_cast<DWORD>(plain.size()),
                            CRYPTPROTECTMEMORY_SAME_LOGON))
        return {};
    const std::string text = toBase64(reinterpret_cast<const BYTE*>(plain.data()),
                                      static_cast<DWORD>(plain.size()));
    return text.empty() ? text : kSessionPrefix + text;
#else
    (void)value;
    return {};
#endif
}

}  // namespace chudware::config_secrets
