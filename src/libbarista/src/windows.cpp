// SPDX-License-Identifier: 0BSD
// Adapted Barista's Windows framing and authentication for libbarista on 2026-12-13. See NOTICE.md.

// Windows AppHook framing and authentication adapted from Barista.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include "transport.hpp"
#include "windows_discovery.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace barista::detail
{
namespace
{
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Digest = std::array<std::uint8_t, 32>;
    constexpr std::size_t maxRecord = 16 + 16384;

    // The socket remains nonblocking. In particular, a peer that never answers
    // the handshake cannot hold up a stop request. Only the writer waits on
    // backpressure, so incoming GamePad reports can still reach the reader.
    bool ready(SOCKET fd, bool writing, const std::atomic_bool& stopping, Clock::time_point deadline)
    {
        while (!stopping && Clock::now() < deadline)
        {
            fd_set active, errors;
            FD_ZERO(&active);
            FD_ZERO(&errors);
            FD_SET(fd, &active);
            FD_SET(fd, &errors);
            timeval timeout{0, 50000};
            const int count = select(0, writing ? nullptr : &active, writing ? &active : nullptr,
                                     &errors, &timeout);
            if (count != 0)
                return count > 0 && !FD_ISSET(fd, &errors) && !stopping;
        }
        return false;
    }

    bool transfer(SOCKET fd, std::span<std::uint8_t> bytes, bool writing,
                  const std::atomic_bool& stopping, Clock::time_point& deadline)
    {
        while (!bytes.empty())
        {
            if (stopping || Clock::now() >= deadline)
                return false;
            auto* ptr = reinterpret_cast<char*>(bytes.data());
            const int length = static_cast<int>(bytes.size());
            const int n = writing ? ::send(fd, ptr, length, 0) : ::recv(fd, ptr, length, 0);
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
            {
                if (!ready(fd, writing, stopping, deadline))
                    return false;
                continue;
            }
            if (n <= 0)
                return false;
            // An idle session may receive no reports. Once any byte arrives,
            // require the whole record, including its length, before the deadline.
            if (deadline == Clock::time_point::max())
                deadline = Clock::now() + 1500ms;
            bytes = bytes.subspan(static_cast<std::size_t>(n));
        }
        return true;
    }

    bool proof(Digest& key, std::string_view role, const Digest& client, const Digest& server, Digest& result)
    {
        std::array<std::uint8_t, 4 + 32 + 32> data;
        auto next = std::copy(role.begin(), role.end(), data.begin());
        next = std::copy(client.begin(), client.end(), next);
        const auto end = std::copy(server.begin(), server.end(), next);
        return BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, key.data(), static_cast<ULONG>(key.size()),
                          data.data(), static_cast<ULONG>(end - data.begin()), result.data(),
                          static_cast<ULONG>(result.size())) == 0;
    }

    bool authenticate(SOCKET fd, Digest& key, const std::atomic_bool& stopping)
    {
        auto deadline = Clock::now() + 3s;
        std::array<std::uint8_t, 4> magic{'B', 'M', 'H', '1'};
        Digest client{}, server{}, received{}, expected{};
        if (BCryptGenRandom(nullptr, client.data(), static_cast<ULONG>(client.size()),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
            !transfer(fd, magic, true, stopping, deadline) ||
            !transfer(fd, client, true, stopping, deadline) ||
            !transfer(fd, server, false, stopping, deadline) ||
            !transfer(fd, received, false, stopping, deadline) ||
            !proof(key, "host", client, server, expected))
            return false;
        unsigned mismatch = 0;
        for (std::size_t i = 0; i < received.size(); ++i)
            mismatch |= received[i] ^ expected[i];
        std::array<std::uint8_t, 1> accepted{};
        return !mismatch && proof(key, "app", client, server, expected) &&
               transfer(fd, expected, true, stopping, deadline) &&
               transfer(fd, accepted, false, stopping, deadline) && accepted[0] == 1;
    }

    class WindowsConnection final : public Connection
    {
    public:
        ~WindowsConnection() override
        {
            shutdown();
            if (m_socket != INVALID_SOCKET)
                closesocket(m_socket);
            if (m_started)
                WSACleanup();
        }

        bool open(windows::Endpoint& target, const std::atomic_bool& stopping)
        {
            WSADATA data{};
            if (stopping || WSAStartup(MAKEWORD(2, 2), &data) != 0)
                return false;
            m_started = true;
            m_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            u_long nonblocking = 1;
            const int noDelay = 1;
            if (m_socket == INVALID_SOCKET || ioctlsocket(m_socket, FIONBIO, &nonblocking) ||
                setsockopt(m_socket, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&noDelay), sizeof(noDelay)))
                return false;
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_port = htons(target.port);
            local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(m_socket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR)
            {
                int error = 0;
                int length = sizeof(error);
                if (WSAGetLastError() != WSAEWOULDBLOCK ||
                    !ready(m_socket, true, stopping, Clock::now() + 1500ms) ||
                    getsockopt(m_socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) ||
                    error != 0)
                    return false;
            }
            return authenticate(m_socket, target.key, stopping);
        }

        bool send(std::span<const std::uint8_t> record) override
        {
            if (record.size() < 16 || record.size() > maxRecord || std::memcmp(record.data(), "MUG1", 4))
                return false;
            std::array<std::uint8_t, 4 + maxRecord> packet;
            const auto length = static_cast<std::uint32_t>(record.size());
            // BMH1 uses a little-endian length on Windows.
            std::memcpy(packet.data(), &length, 4);
            std::copy(record.begin(), record.end(), packet.begin() + 4);
            auto deadline = Clock::now() + 1500ms;
            return transfer(m_socket, std::span(packet).first(4 + record.size()), true, m_closed, deadline);
        }

        bool receive(std::span<std::uint8_t> buffer, std::size_t& size) override
        {
            size = 0;
            std::array<std::uint8_t, 4> header;
            auto deadline = Clock::time_point::max();
            if (!transfer(m_socket, header, false, m_closed, deadline))
                return false;
            std::uint32_t length;
            std::memcpy(&length, header.data(), 4);
            if (length < 16 || length > maxRecord || length > buffer.size() ||
                !transfer(m_socket, buffer.first(length), false, m_closed, deadline) ||
                std::memcmp(buffer.data(), "MUG1", 4))
                return false;
            size = length;
            return true;
        }

        void shutdown() noexcept override
        {
            if (!m_closed.exchange(true) && m_socket != INVALID_SOCKET)
                ::shutdown(m_socket, SD_BOTH);
        }

    private:
        SOCKET m_socket = INVALID_SOCKET;
        std::atomic_bool m_closed{false};
        bool m_started = false;
    };
}

bool valid_endpoint(std::string_view endpoint) noexcept
{
    return endpoint.empty() || endpoint == "barista://local";
}

std::unique_ptr<Connection> connect_transport(const std::string& endpoint, const std::atomic_bool& stopping)
{
    windows::Endpoint target;
    if (!valid_endpoint(endpoint) || stopping || !windows::discover(target, stopping))
        return {};
    auto connection = std::make_unique<WindowsConnection>();
    const bool connected = connection->open(target, stopping);
    SecureZeroMemory(target.key.data(), target.key.size());
    if (!connected || stopping)
        return {};
    return connection;
}
}
