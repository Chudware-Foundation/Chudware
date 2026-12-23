#pragma once
// Credentials and account details inside config.json, encrypted at rest on Windows.
//
// Only the file holds the encrypted form: every native reader passes the parsed document
// through reveal() and every writer passes it through seal(); memory stays plain. On Windows
// a non-empty credential is stored as "dpapi:v1:<base64>", encrypted by DPAPI for the current
// user; elsewhere it is stored as it is. When DPAPI refuses, it is stored as
// "session:v1:<base64>", which only this Windows sign-in can read: after signing out or a
// restart it loads as empty. When that fails too, seal() throws and nothing is saved.
// services/config_secrets.py is the Python twin: change a format or the key list in both.

#include <nlohmann/json.hpp>

#include <string>

namespace chudware::config_secrets {

// The document with its credentials decrypted. One that this user on this machine cannot
// decrypt becomes "", the same as not signed in.
nlohmann::json reveal(nlohmann::json stored);

// The document to write in place of `stored`, the raw document now in the file (read under
// the config lock; null when there is none). An empty or missing credential keeps a stored
// form that cannot be decrypted here, so an unrelated save never erases it.
nlohmann::json seal(nlohmann::json config, const nlohmann::json& stored);

// True when the raw document holds a credential this system would encrypt, or one that is
// kept for this sign-in only and can now be tried again.
bool hasPlaintext(const nlohmann::json& stored);

// True when the raw document holds a credential that is kept for this sign-in only.
bool hasSessionOnly(const nlohmann::json& stored);

// `value` as seal() stores it when DPAPI refuses; "" when Windows cannot do that either.
std::string sealForSession(const std::string& value);

}  // namespace chudware::config_secrets
