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
#include "infrastructure/download/PullComparison.hpp"
#include "infrastructure/download/SafeDownload.hpp"
#include "infrastructure/download/SafePull.hpp"

namespace utx::app::use_case {

// Preview the remote project against a tracked local checkout. Unlike a
// download, pull must understand existing files and never implicitly replace
// anything. This first step is intentionally read-only.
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
                LOG_THIS_INFO("Usage: utx pull --dry-run [--api-target <host:port>]");
                LOG_THIS_INFO("  --dry-run    : Compare local files against remote state without writing.");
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

        if (!dry_run) {
            LOG_THIS_ERROR("Safe file updates are not implemented yet; use 'utx pull --dry-run'.");
            return 1;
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

        LOG_THIS_INFO("🔍 Comparing {} remote target(s) against local project (dry run; no writes)",
                      remote.targets.size());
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

            report(target.path, infrastructure::download::classify_pull_target(
                local, target, staged, local_bytes, remote_bytes));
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

        using infrastructure::download::PullAction;
        LOG_THIS_INFO(
            "Pull preview: {} current, {} to restore, {} to update, {} conflicts, "
            "{} remote removals, {} errors. No files or metadata changed.",
            counters[static_cast<std::size_t>(PullAction::UpToDate)],
            counters[static_cast<std::size_t>(PullAction::Restore)],
            counters[static_cast<std::size_t>(PullAction::Update)],
            counters[static_cast<std::size_t>(PullAction::Conflict)],
            counters[static_cast<std::size_t>(PullAction::RemoteRemoved)],
            counters[static_cast<std::size_t>(PullAction::Error)]
        );
        return counters[static_cast<std::size_t>(PullAction::Error)] == 0 ? 0 : 1;
    }

private:
    infrastructure::context::AppContext ctx_;
};

} // namespace utx::app::use_case
