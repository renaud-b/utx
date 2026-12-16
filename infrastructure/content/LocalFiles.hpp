#pragma once

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/Uuid.hpp"
#include "infrastructure/download/SafeDownload.hpp"

namespace utx::app::infrastructure::content {

using infrastructure::download::FileDescriptor;

[[nodiscard]] inline std::expected<std::pair<FileDescriptor, std::string>, std::string>
open_parent_nofollow(const std::filesystem::path& destination) {
    // All components are supplied by the local user, never by a remote manifest.
    const auto path = std::filesystem::absolute(destination).lexically_normal();
    const auto filename = path.filename().string();
    if (filename.empty() || filename == "." || filename == "..")
        return std::unexpected("Invalid file path");

    FileDescriptor directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory) return std::unexpected("Cannot open filesystem root");

    const auto relative = path.relative_path();
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        if (std::next(it) == relative.end()) break;
        const auto component = it->string();
        if (component.empty() || component == "." || component == "..")
            return std::unexpected("Invalid parent component");
        FileDescriptor child(::openat(directory.get(), component.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!child)
            return std::unexpected("Parent directory missing, inaccessible or a symlink");
        directory = std::move(child);
    }
    return std::pair<FileDescriptor, std::string>(std::move(directory), filename);
}

[[nodiscard]] inline std::expected<std::string, std::string>
read_bounded_local_file(const std::filesystem::path& path, std::size_t limit,
                        bool require_private_permissions = false) {
    const auto parent = open_parent_nofollow(path);
    if (!parent) return std::unexpected(parent.error());
    FileDescriptor file(::openat(parent->first.get(), parent->second.c_str(),
        O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!file) return std::unexpected("Cannot read file without following symlinks");
    struct stat status{};
    if (::fstat(file.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) > limit)
        return std::unexpected("File is not regular or exceeds size limit");
    if (require_private_permissions && (status.st_mode & 077) != 0)
        return std::unexpected("Key file permissions are too open; use chmod 600");

    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(status.st_size));
    std::array<char, 8192> buffer{};
    while (true) {
        const auto amount = ::read(file.get(), buffer.data(), buffer.size());
        if (amount < 0 && errno == EINTR) continue;
        if (amount < 0) return std::unexpected("Failed to read local file");
        if (amount == 0) break;
        if (static_cast<std::size_t>(amount) > limit - bytes.size())
            return std::unexpected("File exceeds size limit");
        bytes.append(buffer.data(), static_cast<std::size_t>(amount));
    }
    struct stat after{};
    if (::fstat(file.get(), &after) != 0 || after.st_size != status.st_size ||
        after.st_mtim.tv_sec != status.st_mtim.tv_sec ||
        after.st_mtim.tv_nsec != status.st_mtim.tv_nsec)
        return std::unexpected("File changed during read");
    return bytes;
}

// Write as a private, fsynced temp file followed by an exclusive hard link.
// The requested pathname is never overwritten, even during concurrent writes.
[[nodiscard]] inline std::expected<void, std::string>
write_new_local_file(const std::filesystem::path& path, std::string_view bytes,
                     mode_t mode = 0600) {
    auto parent = open_parent_nofollow(path);
    if (!parent) return std::unexpected(parent.error());
    const auto temp = ".utx-tmp-" + common::generate_uuid_v7().to_string();

    FileDescriptor output(::openat(parent->first.get(), temp.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!output) return std::unexpected("Cannot create private temporary file");
    auto cleanup = [&] { ::unlinkat(parent->first.get(), temp.c_str(), 0); };
    if (::fchmod(output.get(), mode) != 0) {
        cleanup();
        return std::unexpected("Cannot set file permissions");
    }
    while (!bytes.empty()) {
        const auto n = ::write(output.get(), bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            cleanup();
            return std::unexpected("Cannot write temporary file");
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    if (::fsync(output.get()) != 0) {
        cleanup();
        return std::unexpected("Cannot flush temporary file");
    }
    if (::linkat(parent->first.get(), temp.c_str(),
                 parent->first.get(), parent->second.c_str(), 0) != 0) {
        cleanup();
        return std::unexpected("Destination exists or cannot be created");
    }
    cleanup();
    if (::fsync(parent->first.get()) != 0)
        return std::unexpected("File created but parent directory flush failed");
    return {};
}

} // namespace utx::app::infrastructure::content
