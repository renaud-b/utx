#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "common/Hash.hpp"
#include "domain/Types.hpp"

namespace utx::app::infrastructure::download {

enum class PullAction {
    UpToDate,
    Restore,
    Update,
    Conflict,
    RemoteRemoved,
    Error
};

inline std::string_view pull_action_name(PullAction action) {
    switch (action) {
        case PullAction::UpToDate: return "UP-TO-DATE";
        case PullAction::Restore: return "RESTORE";
        case PullAction::Update: return "UPDATE";
        case PullAction::Conflict: return "CONFLICT";
        case PullAction::RemoteRemoved: return "REMOTE-REMOVED";
        case PullAction::Error: return "ERROR";
    }
    return "ERROR";
}

struct PullDecision {
    PullAction action;
    std::string reason;
};

// Byte comparisons are decisive only for local file safety. A graph may have
// the same semantic state despite generator formatting differences.
// last_synced_hash is a local MD5 baseline, not a canonical graph commitment.
inline PullDecision classify_pull_target(
    const std::optional<domain::DeployTarget>& local_target,
    const domain::DeployTarget& remote_target,
    bool staged,
    const std::expected<std::optional<std::string>, std::string>& local_bytes,
    std::string_view remote_bytes
) {
    if (!local_bytes) return {PullAction::Error, local_bytes.error()};

    if (local_target &&
        (local_target->chain != remote_target.chain ||
         local_target->kind != remote_target.kind)) {
        return {PullAction::Conflict, "tracked chain ID or target kind changed remotely"};
    }

    if (!local_bytes->has_value()) {
        if (staged) {
            return {PullAction::Conflict, "staged file is missing locally"};
        }
        return {PullAction::Restore, "file is missing locally"};
    }

    if (!local_target) {
        return {PullAction::Conflict, "destination exists locally but is not tracked"};
    }

    if (**local_bytes == remote_bytes) {
        return {PullAction::UpToDate,
                staged ? "same bytes; existing staging preserved" : "same bytes"};
    }

    if (staged) {
        return {PullAction::Conflict, "file is staged and differs from remote"};
    }

    if (local_target->last_synced_hash.empty()) {
        return {PullAction::Conflict, "no local synchronization baseline"};
    }

    if (common::md5_hex(**local_bytes) != local_target->last_synced_hash) {
        return {PullAction::Conflict, "local edits differ from last synchronized bytes"};
    }

    return {PullAction::Update, "local bytes unchanged since last sync; remote differs"};
}

} // namespace utx::app::infrastructure::download
