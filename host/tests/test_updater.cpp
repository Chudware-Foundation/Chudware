#include "security/release_keys.h"
#include "security/release_pq_keys.h"
#include "update/updater.h"
#include "update/windows_update_helper.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace fs = std::filesystem;
using chudware::update::Manifest;
using chudware::update::State;
using chudware::update::Updater;

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void writeFile(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    require(static_cast<bool>(out), "could not write test fixture");
}

std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

Manifest corruptManifest() {
    Manifest value;
    value.version = "1.2.0";
    value.platform = "linux";
    value.arch = "x86_64";
    value.keyId = "release-v1";
    value.sha256 = std::string(64, '0');
    value.size = 22;
    value.signature = std::string(88, 'A');
    value.signature.replace(86, 2, "==");
    value.notesUrl = "https://chudware.com/releases/1.2.0";
    return value;
}

Manifest wrongKeyManifest() {
    Manifest value;
    value.version = "1.2.1";
    value.platform = "linux";
    value.arch = "x86_64";
    value.keyId = "release-v1";
    value.sha256 = "45ac4000573891c15d2f881d944f9c98234332693bae7c1410aa2c14ed8a209f";
    value.size = 22;
    // A real Ed25519 signature over the legacy bare digest, produced by
    // private seed 000102...1f. It must not verify under the artifact-v1 domain.
    value.signature = "UHkVz77DialONbSu3wW4Mk0gV2xyyEnAYDbqJpdNe0eLrGwUXBw8HI2AlL8qZ/8eGd/bgvgXVRXsAGTiVFDJCg==";
    value.notesUrl = "https://chudware.com/releases/1.2.1";
    return value;
}

#ifdef CHUDWARE_DEVELOPER_BUILD
// ML-DSA-65 signatures by the developer key (FIPS 204 seed 00..1f), produced by
// pyca/cryptography (OpenSSL) over the chudware-artifact-pq-v1 preimage of
// validDomainManifest() and of innerPayloadMismatchTest()'s outer manifest.
constexpr const char* kValidDomainPqSignature =
    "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"
    "AAAABxEZHiAl";
#if defined(__linux__)
constexpr const char* kInnerOuterPqSignature =
    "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"
    "AAAABg8RGCAq";
#endif

Manifest validDomainManifest() {
    Manifest value;
    value.version = "1.2.2";
    value.platform = "linux";
    value.arch = "x86_64";
    value.keyId = "dev-test-v1";
    value.sha256 = "45ac4000573891c15d2f881d944f9c98234332693bae7c1410aa2c14ed8a209f";
    value.size = 22;
    value.signature = "v/JjOpXwWicDr8iiQL5t5H2/sLs/omo31Cej2GnWa1vpGNx8t8t9KywDJKNJjaXSArbl3xHGjq6pRFiOUbCUDg==";
    value.pqKeyId = "dev-test-mldsa65-v1";
    value.pqSignature = kValidDomainPqSignature;
    value.notesUrl = "https://chudware.com/releases/1.2.2";
    return value;
}

// Accept and reject cases for the hybrid Ed25519 + ML-DSA-65 signature. A build
// that trusts an ML-DSA key (developer builds trust dev-test-mldsa65-v1) must
// require both halves; a separate updater keeps the report counters of
// localSecurityTests independent.
void hybridSignatureTests(const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    const std::string original = readFile(running);
    require(chudware::security::release::hybridRequired(),
            "a build that trusts an ML-DSA key must require hybrid signatures");
    Updater updater;
    updater.configure("1.0.0", root / "data", running);
    std::string error;
    const fs::path download = root / "artifact.download";

    auto rejects = [&](const Manifest& manifest, const char* reason, const char* what) {
        writeFile(download, "signed artifact bytes\n");
        error.clear();
        require(!updater.verifyAndStageDownloaded(manifest, download, &error), what);
        if (error.find(reason) == std::string::npos) std::cerr << "rejection: " << error << '\n';
        require(error.find(reason) != std::string::npos, what);
        require(!fs::exists(download), "rejected hybrid artifact must be deleted");
        require(!fs::exists(root / "data/updates/staged.json"),
                "rejected hybrid artifact must not create staged metadata");
    };

    Manifest badPq = validDomainManifest();
    badPq.pqSignature[10] = badPq.pqSignature[10] == 'A' ? 'B' : 'A';
    rejects(badPq, "ML-DSA-65 signature is invalid",
            "valid Ed25519 with a bad ML-DSA-65 signature must be rejected");

    Manifest badEd = validDomainManifest();
    badEd.signature[10] = badEd.signature[10] == 'A' ? 'B' : 'A';
    rejects(badEd, "Ed25519", "valid ML-DSA-65 with a bad Ed25519 signature must be rejected");

    Manifest missingPq = validDomainManifest();
    missingPq.pqSignature.clear();
    rejects(missingPq, "ML-DSA-65 signature is missing",
            "a missing ML-DSA-65 signature must be rejected by a hybrid client");

    Manifest legacy = validDomainManifest();
    legacy.pqKeyId.clear();
    legacy.pqSignature.clear();
    rejects(legacy, "ML-DSA-65 signature is missing",
            "a legacy Ed25519-only manifest must be rejected by a hybrid client");

    Manifest unknownPq = validDomainManifest();
    unknownPq.pqKeyId = "unknown-mldsa65-key";
    rejects(unknownPq, "ML-DSA-65 release key id is unknown",
            "an untrusted ML-DSA-65 key id must be rejected");

    writeFile(download, "signed artifact bytes\n");
    require(updater.verifyAndStageDownloaded(validDomainManifest(), download, &error),
            "a manifest whose Ed25519 and ML-DSA-65 signatures both verify must stage");
    const std::string staged = readFile(root / "data/updates/staged.json");
    require(staged.find("\"pq_key_id\":\"dev-test-mldsa65-v1\"") != std::string::npos &&
                staged.find(kValidDomainPqSignature) != std::string::npos,
            "staged metadata must retain the verified ML-DSA-65 signature for apply-time re-verification");
    require(readFile(running) == original, "hybrid verification touched the running app");
    fs::remove_all(root);
    std::cout << "hybrid: ed25519+ml-dsa-65 accepted; bad-pq, bad-ed25519, missing-pq, legacy, unknown-pq rejected\n";
}
#endif

Manifest unknownKeyManifest() {
    Manifest value = wrongKeyManifest();
    value.version = "1.2.3";
    value.keyId = "unknown-release-key";
    return value;
}

void versionTests() {
    using chudware::update::compareVersions;
    require(compareVersions("1.0.0-alpha", "1.0.0") < 0, "prerelease sorts before release");
    require(compareVersions("1.0.0-alpha.1", "1.0.0-alpha.beta") < 0,
            "numeric prerelease sorts before text");
    require(compareVersions("1.0.0+build.1", "1.0.0+build.99") == 0,
            "build metadata does not affect precedence");
    // Prerelease builds such as <base>-beta.<n> must order among themselves
    // numerically and below the release they promote into.
    require(compareVersions("0.1.0-beta.42", "0.1.0-beta.43") < 0,
            "beta builds order by prerelease number");
    require(compareVersions("0.1.0-beta.43", "0.1.0") < 0,
            "a beta sorts below the release it promotes into");
    require(compareVersions("0.1.0-beta.9", "0.1.0-beta.10") < 0,
            "beta run numbers compare numerically, not lexically");
}

// The CI signing key must be trusted by packaged builds, not only developer
// builds: CI-built release artifacts carry key id release-ci-v1.
void releaseKeyringTests() {
    using chudware::security::release::findKey;
    const auto* ci = findKey("release-ci-v1");
    require(ci != nullptr, "release-ci-v1 must be a trusted release key");
    require(ci->publicKey[0] == 0xd7 && ci->publicKey[7] == 0x11 &&
                ci->publicKey[31] == 0xf6,
            "release-ci-v1 public key bytes must match the published key");
    require(findKey("release-v1") != nullptr, "release-v1 must stay trusted");
    require(findKey("unknown-release-key") == nullptr, "unknown key ids stay untrusted");
#ifndef CHUDWARE_DEVELOPER_BUILD
    require(findKey("dev-test-v1") == nullptr,
            "developer test key must not be trusted by packaged builds");
    require(chudware::security::release::findPqKey("dev-test-mldsa65-v1") == nullptr,
            "developer ML-DSA test key must not be trusted by packaged builds");
#endif
    require(chudware::security::release::findPqKey("release-ci-mldsa65-v1") != nullptr &&
                chudware::security::release::hybridRequired(),
            "every build must trust the production ML-DSA key and require hybrid signatures");
    require(chudware::security::release::findPqKey("") == nullptr,
            "the ML-DSA ring terminator must never match");
}

void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// The updater polls one GitHub release asset per target; the asset names are
// the platform/arch identity the release workflow publishes and signs.
void manifestUrlTests() {
    using chudware::update::manifestUrl;
    using chudware::update::releaseManifestUrl;
    const std::string base = "https://github.com/Chudware-Foundation/Chudware/releases/latest/download/";
    require(releaseManifestUrl("linux", "x86_64") == base + "update-linux-x86_64.json",
            "linux x86_64 manifest URL");
    require(releaseManifestUrl("macos", "arm64") == base + "update-macos-arm64.json",
            "macOS arm64 manifest URL");
    require(releaseManifestUrl("macos", "x86_64") == base + "update-macos-x86_64.json",
            "macOS x86_64 manifest URL");
    require(releaseManifestUrl("windows", "x86_64") == base + "update-windows-x86_64.json",
            "Windows x86_64 manifest URL");
#if defined(_WIN32)
    const char* platform = "windows";
#elif defined(__APPLE__)
    const char* platform = "macos";
#else
    const char* platform = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "arm64";
#else
    const char* arch = "x86_64";
#endif
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", "");
    require(manifestUrl() == releaseManifestUrl(platform, arch),
            "default manifest URL must be this build's GitHub release asset");
    const std::string custom = "https://updates.example.test/custom/update.json";
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", custom.c_str());
    require(manifestUrl() == custom,
            "CHUDWARE_UPDATE_MANIFEST_URL must replace the default verbatim");
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", "");
}

void stagedLifecycleTests(const fs::path& root) {
    using chudware::update::testing::StagedTransactionState;
    using chudware::update::testing::stagedTransactionState;
    using chudware::update::testing::transitionStagedTransaction;
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path metadata = root / "staged.json";
    writeFile(metadata, R"({"state":"staged","artifact":"update.bin","version":"2.0.0"})");
    std::string error;
    require(stagedTransactionState(metadata) == StagedTransactionState::Staged,
            "new transaction must begin staged");
    require(transitionStagedTransaction(metadata, StagedTransactionState::Staged,
                                        StagedTransactionState::Applying, &error),
            "handoff must atomically consume staged transaction");
    require(!transitionStagedTransaction(metadata, StagedTransactionState::Staged,
                                         StagedTransactionState::Applying, &error),
            "restart must not consume an applying transaction twice");
    require(transitionStagedTransaction(metadata, StagedTransactionState::Applying,
                                        StagedTransactionState::Staged, &error),
            "immediate handoff failure must restore retryable state");
    require(transitionStagedTransaction(metadata, StagedTransactionState::Staged,
                                        StagedTransactionState::Applying, &error),
            "restored transaction must be retryable");
    require(transitionStagedTransaction(metadata, StagedTransactionState::Applying,
                                        StagedTransactionState::Committed, &error),
            "verified replacement must commit transaction");
    require(!transitionStagedTransaction(metadata, StagedTransactionState::Staged,
                                         StagedTransactionState::Applying, &error),
            "committed transaction must never reapply");
}

// With automatic checks off, the worker starts but contacts nothing.
void automaticChecksOffTest(const fs::path& root) {
    fs::remove_all(root);
    chudware::update::Updater updater;
    updater.configure("1.0.0", root, root / "chudware");
    require(updater.automaticChecks(), "checks must be automatic by default");
    updater.setAutomaticChecks(false);
    require(!updater.automaticChecks() && fs::exists(root / "update-checks-off"),
            "turning checks off must persist");
    updater.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    require(updater.running() &&
                updater.snapshot().state == chudware::update::State::Idle,
            "no check may run while automatic checks are off");
    updater.stop();
    fs::remove(root / "update-checks-off");
    require(updater.automaticChecks(), "removing the marker must restore checks");
}

void localSecurityTests(const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    const std::string original = readFile(running);

    Updater updater;
    updater.configure("1.0.0", root / "data", running);
    std::string error;

#ifdef CHUDWARE_DEVELOPER_BUILD
    const fs::path valid = root / "valid.download";
    Manifest relabeled = validDomainManifest();
    relabeled.version = "1.2.3";
    const fs::path relabeledPath = root / "relabeled.download";
    writeFile(relabeledPath, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(relabeled, relabeledPath, &error),
            "artifact signature relabeled to a newer version must be rejected");
    Manifest wrongPlatform = validDomainManifest();
    wrongPlatform.platform = "windows";
    writeFile(relabeledPath, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(wrongPlatform, relabeledPath, &error),
            "artifact signature relabeled to another platform must be rejected");

    Updater equalUpdater;
    equalUpdater.configure("1.2.2", root / "equal-data", running);
    writeFile(relabeledPath, "signed artifact bytes\n");
    require(!equalUpdater.verifyAndStageDownloaded(validDomainManifest(), relabeledPath, &error),
            "equal semantic version must not stage");
    require(error.find("strict semantic-version upgrade") != std::string::npos,
            "equal version rejection must identify upgrade requirement");
    Updater downgradeUpdater;
    downgradeUpdater.configure("2.0.0", root / "downgrade-data", running);
    writeFile(relabeledPath, "signed artifact bytes\n");
    require(!downgradeUpdater.verifyAndStageDownloaded(validDomainManifest(), relabeledPath, &error),
            "downgrade must not stage");
    fs::remove_all(root / "data/updates");
    updater.configure("1.0.0", root / "data", running);
    writeFile(valid, "signed artifact bytes\n");
    require(updater.verifyAndStageDownloaded(validDomainManifest(), valid, &error),
            "artifact-v1 domain signature with known key id must verify");
    require(readFile(root / "data/updates/staged.json").find("\"key_id\":\"dev-test-v1\"") != std::string::npos,
            "staged metadata must retain the verified release key id");
    fs::remove_all(root / "data/updates");
#endif

    const fs::path corrupt = root / "corrupt.download";
    writeFile(corrupt, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(corruptManifest(), corrupt, &error),
            "corrupt artifact must be rejected");
    require(!fs::exists(corrupt), "corrupt artifact must be deleted");
    require(updater.snapshot().reportSerial == 1, "corrupt artifact must be reported once");
    writeFile(corrupt, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(corruptManifest(), corrupt, &error),
            "same corrupt artifact must still be rejected");
    require(!fs::exists(corrupt), "retried corrupt artifact must be deleted");
    require(updater.snapshot().reportSerial == 1,
            "same corrupt artifact must not be reported every retry loop");

    const fs::path wrong = root / "wrong-key.download";
    writeFile(wrong, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(wrongKeyManifest(), wrong, &error),
            "right checksum with wrong signing key must be rejected");
    require(error.find("Ed25519") != std::string::npos,
            "wrong-key rejection must name signature verification");
    require(!fs::exists(wrong), "wrong-key artifact must be deleted");
    require(updater.snapshot().reportSerial == 2, "wrong-key artifact must be reported once");
    writeFile(wrong, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(wrongKeyManifest(), wrong, &error),
            "retried wrong-key artifact must still be rejected");
    require(updater.snapshot().reportSerial == 2,
            "same wrong-key artifact must not be reported every retry loop");

    const fs::path unknown = root / "unknown-key.download";
    writeFile(unknown, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(unknownKeyManifest(), unknown, &error),
            "unknown release key id must be rejected");
    require(error.find("key id") != std::string::npos,
            "unknown-key rejection must name the release key id");
    require(!fs::exists(unknown), "unknown-key artifact must be deleted");
    require(updater.snapshot().reportSerial == 3,
            "unknown release key id must be reported once");

    Manifest truncated = wrongKeyManifest();
    truncated.size = 23;
    const fs::path shortDownload = root / "short.download";
    writeFile(shortDownload, "signed artifact bytes\n");
    require(!updater.verifyAndStageDownloaded(truncated, shortDownload, &error),
            "artifact shorter than the manifest size must be rejected");
    require(error.find("size does not match") != std::string::npos,
            "size rejection must name the size check");
    require(!fs::exists(shortDownload), "size-mismatched artifact must be deleted");

    require(readFile(running) == original, "running application was modified before verification");
    require(!fs::exists(root / "data/updates/staged.json"),
            "rejected artifact must never create staged metadata");
    std::cout << "security: corrupt=rejected+deleted+reported-once wrong-key=rejected+deleted+reported-once size-mismatch=rejected+deleted running-app=untouched\n";
}


#if defined(__linux__) && defined(CHUDWARE_DEVELOPER_BUILD)
void innerPayloadMismatchTest(const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running.AppImage";
    const std::string original = "RUNNING APP MUST STAY UNTOUCHED\n";
    writeFile(running, original);
    const fs::path artifact = root / "hostile.AppImage";
    const std::string inner =
        "{\"arch\":\"x86_64\",\"created_at\":\"2026-08-12T00:00:00Z\","
        "\"files\":[],\"key_id\":\"dev-test-v1\",\"platform\":\"linux\","
        "\"product\":\"Chudware\",\"schema\":\"chudware-payload-v1\","
        "\"version\":\"1.2.3\"}";
    writeFile(artifact,
        "#!/bin/sh\n[ \"$1\" = --appimage-extract ] || exit 2\n"
        "mkdir -p squashfs-root/usr/bin\n"
        "cat > squashfs-root/payload-manifest.v1.json <<'EOF'\n" + inner +
        "\nEOF\nprintf '%s' 'AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==' > squashfs-root/payload-manifest.v1.sig\n"
        "exit 0\n");
    // 0600, exactly as a streamed download lands: the inspector must make the
    // artifact executable itself, or every real update is rejected before its
    // inner payload is ever read.
    fs::permissions(artifact, fs::perms::owner_read | fs::perms::owner_write);
    Manifest outer;
    outer.version = "1.2.4";
    outer.platform = "linux";
    outer.arch = "x86_64";
    outer.keyId = "dev-test-v1";
    outer.sha256 = "ff7996098767e61f9636a82732d9df71498a7e3e4158502c2afc3f5a0934326e";
    outer.size = 465;
    outer.signature = "p10PNvDDkd9HSRzCZIfElWxtBlgvMSSxHiNQ0sG8fgii6BvLHzURsp4tqZsgzkIF0T6tMk19zvVKa+kBs74oBQ==";
    outer.pqKeyId = "dev-test-mldsa65-v1";
    outer.pqSignature = kInnerOuterPqSignature;
    outer.url = "fixture://signed-outer";
    Updater updater;
    updater.configure("1.0.0", root / "data", running);
    std::string error;
    require(!updater.verifyAndStageDownloaded(outer, artifact, &error),
            "valid outer artifact with invalid inner payload must be rejected");
    require(error.find("inner payload integrity failed") != std::string::npos ||
                error.find("Ed25519 identity signature") != std::string::npos,
            "payload rejection must identify the failing signed trust layer");
    require(!fs::exists(artifact), "inner-invalid artifact must be deleted");
    require(!fs::exists(root / "data/updates/staged.json"),
            "inner-invalid artifact must not create staged metadata");
    require(readFile(running) == original,
            "inner-invalid artifact must not touch the running fixture");
}
#endif

#if defined(_WIN32)
void windowsRollbackTests(const fs::path& root) {
    fs::remove_all(root);
    const fs::path install = root / "rollback-install";
    const fs::path rollback = root / "rollback-copy";
    fs::create_directories(install);
    fs::create_directories(rollback);
    writeFile(install / "owned.exe", "changed");
    writeFile(install / "unowned.txt", "leave me");
    writeFile(install / "new-owned.dll", "new file");
    writeFile(rollback / "owned.exe", "original");
    const fs::path state = root / "rollback-state.json";
    writeFile(state,
              R"({"files":[{"path":"owned.exe","existed":true},{"path":"new-owned.dll","existed":false}]})");
    std::string error;
    require(chudware::update::testing::restoreWindowsSnapshotForTest(
                install, rollback, state, &error),
            "Windows rollback must restore a valid snapshot");
    require(readFile(install / "owned.exe") == "original",
            "Windows rollback must restore exact owned bytes");
    require(!fs::exists(install / "new-owned.dll"),
            "Windows rollback must remove newly installed owned files");
    require(readFile(install / "unowned.txt") == "leave me",
            "Windows rollback must never alter unowned files");

    // Snapshots are hard links. A file Setup never replaced is still the snapshot itself.
    fs::create_hard_link(install / "owned.exe", rollback / "linked.exe");
    fs::rename(install / "owned.exe", install / "linked.exe");
    writeFile(state, R"({"files":[{"path":"linked.exe","existed":true}]})");
    require(chudware::update::testing::restoreWindowsSnapshotForTest(
                install, rollback, state, &error),
            "Windows rollback must accept a file that is still its own snapshot");
    require(readFile(install / "linked.exe") == "original",
            "Windows rollback must keep the bytes of an untouched file");

    // The helper saves files under their row number; see snapshot().
    fs::create_directories(install / "sidecars");
    writeFile(install / "sidecars" / "numbered.pyc", "changed");
    writeFile(rollback / "7", "original");
    writeFile(state, R"({"files":[{"path":"sidecars/numbered.pyc","existed":true,"saved":"7"}]})");
    require(chudware::update::testing::restoreWindowsSnapshotForTest(
                install, rollback, state, &error),
            "Windows rollback must restore a numbered snapshot");
    require(readFile(install / "sidecars" / "numbered.pyc") == "original",
            "Windows rollback must restore a numbered file to its own path");
}

// The helper starts only the installer the app verified, and nobody can swap it meanwhile.
void heldInstallerTests(const fs::path& root) {
    using chudware::update::testing::holdInstallerForTest;
    fs::remove_all(root);
    fs::create_directories(root / "real");
    const fs::path installer = root / "real" / "setup.exe", other = root / "other.exe";
    const std::string digest = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    writeFile(installer, "abc");
    writeFile(other, "abd");
    fs::path held;
    require(!holdInstallerForTest(other, digest, held), "a changed installer must be refused");
    require(!holdInstallerForTest(installer, "", held), "a missing digest must be refused");
    require(!holdInstallerForTest(root / "none.exe", digest, held),
            "a missing installer must be refused");
    {
        const auto hold = holdInstallerForTest(installer, digest, held);
        require(hold != nullptr, "the verified installer must be accepted");
        require(!std::ofstream(installer, std::ios::binary | std::ios::app),
                "a held installer must not be writable");
        require(!MoveFileExW(other.c_str(), installer.c_str(), MOVEFILE_REPLACE_EXISTING),
                "a held installer must not be replaceable");
        require(!MoveFileExW(installer.c_str(), (root / "moved.exe").c_str(), 0),
                "a held installer must not be movable");
        require(!MoveFileExW((root / "real").c_str(), (root / "moved").c_str(), 0),
                "the folder of a held installer must not be movable");
    }
    // A link to its folder can be pointed elsewhere, so the helper starts the real path.
    const std::string link = "mklink /J \"" + (root / "link").string() + "\" \"" +
                             (root / "real").string() + "\" >nul";
    require(std::system(link.c_str()) == 0, "could not make the test link");
    const auto linked = holdInstallerForTest(root / "link" / "setup.exe", digest, held);
    require(linked && held == fs::canonical(installer),
            "the helper must start the installer by its real path");

    // Windows must still be able to start a program that is held this way.
    wchar_t system[MAX_PATH];
    require(GetSystemDirectoryW(system, MAX_PATH) != 0, "could not find the system folder");
    fs::copy_file(fs::path(system) / "where.exe", root / "run.exe");
    const HANDLE program = CreateFileW((root / "run.exe").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                       nullptr, OPEN_EXISTING, 0, nullptr);
    require(program != INVALID_HANDLE_VALUE, "could not hold the test program");
    require(std::system(("\"\"" + (root / "run.exe").string() + "\" /? >nul\"").c_str()) == 0,
            "a held program must still start");
    CloseHandle(program);
    fs::remove(root / "link");
}

#ifdef CHUDWARE_DEVELOPER_BUILD
// Antivirus opens a finished download to scan it and holds it without delete
// sharing. Staging used to fail its rename at once and then throw from the
// cleanup delete, which ended the app from the update thread.
HANDLE holdAsScanner(const fs::path& path) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(handle != INVALID_HANDLE_VALUE, "could not hold the test download open");
    return handle;
}

void heldDownloadTests(const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    std::string error;

    // Held for a moment: staging waits for the scan and then succeeds.
    {
        Updater updater;
        updater.configure("1.0.0", root / "brief-data", running);
        const fs::path download = root / "brief.download";
        writeFile(download, "signed artifact bytes\n");
        const HANDLE scanner = holdAsScanner(download);
        std::thread release([scanner] {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            CloseHandle(scanner);
        });
        const bool staged = updater.verifyAndStageDownloaded(validDomainManifest(), download, &error);
        release.join();
        require(staged, "a download another process holds briefly must still stage");
        require(fs::is_regular_file(root / "brief-data/updates/staged.json"),
                "a briefly held download must leave staged metadata");
        require(!fs::exists(download), "a staged download must have moved into the update folder");
    }

    // Held until the updater is told to stop: staging reports the failure and
    // returns. Neither the rename nor the cleanup delete may throw.
    {
        Updater updater;
        updater.configure("1.0.0", root / "held-data", running);
        const fs::path download = root / "held.download";
        writeFile(download, "signed artifact bytes\n");
        const HANDLE scanner = holdAsScanner(download);
        std::thread stop([&updater] {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            updater.stop();
        });
        bool staged = true;
        bool threw = false;
        try {
            staged = updater.verifyAndStageDownloaded(validDomainManifest(), download, &error);
        } catch (...) {
            threw = true;
        }
        stop.join();
        CloseHandle(scanner);
        require(!threw, "a held download must not throw out of staging");
        require(!staged, "a download held until stop must not be reported as staged");
        require(error.find("could not atomically stage verified update") != std::string::npos,
                "a held download must report the staging failure");
        require(!fs::exists(root / "held-data/updates/staged.json"),
                "a held download must leave no staged metadata");
    }
}
#endif
#endif

void servedSecurityTest(const std::string& kind, const std::string& url,
                        const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    const std::string original = readFile(running);
    Updater updater;
    updater.configure("1.0.0", root / "data", running);
    Manifest manifest = kind == "wrong-key" ? wrongKeyManifest() : corruptManifest();
    manifest.url = url;
    std::string error;
    require(!updater.downloadAndStage(manifest, &error), "served hostile artifact must be rejected");
    if (updater.snapshot().reportSerial != 1)
        std::cerr << "served rejection detail: " << error << '\n';
    const auto first = updater.snapshot().reportSerial;
    require(first == 1, "served hostile artifact must be reported once");
    require(!updater.downloadAndStage(manifest, &error), "served hostile retry must be rejected");
    require(updater.snapshot().reportSerial == first, "served hostile retry must not re-report");
    require(readFile(running) == original, "served hostile artifact touched running app");
    require(!fs::exists(root / "data/updates/staged.json"), "served hostile artifact was staged");
    std::cout << "served-security: " << kind
              << " rejected=yes deleted=yes reported=1 running-app=untouched\n";
}

// A 404 for the manifest means no release for this target has been published
// yet. That is the normal state before the first release and must read as a
// quiet up-to-date, never as an HTTP error in the user's face.
void noReleaseTest(const std::string& endpoint, const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", endpoint.c_str());
    Updater updater;
    updater.configure("0.0.9", root / "data", running);
    updater.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const auto snap = updater.snapshot();
        // Idle (worker not yet scheduled) and Checking are both non-terminal.
        if (snap.state != State::Idle && snap.state != State::Checking) {
            require(snap.state == State::Current,
                    "missing release manifest (404) must map to Current, not Error");
            require(snap.message == "Chudware is up to date",
                    "missing release manifest must not surface an HTTP status to the user");
            break;
        }
        require(std::chrono::steady_clock::now() < deadline,
                "first update check never completed");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    updater.stop();
    std::cout << "check-once: no-release-404=current-quiet\n";
}

// Exercise the production manifest poller as well as the artifact verifier.
// Legacy minimum-version metadata must not change the ordinary update state,
// even when it is much higher than both the running and offered versions.
void manifestMetadataTest(const std::string& kind, const std::string& endpoint,
                          const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    const std::string original = "RUNNING APP MUST STAY UNTOUCHED\n";
    writeFile(running, original);
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", endpoint.c_str());
    const bool pqRejected = kind == "invalid-pq-signature" || kind == "legacy";
    const State expected = kind == "invalid-signature" || pqRejected ? State::Error
        : kind == "current" ? State::Current
        : kind == "available" ? State::Available : State::Staged;
    Updater updater;
    updater.configure(kind == "current" ? "1.2.2" : "1.0.0", root / "data", running);
    updater.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const auto snap = updater.snapshot();
        if (snap.state == expected) break;
        require(snap.state == State::Idle || snap.state == State::Checking ||
                    (expected != State::Available &&
                     (snap.state == State::Available || snap.state == State::Downloading)),
                ("unexpected manifest update state: " + snap.message).c_str());
        require(std::chrono::steady_clock::now() < deadline,
                ("manifest update never reached the expected state: " + snap.message).c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    updater.stop();
    const auto snap = updater.snapshot();
    require(snap.state == expected, "manifest update state must remain nonblocking");
    require(readFile(running) == original, "manifest check or staging modified the running app");
    const fs::path metadata = root / "data/updates/staged.json";
    if (expected == State::Staged) {
        require(chudware::update::testing::stagedTransactionState(metadata) ==
                    chudware::update::testing::StagedTransactionState::Staged,
                "verified manifest update must persist a staged transaction");
        require(snap.version == "1.2.2", "staged update must retain the verified version");
        require(snap.reportSerial == 0, "valid manifest update must not report a rejection");
    } else {
        require(!fs::exists(metadata), "unstaged manifest update must not persist a transaction");
        if (kind == "legacy") {
            // Rejected while parsing the manifest: nothing is downloaded.
            require(snap.message.find("ML-DSA-65 signature is missing") != std::string::npos,
                    "a hybrid client must refuse a legacy Ed25519-only manifest");
        } else if (expected == State::Error) {
            require(snap.reportSerial == 1, "invalid manifest artifact must report its rejection");
            require(snap.message.find(pqRejected ? "ML-DSA-65" : "Ed25519") != std::string::npos,
                    "high minimum metadata must not bypass signature verification");
            for (const auto& entry : fs::directory_iterator(root / "data/updates"))
                require(entry.path().filename() == "reported-rejections.txt",
                        "invalid manifest artifact must be deleted rather than staged");
        }
    }
    std::cout << "manifest-metadata: " << kind << " state=nonblocking running-app=untouched\n";
}

// Release verification against a REAL published release: point the production
// check-and-stage path at a live manifest URL (for example
// releaseManifestUrl("linux", "x86_64")) and require that it fetches the
// manifest, follows the release-asset redirect, downloads the artifact, and
// passes every verification gate (size, SHA-256, Ed25519 over the release
// keyring, and the inner payload manifest) before the atomic stage rename.
// Only runs when invoked with --live, so ctest never depends on the network.
void liveReleaseTest(const std::string& endpoint, const std::string& currentVersion,
                     const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path running = root / "running-app";
    writeFile(running, "RUNNING APP MUST STAY UNTOUCHED\n");
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", endpoint.c_str());
    Updater updater;
    updater.configure(currentVersion, root / "data", running);
    updater.start();
    // Staged is published only after the verified artifact and transaction
    // metadata have both been atomically persisted.
    const fs::path metadata = root / "data/updates/staged.json";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(20);
    std::string last;
    for (;;) {
        const auto snap = updater.snapshot();
        if (snap.message != last) {
            last = snap.message;
            std::cout << "live: [" << static_cast<int>(snap.state) << "] " << last
                      << std::endl;
        }
        if (snap.state == State::Staged) {
            std::cout << "live: staged " << snap.version << " over " << currentVersion << '\n';
            require(fs::exists(metadata), "staged update must have persisted metadata");
            break;
        }
        require(snap.state != State::Error && snap.state != State::ManualDownload &&
                    snap.state != State::Current,
                ("live release did not stage an update: " + snap.message).c_str());
        require(std::chrono::steady_clock::now() < deadline,
                ("live update never staged; last status: " + last).c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    updater.stop();
    require(readFile(running) == "RUNNING APP MUST STAY UNTOUCHED\n",
            "staging must not touch the running app");
    require(fs::exists(metadata), "live staged transaction metadata is missing");
    require(chudware::update::testing::stagedTransactionState(metadata) ==
                chudware::update::testing::StagedTransactionState::Staged,
            "live staged transaction is not in the Staged state");
    std::uintmax_t staged = 0;
    for (const auto& entry : fs::directory_iterator(root / "data/updates"))
        if (entry.is_regular_file() && entry.path().extension() != ".json")
            staged = std::max(staged, entry.file_size());
    require(staged > 0, "live staged artifact is empty");
    std::cout << "live: verified size+sha256+ed25519+inner-payload, staged " << staged
              << " bytes, running app untouched\n";
}

// The other half of an update: install the staged artifact over the running
// one. applyPlatformArtifact ends in execv, which would launch the GUI, so run
// this with the install directory on a noexec mount — the replacement is
// already on disk by then, and the blocked relaunch is what makes the result
// inspectable:
//   unshare -Ur -m sh -c 'mount -t tmpfs -o noexec tmpfs /mnt &&
//     test_updater --apply-once <staged root> /mnt/Chudware.AppImage'
void applyStagedOnceTest(const fs::path& root, const fs::path& installed) {
    const fs::path metadata = root / "data/updates/staged.json";
    require(fs::exists(metadata), "no staged update under this root; run --live first");
    fs::path staged;
    for (const auto& entry : fs::directory_iterator(root / "data/updates"))
        if (entry.is_regular_file() && entry.path().extension() != ".json")
            staged = entry.path();
    require(!staged.empty(), "staged artifact is missing");
    writeFile(installed, "OLD INSTALLED BUILD\n");
#ifndef _WIN32
    setenv("APPIMAGE", installed.c_str(), 1);
#endif
    Updater updater;
    updater.configure("0.1.0-beta.0", root / "data", installed);
    const auto result = updater.applyStagedBeforeWindow();
    const char* name = result == chudware::update::ApplyResult::Relaunching ? "Relaunching"
        : result == chudware::update::ApplyResult::Failed ? "Failed"
        : result == chudware::update::ApplyResult::ManualDownload ? "ManualDownload"
        : result == chudware::update::ApplyResult::Rejected ? "Rejected" : "NothingStaged";
    std::cout << "apply-once: result=" << name << std::endl;
    require(result == chudware::update::ApplyResult::Relaunching ||
                result == chudware::update::ApplyResult::Failed,
            "apply must reach the relaunch, not refuse the staged update");
    require(fs::file_size(installed) == fs::file_size(staged),
            "installed file is not the staged artifact's size");
    std::ifstream left(installed, std::ios::binary), right(staged, std::ios::binary);
    std::vector<char> a(1 << 20), b(1 << 20);
    std::uintmax_t compared = 0;
    while (left.read(a.data(), static_cast<std::streamsize>(a.size())) || left.gcount()) {
        right.read(b.data(), left.gcount());
        require(right.gcount() == left.gcount() &&
                    std::equal(a.begin(), a.begin() + left.gcount(), b.begin()),
                "installed bytes differ from the staged artifact");
        compared += static_cast<std::uintmax_t>(left.gcount());
    }
    require((fs::status(installed).permissions() & fs::perms::owner_exec) != fs::perms::none,
            "installed AppImage must be executable");
    std::cout << "apply-once: installed " << compared << " staged bytes over " << installed
              << ", executable, relaunch " << name << '\n';
}

// Runs the production check on whatever `root` already holds until the update is staged.
void stageOnceTest(const std::string& endpoint, const fs::path& root) {
    setEnv("CHUDWARE_UPDATE_MANIFEST_URL", endpoint.c_str());
    fs::create_directories(root);
    writeFile(root / "running-app", "RUNNING APP MUST STAY UNTOUCHED\n");
    Updater updater;
    updater.configure("1.0.0", root / "data", root / "running-app");
    updater.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (updater.snapshot().state != State::Staged) {
        require(updater.snapshot().state != State::Error,
                ("update did not stage: " + updater.snapshot().message).c_str());
        require(std::chrono::steady_clock::now() < deadline, "update never staged");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    // The stop below ends a check that is still running, so let one that would download
    // again get that far.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    require(updater.snapshot().state == State::Staged, "a staged update must stay on offer");
    updater.stop();
}

// The Microsoft Store version, with a Store that answers from here.
void storeUpdateTest(const fs::path& root) {
    fs::remove_all(root);
    fs::create_directories(root);
    std::atomic<int> checks{0};
    std::atomic<bool> offered{false}, reachable{true}, downloads{true};
    std::string installedVersion;
    fs::path installedDocument;
    chudware::update::StoreApi store;
    store.check = [&](chudware::update::StoreOffer& offer, std::string& error) {
        ++checks;
        offer.available = offered;
        offer.version = "2.0.0";
        if (!reachable) error = "no answer";
        return reachable.load();
    };
    store.download = [&](const std::function<void(int)>& percent, const std::function<bool()>&,
                         std::string& error) {
        percent(50);
        if (!downloads) error = "metered";
        return downloads.load();
    };
    store.install = [&](const std::string& version, const fs::path& document, std::string&) {
        installedVersion = version;
        installedDocument = document;
        return true;
    };
    Updater updater;
    updater.configureStore("1.0.0", root, root / "app", store);
    require(!updater.hasStagedUpdate(), "the Store version has no installer of its own");
    updater.start();
    const auto waitFor = [&](State state, int check, const char* message) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (checks < check || updater.snapshot().state != state) {
            require(std::chrono::steady_clock::now() < deadline, message);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    waitFor(State::Current, 1, "no update must read as up to date");
    offered = true;
    downloads = false;
    updater.requestCheckNow();
    waitFor(State::Staged, 2, "an update the Store will not download ahead must still be offered");
    require(updater.snapshot().version == "2.0.0", "the offered version must be shown");
    reachable = false;
    updater.requestCheckNow();
    waitFor(State::Staged, 3, "a failed check must keep the update on offer");
    reachable = true;
    downloads = true;
    updater.requestCheckNow();
    waitFor(State::Staged, 4, "a downloaded update must be offered");
    updater.requestRestart(root / "part.step+");
    updater.stop();
    require(updater.applyStagedAndRestart() == chudware::update::ApplyResult::Relaunching &&
                installedVersion == "2.0.0" && installedDocument == root / "part.step+",
            "the restart must have the Store install the update and reopen the document");
    fs::remove_all(root);
    std::cout << "store: offer, refused download, failed check, restart=ok\n";
}

#if defined(__linux__)
// An install that did not finish is not repeated at every launch, only when the user asks.
// "Restart to update" then installs it and replaces this process with the new version.
void failedThenRestartTest(const fs::path& root, const fs::path& document) {
    using namespace chudware::update::testing;
    const fs::path metadata = root / "data/updates/staged.json", app = root / "running-app";
    setEnv("APPIMAGE", app.c_str());
    require(transitionStagedTransaction(metadata, StagedTransactionState::Staged,
                                        StagedTransactionState::Applying),
            "no staged update to apply; run --stage-once first");
    Updater updater;
    updater.configure("1.0.0", root / "data", app);
    require(updater.applyStagedBeforeWindow() == chudware::update::ApplyResult::NothingStaged,
            "a failed install must not run again by itself");
    require(stagedTransactionState(metadata) == StagedTransactionState::Staged,
            "a failed install must keep the verified download");
    require(readFile(app) == "RUNNING APP MUST STAY UNTOUCHED\n", "launch changed the app");
    updater.requestRestart(document);
    updater.applyStagedAndRestart();
    require(false, "the restart must replace this process");
}
#endif

}  // namespace

int main(int argc, char** argv) {
    versionTests();
    manifestUrlTests();
    releaseKeyringTests();
    stagedLifecycleTests(fs::temp_directory_path() / "chudware-updater-state-test");
    automaticChecksOffTest(fs::temp_directory_path() / "chudware-updater-off-test");
    storeUpdateTest(fs::temp_directory_path() / "chudware-updater-store-test");
    if (argc == 5 && std::string(argv[1]) == "--served") {
        servedSecurityTest(argv[2], argv[3], argv[4]);
    } else if (argc == 4 && std::string(argv[1]) == "--check-once") {
        noReleaseTest(argv[2], argv[3]);
    } else if (argc == 5 && std::string(argv[1]) == "--manifest-metadata") {
        manifestMetadataTest(argv[2], argv[3], argv[4]);
    } else if (argc == 5 && std::string(argv[1]) == "--live") {
        liveReleaseTest(argv[2], argv[3], argv[4]);
    } else if (argc == 4 && std::string(argv[1]) == "--stage-once") {
        stageOnceTest(argv[2], argv[3]);
#if defined(__linux__)
    } else if (argc == 4 && std::string(argv[1]) == "--failed-then-restart") {
        failedThenRestartTest(argv[2], argv[3]);
#endif
    } else if (argc == 4 && std::string(argv[1]) == "--apply-once") {
        applyStagedOnceTest(argv[2], argv[3]);
    } else {
        localSecurityTests(fs::temp_directory_path() / "chudware-updater-test");
#ifdef CHUDWARE_DEVELOPER_BUILD
        hybridSignatureTests(fs::temp_directory_path() / "chudware-updater-hybrid-test");
#endif
    }
#if defined(__linux__) && defined(CHUDWARE_DEVELOPER_BUILD)
        if (argc == 1)
            innerPayloadMismatchTest(fs::temp_directory_path() / "chudware-updater-inner-test");
#endif
#if defined(_WIN32)
        windowsRollbackTests(fs::temp_directory_path() / "chudware-updater-test");
        heldInstallerTests(fs::temp_directory_path() / "chudware-updater-installer-test");
#ifdef CHUDWARE_DEVELOPER_BUILD
        if (argc == 1)
            heldDownloadTests(fs::temp_directory_path() / "chudware-updater-held-test");
#endif
#endif
    std::cout << "versions: semver+prerelease+beta-order=ok\n";
    std::cout << "manifest-url: github-release-asset per platform/arch, env override=ok\n";
    std::cout << "keyring: release-v1+release-ci-v1 trusted, unknown rejected\n";
    return 0;
}
