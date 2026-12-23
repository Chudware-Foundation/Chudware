// test_config_secrets.cpp — credentials in config.json (core/util/config_secrets.cpp) and the
// core readers and writers of that file.
//
// `test_config_secrets reveal IN OUT` and `seal IN OUT` convert a file instead of running the
// cases; services/agent/test_config_secrets.py uses them to check the Python twin.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "agent/auth.h"
#include "agent/config.h"
#include "environment_test_support.h"
#include "sourcing/sourcing.h"
#include "util/config_secrets.h"

namespace fs = std::filesystem;
using nlohmann::json;
namespace secrets = chudware::config_secrets;

namespace {

// Well-formed, but not encrypted by this user on this machine.
const std::string kForeign = "dpapi:v1:AQAAANCMnd8BFdERjHoAwE/Cl+sBAAAA";

std::string readText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct ScratchConfig {
    fs::path root = fs::temp_directory_path() /
                    ("chudware-secrets-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path file = root / "Chudware" / "config.json";
    explicit ScratchConfig(const json& config) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << config.dump(2);
        chudware::test::setEnvironment(chudware::test::appDataEnvironmentVariable(),
                                        root.string().c_str());
    }
    ~ScratchConfig() {
        chudware::test::unsetEnvironment(chudware::test::appDataEnvironmentVariable());
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

json sample() {
    return {{"provider", "anthropic"},
            {"api_key", "fake-top"},
            {"legacy_api_key_provider", "openai"},
            {"keys", {{"gemini", "fake-gemini"}, {"xai", ""}, {"firecrawl", {"fake-a", "fake-b"}}}},
            {"subscription_auth",
             {{"xai-sub",
               {{"active", "me"},
                {"accounts",
                 {{"me", {{"access_token", "fake-access-\xC3\xA9"}, {"expires_at_ms", 12}}}}}}}}},
            {"parts_providers", {{"mouser", {{"api_key", "fake-mouser"}}}}}};
}

}  // namespace

TEST_CASE("credentials round-trip and only they change") {
    const json plain = sample();
    const json stored = secrets::seal(plain, nullptr);
    CHECK(secrets::reveal(stored) == plain);
#ifdef _WIN32
    CHECK(stored.dump().find("fake-") == std::string::npos);
    CHECK(stored["keys"]["firecrawl"][1].get<std::string>().rfind("dpapi:v1:", 0) == 0);
    CHECK(secrets::hasPlaintext(plain));
#else
    CHECK(stored == plain);
    CHECK_FALSE(secrets::hasPlaintext(plain));
#endif
    CHECK_FALSE(secrets::hasPlaintext(stored));
    CHECK(stored["provider"] == "anthropic");
    CHECK(stored["legacy_api_key_provider"] == "openai");
    CHECK(stored["keys"]["xai"] == "");
}

TEST_CASE("an unreadable credential loads as empty and survives an unrelated save") {
    for (const std::string& bad : {kForeign, std::string("dpapi:v1:"), std::string("dpapi:v1:?")}) {
        json stored = sample();
        stored["api_key"] = bad;
        stored["keys"]["gemini"] = bad;
        stored["keys"]["firecrawl"][0] = bad;
        json config = secrets::reveal(stored);
        CHECK(config["api_key"] == "");
        CHECK(config["keys"]["gemini"] == "");
        CHECK(config["keys"]["firecrawl"] == json({"", "fake-b"}));

        config["theme"] = "dark";
        config.erase("api_key");  // the GUI drops the key when it rebuilds its own settings
        const json saved = secrets::seal(config, stored);
        CHECK(saved["api_key"] == bad);
        CHECK(saved["keys"]["gemini"] == bad);
        CHECK(saved["keys"]["firecrawl"][0] == bad);

        config["keys"]["gemini"] = "fake-new";  // a new sign-in replaces it
        CHECK(secrets::reveal(secrets::seal(config, stored))["keys"]["gemini"] == "fake-new");
        config.erase("keys");  // and removing the whole entry is a sign-out
        CHECK_FALSE(secrets::seal(config, stored).contains("keys"));
    }
}

TEST_CASE("clearing a readable credential clears the file") {
    const json stored = secrets::seal(sample(), nullptr);
    json config = secrets::reveal(stored);
    config["api_key"] = "";
    config["parts_providers"]["mouser"].erase("api_key");
    const json saved = secrets::seal(config, stored);
    CHECK(saved["api_key"] == "");
    CHECK(saved["parts_providers"]["mouser"] == json::object());
}

TEST_CASE("a key kept for this sign-in only") {
#ifdef _WIN32
    json config = sample();
    config["api_key"] = secrets::sealForSession("fake-top");
    CHECK(config["api_key"].get<std::string>().rfind("session:v1:", 0) == 0);
    CHECK(secrets::reveal(config) == sample());
    CHECK(secrets::hasSessionOnly(config));
    for (const std::string text : {std::string(), std::string("0123456789ab"), std::string(500, 'x')})
        CHECK(secrets::reveal({{"api_key", secrets::sealForSession(text)}})["api_key"] == text);

    json stored = secrets::seal(sample(), nullptr);
    CHECK_FALSE(secrets::hasPlaintext(stored));
    CHECK_FALSE(secrets::hasSessionOnly(stored));
    CHECK(secrets::seal(sample(), stored) == stored);  // an unchanged key keeps its stored form
    stored["api_key"] = config["api_key"];
    CHECK(secrets::hasPlaintext(stored));  // the next start tries to make it permanent
    const json again = secrets::seal(secrets::reveal(stored), stored);
    CHECK(again["api_key"].get<std::string>().rfind("dpapi:v1:", 0) == 0);

    for (const char* bad : {"session:v1:", "session:v1:?", "session:v1:AAAA",
                            "session:v1:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="}) {
        CHECK(secrets::reveal({{"api_key", bad}})["api_key"] == "");
        CHECK_FALSE(secrets::hasSessionOnly({{"api_key", bad}}));
        CHECK_FALSE(secrets::hasPlaintext({{"api_key", bad}}));
    }
#else
    CHECK(secrets::sealForSession("fake-top").empty());
#endif
}

TEST_CASE("the core readers see decrypted values and the account writer stores none in clear") {
    ScratchConfig scratch(secrets::seal(sample(), nullptr));
    CHECK(chudware::agent::load_config() == sample());
    CHECK(chudware::sourcing::load_config() == sample());

    json legacy = sample();  // a plain-text file with one account from another machine
    json& accounts = legacy["subscription_auth"]["xai-sub"]["accounts"];
    accounts["me"]["refresh_token"] = "fake-refresh";
    accounts["old"] = {{"access_token", kForeign}, {"refresh_token", kForeign}};
    std::ofstream(scratch.file, std::ios::binary | std::ios::trunc) << legacy.dump(2);
    chudware::agent::auth::set_http_post_for_testing(
        [](const std::string&, const std::vector<std::pair<std::string, std::string>>&,
           const std::string& body, int) {
            CHECK(body.find("fake-refresh") != std::string::npos);
            return chudware::agent::HttpResponse{
                200, R"({"access_token":"fake-2","refresh_token":"fake-3","expires_in":3600})", ""};
        });
    CHECK(chudware::agent::auth::ensure_fresh("xai").refreshed);
    chudware::agent::auth::set_http_post_for_testing(nullptr);

    const std::string text = readText(scratch.file);
    const json stored = json::parse(text)["subscription_auth"]["xai-sub"]["accounts"];
    CHECK(stored["old"]["access_token"] == kForeign);
    CHECK(stored["old"]["refresh_token"] == kForeign);
    CHECK(chudware::agent::auth::load_credential("xai-sub")["refresh_token"] == "fake-3");
    CHECK(chudware::agent::load_config()["keys"] == sample()["keys"]);
#ifdef _WIN32
    CHECK(text.find("fake-") == std::string::npos);
#endif
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "session") {
        std::cout << secrets::sealForSession(argv[2]) << "\n";
        return 0;
    }
    const std::string mode = argc == 4 ? argv[1] : "";
    if (mode == "reveal" || mode == "seal") {
        const json in = json::parse(readText(argv[2]));
        std::ofstream out(argv[3], std::ios::binary | std::ios::trunc);
        out << (mode == "seal" ? secrets::seal(in, nullptr) : secrets::reveal(in)).dump(2);
        return out ? 0 : 1;
    }
    return doctest::Context(argc, argv).run();
}
