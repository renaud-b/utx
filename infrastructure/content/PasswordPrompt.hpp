#pragma once

#include <cerrno>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <sodium.h>

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

namespace utx::app::infrastructure::content::crypto {

// Secrets are deliberately read from /dev/tty, never argv, stdin pipelines,
// environment variables or logs. Echo is restored on every exit path.
inline std::expected<std::string, std::string> prompt_secret(std::string_view prompt) {
    const int fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::unexpected("Interactive terminal required for --password");
    struct Fd {
        int value;
        ~Fd() { ::close(value); }
    } tty{fd};

    struct termios before{};
    if (::tcgetattr(fd, &before) != 0)
        return std::unexpected("Cannot read terminal settings");

    struct Echo {
        int fd;
        struct termios original;
        ~Echo() { ::tcsetattr(fd, TCSAFLUSH, &original); }
    } guard{fd, before};

    auto hidden = before;
    hidden.c_lflag &= static_cast<tcflag_t>(~(ECHO | ECHONL));
    if (::tcsetattr(fd, TCSAFLUSH, &hidden) != 0)
        return std::unexpected("Cannot hide password input");

    if (::write(fd, prompt.data(), prompt.size()) < 0)
        return std::unexpected("Cannot prompt on terminal");

    std::string password;
    struct WipeOnExit {
        std::string& value;
        ~WipeOnExit() {
            if (!value.empty()) sodium_memzero(value.data(), value.size());
        }
    } wipe{password};
    while (true) {
        char c = 0;
        const auto n = ::read(fd, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return std::unexpected("Cannot read password");
        if (c == '\n' || c == '\r') break;
        if (password.size() >= 1024)
            return std::unexpected("Passphrase exceeds 1024 bytes");
        password.push_back(c);
    }
    const char newline = '\n';
    (void)::write(fd, &newline, 1);
    return std::move(password);
}

} // namespace utx::app::infrastructure::content::crypto
