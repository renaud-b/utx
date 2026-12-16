#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <httplib.h>

#include "common/Hash.hpp"
#include "common/Uuid.hpp"
#include "domain/graph/Graph.hpp"
#include "infrastructure/context/AppContext.hpp"
#include "infrastructure/deploy_config/DeployConfig.hpp"
#include "infrastructure/deploy_config/StagingManager.hpp"
#include "infrastructure/download/GraphReconstruction.hpp"
#include "use_case/PullCommand.hpp"
#include "use_case/DownloadCommand.hpp"

namespace {
namespace fs = std::filesystem;
using utx::app::domain::DeployTarget;
using utx::app::domain::DeployConfig;
using utx::app::domain::TargetKind;
using utx::app::infrastructure::context::AppContext;
using utx::app::infrastructure::deploy::DeployConfigManager;
using utx::app::infrastructure::deploy::StagingManager;
using utx::domain::graph::Graph;
using utx::domain::graph::GraphElement;

struct Project {
    fs::path root = fs::temp_directory_path() / ("utx-pull-apply-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Project() { fs::create_directories(root); }
    ~Project() { std::error_code ec; fs::remove_all(root, ec); }
    void write(std::string_view path, std::string_view value) const {
        const auto dest = root / std::string(path);
        fs::create_directories(dest.parent_path());
        std::ofstream out(dest, std::ios::binary);
        out.write(value.data(), static_cast<std::streamsize>(value.size()));
    }
    std::string read(std::string_view path) const {
        std::ifstream in(root / std::string(path), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
};

std::shared_ptr<GraphElement> scalar(std::string name, std::string value,
                                     std::string type = "string") {
    auto item = std::make_shared<GraphElement>(std::move(name));
    item->set_property("value", value);
    item->set_property("value.type", type);
    return item;
}

std::string manifest_graph(std::vector<DeployTarget> targets) {
    Graph graph(utx::common::generate_uuid_v7());
    graph.root()->add_child(scalar("version", "1", "int"));
    auto container = std::make_shared<GraphElement>("targets");
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto& t = targets[i];
        auto entry = std::make_shared<GraphElement>(std::to_string(i));
        entry->add_child(scalar("path", t.path));
        entry->add_child(scalar("chain", t.chain));
        entry->add_child(scalar("kind", utx::app::domain::to_string(t.kind)));
        entry->add_child(scalar("last_synced_hash", t.last_synced_hash));
        container->add_child(entry);
    }
    graph.root()->add_child(container);
    return graph.to_json_string();
}

std::string content_graph(std::string value) {
    Graph graph(utx::common::generate_uuid_v7());
    graph.root()->add_child(scalar("message", std::move(value)));
    return graph.to_json_string();
}

std::string rendered_json(std::string message) {
    const auto parsed = Graph::from_json(content_graph(std::move(message)));
    return utx::app::infrastructure::download::GraphReconstruction::
        render_target(parsed.root(), TargetKind::Json);
}

struct Node {
    httplib::Server server;
    std::thread worker;
    int port{0};
    ~Node() {
        server.stop();
        if (worker.joinable()) worker.join();
    }
    void start() {
        port = server.bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        worker = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    std::string endpoint() const { return "127.0.0.1:" + std::to_string(port); }
};

AppContext context(const Project& p, const Node& n, DeployConfig config) {
    AppContext ctx;
    ctx.root = p.root;
    ctx.project_config.api_target = n.endpoint();
    ctx.project_config.deploy_chain = "manifest-chain";
    ctx.deploy_config = std::move(config);
    ctx.network_client.target = n.endpoint();
    return ctx;
}

TEST(PullIntegration, DryRunWritesNothingThenPullRestoresAndUpdatesSafeFiles) {
    Project p;
    const auto original = rendered_json("old");
    const auto newer = rendered_json("new");
    const DeployTarget tracked{
        .path = "existing.json", .chain = "existing-chain",
        .kind = TargetKind::Json, .last_synced_hash = utx::common::md5_hex(original)};
    const DeployTarget added{
        .path = "sub/new.json", .chain = "new-chain",
        .kind = TargetKind::Json, .last_synced_hash = utx::common::md5_hex(newer)};
    DeployConfig local;
    local.targets.push_back(tracked);
    ASSERT_TRUE(DeployConfigManager::save_deploy_config_atomic(p.root, local));
    p.write("existing.json", original);
    ASSERT_TRUE(StagingManager::save(p.root, {}));
    p.write(".utx/config.json", "DO NOT TOUCH ME");

    Node n;
    n.server.Get("/graph/manifest-chain", [=](const auto&, auto& response) {
        response.set_content(manifest_graph({tracked, added}), "application/json");
    });
    n.server.Get("/graph/existing-chain", [=](const auto&, auto& response) {
        response.set_content(content_graph("new"), "application/json");
    });
    n.server.Get("/graph/new-chain", [=](const auto&, auto& response) {
        response.set_content(content_graph("new"), "application/json");
    });
    n.start();

    const auto before_manifest = p.read(".utx.deploy.json");
    const auto before_staging = p.read(".utx/staging.json");
    ASSERT_EQ(utx::app::use_case::PullCommand(context(p, n, local))
        .execute({"utx", "pull", "--dry-run"}), 0);
    EXPECT_EQ(p.read(".utx.deploy.json"), before_manifest);
    EXPECT_EQ(p.read(".utx/staging.json"), before_staging);
    EXPECT_EQ(p.read("existing.json"), original);
    EXPECT_FALSE(fs::exists(p.root / "sub/new.json"));

    ASSERT_EQ(utx::app::use_case::PullCommand(context(p, n, local))
        .execute({"utx", "pull"}), 0);
    EXPECT_EQ(p.read("existing.json"), newer);
    EXPECT_EQ(p.read("sub/new.json"), newer);
    EXPECT_EQ(p.read(".utx/staging.json"), before_staging);
    EXPECT_EQ(p.read(".utx/config.json"), "DO NOT TOUCH ME");

    DeployConfigManager manager;
    const auto updated = manager.load_deploy_config(p.root);
    ASSERT_TRUE(updated.has_value());
    ASSERT_EQ(updated->targets.size(), 2U);
    EXPECT_EQ(updated->targets[0].last_synced_hash, utx::common::md5_hex(newer));
    EXPECT_EQ(updated->targets[1].path, "sub/new.json");
    EXPECT_EQ(updated->targets[1].last_synced_hash, utx::common::md5_hex(newer));
}

TEST(PullIntegration, StagedLocalEditsAreNotOverwrittenAndRemainStaged) {
    Project p;
    const auto original = rendered_json("old");
    const auto remote = rendered_json("new");
    const DeployTarget tracked{
        .path = "existing.json", .chain = "existing-chain",
        .kind = TargetKind::Json, .last_synced_hash = utx::common::md5_hex(original)};
    DeployConfig local;
    local.targets.push_back(tracked);
    ASSERT_TRUE(DeployConfigManager::save_deploy_config_atomic(p.root, local));
    p.write("existing.json", "my private edits");
    ASSERT_TRUE(StagingManager::save(p.root, {"existing.json"}));

    Node n;
    n.server.Get("/graph/manifest-chain", [=](const auto&, auto& response) {
        response.set_content(manifest_graph({tracked}), "application/json");
    });
    n.server.Get("/graph/existing-chain", [=](const auto&, auto& response) {
        response.set_content(content_graph("new"), "application/json");
    });
    n.start();

    const auto before_manifest = p.read(".utx.deploy.json");
    const auto before_staging = p.read(".utx/staging.json");
    EXPECT_EQ(utx::app::use_case::PullCommand(context(p, n, local))
        .execute({"utx", "pull"}), 1);
    EXPECT_EQ(p.read("existing.json"), "my private edits");
    EXPECT_EQ(p.read(".utx.deploy.json"), before_manifest);
    EXPECT_EQ(p.read(".utx/staging.json"), before_staging);
    EXPECT_NE(p.read("existing.json"), remote);
}


TEST(PullIntegration, SourcePullUsesRemoteRenderNotLocalGenerators) {
    Project p;
    const std::string before = "let answer=1;\n";
    const std::string after = "let answer = 42;\n";
    const DeployTarget tracked{
        .path = "app.js", .chain = "js-chain", .kind = TargetKind::Js,
        .last_synced_hash = utx::common::md5_hex(before)};
    const DeployTarget published{
        .path = "app.js", .chain = "js-chain", .kind = TargetKind::Js,
        .last_synced_hash = utx::common::md5_hex(after)};
    DeployConfig local;
    local.targets.push_back(tracked);
    ASSERT_TRUE(DeployConfigManager::save_deploy_config_atomic(p.root, local));
    p.write("app.js", before);
    ASSERT_TRUE(StagingManager::save(p.root, {}));

    Node n;
    n.server.Get("/graph/manifest-chain", [=](const auto&, auto& response) {
        response.set_content(manifest_graph({published}), "application/json");
    });
    n.server.Get("/chain/js-chain/config", [](const auto&, auto& response) {
        response.set_content(
            R"({"data":{"projectors":["OwnerProjector","JsProjector"]}})",
            "application/json");
    });
    std::atomic<int> rendered{0};
    n.server.Get("/render/js-chain", [&](const auto&, auto& response) {
        ++rendered;
        response.set_content(after, "application/javascript");
    });
    // Deliberately no /graph/js-chain route: the node owns JS rendering.
    n.start();

    const auto old_manifest = p.read(".utx.deploy.json");
    ASSERT_EQ(utx::app::use_case::PullCommand(context(p, n, local))
        .execute({"utx", "pull", "--dry-run"}), 0);
    EXPECT_EQ(p.read(".utx.deploy.json"), old_manifest);
    EXPECT_EQ(p.read("app.js"), before);

    ASSERT_EQ(utx::app::use_case::PullCommand(context(p, n, local))
        .execute({"utx", "pull"}), 0);
    EXPECT_EQ(p.read("app.js"), after);
    EXPECT_EQ(rendered.load(), 2);

    DeployConfigManager manager;
    const auto updated = manager.load_deploy_config(p.root);
    ASSERT_TRUE(updated.has_value());
    ASSERT_EQ(updated->targets.size(), 1U);
    EXPECT_EQ(updated->targets[0].last_synced_hash, utx::common::md5_hex(after));
}

TEST(DownloadIntegration, RenderedJsIsDownloadedAndHashTracksActualBytes) {
    Project p;
    const std::string rendered_source = "const rendered = 'from node';\n";
    const DeployTarget remote{
        .path = "app.js", .chain = "js-chain", .kind = TargetKind::Js,
        // A publisher may store a source hash different from generated bytes.
        .last_synced_hash = utx::common::md5_hex("const rendered='from node'")};

    Node n;
    n.server.Get("/graph/manifest-chain", [=](const auto&, auto& response) {
        response.set_content(manifest_graph({remote}), "application/json");
    });
    n.server.Get("/chain/manifest-chain/config", [](const auto&, auto& response) {
        response.set_content(
            R"({"data":{"projectors":["OwnerProjector","GraphProjector"]}})",
            "application/json");
    });
    n.server.Get("/chain/manifest-chain/owners", [](const auto&, auto& response) {
        response.set_content(
            R"({"data":{"chain_id":"manifest-chain","height":0,"head_hash":"abcd","owners":["0x1111111111111111111111111111111111111111"]}})",
            "application/json");
    });
    n.server.Get("/chain/js-chain/config", [](const auto&, auto& response) {
        response.set_content(
            R"({"data":{"projectors":["OwnerProjector","JsProjector"]}})",
            "application/json");
    });
    std::atomic<int> render_requests{0};
    n.server.Get("/render/js-chain", [&](const auto&, auto& response) {
        ++render_requests;
        response.set_content(rendered_source, "application/javascript");
    });
    // No /graph/js-chain endpoint is offered.
    n.start();

    ASSERT_EQ(utx::app::use_case::DownloadCommand(context(p, n, {}))
        .execute({"utx", "download", "manifest-chain", "--yes", "--no-avatar"}), 0);
    EXPECT_EQ(render_requests.load(), 1);
    EXPECT_EQ(p.read("app.js"), rendered_source);

    DeployConfigManager manager;
    const auto downloaded = manager.load_deploy_config(p.root);
    ASSERT_TRUE(downloaded.has_value());
    ASSERT_EQ(downloaded->targets.size(), 1U);
    EXPECT_EQ(downloaded->targets[0].last_synced_hash,
              utx::common::md5_hex(rendered_source));

    // The just-downloaded working tree must also be up-to-date for pull.
    ASSERT_EQ(utx::app::use_case::PullCommand(context(p, n, *downloaded))
        .execute({"utx", "pull", "--dry-run"}), 0);
    EXPECT_EQ(p.read("app.js"), rendered_source);
}

} // namespace
