#pragma once

#include <expected>
#include <string>

#include <httplib.h>

#include "infrastructure/deploy_config/ContentArtifactCommitment.hpp"

namespace utx::app::infrastructure::content {

// Full-file integrity is bound to the immutable namespaced chain address.
// This establishes integrity of returned bytes, not finality or retention.
[[nodiscard]] inline std::expected<std::string, std::string>
download_content(const std::string& endpoint, const std::string& chain_id) {
    if (!valid_content_id(chain_id))
        return std::unexpected("Invalid content artifact chain ID");
    httplib::Client client(endpoint);
    client.set_connection_timeout(5);
    client.set_read_timeout(30);

    std::string bytes;
    const auto response = client.Get("/render/" + chain_id,
        [&](const char* chunk, std::size_t length) {
            if (bytes.size() > kMaxContentBytes ||
                length > kMaxContentBytes - bytes.size()) return false;
            bytes.append(chunk, length);
            return true;
        });
    if (!response || response->status != 200)
        return std::unexpected("Content artifact unavailable, incomplete or oversized");
    if (response->get_header_value("Content-Type") != "application/octet-stream")
        return std::unexpected("Unexpected content artifact Content-Type");

    const auto commitment = commit_bytes(bytes);
    if (!commitment || commitment->chain_id != chain_id)
        return std::unexpected("Content bytes do not match requested Merkle chain ID");
    return bytes;
}

} // namespace utx::app::infrastructure::content
