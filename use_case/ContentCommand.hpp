#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <sodium.h>

#include "AbstractCommand.hpp"
#include "common/Logger.hpp"
#include "domain/Types.hpp"
#include "infrastructure/content/ContentArtifactDownload.hpp"
#include "infrastructure/content/EncryptedEnvelope.hpp"
#include "infrastructure/content/KeyFiles.hpp"
#include "infrastructure/content/LocalFiles.hpp"
#include "infrastructure/content/PasswordPrompt.hpp"
#include "infrastructure/deploy_config/DeployClient.hpp"
#include "infrastructure/wallet/WalletHelper.hpp"

namespace utx::app::use_case {

// Standalone content operations: immutable bytes are published/verified by the
// existing deploy/render protocol. Confidentiality is client-only and optional.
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
        Options options;
        options.endpoint = project_.api_target.empty()
            ? "127.0.0.1:8080" : project_.api_target;
        options.wallet_path = project_.wallet_path;

        for (std::size_t i = 4; i < args.size(); ++i) {
            const auto arg = args[i];
            if (arg == "--debug") continue;
            if (arg == "--encrypt") { options.encrypt = true; continue; }
            if (arg == "--decrypt") { options.decrypt = true; continue; }
            if (arg == "--generate-key") { options.generate_key = true; continue; }
            if (arg == "--password") { options.password = true; continue; }

            if (arg != "--api-target" && arg != "--wallet" &&
                arg != "--output" && arg != "--key-file" && arg != "--key-out") {
                LOG_THIS_ERROR("Unknown content option: {}", arg);
                return 1;
            }
            if (i + 1 >= args.size() || args[i+1].starts_with("--")) {
                LOG_THIS_ERROR("Missing value for {}", arg);
                return 1;
            }
            const auto value = args[++i];
            if (arg == "--api-target") options.endpoint = value;
            else if (arg == "--wallet") options.wallet_path = value;
            else if (arg == "--output") options.output = value;
            else if (arg == "--key-file") options.key_file = value;
            else options.key_out = value;
        }

        if (publishing) {
            if (options.decrypt || !options.output.empty()) {
                LOG_THIS_ERROR("Download options cannot be used with content publish");
                return 1;
            }
            if (options.wallet_path.empty()) {
                LOG_THIS_ERROR("Content publication requires a wallet (--wallet <path> or utx login).");
                return 1;
            }
            if (!valid_key_options(options, true)) return 1;
            return publish(args[3], options);
        }

        if (options.encrypt || options.generate_key || !options.key_out.empty()) {
            LOG_THIS_ERROR("Publish encryption options cannot be used with content download");
            return 1;
        }
        if (!valid_key_options(options, false)) return 1;
        if (options.output.empty()) {
            LOG_THIS_ERROR("Content download requires --output <new-file>");
            return 1;
        }
        return download(args[3], options);
    }

private:
    struct Options {
        std::string endpoint;
        std::string wallet_path;
        std::string output;
        std::string key_file;
        std::string key_out;
        bool encrypt = false;
        bool decrypt = false;
        bool generate_key = false;
        bool password = false;
    };

    // Erase sensitive allocations even if the operation fails midway.
    struct WipeOnExit {
        std::string& value;
        ~WipeOnExit() {
            if (!value.empty()) sodium_memzero(value.data(), value.size());
        }
    };

    static void help() {
        LOG_THIS_INFO("Usage: utx content publish <file> [--wallet <path>] [--api-target <host:port>]");
        LOG_THIS_INFO("         [--encrypt (--generate-key [--key-out <file>] | --key-file <file> | --password)]");
        LOG_THIS_INFO("       utx content download <artifact-id> --output <new-file>");
        LOG_THIS_INFO("         [--decrypt (--key-file <file> | --password)] [--api-target <host:port>]");
        LOG_THIS_INFO("Passphrases are prompted on /dev/tty; secrets are never command-line arguments.");
    }

    static bool valid_key_options(const Options& o, bool publishing) {
        const auto mode_count =
            static_cast<int>(o.generate_key) + static_cast<int>(o.password) +
            static_cast<int>(!o.key_file.empty());
        const bool enabled = publishing ? o.encrypt : o.decrypt;
        if (enabled ? mode_count != 1 : mode_count != 0) {
            LOG_THIS_ERROR("Select exactly one key mode when encryption/decryption is enabled");
            return false;
        }
        if (!o.key_out.empty() && (!publishing || !o.generate_key || !enabled)) {
            LOG_THIS_ERROR("--key-out is only available with publish --encrypt --generate-key");
            return false;
        }
        if (!publishing && o.generate_key) {
            LOG_THIS_ERROR("Cannot generate a new key when decrypting");
            return false;
        }
        return true;
    }

    static std::expected<infrastructure::content::crypto::SecretKey, std::string>
    read_secret_key(const std::string& path) {
        auto input = infrastructure::content::read_bounded_local_file(path, 67, true);
        if (!input) return std::unexpected(input.error());
        WipeOnExit wipe_hex{*input};
        return infrastructure::content::crypto::parse_key_hex(*input);
    }

    static std::expected<std::string, std::string>
    prompted_password(bool confirm) {
        using namespace infrastructure::content::crypto;
        auto requested = prompt_secret("Encryption password: ");
        if (!requested) return std::unexpected(requested.error());
        auto password = std::move(*requested);
        WipeOnExit wipe{password};
        if (confirm) {
            if (password.size() < 12)
                return std::unexpected("Use a passphrase of at least 12 characters");
            auto second_result = prompt_secret("Confirm password: ");
            if (!second_result) return std::unexpected(second_result.error());
            auto second = std::move(*second_result);
            WipeOnExit wipe_second{second};
            if (password.size() != second.size() ||
                sodium_memcmp(password.data(), second.data(), password.size()) != 0)
                return std::unexpected("Passwords do not match");
        }
        return password;
    }

    static int publish(const std::string& path, const Options& o) {
        namespace content = infrastructure::content;
        namespace crypto = content::crypto;

        const auto input = content::read_bounded_local_file(path, content::kMaxContentBytes);
        if (!input) {
            LOG_THIS_ERROR("Cannot read content: {}", input.error());
            return 1;
        }
        std::string bytes = std::move(*input);
        WipeOnExit wipe_input{bytes};

        std::optional<crypto::SecretKey> key;
        if (o.encrypt) {
            std::expected<std::string, std::string> sealed =
                std::unexpected("Missing encryption mode");
            if (o.generate_key || !o.key_file.empty()) {
                auto selected = o.generate_key
                    ? crypto::random_key() : read_secret_key(o.key_file);
                if (!selected) {
                    LOG_THIS_ERROR("Cannot obtain encryption key: {}", selected.error());
                    return 1;
                }
                key.emplace(std::move(*selected));
                sealed = crypto::encrypt_raw(bytes, *key);
            } else {
                auto password_result = prompted_password(true);
                if (!password_result) {
                    LOG_THIS_ERROR("Cannot read passphrase: {}", password_result.error());
                    return 1;
                }
                auto password = std::move(*password_result);
                WipeOnExit wipe_password{password};
                sealed = crypto::encrypt_password(bytes, password);
            }
            if (!sealed) {
                LOG_THIS_ERROR("Cannot encrypt content: {}", sealed.error());
                return 1;
            }
            // The source plaintext must not be left in a deallocated string
            // buffer when replacing it with the encrypted envelope.
            if (!bytes.empty()) sodium_memzero(bytes.data(), bytes.size());
            bytes = std::move(*sealed);
        }

        const auto commitment = content::commit_bytes(bytes);
        if (!commitment) {
            LOG_THIS_ERROR("Cannot publish content: {}", commitment.error());
            return 1;
        }

        if (o.generate_key) {
            std::filesystem::path destination = o.key_out;
            if (destination.empty()) {
                const auto directory = crypto::default_key_directory();
                if (!directory) {
                    LOG_THIS_ERROR("Cannot create default key directory: {}", directory.error());
                    return 1;
                }
                destination = *directory / (commitment->chain_id + ".key");
            }
            auto hex = crypto::encode_key_hex(*key);
            WipeOnExit wipe_hex{hex};
            const auto saved = content::write_new_local_file(destination, hex, 0600);
            if (!saved) {
                LOG_THIS_ERROR("Cannot securely save generated key: {}", saved.error());
                return 1;
            }
            LOG_THIS_INFO("Generated decryption key saved to: {}", destination.string());
        }

        infra::wallet::KeyPair wallet;
        try {
            wallet = infra::wallet::WalletHelper::load_from_file(o.wallet_path);
        } catch (const std::exception& e) {
            LOG_THIS_ERROR("Cannot load wallet: {}", e.what());
            return 1;
        }

        domain::DeployRequest request;
        request.chain_id = commitment->chain_id;
        request.content = std::move(bytes);
        request.kind = "content-artifact";
        request.projectors = {"ContentArtifactProjector"};
        // Do not leak the original filename to the deploy planner when sealed.
        request.file_path = o.encrypt ? "sealed-content" :
            std::filesystem::path(path).filename().string();
        request.commit_message = "publish immutable content artifact";
        request.force_snapshot = false;

        infrastructure::deploy::DeployClient client(o.endpoint);
        const auto result = client.deploy(request, wallet);
        if (!result || !result->success) {
            LOG_THIS_ERROR("Content publication failed: {}",
                result ? "not finalized" : result.error());
            return 1;
        }
        LOG_THIS_INFO("Content Artifact finalized: {}", commitment->chain_id);
        return 0;
    }

    static int download(const std::string& chain_id, const Options& o) {
        namespace content = infrastructure::content;
        namespace crypto = content::crypto;
        auto response = content::download_content(o.endpoint, chain_id);
        if (!response) {
            LOG_THIS_ERROR("Content download failed: {}", response.error());
            return 1;
        }
        std::string bytes = std::move(*response);
        WipeOnExit wipe_content{bytes};
        if (o.decrypt) {
            std::expected<std::string, std::string> opened =
                std::unexpected("Missing decryption mode");
            if (!o.key_file.empty()) {
                auto key = read_secret_key(o.key_file);
                if (!key) {
                    LOG_THIS_ERROR("Cannot load decryption key: {}", key.error());
                    return 1;
                }
                opened = crypto::decrypt_raw(bytes, *key);
            } else {
                auto password_result = prompted_password(false);
                if (!password_result) {
                    LOG_THIS_ERROR("Cannot read passphrase: {}", password_result.error());
                    return 1;
                }
                auto password = std::move(*password_result);
                WipeOnExit wipe_password{password};
                opened = crypto::decrypt_password(bytes, password);
            }
            if (!opened) {
                LOG_THIS_ERROR("Cannot decrypt content: {}", opened.error());
                return 1;
            }
            bytes = std::move(*opened);
        }
        const auto saved = content::write_new_local_file(o.output, bytes, 0600);
        if (!saved) {
            LOG_THIS_ERROR("Cannot create output: {}", saved.error());
            return 1;
        }
        LOG_THIS_INFO("Content Artifact verified{}: {} ({} bytes)",
                      o.decrypt ? " and decrypted" : "",
                      chain_id, bytes.size());
        return 0;
    }

    domain::ProjectConfig project_;
};

} // namespace utx::app::use_case
