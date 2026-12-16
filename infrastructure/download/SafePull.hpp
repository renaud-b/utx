#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <cstdint>
#include <iterator>
#include <system_error>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "infrastructure/download/SafeDownload.hpp"
#include "common/Uuid.hpp"

namespace utx::app::infrastructure::download {

// A pull must never follow a remote-controlled path through a local symlink.
// Missing files are distinct from inaccessible/unsafe destinations.
inline std::expected<std::optional<std::string>, std::string>
read_local_file_nofollow(const std::filesystem::path& root,
                         const std::string& path,
                         bool allow_local_manifest = false) {
    constexpr std::size_t kMaxLocalBytes = 64 * 1024 * 1024;
    if (!safe_target_path(path) &&
        !(allow_local_manifest && path == ".utx.deploy.json"))
        return std::unexpected("unsafe local path");

    FileDescriptor directory(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!directory) return std::unexpected("cannot open repository root without following links");

    const std::filesystem::path relative(path);
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        const auto component = it->string();
        if (std::next(it) != relative.end()) {
            FileDescriptor child(::openat(directory.get(), component.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (!child && errno == ENOENT) return std::optional<std::string>{};
            if (!child) return std::unexpected("unsafe or inaccessible parent directory");
            directory = std::move(child);
            continue;
        }

        // O_NONBLOCK prevents waiting on a FIFO before fstat rejects it.
        FileDescriptor file(::openat(directory.get(), component.c_str(),
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (!file && errno == ENOENT) return std::optional<std::string>{};
        if (!file) return std::unexpected("unsafe or inaccessible local file");

        struct stat before{};
        if (::fstat(file.get(), &before) != 0 || !S_ISREG(before.st_mode))
            return std::unexpected("local destination is not a regular file");
        if (before.st_size < 0 ||
            static_cast<std::uint64_t>(before.st_size) > kMaxLocalBytes)
            return std::unexpected("local file exceeds 64 MiB pull preview limit");

        std::string bytes;
        bytes.reserve(static_cast<std::size_t>(before.st_size));
        std::array<char, 8192> buffer{};
        while (true) {
            const auto count = ::read(file.get(), buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) return std::unexpected("cannot read local file");
            if (count == 0) break;
            if (bytes.size() + static_cast<std::size_t>(count) > kMaxLocalBytes)
                return std::unexpected("local file changed or exceeds preview limit");
            bytes.append(buffer.data(), static_cast<std::size_t>(count));
        }

        struct stat after{};
        if (::fstat(file.get(), &after) != 0 ||
            before.st_size != after.st_size ||
            before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
            before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
            bytes.size() != static_cast<std::size_t>(after.st_size))
            return std::unexpected("local file changed while being read");

        return std::optional<std::string>(std::move(bytes));
    }

    return std::unexpected("empty file path");
}

    
// Atomic same-directory installation. New files are linked exclusively, never
// replaced. Existing files are replaced only after an exact no-follow recheck.
// This protects ordinary working-tree edits; like safe download it assumes no
// hostile process concurrently replacing entries between recheck and rename.
inline std::expected<void, std::string>
install_pulled_file_if_unchanged(const std::filesystem::path& root,
                                 const std::string& path,
                                 const std::optional<std::string>& expected_bytes,
                                 std::string_view new_bytes) {
    // The local manifest has a fixed CLI-owned filename; remote targets do not.
    if (path != ".utx.deploy.json" && !safe_target_path(path))
        return std::unexpected("unsafe destination path");

    FileDescriptor directory(::open(root.c_str(),
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!directory) return std::unexpected("cannot open repository root");

    const std::filesystem::path relative(path);
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        const auto component = it->string();
        if (std::next(it) == relative.end()) {
            // Validate that the destination still contains the bytes classified
            // by the preview, and capture its identity before replacing it.
            struct stat before{};
            if (expected_bytes) {
                FileDescriptor current(::openat(directory.get(), component.c_str(),
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
                if (!current || ::fstat(current.get(), &before) != 0 ||
                    !S_ISREG(before.st_mode))
                    return std::unexpected("local destination changed before pull");
                if (before.st_size < 0 ||
                    static_cast<std::uint64_t>(before.st_size) != expected_bytes->size())
                    return std::unexpected("local destination changed before pull");

                std::string current_bytes;
                current_bytes.reserve(expected_bytes->size());
                std::array<char, 8192> buffer{};
                for (;;) {
                    const auto n = ::read(current.get(), buffer.data(), buffer.size());
                    if (n < 0 && errno == EINTR) continue;
                    if (n < 0) return std::unexpected("cannot recheck local destination");
                    if (n == 0) break;
                    if (current_bytes.size() + static_cast<std::size_t>(n) > expected_bytes->size())
                        return std::unexpected("local destination changed before pull");
                    current_bytes.append(buffer.data(), static_cast<std::size_t>(n));
                }
                struct stat after{};
                if (::fstat(current.get(), &after) != 0 ||
                    before.st_size != after.st_size ||
                    before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
                    before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
                    current_bytes != *expected_bytes)
                    return std::unexpected("local destination changed before pull");
            } else {
                struct stat status{};
                if (::fstatat(directory.get(), component.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 ||
                    errno != ENOENT)
                    return std::unexpected("destination appeared before pull");
            }

            const auto temp = ".utx-pull-" + utx::common::generate_uuid_v7().to_string() + ".tmp";
            FileDescriptor output(::openat(directory.get(), temp.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (!output) return std::unexpected("cannot create temporary pull file");
            const auto remove_temp = [&]() {
                ::unlinkat(directory.get(), temp.c_str(), 0);
            };
            const auto mode = expected_bytes
                ? static_cast<mode_t>(before.st_mode & 0777)
                : static_cast<mode_t>(0644);
            if (::fchmod(output.get(), mode) != 0) {
                remove_temp();
                return std::unexpected("cannot set pulled file permissions");
            }
            while (!new_bytes.empty()) {
                const auto n = ::write(output.get(), new_bytes.data(), new_bytes.size());
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) {
                    remove_temp();
                    return std::unexpected("cannot write temporary pull file");
                }
                new_bytes.remove_prefix(static_cast<std::size_t>(n));
            }
            if (::fsync(output.get()) != 0) {
                remove_temp();
                return std::unexpected("cannot flush temporary pull file");
            }

            if (expected_bytes) {
                // Check the final pathname, not merely the already-open inode.
                struct stat latest{};
                if (::fstatat(directory.get(), component.c_str(), &latest, AT_SYMLINK_NOFOLLOW) != 0 ||
                    !S_ISREG(latest.st_mode) ||
                    latest.st_dev != before.st_dev || latest.st_ino != before.st_ino ||
                    latest.st_size != before.st_size ||
                    latest.st_mtim.tv_sec != before.st_mtim.tv_sec ||
                    latest.st_mtim.tv_nsec != before.st_mtim.tv_nsec) {
                    remove_temp();
                    return std::unexpected("local destination changed before install");
                }
                if (::renameat(directory.get(), temp.c_str(), directory.get(), component.c_str()) != 0) {
                    remove_temp();
                    return std::unexpected("cannot atomically replace local file");
                }
            } else {
                // linkat() cannot replace a file that appears concurrently.
                if (::linkat(directory.get(), temp.c_str(), directory.get(), component.c_str(), 0) != 0) {
                    remove_temp();
                    return std::unexpected("cannot atomically create new file without overwriting");
                }
                remove_temp();
            }
            if (::fsync(directory.get()) != 0)
                return std::unexpected("pulled file installed but directory flush failed");
            return {};
        }

        // Intermediate directories are created only when restoring a missing
        // file. Existing-file replacement must not invent a new parent.
        if (!expected_bytes && ::mkdirat(directory.get(), component.c_str(), 0755) != 0 &&
            errno != EEXIST) {
            return std::unexpected("cannot create parent directory");
        }
        FileDescriptor child(::openat(directory.get(), component.c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!child) return std::unexpected("unsafe or inaccessible parent directory");
        directory = std::move(child);
    }
    return std::unexpected("empty destination path");
}

} // namespace utx::app::infrastructure::download
