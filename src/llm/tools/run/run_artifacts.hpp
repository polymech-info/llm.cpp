#pragma once
//
// Per-invocation harvest of files that changed while `run` executed.
// Notifications are evidence. This collector decides what may be published.
//

#include "fs/file_watcher.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace media::llm::run {

enum class CollectionMode {
    Live,
    Snapshot,
    Hybrid,
    Unavailable
};

enum class ArtifactAttribution {
    Explicit,
    InvocationOutput,
    ProcessCorrelated,
    WorkspaceInferred,
    Ambiguous
};

struct RunIdentity {
    std::string tenant_id;
    std::string account_id;
    std::string session_id;
    std::string turn_id;
    std::string invocation_id;
};

struct ArtifactRoot {
    std::filesystem::path path;
    enum class Kind { Cwd, ConfigDir, InvocationOutput } kind = Kind::Cwd;
};

struct HarvestedArtifact {
    std::filesystem::path path;
    std::uint64_t bytes = 0;
    ArtifactRoot::Kind root = ArtifactRoot::Kind::Cwd;
    std::string change;       // created | rewritten
    std::string attribution;  // invocation_output | workspace_inferred | ambiguous
};

struct RootReport {
    ArtifactRoot::Kind root = ArtifactRoot::Kind::Cwd;
    CollectionMode mode = CollectionMode::Unavailable;
    bool overflow = false;
    bool watch_lost = false;
    bool snapshot_truncated = false;
    bool history_truncated = false;
    bool incomplete = false;
    std::error_code error;
};

struct ArtifactHarvest {
    std::vector<HarvestedArtifact> files;
    std::vector<RootReport> roots;
    bool truncated = false;
    bool incomplete = false;
    bool overlapping = false;
};

struct HarvestTiming {
    std::chrono::milliseconds initial_wait{20};
    std::chrono::milliseconds quiet_period{40};
    std::chrono::milliseconds maximum_wait{250};
};

class RunArtifactScope {
public:
    RunArtifactScope();
    RunArtifactScope(RunArtifactScope&& other) noexcept;
    RunArtifactScope& operator=(RunArtifactScope&& other) noexcept;
    RunArtifactScope(const RunArtifactScope&) = delete;
    RunArtifactScope& operator=(const RunArtifactScope&) = delete;
    ~RunArtifactScope();

    static RunArtifactScope begin(RunIdentity identity,
                                  std::filesystem::path cwd,
                                  std::filesystem::path config_dir,
                                  HarvestTiming timing = {});

    static RunArtifactScope begin(std::string session_id,
                                  std::string invocation_id,
                                  std::filesystem::path cwd,
                                  std::filesystem::path config_dir,
                                  HarvestTiming timing = {});

    ArtifactHarvest finish();
    const std::filesystem::path& output_dir() const noexcept;
    const RunIdentity& identity() const noexcept;

private:
    struct State;
    explicit RunArtifactScope(std::unique_ptr<State> state);
    void release() noexcept;

    std::unique_ptr<State> state_;
    bool finished_ = false;
};

std::filesystem::path run_invocation_output_dir(const RunIdentity& identity,
                                                const std::filesystem::path& config_dir);

const char* attribution_token(ArtifactAttribution attribution) noexcept;

void attach_run_artifacts(nlohmann::json& envelope, const ArtifactHarvest& harvest);

void end_run_artifact_session(const std::string& tenant_id,
                              const std::string& account_id,
                              const std::string& session_id);

/// Test hooks. Production callers leave the defaults alone.
void reset_run_artifact_cache_for_test();
void set_watch_history_capacity_for_test(std::size_t capacity);
void set_snapshot_walk_cap_for_test(std::size_t cap);

} // namespace media::llm::run
