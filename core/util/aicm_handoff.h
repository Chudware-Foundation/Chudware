// AICM handoff — desktop shared memory or tenant-private mesh publication.
//
// Producer (libchudware / hostd session): publish(key, bytes) returns a URI for
// a POSIX shared-memory object (Linux), named file mapping (Windows), or a
// private mesh file (tenant cells/configured publication root):
//
//   aicm-shm://<name>     POSIX shm / Windows named mapping
//   <filesystem path>     private mesh file, or desktop shm-unavailable fallback
//
// Consumer (host loadDocMesh / render::loadAicmFile): map(uri) returns bytes valid
// until unmap(). Private files use no-follow opens and read-only POSIX mappings;
// desktop fallback paths use a normal disk read. In the publishing process
// large fallbacks can be mapped read-only. A live Windows file view defers
// removal of that file until the view is unmapped.
//
// Same-process readers can pin the producer's immutable buffer while it is live.
// Other readers open the published shm object or mesh file.
//
// Keys need only be unique within the publishing process (e.g. "docid_r12", "field_3").
// Desktop shared objects/fallback names are scoped by process id. In a tenant cell,
// CHUDWARE_CELL_STATE selects <state>/mesh instead: private files have server-minted
// opaque names unrelated to keys, and contain raw AICM bytes (no shm size header).
// Older revisions for the same doc prefix can be released via release / release_older_than.
// On Linux a process removes, before its first publication, the shared objects of publishers
// that were killed; Windows drops a mapping by itself when its last handle closes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace chudware {
namespace aicm_handoff {

// True when uri is an aicm-shm:// handoff (not a filesystem path).
bool is_shm_uri(const std::string& uri);

// Configure a private publication directory before publishing (hostd/tests).
// Empty root restores CHUDWARE_CELL_STATE/mesh, or desktop defaults if unset.
// The directory must be absolute, owned by this user, mode 0700, and symlink-free;
// a missing final component is created. Unsupported platforms fail closed.
// An invalid nonempty configuration remains selected, so publication cannot fall
// back to desktop shm/temp files. Existing publications remain releasable.
bool set_publication_root(const std::string& root, std::string& err);

// Publish bytes under `key`. Cell/configured-root mode returns an opaque .aicm
// file path, or empty on failure (never falls back outside the root). Desktop mode
// returns aicm-shm://… or a temp-file path if shm creation failed.
std::string publish(const std::string& key, const uint8_t* data, size_t n);
// Publish one immutable packet assembled from consecutive ranges. Data
// must remain valid until this function returns. No ranges are retained.
struct ByteRange {
    const uint8_t* data;
    size_t size;
};
std::string publish_ranges(const std::string& key, const std::vector<ByteRange>& ranges,
                           uint64_t mapping_budget);
// Same-process readers pin live immutable producer storage directly. After
// it expires, the OS mapping or file remains readable until release.
// The publisher must never modify the vector through a mutable alias.
// Identical packets may share one publication. The final release removes
// it. Up to 256 mappings share the smaller of mapping_budget and 256 MiB.
// Additional packets use the same file transport as an unavailable mapping.
std::string publish_shared(const std::string& key,
                           std::shared_ptr<const std::vector<uint8_t>> bytes,
                           uint64_t mapping_budget = UINT64_MAX);
// Study results can be reopened for the lifetime of the engine. Bound their
// combined shared memory and handle use, keeping further results in files.
// Identical plots reuse an existing publication after a byte comparison.
std::string publish_study(const std::vector<uint8_t>& bytes, uint64_t mapping_budget);
inline std::string publish(const std::string& key, const std::vector<uint8_t>& bytes) {
    return publish(key, bytes.data(), bytes.size());
}

// Map a handoff URI (or filesystem path) for reading. On success *data points at
// *size bytes valid until unmap(), remapping, or destruction. Returns false
// and sets err on failure.
// In private-root mode only opaque mesh paths beneath that root are admitted,
// opened without following symlinks, and mapped read-only (cached bytes stay pinned).
// Desktop filesystem paths read into a heap buffer owned by the Mapping.
struct Mapping {
    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping();

    const uint8_t* data = nullptr;
    size_t size = 0;
    // Platform private — do not touch.
    void* impl = nullptr;
};
bool map(const std::string& uri, Mapping& out, std::string& err);
void unmap(Mapping& m);

// Drop a published object (shm/file unlink + in-process cache). Safe if never published.
void release(const std::string& key);

// Release every cached/published key whose name starts with the document prefix
// and whose trailing "_rN" revision is strictly less than `keep_rev`. Used after
// a rebuild so old revision shm objects/files do not accumulate forever.
void release_older_than(const std::string& doc_id, long keep_rev);

// Release every key for this document (all revisions). Call from doc_close.
void release_doc(const std::string& doc_id);

// Release every cached publish (all docs). Call from hostd process teardown so
// kill/drain does not leave orphaned shm objects or cell mesh files. atexit-registered
// on first publish as a backstop for clean process exit.
void release_all();

// Sanitize doc_id + revision into a stable per-process key (no path separators).
std::string key_for(const std::string& doc_id, long revision);

}  // namespace aicm_handoff
}  // namespace chudware
