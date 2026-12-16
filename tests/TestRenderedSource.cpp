#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include "infrastructure/download/RenderedSource.hpp"

namespace {
using utx::app::domain::TargetKind;
using utx::app::infrastructure::download::append_bounded;
using utx::app::infrastructure::download::fetch_rendered_source;
using utx::app::infrastructure::download::normalized_content_type;
using utx::app::infrastructure::download::render_contract;

struct RenderNode {
    httplib::Server server;
    std::thread thread;
    std::atomic<int> render_requests{0};
    int port{0};

    ~RenderNode() {
        server.stop();
        if (thread.joinable()) thread.join();
    }

    void start(std::vector<std::string> projectors, std::string media_type,
               std::string payload, int http_status = 200) {
        server.Get("/chain/demo/config", [projectors = std::move(projectors)]
                   (const auto&, auto& response) {
            const nlohmann::json result = {
                {"data", {{"projectors", projectors}}}
            };
            response.set_content(result.dump(), "application/json");
        });
        server.Get("/render/demo", [this, media_type = std::move(media_type),
                                    payload = std::move(payload), http_status]
                   (const auto&, auto& response) {
            ++render_requests;
            response.status = http_status;
            response.set_content(payload, media_type);
        });
        port = server.bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }

    std::string endpoint() const {
        return "127.0.0.1:" + std::to_string(port);
    }
};

TEST(RenderedSource, AcceptsNodeBytesForAllSourceLanguages) {
    struct Case {
        TargetKind kind;
        const char* projector;
        const char* mime;
        const char* bytes;
    };
    const Case cases[] = {
        {TargetKind::Html, "WebProjector", "text/html", "<!DOCTYPE html><p>from node</p>"},
        {TargetKind::Js, "JsProjector", "application/javascript", "const value = 42;\n"},
        {TargetKind::Css, "CssProjector", "text/css", "body {color: red;}"},
        {TargetKind::Markdown, "MarkdownProjector", "text/markdown", "# Hello\n"},
        {TargetKind::Go, "GoProjector", "text/plain", "package main\n"},
        {TargetKind::Cpp, "CppProjector", "text/plain", "#include <string>\n"}
    };

    for (const auto& test : cases) {
        RenderNode node;
        node.start({"OwnerProjector", test.projector},
                   std::string(test.mime) + "; charset=utf-8", test.bytes);
        const auto result = fetch_rendered_source(node.endpoint(), "demo", test.kind);
        ASSERT_TRUE(result.has_value()) << test.projector << ": " << result.error();
        EXPECT_EQ(*result, test.bytes);
        EXPECT_EQ(node.render_requests.load(), 1);
    }
}

TEST(RenderedSource, RejectsUnexpectedProjectorBeforeDownloading) {
    RenderNode node;
    node.start({"OwnerProjector", "WebProjector", "JsProjector"},
               "application/javascript", "misleading JS");
    const auto result = fetch_rendered_source(node.endpoint(), "demo", TargetKind::Js);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find("projector"), std::string::npos);
    EXPECT_EQ(node.render_requests.load(), 0);
}

TEST(RenderedSource, RejectsWrongContentTypeEvenWithHttp200) {
    RenderNode node;
    node.start({"OwnerProjector", "JsProjector"}, "text/html",
               "<html>error</html>");
    const auto result = fetch_rendered_source(node.endpoint(), "demo", TargetKind::Js);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find("content type"), std::string::npos);
    EXPECT_EQ(node.render_requests.load(), 1);
}

TEST(RenderedSource, RejectsRenderErrorInsteadOfWritingItsHtmlPage) {
    RenderNode node;
    node.start({"OwnerProjector", "JsProjector"}, "text/html",
               "<html>not ready</html>", 404);
    EXPECT_FALSE(fetch_rendered_source(node.endpoint(), "demo", TargetKind::Js));
}

TEST(RenderedSource, RejectsUnsupportedKindAndUnsafeChainId) {
    EXPECT_FALSE(render_contract(TargetKind::Json));
    EXPECT_FALSE(render_contract(TargetKind::Graph));
    EXPECT_FALSE(render_contract(TargetKind::Identity));
    EXPECT_FALSE(render_contract(TargetKind::Artifact));
    EXPECT_FALSE(fetch_rendered_source("127.0.0.1:8080", "../escape", TargetKind::Js));
    EXPECT_FALSE(fetch_rendered_source("127.0.0.1:8080", "demo", TargetKind::Json));
}

TEST(RenderedSource, BoundsStreamedResponseBeforeAppending) {
    std::string dst = "123";
    EXPECT_TRUE(append_bounded(dst, "4", 1, 4));
    EXPECT_EQ(dst, "1234");
    EXPECT_FALSE(append_bounded(dst, "X", 1, 4));
    EXPECT_EQ(dst, "1234");
    EXPECT_FALSE(append_bounded(dst, "X", 1, 3));
    EXPECT_EQ(normalized_content_type("APPLICATION/JAVASCRIPT; charset=utf-8"),
              "application/javascript");
    EXPECT_EQ(normalized_content_type("text/plain"), "text/plain");
    EXPECT_EQ(normalized_content_type("   "), "");
}
} // namespace
