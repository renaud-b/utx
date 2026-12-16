#pragma once

#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <future>
#include <atomic>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "AbstractCommand.hpp"
#include "common/Hash.hpp"
#include "common/HumanReadableSize.hpp"
#include "common/Logger.hpp"
#include "common/ThreadPool.hpp"
#include "domain/Types.hpp"
#include "infrastructure/context/AppContext.hpp"
#include "infrastructure/deploy_config/DeployConfig.hpp"
#include "infrastructure/download/SafeDownload.hpp"
#include "infrastructure/download/ArtifactDownload.hpp"
#include "infrastructure/download/GraphReconstruction.hpp"
#include "infrastructure/download/RenderedSource.hpp"
#include "infrastructure/inspection/ChainInspection.hpp"

namespace utx::app::use_case {
    namespace fs = std::filesystem;
    namespace app_domain = utx::app::domain;
    namespace graph = utx::domain::graph;

    class DownloadCommand final : public AbstractCommand {
    public:
        static constexpr size_t kMaxParallelDownloads = 8;

        explicit DownloadCommand(infrastructure::context::AppContext ctx)
            : ctx_(std::move(ctx)) {}

        [[nodiscard]]
        int execute(const std::vector<std::string>& args) override {
            if (args.size() < 3 || args[2] == "--help" || args[2] == "-h") {
                LOG_THIS_INFO(
                    "Usage: utx download <manifest_chain_id> [--api-target <host:port>] [--chain <id>] [--dry-run] [--yes] [--no-avatar]");
                LOG_THIS_INFO("  <manifest_chain_id>        : Chain that stores .utx.deploy.json.");
                LOG_THIS_INFO("  --api-target <host:port>   : Override the network API target.");
                LOG_THIS_INFO("  --chain <id>               : Alias for the manifest chain id.");
                LOG_THIS_INFO("  --dry-run                  : Fetch and decode remote state without writing files.");
                LOG_THIS_INFO("  --yes                      : Accept downloading without an interactive prompt.");
                LOG_THIS_INFO("  --no-avatar                : Do not preview the publisher's picture.");
                return 1;
            }

            std::string manifest_chain_id;
            std::string api_target_override;
            bool dry_run = false;
            bool assume_yes = false;
            bool show_avatar = true;

            for (size_t i = 2; i < args.size(); ++i) {
                const auto& arg = args[i];
                if (arg == "--api-target" && i + 1 < args.size()) {
                    api_target_override = args[++i];
                    continue;
                }
                if (arg == "--chain" && i + 1 < args.size()) {
                    manifest_chain_id = args[++i];
                    continue;
                }
                if (arg == "--dry-run") {
                    dry_run = true;
                    continue;
                }
                if (arg == "--yes") {
                    assume_yes = true;
                    continue;
                }
                if (arg == "--no-avatar") {
                    show_avatar = false;
                    continue;
                }
                if (arg.rfind("--", 0) == 0) {
                    continue;
                }
                if (manifest_chain_id.empty()) {
                    manifest_chain_id = arg;
                }
            }

            if (manifest_chain_id.empty()) {
                manifest_chain_id = ctx_.project_config.deploy_chain;
            }

            if (manifest_chain_id.empty()) {
                LOG_THIS_ERROR("{}❌ Missing manifest chain id.{}", app_domain::color::red, app_domain::color::reset);
                return 1;
            }

            if (!infrastructure::download::safe_chain_id(manifest_chain_id)) {
                LOG_THIS_ERROR("Invalid manifest chain ID");
                return 1;
            }

            if (!api_target_override.empty()) {
                ctx_.network_client.target = api_target_override;
                ctx_.project_config.api_target = api_target_override;
            } else if (!ctx_.project_config.api_target.empty()) {
                ctx_.network_client.target = ctx_.project_config.api_target;
            }

            const auto download_started_at = std::chrono::steady_clock::now();

            LOG_THIS_INFO("{}⬇️ Downloading manifest from chain {} via {}...{}",
                          app_domain::color::cyan,
                          manifest_chain_id,
                          ctx_.network_client.target,
                          app_domain::color::reset);
            if (dry_run) {
                LOG_THIS_INFO("{}🧪 Dry run enabled: no local files will be written.{}",
                              app_domain::color::yellow,
                              app_domain::color::reset);
            }

            auto manifest_graph = ctx_.network_client.fetch_graph_state(manifest_chain_id);
            if (!manifest_graph || !manifest_graph->root()) {
                LOG_THIS_ERROR("{}❌ Could not fetch manifest graph: {}{}",
                               app_domain::color::red,
                               manifest_graph ? "Missing manifest root" : manifest_graph.error(),
                               app_domain::color::reset);
                return 1;
            }

            app_domain::DeployConfig deploy_config;
            try {
                deploy_config = infrastructure::download::GraphReconstruction::reconstruct_deploy_config(*manifest_graph->root());
            } catch (const std::exception&) {
                LOG_THIS_ERROR("Invalid deploy manifest");
                return 1;
            }
            const auto validation_mode = dry_run
                ? infrastructure::download::DestinationValidationMode::ManifestOnly
                : infrastructure::download::DestinationValidationMode::RequireNewFiles;
            if (auto validation = infrastructure::download::validate_destinations(
                    ctx_.root, deploy_config, validation_mode); !validation) {
                LOG_THIS_ERROR("Download refused: {}", validation.error());
                return 1;
            }

            // Preview the node-reported chain owners before fetching file contents.
            // Their decentralized profiles are descriptive only; the owner addresses
            // come from the chain configuration, never from the manifest or profiles.
            const auto info = infrastructure::inspection::fetch_chain_info(
                ctx_.network_client.target, manifest_chain_id);
            if (!info) {
                LOG_THIS_ERROR("Download refused: {}", info.error());
                return 1;
            }

            infrastructure::inspection::print_chain_info(*info, std::cout, show_avatar);
            LOG_THIS_INFO("  Repository files: {}", deploy_config.targets.size());
            if (!infrastructure::inspection::download_approved(
                    dry_run, assume_yes, std::cin, std::cout)) {
                LOG_THIS_INFO("Download cancelled: no files were written.");
                return 1;
            }

            ctx_.deploy_config = deploy_config;
            ctx_.project_config.deploy_chain = manifest_chain_id;

            struct DownloadOutcome {
                std::string path;
                std::string chain;
                std::string error;
                std::size_t bytes{0};
                std::string downloaded_hash;
            };

            std::vector<DownloadOutcome> outcomes(ctx_.deploy_config.targets.size());
            std::atomic<std::size_t> completed{0};

            const std::size_t worker_count = std::max<std::size_t>(
                1,
                std::min<std::size_t>(kMaxParallelDownloads, ctx_.deploy_config.targets.size()));

            LOG_THIS_INFO("{}🧵 Downloading {} target(s) with up to {} workers...{}",
                          app_domain::color::cyan,
                          ctx_.deploy_config.targets.size(),
                          worker_count,
                          app_domain::color::reset);

            utx::common::ThreadPool pool(worker_count);
            std::vector<std::future<void>> futures;
            futures.reserve(ctx_.deploy_config.targets.size());

            std::atomic<bool> loader_running{true};
            std::thread loader_thread;
            if (!ctx_.deploy_config.targets.empty()) {
                loader_thread = std::thread([&]() {
                    const std::array<char, 4> spinner{'|', '/', '-', '\\'};
                    std::size_t tick = 0;
                    while (loader_running.load()) {
                        const auto done = completed.load();
                        std::cout << "\r" << app_domain::color::cyan
                                  << "⏳ " << spinner[tick % spinner.size()]
                                  << " Downloading " << done << "/" << ctx_.deploy_config.targets.size()
                                  << " target(s)..." << app_domain::color::reset << std::flush;
                        ++tick;
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }

                    const auto done = completed.load();
                    std::cout << "\r" << std::string(80, ' ') << "\r"
                              << app_domain::color::cyan
                              << "⏳ Downloading " << done << "/" << ctx_.deploy_config.targets.size()
                              << " target(s)..." << app_domain::color::reset << std::flush;
                });
            }

            for (std::size_t index = 0; index < ctx_.deploy_config.targets.size(); ++index) {
                const auto target = ctx_.deploy_config.targets[index];
                futures.emplace_back(pool.enqueue([this, target, dry_run, index, &outcomes, &completed]() {
                    auto& outcome = outcomes[index];
                    outcome.path = target.path;
                    outcome.chain = target.chain;

                    if (target.chain.empty()) {
                        outcome.error = "missing chain id";
                        ++completed;
                        return;
                    }

                    try {
                        std::string content;
                        if (target.kind == app_domain::TargetKind::Artifact) {
                            auto bytes = infrastructure::download::fetch_artifact(
                                ctx_.network_client.target, target.chain, target.last_synced_hash);
                            if (!bytes) {
                                outcome.error = bytes.error();
                                ++completed;
                                return;
                            }
                            content = std::move(*bytes);
                        } else if (infrastructure::download::render_contract(target.kind)) {
                            auto rendered = infrastructure::download::fetch_rendered_source(
                                ctx_.network_client.target, target.chain, target.kind);
                            if (!rendered) {
                                outcome.error = rendered.error();
                                ++completed;
                                return;
                            }
                            content = std::move(*rendered);
                        } else {
                            infrastructure::chain::NetworkClient local_client{ctx_.network_client.target};
                            auto file_graph = local_client.fetch_graph_state(target.chain);
                            if (!file_graph || !file_graph->root()) {
                                outcome.error = file_graph ? "missing graph root" : file_graph.error();
                                ++completed;
                                return;
                            }
                            content = infrastructure::download::GraphReconstruction::render_target(
                                file_graph->root(), target.kind);
                        }
                        outcome.bytes = content.size();
                        outcome.downloaded_hash = common::md5_hex(content);
                        if (!dry_run) {
                            if (auto result = infrastructure::download::write_new_file(
                                    ctx_.root, target.path, content); !result)
                                outcome.error = result.error();
                        }
                    } catch (const std::exception&) {
                        outcome.error = "Failed to reconstruct target";
                    }
                    ++completed;
                }));
            }

            for (auto& future : futures) {
                future.get();
            }

            loader_running = false;
            if (loader_thread.joinable()) {
                loader_thread.join();
            }

            if (!ctx_.deploy_config.targets.empty()) {
                std::cout << std::endl;
            }

            size_t downloaded = 0;
            size_t failed = 0;
            std::uint64_t restored_bytes = 0;

            for (auto& target : ctx_.deploy_config.targets) {
                const auto it = std::ranges::find_if(outcomes, [&](const auto& outcome) {
                    return outcome.path == target.path && outcome.chain == target.chain;
                });
                if (it == outcomes.end()) {
                    ++failed;
                    continue;
                }

                if (target.chain.empty()) {
                    LOG_THIS_WARN("{}⚠️ Skipping {} because it has no chain id.{}",
                                  app_domain::color::yellow,
                                  target.path,
                                  app_domain::color::reset);
                    ++failed;
                    continue;
                }

                if (!it->error.empty()) {
                    LOG_THIS_ERROR("{}❌ Could not restore {} on chain {}: {}{}",
                                   app_domain::color::red,
                                   target.path,
                                   target.chain,
                                   it->error,
                                   app_domain::color::reset);
                    ++failed;
                    continue;
                }

                if (dry_run) {
                    LOG_THIS_INFO("{}🧪 Would restore {} ({}){}",
                                  app_domain::color::yellow,
                                  target.path,
                                  utx::common::human_readable_bytes(it->bytes),
                                  app_domain::color::reset);
                } else {
                    // The remote manifest hash describes the publisher's source
                    // bytes. A generator may normalize formatting; a freshly
                    // downloaded file must be CLEAN against its actual bytes.
                    target.last_synced_hash = it->downloaded_hash;
                    LOG_THIS_INFO("{}✅ Downloaded {} ({}){}",
                                  app_domain::color::green,
                                  target.path,
                                  utx::common::human_readable_bytes(it->bytes),
                                  app_domain::color::reset);
                }
                restored_bytes += it->bytes;
                ++downloaded;
            }

            if (!dry_run && failed == 0) {
                const auto manifest = json(ctx_.deploy_config).dump(4);
                const auto local = json(ctx_.project_config).dump(4);
                if (auto result = infrastructure::download::write_new_file(
                        ctx_.root, ".utx.deploy.json", manifest); !result) {
                    LOG_THIS_ERROR("Cannot save manifest: {}", result.error());
                    return 1;
                }
                if (auto result = infrastructure::download::write_new_file(
                        ctx_.root, ".utx/config.json", local); !result) {
                    LOG_THIS_ERROR("Cannot save local configuration: {}", result.error());
                    return 1;
                }
            }

            const auto download_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - download_started_at).count();

            LOG_THIS_INFO("{}🎯 Download complete: {} file(s) {}, {} failed, {} total in {} ms.{}",
                          dry_run ? app_domain::color::yellow : app_domain::color::green,
                          downloaded,
                          dry_run ? "would be restored" : "restored",
                          failed,
                          utx::common::human_readable_bytes(restored_bytes),
                          download_elapsed_ms,
                          app_domain::color::reset);

            return failed == 0 ? 0 : 1;
        }

    private:
        infrastructure::context::AppContext ctx_;
    };
}
