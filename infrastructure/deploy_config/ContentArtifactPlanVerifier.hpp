#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/Base64.hpp"
#include "common/Hash.hpp"
#include "ContentArtifactCommitment.hpp"
#include "ArtifactTransport.hpp"

namespace utx::app::infrastructure::content {

inline constexpr std::string_view kContentChunkPrefix =
    "urn:pi:artifact:content:chunk:v1:";

[[nodiscard]] inline std::expected<void, std::string>
verify_content_genesis(std::string_view encoded, const Commitment& commitment) {
    // Genesis is canonical Base64(MessagePack(ChainConfig)).
    if (encoded.size() > 44 * 1024)
        return std::unexpected("Oversized content artifact genesis");
    try {
        const auto payload = common::base64::decode(std::string(encoded));
        if (payload.size() > 32 * 1024 ||
            common::base64::encode(payload) != encoded)
            return std::unexpected("Noncanonical content artifact genesis Base64");

        const auto j = nlohmann::json::from_msgpack(payload.begin(), payload.end());
        const auto roundtrip = nlohmann::json::to_msgpack(j);
        if (!(roundtrip.size() == payload.size() &&
            std::equal(roundtrip.begin(), roundtrip.end(), payload.begin(),
                [](std::uint8_t a, char b) {
                    return a == static_cast<std::uint8_t>(b);
                })))
            return std::unexpected("Noncanonical content artifact genesis MessagePack");
        if (!j.is_object() || j.size() != 4 ||
            j.at("projectors") != nlohmann::json::array({"ContentArtifactProjector"}) ||
            j.at("labels") != nlohmann::json::array() ||
            j.at("retention") != nlohmann::json{
                {"max_blocks", 0}, {"max_size_bytes", 0}, {"rotate", false}}) {
            return std::unexpected("Unexpected content artifact genesis configuration");
        }
        const auto& manifest = j.at("content_artifact");
        if (!manifest.is_object() || manifest.size() != 4 ||
            !manifest.at("format").is_number_unsigned() ||
            manifest.at("format").get<unsigned>() != 1 ||
            !manifest.at("total_size").is_number_unsigned() ||
            manifest.at("total_size").get<std::uint64_t>() != commitment.total_size ||
            manifest.at("merkle_root") != hex_digest(commitment.root)) {
            return std::unexpected("Content artifact genesis commitment mismatch");
        }
        const auto& leaves = manifest.at("leaves");
        if (!leaves.is_array() || leaves.size() != commitment.leaves.size())
            return std::unexpected("Content artifact genesis leaf count mismatch");
        for (std::size_t i = 0; i < leaves.size(); ++i) {
            if (leaves[i] != hex_digest(commitment.leaves[i]))
                return std::unexpected("Content artifact genesis leaf mismatch");
        }
        return {};
    } catch (const std::exception&) {
        return std::unexpected("Malformed content artifact genesis");
    }
}

[[nodiscard]] inline std::expected<std::uint32_t, std::string>
verify_content_chunk(std::string_view payload, const Commitment& commitment,
                     std::string_view source) {
    if (!payload.starts_with(kContentChunkPrefix) ||
        payload.size() > kContentChunkPrefix.size() + kChunkBytes + 64)
        return std::unexpected("Invalid content artifact chunk prefix or length");
    try {
        const auto inner = payload.substr(kContentChunkPrefix.size());
        const auto j = nlohmann::json::from_msgpack(inner.begin(), inner.end());
        if (!j.is_object() || j.size() != 2 ||
            !j.at("index").is_number_unsigned() || !j.at("bytes").is_binary())
            return std::unexpected("Invalid content chunk schema");
        const auto ix = j.at("index").get<std::uint64_t>();
        if (ix >= commitment.leaves.size()) return std::unexpected("Chunk index out of bounds");
        const auto& binary = j.at("bytes").get_binary();
        const std::size_t offset = static_cast<std::size_t>(ix) * kChunkBytes;
        const std::size_t expected_size = std::min(kChunkBytes, source.size() - offset);
        if (binary.size() != expected_size ||
            !std::equal(binary.begin(), binary.end(),
                        source.begin() + static_cast<std::ptrdiff_t>(offset),
                        [](std::uint8_t a, char b) {
                            return a == static_cast<std::uint8_t>(b);
                        }))
            return std::unexpected("Planned content chunk differs from local bytes");
        const auto canonical = nlohmann::json::to_msgpack(j);
        if (!(canonical.size() == inner.size() &&
            std::equal(canonical.begin(), canonical.end(), inner.begin(),
                [](std::uint8_t a, char b) {
                    return a == static_cast<std::uint8_t>(b);
                })))
            return std::unexpected("Noncanonical content chunk MessagePack");
        return static_cast<std::uint32_t>(ix);
    } catch (const std::exception&) {
        return std::unexpected("Malformed content artifact chunk");
    }
}

[[nodiscard]] inline std::expected<void, std::string>
verify_content_plan(const nlohmann::json& plan, std::string_view source,
                    std::string_view sender, const Commitment& commitment) {
    try {
        if (!plan.is_object() ||
            plan.at("strategy") != "content-artifact" ||
            plan.at("chain_id") != commitment.chain_id ||
            plan.at("content_hash") != common::sha256_hex(std::string(source)) ||
            plan.at("submission_enabled") != true ||
            !plan.at("transactions").is_array() ||
            !plan.at("plan_id").is_string() ||
            plan.at("plan_id").get<std::string>().empty() ||
            !plan.at("plan_hash").is_string()) {
            return std::unexpected("Invalid content artifact prepare response");
        }
        const auto status = plan.at("content_status").get<std::string>();
        if (status != "create" && status != "resume" && status != "already_published")
            return std::unexpected("Unknown content artifact publication status");

        const auto& transactions = plan.at("transactions");
        const auto total = commitment.leaves.size();
        if (transactions.size() > total + 1)
            return std::unexpected("Too many content artifact transactions");
        if (status == "already_published" && !transactions.empty())
            return std::unexpected("Already-published content requires an empty plan");
        if (status != "already_published" && transactions.empty())
            return std::unexpected("Incomplete content artifact transaction plan");

        bool genesis = status == "create";
        if (genesis && transactions.size() != total + 1)
            return std::unexpected("New content artifact requires all chunks and genesis");
        if (status == "resume" && transactions.size() > total)
            return std::unexpected("Resume contains unexpected genesis");
        const std::size_t expected_first = status == "already_published"
            ? total : genesis ? 0 : total - transactions.size();
        if (status == "resume" && expected_first >= total)
            return std::unexpected("Invalid resume suffix");

        std::string plan_preimage =
            "UTX-CONTENT-ARTIFACT-DEPLOY-V1\n" + commitment.chain_id + "\n" +
            common::sha256_hex(std::string(sender)) + "\n" +
            status + "\n" + std::to_string(expected_first) + "\n";

        std::size_t next = expected_first;
        for (std::size_t i = 0; i < transactions.size(); ++i) {
            const auto payload = infrastructure::deploy::decode_planned_payload(transactions[i]);
            if (!payload) return std::unexpected(payload.error());
            if (genesis && i == 0) {
                if (payload->artifact_binary)
                    return std::unexpected("Genesis must be a text/Base64 plan payload");
                const auto check = verify_content_genesis(payload->bytes, commitment);
                if (!check) return std::unexpected(check.error());
            } else {
                if (!payload->artifact_binary)
                    return std::unexpected("Content chunk must use binary transport");
                const auto index = verify_content_chunk(payload->bytes, commitment, source);
                if (!index) return std::unexpected(index.error());
                if (*index != next++)
                    return std::unexpected("Content chunk suffix is not contiguous");
            }
            plan_preimage += common::sha256_hex(payload->bytes) + "\n";
        }
        if (status != "already_published" && next != total)
            return std::unexpected("Missing terminal content chunk");
        if (plan.at("plan_hash") != common::sha256_hex(plan_preimage))
            return std::unexpected("Content artifact plan hash mismatch");
        if (!transactions.empty() && (!plan.contains("ring_reference") ||
                                       !plan.at("ring_reference").is_object()))
            return std::unexpected("Missing content artifact ring reference");
        return {};
    } catch (const std::exception&) {
        return std::unexpected("Malformed content artifact prepare plan");
    }
}

} // namespace utx::app::infrastructure::content
