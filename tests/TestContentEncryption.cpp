#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "common/Base64.hpp"
#include "common/Hash.hpp"
#include "common/Uuid.hpp"
#include "infrastructure/content/EncryptedEnvelope.hpp"
#include "infrastructure/content/LocalFiles.hpp"
#include "infrastructure/deploy_config/ContentArtifactPlanVerifier.hpp"
#include "infrastructure/deploy_config/ContentArtifactCommitment.hpp"
#include "infrastructure/wallet/WalletHelper.hpp"
#include "use_case/ContentCommand.hpp"

namespace {
namespace fs = std::filesystem;
using namespace utx::app::infrastructure::content;
namespace crypto = utx::app::infrastructure::content::crypto;
using nlohmann::json;

struct TempProject {
    fs::path dir = fs::temp_directory_path() /
        ("utx-sealed-test-" + utx::common::generate_uuid_v7().to_string());
    TempProject() { fs::create_directories(dir); }
    ~TempProject() { std::error_code ec; fs::remove_all(dir, ec); }
    fs::path path(std::string_view suffix) const {
        return dir / std::string(suffix);
    }
};

struct StubNode {
    httplib::Server server;
    std::thread worker;
    std::string endpoint;
    ~StubNode() {
        server.stop();
        if (worker.joinable()) worker.join();
    }
    void start() {
        const auto port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Cannot start crypto HTTP test server");
        endpoint = "http://127.0.0.1:" + std::to_string(port);
        worker = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
};

json already_published_plan(const std::string& bytes, const std::string& sender) {
    const auto commitment = commit_bytes(bytes).value();
    const auto preimage = std::string("UTX-CONTENT-ARTIFACT-DEPLOY-V1\n") +
        commitment.chain_id + "\n" + utx::common::sha256_hex(sender) + "\n" +
        "already_published\n" + std::to_string(commitment.leaves.size()) + "\n";
    return {
        {"plan_id", "no-op-content"},
        {"plan_hash", utx::common::sha256_hex(preimage)},
        {"chain_id", commitment.chain_id},
        {"strategy", "content-artifact"},
        {"content_hash", utx::common::sha256_hex(bytes)},
        {"content_status", "already_published"},
        {"submission_enabled", true},
        {"transactions", json::array()}
    };
}

} // namespace

TEST(ContentEncryption, RawKeyRoundTripRandomNoncesAndNoPlaintextLeak) {
    auto key = crypto::random_key();
    ASSERT_TRUE(key.has_value());
    const std::string plain("\x00\xff\x80hello\0world", 14);
    const auto first = crypto::encrypt_raw(plain, *key);
    const auto second = crypto::encrypt_raw(plain, *key);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_NE(*first, *second);
    // Confidentiality is provided by the AEAD, not substring checks.
    const auto restored = crypto::decrypt_raw(*first, *key);
    ASSERT_TRUE(restored);
    EXPECT_EQ(*restored, plain);
    EXPECT_EQ(crypto::envelope_mode(*first), crypto::kRawKey);

    auto wrong = crypto::random_key();
    ASSERT_TRUE(wrong);
    EXPECT_FALSE(crypto::decrypt_raw(*first, *wrong));

    auto tampered = *first;
    tampered.back() ^= 1;
    EXPECT_FALSE(crypto::decrypt_raw(tampered, *key));
    tampered = *first;
    tampered[crypto::kHeaderBytes - 1] ^= 1;
    EXPECT_FALSE(crypto::decrypt_raw(tampered, *key));
    EXPECT_FALSE(crypto::decrypt_raw(first->substr(0, crypto::kHeaderBytes), *key));
    EXPECT_FALSE(crypto::decrypt_raw("not encrypted", *key));

    const auto empty = crypto::encrypt_raw("", *key);
    ASSERT_TRUE(empty);
    ASSERT_TRUE(crypto::decrypt_raw(*empty, *key));
    EXPECT_EQ(*crypto::decrypt_raw(*empty, *key), "");
}

TEST(ContentEncryption, Argon2idPasswordRoundTripAndWrongSecret) {
    const auto blob = crypto::encrypt_password("confidential data", "a long enough example passphrase");
    ASSERT_TRUE(blob);
    EXPECT_EQ(crypto::envelope_mode(*blob), crypto::kPassword);
    EXPECT_EQ(crypto::decrypt_password(*blob, "a long enough example passphrase").value(),
              "confidential data");
    EXPECT_FALSE(crypto::decrypt_password(*blob, "incorrect secret"));
    auto changed = *blob;
    changed[9] ^= 1; // Tampered KDF parameters must fail closed, not allocate arbitrary memory.
    EXPECT_FALSE(crypto::decrypt_password(changed, "a long enough example passphrase"));
    auto key = crypto::random_key();
    ASSERT_TRUE(key);
    EXPECT_FALSE(crypto::decrypt_raw(*blob, *key));
}

TEST(ContentEncryption, StrictUserKeyFormatAndPrivateKeyFilePermissions) {
    TempProject p;
    auto generated = crypto::random_key();
    ASSERT_TRUE(generated);
    const auto content = crypto::encode_key_hex(*generated);
    ASSERT_TRUE(write_new_local_file(p.path("secret.key"), content, 0600));
    const auto read = read_bounded_local_file(p.path("secret.key"), 67, true);
    ASSERT_TRUE(read);
    const auto key = crypto::parse_key_hex(*read);
    ASSERT_TRUE(key);
    EXPECT_EQ(crypto::decrypt_raw(*crypto::encrypt_raw("ok", *key), *generated).value(),
              "ok");
    EXPECT_FALSE(crypto::parse_key_hex("weak key"));
    EXPECT_FALSE(crypto::parse_key_hex(content + "garbage"));
    std::ofstream(p.path("insecure.key")) << content;
    ASSERT_EQ(::chmod(p.path("insecure.key").c_str(), 0644), 0);
    EXPECT_FALSE(read_bounded_local_file(p.path("insecure.key"), 67, true));
    fs::create_symlink(p.path("secret.key"), p.path("symlink.key"));
    EXPECT_FALSE(read_bounded_local_file(p.path("symlink.key"), 67, true));
}

TEST(ContentEncryption, DownloadDecryptIsVerifiedBeforeOutputCreation) {
    TempProject p;
    auto key = crypto::random_key();
    ASSERT_TRUE(key);
    const auto plain = std::string("\x00\xff\x42", 3);
    const auto blob = crypto::encrypt_raw(plain, *key);
    ASSERT_TRUE(blob);
    const auto id = commit_bytes(*blob).value().chain_id;
    ASSERT_TRUE(write_new_local_file(p.path("key.hex"), crypto::encode_key_hex(*key)));

    StubNode node;
    node.server.Get(R"(/render/(artifact-[0-9a-f]{64}))",
        [blob](const auto&, auto& response) {
            response.set_content(*blob, "application/octet-stream");
        });
    node.start();

    utx::app::domain::ProjectConfig cfg;
    cfg.api_target = node.endpoint;
    const auto output = p.path("decrypted.bin");
    EXPECT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "download", id, "--output", output.string(),
        "--decrypt", "--key-file", p.path("key.hex").string()
    }), 0);
    EXPECT_EQ(read_bounded_local_file(output, 8).value(), plain);

    const auto already_exists = utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "download", id, "--output", output.string(),
        "--decrypt", "--key-file", p.path("key.hex").string()
    });
    EXPECT_EQ(already_exists, 1);
    EXPECT_EQ(read_bounded_local_file(output, 8).value(), plain);

    auto wrong = crypto::random_key();
    ASSERT_TRUE(wrong);
    ASSERT_TRUE(write_new_local_file(p.path("wrong.key"), crypto::encode_key_hex(*wrong)));
    EXPECT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "download", id, "--output", p.path("should-not-exist").string(),
        "--decrypt", "--key-file", p.path("wrong.key").string()
    }), 1);
    EXPECT_FALSE(fs::exists(p.path("should-not-exist")));
}

TEST(ContentEncryption, GenerateKeyBeforePublicationAndRecoverFromChosenKey) {
    TempProject p;
    const std::string plain = "secret pdf like bytes";
    ASSERT_TRUE(write_new_local_file(p.path("private.txt"), plain));
    auto wallet = utx::infra::wallet::WalletHelper::generate_keypair();
    ASSERT_TRUE(utx::infra::wallet::WalletHelper::save_to_file(
        wallet, p.path("wallet.json").string()));

    std::string published_ciphertext;
    StubNode node;
    node.server.Post("/api/deploy/prepare", [&](const auto& req, auto& response) {
        const auto j = json::parse(req.body);
        EXPECT_EQ(j.at("kind"), "content-artifact");
        EXPECT_FALSE(j.contains("content"));
        published_ciphertext = utx::common::base64::decode(
            j.at("content_b64").template get<std::string>());
        EXPECT_NE(published_ciphertext, plain);
        response.set_content(
            already_published_plan(published_ciphertext, wallet.address).dump(),
            "application/json");
    });
    node.start();

    utx::app::domain::ProjectConfig cfg;
    cfg.api_target = node.endpoint;
    const auto key_file = p.path("chosen-name.key");
    EXPECT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "publish", p.path("private.txt").string(),
        "--wallet", p.path("wallet.json").string(),
        "--encrypt", "--generate-key", "--key-out", key_file.string()
    }), 0);
    ASSERT_FALSE(published_ciphertext.empty());
    const auto read_key = read_bounded_local_file(key_file, 67, true);
    ASSERT_TRUE(read_key);
    auto key = crypto::parse_key_hex(*read_key);
    ASSERT_TRUE(key);
    EXPECT_EQ(crypto::decrypt_raw(published_ciphertext, *key).value(), plain);
    EXPECT_EQ(read_bounded_local_file(p.path("private.txt"), 128).value(), plain);

    // Reusing a user-selected file key must publish independently encrypted
    // bytes (fresh nonce), without changing the existing private key file.
    const auto first_ciphertext = published_ciphertext;
    EXPECT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "publish", p.path("private.txt").string(),
        "--wallet", p.path("wallet.json").string(),
        "--encrypt", "--key-file", key_file.string()
    }), 0);
    EXPECT_NE(published_ciphertext, first_ciphertext);
    EXPECT_EQ(crypto::decrypt_raw(published_ciphertext, *key).value(), plain);
    EXPECT_EQ(read_bounded_local_file(key_file, 67, true).value(), *read_key);

    EXPECT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "publish", p.path("private.txt").string(),
        "--wallet", p.path("wallet.json").string(),
        "--encrypt", "--generate-key", "--key-out", key_file.string()
    }), 1); // Must not overwrite existing key file.
}
