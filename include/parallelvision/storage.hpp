#pragma once
#include "common/filesystem.hpp"
#include "parallelvision/scheduler.hpp"
#include <string>

namespace pv::storage {
struct Manifest {
    std::uint64_t job_id;
    std::string owner;
    Operation operation;
    Priority priority;
    int width, height;
    std::string input_path;
    std::uint64_t input_bytes;
    std::string input_sha256;
    std::vector<TileRect> tiles; // IDs are 1-based, exactly as A/B
};
struct StoredTile { TileResult result; TileRect rect; };
struct RecoveryJob {
    Manifest manifest;
    std::vector<Attempt> committed;
    std::vector<std::uint64_t> missing;
    bool result_ready;
};
enum class FailureAction { fix_request, wait_for_space, stop_storage };
FailureAction failure_action(oslab::fs::ErrorCode code) noexcept;

// Owned by the server event loop. A validates ownership; D validates current
// PID/attempt using Scheduler::begin_commit BEFORE calling store_tile.
class JobStorage {
public:
    explicit JobStorage(oslab::fs::FileSystem& fs);
    // Writes input then manifest; returns when both are durable. Cleans this
    // unsubmitted directory on failure if storage remains writable.
    Manifest create_job(std::uint64_t job_id, const std::string& owner,
                        Operation operation, Priority priority, const Bytes& encoded);
    Manifest manifest(std::uint64_t job_id);
    Image read_source(std::uint64_t job_id);
    // Refuses to overwrite a different committed record. Same attempt/PID/pixels
    // is idempotent. Rejecting an uncommitted stale attempt is still D's job.
    void store_tile(const TileResult& result);
    StoredTile read_tile(std::uint64_t job_id, std::uint64_t tile_id);
    // Requires all valid tiles; writes result.png before the result.json marker.
    Bytes finalize(std::uint64_t job_id);
    Bytes read_result(std::uint64_t job_id); // verifies result.json length/hash
    // No manifest means an unpublished upload. Corruption and I/O errors propagate.
    std::optional<RecoveryJob> inspect_recovery(std::uint64_t job_id);
    void discard_unsubmitted(std::uint64_t job_id); // never call for queued jobs
    static std::string job_path(std::uint64_t job_id);
    static std::string tile_path(std::uint64_t job_id, std::uint64_t tile_id);
private:
    oslab::fs::FileSystem& fs_;
};
} // namespace pv::storage
