// SPDX-License-Identifier: 0BSD

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace barista::detail
{
    // One complete MUG1 record per call. One reader and one writer may run
    // concurrently. shutdown() is idempotent and unblocks both operations.
    class Connection
    {
    public:
        virtual ~Connection() = default;
        virtual bool send(std::span<const std::uint8_t> record) = 0;
        virtual bool receive(std::span<std::uint8_t> buffer, std::size_t& size) = 0;
        virtual void shutdown() noexcept = 0;
    };

    bool valid_endpoint(std::string_view endpoint) noexcept;
    std::unique_ptr<Connection> connect_transport(const std::string& endpoint, const std::atomic_bool& stopping);
}
