#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/sha.h>

#include "common/Hash.hpp"

namespace utx::app::infrastructure::content {

using Digest = std::array<std::uint8_t, 32>;

inline constexpr std::size_t kChunkBytes = 24 * 1024;
inline constexpr std::size_t kMaxContentBytes = 8 * 1024 * 1024;
inline constexpr std::string_view kNamespace = "artifact-";
inline constexpr std::string_view kDomain = "UTX-ARTIFACT-V1";

struct Commitment {
    std::uint64_t total_size = 0;
    Digest root{};
    std::vector<Digest> leaves;
    std::string chain_id;
};

[[nodiscard]] inline bool valid_content_id(std::string_view chain) {
    if (!chain.starts_with(kNamespace) || chain.size() != kNamespace.size() + 64)
        return false;
    return std::ranges::all_of(chain.substr(kNamespace.size()), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

[[nodiscard]] inline std::string hex_digest(const Digest& digest) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (auto byte : digest) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

[[nodiscard]] inline Digest sha256_digest(std::span<const std::uint8_t> bytes) {
    Digest result{};
    static const std::uint8_t empty = 0;
    if (!SHA256(bytes.empty() ? &empty : bytes.data(), bytes.size(), result.data()))
        throw std::runtime_error("SHA-256 unavailable");
    return result;
}

[[nodiscard]] inline Digest leaf_hash(std::span<const std::uint8_t> bytes) {
    // At most 24 KiB; the prefix separates leaves from internal nodes.
    std::vector<std::uint8_t> input;
    input.reserve(bytes.size() + 1);
    input.push_back(0);
    input.insert(input.end(), bytes.begin(), bytes.end());
    return sha256_digest(input);
}

[[nodiscard]] inline Digest parent_hash(const Digest& left, const Digest& right) {
    std::array<std::uint8_t, 65> input{};
    input[0] = 1;
    std::copy(left.begin(), left.end(), input.begin() + 1);
    std::copy(right.begin(), right.end(), input.begin() + 33);
    return sha256_digest(input);
}

[[nodiscard]] inline Digest merkle_root(std::span<const Digest> leaves) {
    if (leaves.empty()) throw std::invalid_argument("No content-artifact leaves");
    if (leaves.size() == 1) return leaves.front();
    // RFC 9162 split: do not duplicate the odd last leaf.
    const std::size_t split = std::bit_floor(leaves.size() - 1);
    return parent_hash(merkle_root(leaves.first(split)),
                       merkle_root(leaves.subspan(split)));
}

[[nodiscard]] inline constexpr std::size_t chunk_count(std::size_t size) {
    return size == 0 ? 1 : (size - 1) / kChunkBytes + 1;
}

[[nodiscard]] inline std::expected<Commitment, std::string>
commit_bytes(std::string_view bytes) {
    if (bytes.size() > kMaxContentBytes)
        return std::unexpected("Content Artifact exceeds 8 MiB");
    Commitment result;
    result.total_size = bytes.size();
    result.leaves.reserve(chunk_count(bytes.size()));
    for (std::size_t i = 0; i < chunk_count(bytes.size()); ++i) {
        const auto offset = i * kChunkBytes;
        const auto size = std::min(kChunkBytes, bytes.size() - offset);
        result.leaves.push_back(leaf_hash({
            reinterpret_cast<const std::uint8_t*>(bytes.data() + offset), size
        }));
    }
    result.root = merkle_root(result.leaves);

    // Namespaced identity = SHA256(15 ASCII domain bytes || uint64 BE size || root).
    std::vector<std::uint8_t> preimage(kDomain.begin(), kDomain.end());
    for (int shift = 56; shift >= 0; shift -= 8)
        preimage.push_back(static_cast<std::uint8_t>(result.total_size >> shift));
    preimage.insert(preimage.end(), result.root.begin(), result.root.end());
    result.chain_id = std::string(kNamespace) + hex_digest(sha256_digest(preimage));
    return result;
}

} // namespace utx::app::infrastructure::content
