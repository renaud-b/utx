#pragma once

#include <cerrno>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iterator>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "infrastructure/content/LocalFiles.hpp"

namespace utx::app::infrastructure::content::crypto {

// The default generated-key directory is private and is never traversed
// through symlinks. No existing directory permissions are silently changed.
[[nodiscard]] inline std::expected<std::filesystem::path, std::string>
default_key_directory() {
    const char* home = std::getenv("HOME");
    if (!home || home[0] != '/')
        return std::unexpected("HOME must be an absolute path for generated keys");

    const auto target = (std::filesystem::path(home) / ".config" / "utx" / "keys")
        .lexically_normal();
    infrastructure::download::FileDescriptor directory(
        ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory) return std::unexpected("Cannot access filesystem root");

    const auto relative = target.relative_path();
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        const auto component = it->string();
        if (component.empty() || component == ".." || component == ".")
            return std::unexpected("Invalid generated key directory");
        if (::mkdirat(directory.get(), component.c_str(), 0700) != 0 &&
            errno != EEXIST)
            return std::unexpected("Cannot create generated key directory");
        infrastructure::download::FileDescriptor child(::openat(
            directory.get(), component.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!child)
            return std::unexpected("Generated key directory contains a symlink");
        if (std::next(it) == relative.end()) {
            struct stat state{};
            if (::fstat(child.get(), &state) != 0 || !S_ISDIR(state.st_mode) ||
                (state.st_mode & 077) != 0)
                return std::unexpected("Key directory must not be accessible to group/others");
        }
        directory = std::move(child);
    }
    return target;
}

} // namespace utx::app::infrastructure::content::crypto
