#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <sodium.h>

#include "infrastructure/deploy_config/ContentArtifactCommitment.hpp"

namespace utx::app::infrastructure::content::crypto {

// UTXENC v1, a fixed-size authenticated header:
//   ASCII "UTXENC" (6) | version (1) | mode (1)
//   opslimit BE32 | memlimit BE32 | salt (16) | nonce (24)
// followed by XChaCha20-Poly1305 ciphertext and 16-byte tag.
// The entire header is AEAD associated data. No filename or key is stored.
inline constexpr std::string_view kMagic = "UTXENC";
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::uint8_t kRawKey = 1;
inline constexpr std::uint8_t kPassword = 2;
inline constexpr std::size_t kSaltBytes = crypto_pwhash_SALTBYTES;
inline constexpr std::size_t kNonceBytes = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
inline constexpr std::size_t kKeyBytes = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
inline constexpr std::size_t kTagBytes = crypto_aead_xchacha20poly1305_ietf_ABYTES;
inline constexpr std::size_t kHeaderBytes = 6 + 1 + 1 + 4 + 4 + kSaltBytes + kNonceBytes;
inline constexpr std::size_t kOverheadBytes = kHeaderBytes + kTagBytes;
inline constexpr std::uint32_t kOpsLimit = crypto_pwhash_OPSLIMIT_MODERATE;
inline constexpr std::uint32_t kMemLimit = crypto_pwhash_MEMLIMIT_MODERATE;
static_assert(kSaltBytes == 16 && kNonceBytes == 24 && kKeyBytes == 32);
static_assert(kOverheadBytes == 72);

struct SecretKey {
    std::array<unsigned char, kKeyBytes> bytes{};
    SecretKey() = default;
    SecretKey(const SecretKey&) = delete;
    SecretKey& operator=(const SecretKey&) = delete;
    SecretKey(SecretKey&& other) noexcept : bytes(other.bytes) {
        sodium_memzero(other.bytes.data(), other.bytes.size());
    }
    SecretKey& operator=(SecretKey&& other) noexcept {
        if (this != &other) {
            sodium_memzero(bytes.data(), bytes.size());
            bytes = other.bytes;
            sodium_memzero(other.bytes.data(), other.bytes.size());
        }
        return *this;
    }
    ~SecretKey() { sodium_memzero(bytes.data(), bytes.size()); }
};

[[nodiscard]] inline std::expected<SecretKey, std::string> random_key() {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    SecretKey key;
    randombytes_buf(key.bytes.data(), key.bytes.size());
    return key;
}

[[nodiscard]] inline std::expected<SecretKey, std::string>
parse_key_hex(std::string_view hex) {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    if (hex.ends_with("\r\n")) hex.remove_suffix(2);
    else if (hex.ends_with("\n")) hex.remove_suffix(1);
    if (hex.size() != kKeyBytes * 2)
        return std::unexpected("Key file must contain exactly 64 hexadecimal characters");
    SecretKey key;
    std::size_t parsed = 0;
    if (sodium_hex2bin(key.bytes.data(), key.bytes.size(),
                       hex.data(), hex.size(), nullptr, &parsed, nullptr) != 0 ||
        parsed != key.bytes.size())
        return std::unexpected("Invalid 256-bit hexadecimal key");
    return key;
}

[[nodiscard]] inline std::string encode_key_hex(const SecretKey& key) {
    std::array<char, kKeyBytes * 2 + 1> hex{};
    sodium_bin2hex(hex.data(), hex.size(), key.bytes.data(), key.bytes.size());
    return std::string(hex.data(), kKeyBytes * 2) + "\n";
}

inline void put_be32(std::string& header, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8)
        header.push_back(static_cast<char>(v >> shift));
}

[[nodiscard]] inline std::uint32_t get_be32(std::string_view data, std::size_t offset) {
    std::uint32_t result = 0;
    for (std::size_t i = 0; i < 4; ++i)
        result = (result << 8) | static_cast<std::uint8_t>(data[offset + i]);
    return result;
}

[[nodiscard]] inline std::string make_header(std::uint8_t mode,
                                             std::span<const unsigned char> salt) {
    std::string header(kMagic);
    header.push_back(static_cast<char>(kVersion));
    header.push_back(static_cast<char>(mode));
    put_be32(header, mode == kPassword ? kOpsLimit : 0);
    put_be32(header, mode == kPassword ? kMemLimit : 0);
    header.append(reinterpret_cast<const char*>(salt.data()), kSaltBytes);
    std::array<unsigned char, kNonceBytes> nonce{};
    randombytes_buf(nonce.data(), nonce.size());
    header.append(reinterpret_cast<const char*>(nonce.data()), nonce.size());
    return header;
}

[[nodiscard]] inline std::expected<std::string, std::string>
encrypt_with_key(std::string_view plaintext, const SecretKey& key,
                 std::uint8_t mode, std::span<const unsigned char> salt) {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    if ((mode != kRawKey && mode != kPassword) || salt.size() != kSaltBytes)
        return std::unexpected("Invalid encryption parameters");
    if (plaintext.size() > kMaxContentBytes - kOverheadBytes)
        return std::unexpected("Encrypted Content Artifact exceeds 8 MiB");

    const auto header = make_header(mode, salt);
    std::string blob = header;
    blob.resize(header.size() + plaintext.size() + kTagBytes);
    unsigned long long written = 0;
    const auto* nonce = reinterpret_cast<const unsigned char*>(
        blob.data() + kHeaderBytes - kNonceBytes);
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
        reinterpret_cast<unsigned char*>(blob.data() + kHeaderBytes), &written,
        reinterpret_cast<const unsigned char*>(plaintext.data()), plaintext.size(),
        reinterpret_cast<const unsigned char*>(header.data()), header.size(),
        nullptr, nonce, key.bytes.data()) != 0 ||
        written != plaintext.size() + kTagBytes) {
        return std::unexpected("Authenticated encryption failed");
    }
    return blob;
}

[[nodiscard]] inline std::expected<std::string, std::string>
encrypt_raw(std::string_view plaintext, const SecretKey& key) {
    std::array<unsigned char, kSaltBytes> empty_salt{};
    return encrypt_with_key(plaintext, key, kRawKey, empty_salt);
}

[[nodiscard]] inline std::expected<SecretKey, std::string>
password_key(std::string_view password, std::span<const unsigned char> salt) {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    if (password.empty() || password.size() > 1024 || salt.size() != kSaltBytes)
        return std::unexpected("Invalid encryption passphrase or salt");
    SecretKey key;
    if (crypto_pwhash(key.bytes.data(), key.bytes.size(),
                      password.data(), password.size(), salt.data(),
                      kOpsLimit, kMemLimit, crypto_pwhash_ALG_ARGON2ID13) != 0)
        return std::unexpected("Argon2id key derivation failed");
    return key;
}

[[nodiscard]] inline std::expected<std::string, std::string>
encrypt_password(std::string_view plaintext, std::string_view password) {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    std::array<unsigned char, kSaltBytes> salt{};
    randombytes_buf(salt.data(), salt.size());
    auto key = password_key(password, salt);
    if (!key) return std::unexpected(key.error());
    return encrypt_with_key(plaintext, *key, kPassword, salt);
}

[[nodiscard]] inline std::expected<std::uint8_t, std::string>
envelope_mode(std::string_view blob) {
    if (blob.size() < kOverheadBytes || blob.size() > kMaxContentBytes ||
        !blob.starts_with(kMagic) ||
        static_cast<std::uint8_t>(blob[6]) != kVersion)
        return std::unexpected("Not a supported encrypted UTXENC v1 artifact");
    const auto mode = static_cast<std::uint8_t>(blob[7]);
    if (mode != kRawKey && mode != kPassword)
        return std::unexpected("Unsupported encryption mode");
    const auto ops = get_be32(blob, 8);
    const auto mem = get_be32(blob, 12);
    const auto salt = blob.substr(16, kSaltBytes);
    if (mode == kRawKey) {
        if (ops != 0 || mem != 0 ||
            !std::ranges::all_of(salt, [](unsigned char ch) { return ch == 0; }))
            return std::unexpected("Invalid raw-key envelope parameters");
    } else if (ops != kOpsLimit || mem != kMemLimit) {
        return std::unexpected("Unsupported Argon2id envelope parameters");
    }
    return mode;
}

[[nodiscard]] inline std::expected<std::string, std::string>
decrypt_with_key(std::string_view blob, const SecretKey& key, std::uint8_t mode) {
    if (sodium_init() < 0) return std::unexpected("libsodium unavailable");
    const auto actual_mode = envelope_mode(blob);
    if (!actual_mode) return std::unexpected(actual_mode.error());
    if (*actual_mode != mode)
        return std::unexpected("Encrypted artifact requires another key mode");
    const auto length = blob.size() - kHeaderBytes;
    std::string result(length - kTagBytes, '\0');
    unsigned long long decrypted = 0;
    const auto* nonce = reinterpret_cast<const unsigned char*>(
        blob.data() + kHeaderBytes - kNonceBytes);
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(
        reinterpret_cast<unsigned char*>(result.data()), &decrypted,
        nullptr,
        reinterpret_cast<const unsigned char*>(blob.data() + kHeaderBytes), length,
        reinterpret_cast<const unsigned char*>(blob.data()), kHeaderBytes,
        nonce, key.bytes.data()) != 0) {
        if (!result.empty()) sodium_memzero(result.data(), result.size());
        return std::unexpected("Decryption failed (invalid key or modified data)");
    }
    result.resize(static_cast<std::size_t>(decrypted));
    return result;
}

[[nodiscard]] inline std::expected<std::string, std::string>
decrypt_raw(std::string_view blob, const SecretKey& key) {
    return decrypt_with_key(blob, key, kRawKey);
}

[[nodiscard]] inline std::expected<std::string, std::string>
decrypt_password(std::string_view blob, std::string_view password) {
    const auto mode = envelope_mode(blob);
    if (!mode) return std::unexpected(mode.error());
    if (*mode != kPassword)
        return std::unexpected("Encrypted artifact requires a key file");
    const auto salt = std::span(
        reinterpret_cast<const unsigned char*>(blob.data() + 16), kSaltBytes);
    auto key = password_key(password, salt);
    if (!key) return std::unexpected(key.error());
    return decrypt_with_key(blob, *key, kPassword);
}

} // namespace utx::app::infrastructure::content::crypto
