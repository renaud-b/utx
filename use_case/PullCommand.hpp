#pragma once

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "AbstractCommand.hpp"
#include "common/Logger.hpp"
#include "infrastructure/context/AppContext.hpp"
#include "infrastructure/deploy_config/StagingManager.hpp"
#include "infrastructure/download/ArtifactDownload.hpp"
#include "infrastructure/download/GraphReconstruction.hpp"
#include "infrastructure/download/RenderedSource.hpp"
#include "infrastructure/download/PullComparison.hpp"
#include "infrastructure/download/SafeDownload.hpp"
#include "infrastructure/download/SafePull.hpp"

namespace utx::app::use_case {

// Reconcile a tracked checkout against its remote manifest. Only files with
// a verified local baseline can be updated; local edits and staging are sacred.
class PullCommand final : public AbstractCommand {
public:
    explicit PullCommand(infrastructure::context::AppContext ctx)
        : ctx_(std::move(ctx)) {}

    [[nodiscard]]
    int execute(const std::vector<std::string>& args) override {
        bool dry_run = false;
        std::string api_target_override;

        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--help" || args[i] == "-h") {
                LOG_THIS_INFO("Usage: utx pull [--dry-run] [--api-target <host:port>]");
                LOG_THIS_INFO("  --dry-run    : Preview changes without writing (default: apply safe changes).");
                LOG_THIS_INFO("  --api-target: Override the network API target for this invocation.");
                return 0;
            }
            if (args[i] == "--dry-run") {
                dry_run = true;
            } else if (args[i] == "--debug") {
                // Global logging flag handled by main.cpp.
            } else if (args[i] == "--api-target") {
                if (++i >= args.size() || args[i].starts_with("--")) {
                    LOG_THIS_ERROR("Missing value for --api-target.");
                    return 1;
                }
                api_target_override = args[i];
            } else {
                LOG_THIS_ERROR("Unknown pull option: {}", args[i]);
                return 1;
            }
        }

        if (ctx_.project_config.deploy_chain.empty()) {
            LOG_THIS_ERROR("Missing project deploy chain in .utx/config.json.");
            return 1;
        }
        if (!infrastructure::download::safe_chain_id(ctx_.project_config.deploy_chain)) {
            LOG_THIS_ERROR("Invalid project deploy chain ID.");
            return 1;
        }

        const auto staging = infrastructure::deploy::StagingManager::load(ctx_.root);
        if (!staging) {
            LOG_THIS_ERROR("Cannot inspect staging: {}", staging.error());
            return 1;
        }

        if (!api_target_override.empty()) {
            ctx_.network_client.target = api_target_override;
        }

        const auto manifest_graph = ctx_.network_client.fetch_graph_state(ctx_.project_config.deploy_chain);
        if (!manifest_graph || !manifest_graph->root()) {
            LOG_THIS_ERROR("Cannot read remote manifest: {}",
                manifest_graph ? "missing graph root" : manifest_graph.error());
            return 1;
        }

        domain::DeployConfig remote;
        try {
            remote = infrastructure::download::GraphReconstruction::
                reconstruct_deploy_config(*manifest_graph->root());
        } catch (const std::exception& e) {
            LOG_THIS_ERROR("Cannot decode remote manifest: {}", e.what());
            return 1;
        }
        if (const auto validated = infrastructure::download::validate_destinations(
                ctx_.root, remote, infrastructure::download::DestinationValidationMode::ManifestOnly);
            !validated) {
            LOG_THIS_ERROR("Unsafe remote manifest: {}", validated.error());
            return 1;
        }

        std::optional<std::string> original_manifest;
        if (!dry_run) {
            const auto snapshot = infrastructure::download::read_local_file_nofollow(
                ctx_.root, ".utx.deploy.json", true);
            if (!snapshot || !snapshot->has_value()) {
                LOG_THIS_ERROR("Cannot safely read local deploy manifest.");
                return 1;
            }
            original_manifest = **snapshot;
            try {
                if (json(json::parse(*original_manifest).get<domain::DeployConfig>()) !=
                    json(ctx_.deploy_config)) {
                    LOG_THIS_ERROR("Local manifest changed since project load.");
                    return 1;
                }
            } catch (const std::exception&) {
                LOG_THIS_ERROR("Cannot parse local deploy manifest.");
                return 1;
            }
        }

        LOG_THIS_INFO("🔍 Comparing {} remote target(s) against local project{}",
                      remote.targets.size(), dry_run ? " (dry run; no writes)" : "");
        struct PlannedWrite {
            domain::DeployTarget remote;
            std::optional<std::string> expected_local_bytes;
            std::string remote_bytes;
        };
        std::vector<PlannedWrite> pending_writes;
        std::array<std::size_t, 6> counters{};
        auto report = [&](const std::string& path, infrastructure::download::PullDecision decision) {
            ++counters[static_cast<std::size_t>(decision.action)];
            LOG_THIS_INFO("  [{}] {} — {}", infrastructure::download::pull_action_name(decision.action),
                          path, decision.reason);
        };

        for (const auto& target : remote.targets) {
            const auto local_it = std::ranges::find_if(
                ctx_.deploy_config.targets,
                [&](const domain::DeployTarget& candidate) { return candidate.path == target.path; });
            std::optional<domain::DeployTarget> local;
            if (local_it != ctx_.deploy_config.targets.end()) {
                local = *local_it;
            }
            const bool staged = std::ranges::find(*staging, target.path) != staging->end();

            // Fail closed on unsafe local filesystem entries; never read through links.
            const auto local_bytes = infrastructure::download::read_local_file_nofollow(
                ctx_.root, target.path);
            if (!local_bytes) {
                report(target.path, {infrastructure::download::PullAction::Error, local_bytes.error()});
                continue;
            }

            // Chain/kind changes are conflicts even if their rendered bytes match.
            if (local && (local->chain != target.chain || local->kind != target.kind)) {
                report(target.path, {infrastructure::download::PullAction::Conflict,
                    "tracked chain ID or target kind changed remotely"});
                continue;
            }

            std::string remote_bytes;
            try {
                if (target.kind == domain::TargetKind::Artifact) {
                    const auto artifact = infrastructure::download::fetch_artifact(
                        ctx_.network_client.target, target.chain, target.last_synced_hash);
                    if (!artifact) {
                        report(target.path, {infrastructure::download::PullAction::Error,
                            artifact.error()});
                        continue;
                    }
                    remote_bytes = *artifact;
                } else if (infrastructure::download::render_contract(target.kind)) {
                    const auto rendered = infrastructure::download::fetch_rendered_source(
                        ctx_.network_client.target, target.chain, target.kind);
                    if (!rendered) {
                        report(target.path, {infrastructure::download::PullAction::Error,
                            rendered.error()});
                        continue;
                    }
                    remote_bytes = *rendered;
                } else {
                    infrastructure::chain::NetworkClient client{ctx_.network_client.target};
                    const auto graph = client.fetch_graph_state(target.chain);
                    if (!graph || !graph->root()) {
                        report(target.path, {infrastructure::download::PullAction::Error,
                            graph ? "missing graph root" : graph.error()});
                        continue;
                    }
                    remote_bytes = infrastructure::download::GraphReconstruction::
                        render_target(graph->root(), target.kind);
                }
            } catch (const std::exception& e) {
                report(target.path, {infrastructure::download::PullAction::Error,
                    std::string("remote reconstruction failed: ") + e.what()});
                continue;
            }

            const auto decision = infrastructure::download::classify_pull_target(
                local, target, staged, local_bytes, remote_bytes);
            report(target.path, decision);
            if (!dry_run && (decision.action == infrastructure::download::PullAction::Restore ||
                             decision.action == infrastructure::download::PullAction::Update)) {
                pending_writes.push_back(PlannedWrite{
                    .remote = target,
                    .expected_local_bytes = *local_bytes,
                    .remote_bytes = std::move(remote_bytes)
                });
            } else if (!dry_run && decision.action == infrastructure::download::PullAction::UpToDate &&
                       !staged && local) {
                // In the byte-equivalent case, repair a stale local status baseline,
                // but never alter explicit staging or the chain identity.
                for (auto& tracked : ctx_.deploy_config.targets) {
                    if (tracked.path == target.path) {
                        tracked.last_synced_hash = common::md5_hex(**local_bytes);
                        break;
                    }
                }
            }
        }

        // A removed remote target requires an explicit human decision: a pull
        // does not delete local files or silently remove entries from the manifest.
        for (const auto& target : ctx_.deploy_config.targets) {
            if (std::ranges::none_of(remote.targets, [&](const auto& r) {
                    return r.path == target.path; })) {
                report(target.path, {infrastructure::download::PullAction::RemoteRemoved,
                    "no longer in remote manifest; local file preserved"});
            }
        }

        std::size_t applied = 0;
        std::size_t write_errors = 0;
        if (!dry_run) {
            // Refuse to apply a plan based on an out-of-date local manifest.
            const auto current_manifest = infrastructure::download::read_local_file_nofollow(
                ctx_.root, ".utx.deploy.json", true);
            if (!current_manifest || !current_manifest->has_value() ||
                **current_manifest != *original_manifest) {
                LOG_THIS_ERROR("Local manifest changed while fetching remote content; no updates applied.");
                return 1;
            }

            for (const auto& change : pending_writes) {
                // Another shell may have staged this path after the preview.
                const auto latest_staging =
                    infrastructure::deploy::StagingManager::load(ctx_.root);
                if (!latest_staging ||
                    std::ranges::find(*latest_staging, change.remote.path) != latest_staging->end()) {
                    LOG_THIS_ERROR("[CONFLICT] {} — staging changed during pull",
                                   change.remote.path);
                    ++write_errors;
                    continue;
                }

                const auto installed = infrastructure::download::install_pulled_file_if_unchanged(
                    ctx_.root, change.remote.path,
                    change.expected_local_bytes, change.remote_bytes);
                if (!installed) {
                    LOG_THIS_ERROR("[CONFLICT] {} — {}", change.remote.path, installed.error());
                    ++write_errors;
                    continue;
                }

                const auto new_hash = common::md5_hex(change.remote_bytes);
                const auto existing = std::ranges::find_if(
                    ctx_.deploy_config.targets,
                    [&](const domain::DeployTarget& t) { return t.path == change.remote.path; });
                if (existing != ctx_.deploy_config.targets.end()) {
                    existing->last_synced_hash = new_hash;
                } else {
                    auto tracked = change.remote;
                    tracked.last_synced_hash = new_hash;
                    ctx_.deploy_config.targets.push_back(std::move(tracked));
                }
                ++applied;
                LOG_THIS_INFO("  [APPLIED] {}", change.remote.path);
            }

            const auto updated_config = json(ctx_.deploy_config);
            if (updated_config != json::parse(*original_manifest)) {
                const auto updated_manifest = updated_config.dump(4);
                const auto saved = infrastructure::download::install_pulled_file_if_unchanged(
                    ctx_.root, ".utx.deploy.json", original_manifest, updated_manifest);
                if (!saved) {
                    LOG_THIS_ERROR("Some files may have been updated, but saving the manifest failed: {}",
                                   saved.error());
                    return 1;
                }
            }
        }

        using infrastructure::download::PullAction;
        LOG_THIS_INFO(
            "Pull: {} current, {} to restore, {} to update, {} conflicts, "
            "{} remote removals, {} errors.{}",

            counters[static_cast<std::size_t>(PullAction::UpToDate)],
            counters[static_cast<std::size_t>(PullAction::Restore)],
            counters[static_cast<std::size_t>(PullAction::Update)],
            counters[static_cast<std::size_t>(PullAction::Conflict)],
            counters[static_cast<std::size_t>(PullAction::RemoteRemoved)],
            counters[static_cast<std::size_t>(PullAction::Error)],
            dry_run ? " No files or metadata changed." : ""
        );
        if (!dry_run) LOG_THIS_INFO("Applied {} safe update(s); {} write conflict(s). "
                                    "Staging and private config were not modified.",
                                    applied, write_errors);
        return (counters[static_cast<std::size_t>(PullAction::Error)] == 0 &&
                (dry_run || counters[static_cast<std::size_t>(PullAction::Conflict)] == 0) &&
                write_errors == 0) ? 0 : 1;
    }

private:
    infrastructure::context::AppContext ctx_;
};

} // namespace utx::app::use_case
