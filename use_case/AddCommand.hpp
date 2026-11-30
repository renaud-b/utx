#pragma once

#include <filesystem>
#include <utility>
#include "AbstractCommand.hpp"
#include "common/Logger.hpp"
#include "common/Uuid.hpp"
#include "infrastructure/context/AppContext.hpp"
#include "infrastructure/deploy_config/DeployConfig.hpp"
#include "infrastructure/deploy_config/StagingManager.hpp"
#include "infrastructure/ignore/IgnoreManager.hpp"

namespace utx::app::use_case {
    namespace fs = std::filesystem;

    /** Marker interface for command objects in the application domain. */
    class AddCommand final : public AbstractCommand {
    public:
        explicit AddCommand(
            infrastructure::context::AppContext  ctx
        ) :
        ctx_(std::move(ctx)) {}

        [[nodiscard]]
        int execute(const std::vector<std::string>& args) override {
            if (args.size() < 3 || args[2] == "--help" || args[2] == "-h") {
                LOG_THIS_INFO(
                    "Usage: utx add <path> [<path> ...] [--chain <id>] [--kind <kind>] [--force]");
                LOG_THIS_INFO("  --chain <id>       : Specify the target chain ID (optional).");
                LOG_THIS_INFO("  --kind <kind>      : Specify the target kind (Graph, Html, Js, Cpp, Css, Markdown, Artifact).");
                LOG_THIS_INFO("  --force            : Force adding even if ignored by .utxignore.");
                LOG_THIS_INFO("  Note: genesis labels and Go deploys are not supported by the current V1 node deploy protocol.");
                return 1;
            }

            bool force = false;
            std::optional<std::string> chain_opt;
            std::optional<domain::TargetKind> kind_opt;
            std::vector<fs::path> target_paths;

            for (size_t i = 2; i < args.size(); ++i) {
                if (args[i] == "--force") {
                    force = true;
                    continue;
                }
                if (args[i] == "--debug") {
                    // main.cpp already handles the global logging flag.
                    continue;
                }
                if (args[i] == "--label" || args[i] == "--labels") {
                    LOG_THIS_ERROR(
                        "❌ Genesis labels are not supported by the current V1 node deploy protocol."
                    );
                    LOG_THIS_INFO(
                        "   No target was added. Remove the label option and retry."
                    );
                    return 1;
                }
                if (args[i] == "--chain" || args[i] == "--kind") {
                    const auto option = args[i];
                    if (i + 1 >= args.size() || args[i + 1].starts_with("--")) {
                        LOG_THIS_ERROR("Missing value for {}.", option);
                        return 1;
                    }
                    const auto value = args[++i];
                    if (option == "--chain") {
                        chain_opt = value;
                    } else if (auto kind = domain::parse_kind(value)) {
                        kind_opt = *kind;
                    } else {
                        LOG_THIS_ERROR("Unknown target kind: {}", value);
                        return 1;
                    }
                    continue;
                }
                if (args[i].starts_with("--")) {
                    LOG_THIS_ERROR("Unknown option: {}", args[i]);
                    return 1;
                }
                target_paths.push_back(fs::absolute(args[i]));
            }

            if (target_paths.empty()) {
                LOG_THIS_ERROR("❌ No file or directory specified.");
                return 1;
            }
            if (chain_opt && target_paths.size() != 1) {
                LOG_THIS_ERROR("❌ --chain can only be used with a single file.");
                return 1;
            }
            if (kind_opt == domain::TargetKind::Go) {
                LOG_THIS_ERROR(
                    "❌ Go deploys are not supported by the current V1 node deploy planner."
                );
                return 1;
            }

            // Validate every operand before changing the manifest or staging selection.
            for (const auto& target_path : target_paths) {
                if (!fs::exists(target_path)) {
                    LOG_THIS_ERROR("❌ File not found: {}", target_path.string());
                    return 1;
                }
                const auto relative = fs::relative(target_path, ctx_.root);
                if (relative.empty() || *relative.begin() == "..") {
                    LOG_THIS_ERROR("{}❌ Path must be inside the repository root.{}",
                                   domain::color::red, domain::color::reset);
                    return 1;
                }
                if (fs::is_directory(target_path) && chain_opt) {
                    LOG_THIS_ERROR("{}❌ --chain cannot be used when adding a directory (each file needs its own chain).{}",
                                   domain::color::red, domain::color::reset);
                    return 1;
                }
                if (!fs::is_regular_file(target_path) && !fs::is_directory(target_path)) {
                    LOG_THIS_ERROR("{}❌ Unsupported path type: {}{}", domain::color::red,
                                   target_path.string(), domain::color::reset);
                    return 1;
                }
            }

            const auto staged = infrastructure::deploy::StagingManager::load(ctx_.root);
            if (!staged) {
                LOG_THIS_ERROR("❌ {}", staged.error());
                return 1;
            }
            auto staged_paths = *staged;
            const auto ignores = ctx_.ignore_manager.load_ignore_set(ctx_.root);

            size_t added = 0;
            size_t skipped_ignored = 0;
            size_t skipped_non_regular = 0;
            size_t unsupported_go = 0;

            // Lambda qui ajoute un fichier unique
            auto add_one_file = [&](const fs::path &file_path) {
                if (!fs::exists(file_path) || !fs::is_regular_file(file_path)) {
                    skipped_non_regular++;
                    return;
                }

                const std::string target_file_rel_path = infrastructure::ignore::normalize_rel_path(fs::relative(file_path, ctx_.root).generic_string());

                if (!force && ignores.is_ignored(target_file_rel_path, false)) {
                    skipped_ignored++;
                    return;
                }

                domain::TargetKind kind = domain::TargetKind::Graph;
                if (kind_opt.has_value()) {
                    kind = *kind_opt;
                } else {
                    kind = deduce_kind_from_extension(file_path);
                }

                if (kind == domain::TargetKind::Go) {
                    LOG_THIS_ERROR(
                        "❌ Cannot add {}: Go deploys are not supported by the current V1 node deploy planner.",
                        target_file_rel_path
                    );
                    unsupported_go++;
                    return;
                }

                // Try to retrieve previous chain id in deploy config
                const auto it = std::ranges::find_if(ctx_.deploy_config.targets,
                                                     [&](const domain::DeployTarget &t) {
                                                         return t.path == target_file_rel_path;
                                                     });
                std::string chain_id;
                if (chain_opt.has_value()) {
                    LOG_THIS_INFO("{}ℹ️ Using provided chain id for {}: {}{}",
                                  domain::color::cyan, target_file_rel_path, *chain_opt,
                                  domain::color::reset);
                    chain_id = *chain_opt;
                } else if (it != ctx_.deploy_config.targets.end() && !it->chain.empty()) {
                    LOG_THIS_INFO("{}ℹ️ Reusing existing chain id for {}: {}{}",
                                  domain::color::cyan, target_file_rel_path, it->chain,
                                  domain::color::reset);
                    chain_id = it->chain;
                } else {
                    chain_id = utx::common::generate_uuid_v7().to_string();
                    LOG_THIS_INFO("{}ℹ️ Generated new chain id for {}: {}{}",
                                  domain::color::cyan, target_file_rel_path, chain_id,
                                  domain::color::reset);
                }

                upsert_target(ctx_.deploy_config, target_file_rel_path, chain_id, kind);
                if (std::ranges::find(staged_paths, target_file_rel_path) == staged_paths.end()) {
                    staged_paths.push_back(target_file_rel_path);
                }
                added++;

                LOG_THIS_INFO("  {}+{} {} -> chain:{} (kind:{}){}",
                              domain::color::green, domain::color::reset,
                              target_file_rel_path,
                              chain_id,
                              to_string(kind),
                              domain::color::reset);
            };

            for (const auto& target_path : target_paths) {
                LOG_THIS_INFO("Adding path: {}", target_path.string());
                if (fs::is_regular_file(target_path)) {
                    add_one_file(target_path);
                } else {
                    // Walk recursively, skipping ignored dirs early
                    for (fs::recursive_directory_iterator it(target_path), end; it != end; ++it) {
                        const auto &entry = *it;

                        const auto rel = infrastructure::ignore::normalize_rel_path(fs::relative(entry.path(), ctx_.root).generic_string());
                        const bool is_dir = entry.is_directory();

                        if (!force && ignores.is_ignored(rel, is_dir)) {
                            if (is_dir) it.disable_recursion_pending();
                            skipped_ignored++;
                            continue;
                        }

                        if (entry.is_regular_file()) {
                            add_one_file(entry.path());
                        } else {
                            // sockets, symlinks, etc.
                            if (!is_dir) skipped_non_regular++;
                        }
                    }
                }
            }

            if (unsupported_go > 0) {
                LOG_THIS_ERROR(
                    "❌ Add aborted: {} Go target(s) are unsupported by the current V1 node deploy planner.",
                    unsupported_go
                );
                return 1;
            }

            if (added == 0) {
                LOG_THIS_WARN("{}⚠️ Nothing added. (ignored: {}, non-regular: {}){}",
                              domain::color::yellow, skipped_ignored, skipped_non_regular,
                              domain::color::reset);
                return 0;
            }

            // Keep the versioned tracked-target manifest separate from local selection.
            if (const auto saved =
                    infrastructure::deploy::DeployConfigManager::save_deploy_config_atomic(
                        ctx_.root, ctx_.deploy_config
                    ); !saved) {
                LOG_THIS_ERROR("❌ {}", saved.error());
                return 1;
            }
            if (const auto saved =
                    infrastructure::deploy::StagingManager::save(ctx_.root, staged_paths);
                !saved) {
                LOG_THIS_ERROR("❌ {}", saved.error());
                return 1;
            }

            LOG_THIS_INFO("\n{}✅ Add complete: {} file(s) staged. (ignored: {}, non-regular: {}){}",
                          domain::color::green, added, skipped_ignored, skipped_non_regular,
                          domain::color::reset);

            return 0;
        }
    private:


        static domain::TargetKind deduce_kind_from_extension(const fs::path &p) {
            auto ext = p.extension().string();
            std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return std::tolower(c); });

            if (ext == ".html" || ext == ".htm") return domain::TargetKind::Html;
            if (ext == ".cpp" || ext == ".hpp") return domain::TargetKind::Cpp;
            if (ext == ".json") return utx::app::domain::TargetKind::Json;
            if (ext == ".js" || ext == ".mjs" || ext == ".cjs") return domain::TargetKind::Js;
            if (ext == ".css") return domain::TargetKind::Css;
            if (ext == ".md" || ext == ".markdown") return domain::TargetKind::Markdown;
            if (ext == ".go") return domain::TargetKind::Go;
            // Source extensions keep their structural parsers. Opaque assets
            // can be detected without interpreting the bytes as graph JSON.
            if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" ||
                ext == ".gif" || ext == ".webp" || ext == ".avif" ||
                ext == ".ico" || ext == ".woff" || ext == ".woff2" ||
                ext == ".ttf" || ext == ".otf" || ext == ".eot" ||
                ext == ".wasm" || ext == ".pdf") {
                return domain::TargetKind::Artifact;
            }
            return domain::TargetKind::Graph;
        }

        static void upsert_target(domain::DeployConfig &deploy_config,
                                  const std::string &rel_path,
                                  const std::string &chain_id,
                                  domain::TargetKind kind) {
            auto it = std::ranges::find_if(
                deploy_config.targets,
                [&](auto &t) {
                    return t.path == rel_path;
                }
            );

            if (it != deploy_config.targets.end()) {
                // Re-adding an existing target is staging, NOT invalidation.
                // Changing its destination or parser does require a new deploy.
                if (it->chain != chain_id || it->kind != kind) {
                    it->last_synced_hash.clear();
                }
                it->chain = chain_id;
                it->kind = kind;
            } else {
                domain::DeployTarget t;
                t.path = rel_path;
                t.chain = chain_id;
                t.kind = kind;
                t.last_synced_hash.clear();
                deploy_config.targets.push_back(std::move(t));
            }
        }

        infrastructure::context::AppContext ctx_;
    };


}
