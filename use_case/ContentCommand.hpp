#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "AbstractCommand.hpp"
#include "common/Logger.hpp"
#include "domain/Types.hpp"
#include "infrastructure/content/ContentArtifactDownload.hpp"
#include "infrastructure/content/LocalFiles.hpp"
#include "infrastructure/deploy_config/DeployClient.hpp"
#include "infrastructure/wallet/WalletHelper.hpp"

namespace utx::app::use_case {

// Standalone immutable content operations: no project staging, no manifest
// mutations, no parser, and no wallet required for downloads.
class ContentCommand final : public AbstractCommand {
public:
    explicit ContentCommand(domain::ProjectConfig project)
        : project_(std::move(project)) {}

    [[nodiscard]] int execute(const std::vector<std::string>& args) override {
        if (args.size() < 3 || args[2] == "--help" || args[2] == "-h") {
            help();
            return args.size() < 3 ? 1 : 0;
        }
        if (args[2] != "publish" && args[2] != "download") {
            help();
            return 1;
        }
        if (args.size() < 4 || args[3].starts_with("--")) {
            LOG_THIS_ERROR("Missing file path or Content Artifact ID.");
            return 1;
        }

        const bool publishing = args[2] == "publish";
        std::string endpoint = project_.api_target.empty()
            ? "127.0.0.1:8080" : project_.api_target;
        std::string wallet_path = project_.wallet_path;
        std::string output;
        for (std::size_t i = 4; i < args.size(); ++i) {
            if (args[i] == "--debug") continue;
            if (args[i] != "--api-target" && args[i] != "--wallet" &&
                args[i] != "--output") {
                LOG_THIS_ERROR("Unknown content option: {}", args[i]);
                return 1;
            }
            const auto option = args[i];
            if (i + 1 >= args.size() || args[i+1].starts_with("--")) {
                LOG_THIS_ERROR("Missing value for {}", option);
                return 1;
            }
            const auto value = args[++i];
            if (option == "--api-target") endpoint = value;
            else if (option == "--wallet") wallet_path = value;
            else output = value;
        }

        if (publishing) {
            if (!output.empty()) {
                LOG_THIS_ERROR("--output is only valid for content download");
                return 1;
            }
            if (wallet_path.empty()) {
                LOG_THIS_ERROR("Content publication requires a wallet (--wallet <path> or utx login).");
                return 1;
            }
            return publish(args[3], wallet_path, endpoint);
        }

        if (output.empty()) {
            LOG_THIS_ERROR("Content download requires --output <new-file>");
            return 1;
        }
        return download(args[3], output, endpoint);
    }

private:
    static void help() {
        LOG_THIS_INFO("Usage: utx content publish <file> [--wallet <wallet.json>] [--api-target <host:port>]");
        LOG_THIS_INFO("       utx content download <artifact-id> --output <file> [--api-target <host:port>]");
        LOG_THIS_INFO("Content is immutable and public unless encrypted locally first.");
    }

    static int publish(const std::string& path, const std::string& wallet_path,
                       const std::string& endpoint) {
        const auto bytes = infrastructure::content::read_bounded_local_file(
            path, infrastructure::content::kMaxContentBytes);
        if (!bytes) {
            LOG_THIS_ERROR("Cannot read content: {}", bytes.error());
            return 1;
        }
        const auto commitment = infrastructure::content::commit_bytes(*bytes);
        if (!commitment) {
            LOG_THIS_ERROR("Cannot publish content: {}", commitment.error());
            return 1;
        }

        infra::wallet::KeyPair wallet;
        try {
            wallet = infra::wallet::WalletHelper::load_from_file(wallet_path);
        } catch (const std::exception& e) {
            LOG_THIS_ERROR("Cannot load wallet: {}", e.what());
            return 1;
        }
        domain::DeployRequest request;
        request.chain_id = commitment->chain_id;
        request.content = *bytes;
        request.kind = "content-artifact";
        request.projectors = {"ContentArtifactProjector"};
        request.file_path = std::filesystem::path(path).filename().string();
        request.commit_message = "publish immutable content artifact";
        request.force_snapshot = false;

        infrastructure::deploy::DeployClient client(endpoint);
        const auto result = client.deploy(request, wallet);
        if (!result || !result->success) {
            LOG_THIS_ERROR("Content publication failed: {}",
                result ? "not finalized" : result.error());
            return 1;
        }
        LOG_THIS_INFO("Content Artifact finalized: {}", commitment->chain_id);
        return 0;
    }

    static int download(const std::string& chain_id, const std::string& output,
                        const std::string& endpoint) {
        const auto bytes = infrastructure::content::download_content(endpoint, chain_id);
        if (!bytes) {
            LOG_THIS_ERROR("Content download failed: {}", bytes.error());
            return 1;
        }
        const auto saved = infrastructure::content::write_new_local_file(output, *bytes);
        if (!saved) {
            LOG_THIS_ERROR("Cannot create output: {}", saved.error());
            return 1;
        }
        LOG_THIS_INFO("Content Artifact verified and downloaded: {} ({} bytes)",
                      chain_id, bytes->size());
        return 0;
    }

    domain::ProjectConfig project_;
};

} // namespace utx::app::use_case
