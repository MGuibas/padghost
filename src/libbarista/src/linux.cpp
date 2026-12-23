// SPDX-License-Identifier: 0BSD
// Adapted Barista's Unix socket transport for libbarista on 2026-12-13. See NOTICE.md.

#include "transport.hpp"
#include "info.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace barista::detail
{
    namespace
    {
        constexpr std::size_t HeaderSize = 16;
        constexpr std::size_t MaxRecord = HeaderSize + 16384;

        bool is_local(std::string_view endpoint) noexcept
        {
            return endpoint.empty() || endpoint == "barista://local";
        }

        class LinuxConnection final : public Connection
        {
        public:
            LinuxConnection() = default;
            LinuxConnection(const LinuxConnection&) = delete;
            LinuxConnection& operator=(const LinuxConnection&) = delete;
            ~LinuxConnection() override
            {
                if (fd_ >= 0) ::close(fd_);
            }

            bool open(const std::string& path, uid_t uid)
            {
                struct stat info{};
                if (::lstat(path.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
                    (info.st_uid != uid && info.st_uid != 0))
                    return false;

                // Connecting must not block stop() if the listener's backlog is full.
                fd_ = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                if (fd_ < 0) return false;
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
                if (::connect(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
                    return false;

                // Verify the connected peer even if the pathname changed after lstat().
                ucred peer{};
                socklen_t length = sizeof(peer);
                if (::getsockopt(fd_, SOL_SOCKET, SO_PEERCRED, &peer, &length) != 0 ||
                    length != sizeof(peer) || (peer.uid != uid && peer.uid != 0))
                    return false;

                // Independent workers can block on this socket. Only sends expire.
                const int bufferSize = 2 * 1024 * 1024;
                (void)::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &bufferSize, sizeof(bufferSize));
                (void)::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &bufferSize, sizeof(bufferSize));
                const timeval timeout{0, 100000};
                return ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
                       ::fcntl(fd_, F_SETFL, 0) == 0;
            }

            bool send(std::span<const std::uint8_t> record) override
            {
                if (record.size() < HeaderSize || record.size() > MaxRecord) return false;
                ssize_t sent;
                do
                {
                    sent = ::send(fd_, record.data(), record.size(), MSG_NOSIGNAL);
                } while (sent < 0 && errno == EINTR);
                return sent == static_cast<ssize_t>(record.size());
            }

            bool receive(std::span<std::uint8_t> buffer, std::size_t& size) override
            {
                size = 0;
                ssize_t received;
                do
                {
                    // MSG_TRUNC reports the original length even if the prefix fit.
                    received = ::recv(fd_, buffer.data(), buffer.size(), MSG_TRUNC);
                } while (received < 0 && errno == EINTR);
                if (received < static_cast<ssize_t>(HeaderSize) ||
                    static_cast<std::size_t>(received) > buffer.size() ||
                    static_cast<std::size_t>(received) > MaxRecord)
                    return false;
                size = static_cast<std::size_t>(received);
                return true;
            }

            void shutdown() noexcept override
            {
                // Keep the descriptor alive until both workers have released it.
                ::shutdown(fd_, SHUT_RDWR);
            }

        private:
            int fd_ = -1;
        };
    }

    bool valid_endpoint(std::string_view endpoint) noexcept
    {
        return is_local(endpoint) ||
               (endpoint.starts_with('/') && endpoint.size() < sizeof(sockaddr_un::sun_path) &&
                endpoint.find('\0') == std::string_view::npos);
    }

    std::unique_ptr<Connection> connect_transport(const std::string& endpoint, const std::atomic_bool& stopping)
    {
        if (stopping || !valid_endpoint(endpoint)) return {};
        const uid_t uid = ::geteuid();
        const auto path = effective_endpoint(endpoint);
        auto connection = std::make_unique<LinuxConnection>();
        if (!connection->open(path, uid) || stopping) return {};
        return connection;
    }
}
