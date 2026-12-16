#pragma once

#include <algorithm>
#include <cctype>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "domain/Types.hpp"
#include "infrastructure/download/SafeDownload.hpp"

namespace utx::app::infrastructure::download {

// The node decides how a chain is rendered. The CLI must verify that the
// *first* render-capable projector (the one selected by ParserController)
// matches the kind advertised by the versioned project manifest.
struct RenderContract {
    std::string_view projector;
    std::string_view mime;
};

inline std::optional<RenderContract> render_contract(domain::TargetKind kind) {
    switch (kind) {
        case domain::TargetKind::Html:     return RenderContract{"WebProjector", "text/html"};
        case domain::TargetKind::Js:       return RenderContract{"JsProjector", "application/javascript"};
        case domain::TargetKind::Css:      return RenderContract{"CssProjector", "text/css"};
        case domain::TargetKind::Markdown: return RenderContract{"MarkdownProjector", "text/markdown"};
        case domain::TargetKind::Go:       return RenderContract{"GoProjector", "text/plain"};
        case domain::TargetKind::Cpp:      return RenderContract{"CppProjector", "text/plain"};
        default:                           return std::nullopt;
    }
}

inline bool is_http_render_projector(std::string_view projector) {
    return projector == "ArtifactProjector" ||
           projector == "WebProjector" ||
           projector == "JsProjector" ||
           projector == "CssProjector" ||
           projector == "GoProjector" ||
           projector == "MarkdownProjector" ||
           projector == "CppProjector";
}

// Accept a charset parameter (e.g. "text/html; charset=utf-8"), but not an
// unrelated media type or an HTML error page masquerading as source content.
inline std::string normalized_content_type(std::string mime) {
    if (const auto sep = mime.find(';'); sep != std::string::npos) mime.erase(sep);
    auto begin = mime.find_first_not_of(" \t");
    if (begin == std::string::npos) return {};
    auto end = mime.find_last_not_of(" \t");
    mime = mime.substr(begin, end - begin + 1);
    std::transform(mime.begin(), mime.end(), mime.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return mime;
}


// A bounded receiver is shared by the config and source reads. The cap is
// enforced while streaming, before an untrusted body can be buffered.
inline bool append_bounded(std::string& dst, const char* bytes,
                           std::size_t length, std::size_t maximum) {
    if (dst.size() > maximum || length > maximum - dst.size()) return false;
    dst.append(bytes, length);
    return true;
}

// Rendered source is node-reported output, not a proof of canonical history.
// Keep the existing Artifact protocol and its independent SHA-256 verification.
inline std::expected<std::string, std::string> fetch_rendered_source(
    const std::string& endpoint,
    const std::string& chain,
    domain::TargetKind kind) {

    constexpr std::size_t kMaxConfigBytes = 256 * 1024;
    constexpr std::size_t kMaxSourceBytes = 64 * 1024 * 1024;
    const auto contract = render_contract(kind);
    if (!contract) return std::unexpected("Target kind does not support /render source reconstruction");
    if (!safe_chain_id(chain)) return std::unexpected("Invalid render chain ID");

    httplib::Client client(endpoint);
    client.set_connection_timeout(4);
    client.set_read_timeout(15);

    std::string config_bytes;
    const auto config_response = client.Get("/chain/" + chain + "/config",
        [&](const char* chunk, std::size_t length) {
            return append_bounded(config_bytes, chunk, length, kMaxConfigBytes);
        });
    if (!config_response || config_response->status != 200)
        return std::unexpected("Chain configuration unavailable or oversized");

    std::string selected_projector;
    try {
        const auto envelope = nlohmann::json::parse(config_bytes);
        const auto& config = envelope.contains("data") ? envelope.at("data") : envelope;
        const auto& projectors = config.at("projectors");
        if (!projectors.is_array()) return std::unexpected("Invalid chain projector configuration");
        for (const auto& projector : projectors) {
            if (!projector.is_string()) return std::unexpected("Invalid chain projector name");
            const auto name = projector.get<std::string>();
            if (is_http_render_projector(name)) {
                selected_projector = name;
                break;
            }
        }
    } catch (const std::exception&) {
        return std::unexpected("Malformed chain projector configuration");
    }

    if (selected_projector != contract->projector) {
        return std::unexpected("Manifest kind does not match the chain's render projector");
    }

    std::string bytes;
    const auto response = client.Get("/render/" + chain,
        [&](const char* chunk, std::size_t length) {
            return append_bounded(bytes, chunk, length, kMaxSourceBytes);
        });
    if (!response || response->status != 200)
        return std::unexpected("Source render unavailable or exceeded the 64 MiB limit");

    if (normalized_content_type(response->get_header_value("Content-Type")) != contract->mime)
        return std::unexpected("Unexpected content type from source render");

    return bytes;
}

} // namespace utx::app::infrastructure::download
