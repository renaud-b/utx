#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "common/Base64.hpp"
#include "common/Hash.hpp"
#include "common/Uuid.hpp"
#include "infrastructure/deploy_config/ContentArtifactCommitment.hpp"
#include "infrastructure/deploy_config/ContentArtifactPlanVerifier.hpp"
#include "infrastructure/deploy_config/ArtifactTransport.hpp"
#include "infrastructure/content/ContentArtifactDownload.hpp"
#include "infrastructure/content/LocalFiles.hpp"
#include "infrastructure/wallet/WalletHelper.hpp"
#include "use_case/ContentCommand.hpp"

namespace {
namespace fs = std::filesystem;
using nlohmann::json;
using namespace utx::app::infrastructure::content;
using utx::app::infrastructure::deploy::signed_transaction_from_json;

struct TempFiles {
    fs::path root = fs::temp_directory_path() /
        ("utx-content-test-" + utx::common::generate_uuid_v7().to_string());
    TempFiles() { fs::create_directories(root); }
    ~TempFiles() { std::error_code ec; fs::remove_all(root, ec); }
    fs::path path(std::string_view s) const { return root / std::string(s); }
};

struct Node {
    httplib::Server server;
    std::thread worker;
    std::string url;
    ~Node() {
        server.stop();
        if (worker.joinable()) worker.join();
    }
    void start() {
        const int port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Cannot bind test node");
        url = "http://127.0.0.1:" + std::to_string(port);
        worker = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
};

std::string chunk_payload(std::string_view bytes, std::size_t i) {
    const auto offset = i * kChunkBytes;
    const auto len = std::min(kChunkBytes, bytes.size() - offset);
    const auto binary = std::vector<std::uint8_t>(
        bytes.begin() + static_cast<std::ptrdiff_t>(offset),
        bytes.begin() + static_cast<std::ptrdiff_t>(offset + len));
    const auto packed = json::to_msgpack({
        {"index", static_cast<std::uint32_t>(i)},
        {"bytes", json::binary(binary)}
    });
    return std::string(kContentChunkPrefix) +
        std::string(packed.begin(), packed.end());
}

json make_plan(std::string_view bytes, std::string sender,
               std::string status, std::size_t first_missing = 0) {
    const auto commitment = commit_bytes(bytes).value();
    json txs = json::array();
    if (status == "create") {
        json leaves = json::array();
        for (const auto& leaf : commitment.leaves) leaves.push_back(hex_digest(leaf));
        const json config = {
            {"labels", json::array()},
            {"projectors", json::array({"ContentArtifactProjector"})},
            {"retention", {{"max_blocks", 0}, {"max_size_bytes", 0}, {"rotate", false}}},
            {"content_artifact", {
                {"format", 1U}, {"total_size", commitment.total_size},
                {"merkle_root", hex_digest(commitment.root)}, {"leaves", leaves}
            }}
        };
        const auto genesis = json::to_msgpack(config);
        txs.push_back({{"payload_data", utx::common::base64::encode(
            std::string(genesis.begin(), genesis.end()))}});
    }
    if (status != "already_published") {
        for (std::size_t i = first_missing; i < commitment.leaves.size(); ++i)
            txs.push_back({{"payload_data_b64", utx::common::base64::encode(
                chunk_payload(bytes, i))}});
    }
    const auto prefix = std::string("UTX-CONTENT-ARTIFACT-DEPLOY-V1\n") +
        commitment.chain_id + "\n" + utx::common::sha256_hex(sender) + "\n" +
        status + "\n" + std::to_string(
            status == "already_published" ? commitment.leaves.size() : first_missing) + "\n";
    std::string preimage = prefix;
    for (const auto& tx : txs) {
        const auto payload = utx::app::infrastructure::deploy::decode_planned_payload(tx);
        if (!payload) throw std::runtime_error(payload.error());
        preimage += utx::common::sha256_hex(payload->bytes) + "\n";
    }
    return {
        {"plan_id", "content-plan-test"},
        {"plan_hash", utx::common::sha256_hex(preimage)},
        {"chain_id", commitment.chain_id},
        {"strategy", "content-artifact"},
        {"content_hash", utx::common::sha256_hex(std::string(bytes))},
        {"content_status", status},
        {"submission_enabled", true},
        {"ring_reference", {{"ring_version", 5}}},
        {"transactions", txs}
    };
}
} // namespace

TEST(ContentArtifact, MatchesPublishedIndependentMerkleVectors) {
    const auto empty = commit_bytes("").value();
    EXPECT_EQ(hex_digest(empty.root),
              "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d");
    EXPECT_EQ(empty.chain_id,
              "artifact-7aa7a77349dbdf7a17d033c62f2d566d2736a73a183bf358621068b252b60031");
    const auto four = commit_bytes(std::string("\x00\xff\x80\x61", 4)).value();
    EXPECT_EQ(four.chain_id,
              "artifact-e16841177c3a1dffef7db7d90021cbaeb2332f6f7dab4a2c5ced8a9ff5484fb3");

    std::string odd;
    for (int i = 0; i < 96; ++i)
        for (int b = 0; b < 256; ++b) odd.push_back(static_cast<char>(b));
    odd.push_back('\0');
    const auto commitment = commit_bytes(odd).value();
    EXPECT_EQ(hex_digest(commitment.root),
              "34209272f0d9937d6b0a4896a92caba57699c78c8c171cdace6f3982ebc59749");
    EXPECT_EQ(commitment.chain_id,
              "artifact-f4b47935a599648a15b171e6cb0f784a231891ca383da7c7b3531ec15f1c755c");
    EXPECT_FALSE(commit_bytes(std::string(kMaxContentBytes + 1, 'a')));
    EXPECT_FALSE(valid_content_id("artifact-invalid"));
}

TEST(ContentArtifact, VerifiesExactGenesisChunksSuffixAndPlanHash) {
    const auto bytes = std::string(2 * kChunkBytes + 5, '\xAB');
    const auto commitment = commit_bytes(bytes).value();
    const auto sender = "0x1111111111111111111111111111111111111111";
    auto create = make_plan(bytes, sender, "create");
    ASSERT_TRUE(verify_content_plan(create, bytes, sender, commitment));
    auto resume = make_plan(bytes, sender, "resume", 1);
    ASSERT_TRUE(verify_content_plan(resume, bytes, sender, commitment));
    auto complete = make_plan(bytes, sender, "already_published");
    ASSERT_TRUE(verify_content_plan(complete, bytes, sender, commitment));

    auto tampered = create;
    tampered["transactions"][1]["payload_data_b64"] =
        utx::common::base64::encode(chunk_payload("wrong", 0));
    EXPECT_FALSE(verify_content_plan(tampered, bytes, sender, commitment));
    tampered = create;
    tampered["plan_hash"] = "broken";
    EXPECT_FALSE(verify_content_plan(tampered, bytes, sender, commitment));
    tampered = create;
    tampered["chain_id"] = "artifact-bad";
    EXPECT_FALSE(verify_content_plan(tampered, bytes, sender, commitment));
    tampered = resume;
    tampered["transactions"][0]["payload_data_b64"] =
        utx::common::base64::encode(chunk_payload(bytes, 0));
    EXPECT_FALSE(verify_content_plan(tampered, bytes, sender, commitment));
    EXPECT_FALSE(verify_content_plan(create, bytes, "other-sender", commitment));
}

TEST(ContentArtifact, VerifiedDownloadRejectsCorruptSourceAndNeverOverwrites) {
    TempFiles files;
    const std::string bytes("\x00\xff\x80\x61", 4);
    const auto expected = commit_bytes(bytes).value();

    Node n;
    n.server.Get(R"(/render/(artifact-[0-9a-f]{64}))",
        [&](const auto& request, auto& response) {
            if (request.matches[1] == expected.chain_id)
                response.set_content(bytes, "application/octet-stream");
            else
                response.set_content("not the requested bytes", "application/octet-stream");
        });
    n.start();

    ASSERT_EQ(download_content(n.url, expected.chain_id).value(), bytes);
    const auto wrong = commit_bytes("different").value().chain_id;
    EXPECT_FALSE(download_content(n.url, wrong));
    EXPECT_FALSE(download_content(n.url, "artifact-bad"));

    utx::app::domain::ProjectConfig config;
    config.api_target = n.url;
    const auto out = files.path("output.bin");
    EXPECT_EQ(utx::app::use_case::ContentCommand(config).execute(
        {"utx", "content", "download", expected.chain_id, "--output", out.string()}), 0);
    EXPECT_EQ(read_bounded_local_file(out, 16).value(), bytes);
    EXPECT_EQ(utx::app::use_case::ContentCommand(config).execute(
        {"utx", "content", "download", expected.chain_id, "--output", out.string()}), 1);
    EXPECT_EQ(read_bounded_local_file(out, 16).value(), bytes);
    fs::create_symlink(out, files.path("symlink"));
    EXPECT_FALSE(write_new_local_file(files.path("symlink"), bytes));
}

TEST(ContentArtifact, PublishesRealSignedChunksAndWaitsForFinalization) {
    TempFiles files;
    const auto input = files.path("secret.bin");
    const std::string bytes("\\x00\\xff\\x80\\x61", 4);
    ASSERT_TRUE(write_new_local_file(input, bytes));
    const auto wallet = utx::infra::wallet::WalletHelper::generate_keypair();
    const auto wallet_path = files.path("wallet.json");
    ASSERT_TRUE(utx::infra::wallet::WalletHelper::save_to_file(wallet,
        wallet_path.string()));

    const auto expected = commit_bytes(bytes).value();
    const auto plan = make_plan(bytes, wallet.address, "create");
    std::atomic<int> prepare_count{0};
    std::atomic<int> submit_count{0};

    Node node;
    node.server.Post("/api/deploy/prepare", [&](const auto& req, auto& response) {
        const auto j = json::parse(req.body);
        ++prepare_count;
        EXPECT_EQ(j.at("kind"), "content-artifact");
        EXPECT_EQ(j.at("chain_id"), expected.chain_id);
        EXPECT_EQ(utx::common::base64::decode(
            j.at("content_b64").template get<std::string>()), bytes);
        response.set_content(plan.dump(), "application/json");
    });
    node.server.Post("/api/deploy/submit", [&](const auto& req, auto& response) {
        const auto j = json::parse(req.body);
        ++submit_count;
        EXPECT_EQ(j.at("chain_id"), expected.chain_id);
        const auto& txs = j.at("signed_transactions");
        ASSERT_EQ(txs.size(), plan["transactions"].size());
        for (std::size_t i = 0; i < txs.size(); ++i) {
            const auto sent = signed_transaction_from_json(txs[i]);
            const auto proposed = utx::app::infrastructure::deploy::
                decode_planned_payload(plan["transactions"][i]);
            ASSERT_TRUE(sent);
            ASSERT_TRUE(proposed);
            EXPECT_EQ(sent->sender.to_string(), wallet.address);
            EXPECT_EQ(sent->receiver.to_string(), expected.chain_id);
            EXPECT_EQ(sent->data, proposed->bytes);
            EXPECT_EQ(txs[i].contains("data_b64"), i > 0);
        }
        json pending = json::array();
        for (std::size_t i = 0; i < txs.size(); ++i)
            pending.push_back("pending-" + std::to_string(i));
        response.status = 202;
        response.set_content(json{
            {"status", "queued"}, {"pending_block_ids", pending}
        }.dump(), "application/json");
    });
    node.server.Get(R"(/chain/(artifact-[0-9a-f]{64})/pending/(pending-[0-9]+))",
        [&](const auto& req, auto& response) {
            response.set_content(json{
                {"id", req.matches[2].str()},
                {"chain_address", expected.chain_id},
                {"state", "Finalized"}
            }.dump(), "application/json");
        });
    node.start();

    utx::app::domain::ProjectConfig cfg;
    cfg.api_target = node.url;
    ASSERT_EQ(utx::app::use_case::ContentCommand(cfg).execute({
        "utx", "content", "publish", input.string(), "--wallet", wallet_path.string()
    }), 0);
    EXPECT_EQ(prepare_count.load(), 1);
    EXPECT_EQ(submit_count.load(), 1);
}

TEST(ContentArtifact, PrepareUsesCanonicalBinaryTransportAndRejectsBadPlan) {
    const auto bytes = std::string("\x00\xff\x80\x61", 4);
    const auto commitment = commit_bytes(bytes).value();
    Node n;
    json request;
    n.server.Post("/api/deploy/prepare", [&](const auto& req, auto& response) {
        request = json::parse(req.body);
        const auto plan = make_plan(bytes, "sender", "create");
        response.set_content(plan.dump(), "application/json");
    });
    n.start();
    utx::app::infrastructure::deploy::DeployClient client(n.url);
    utx::app::domain::DeployRequest req;
    req.kind = "content-artifact";
    req.chain_id = commitment.chain_id;
    req.content = bytes;
    const auto plan = client.prepare(req, "sender");
    ASSERT_TRUE(plan);
    EXPECT_EQ(request.at("kind"), "content-artifact");
    EXPECT_FALSE(request.contains("content"));
    EXPECT_EQ(utx::common::base64::decode(request.at("content_b64")), bytes);
    EXPECT_TRUE(verify_content_plan(*plan, bytes, "sender", commitment));
}
