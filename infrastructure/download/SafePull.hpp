#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "infrastructure/download/SafeDownload.hpp"

namespace utx::app::infrastructure::download {

// A pull must never follow a remote-controlled path through a local symlink.
// Missing files are distinct from inaccessible/unsafe destinations.
inline std::expected<std::optional<std::string>, std::string>
read_local_file_nofollow(const std::filesystem::path& root,
                         const std::string& path) {
    constexpr std::size_t kMaxLocalBytes = 64 * 1024 * 1024;
    if (!safe_target_path(path))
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

} // namespace utx::app::infrastructure::download
