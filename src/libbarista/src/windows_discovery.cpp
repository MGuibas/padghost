// SPDX-License-Identifier: 0BSD
// Adapted Barista's Windows service discovery for libbarista on 2026-12-13. See NOTICE.md.

// Barista's Windows service owns discovery and checks the calling account.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <roapi.h>
#include <winrt/Windows.Data.Json.h>

#include "windows_discovery.hpp"

#include <chrono>
#include <string>
#include <string_view>

namespace barista::detail::windows
{
namespace
{
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    DWORD service_pid()
    {
        SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
        if (!manager)
            return 0;
        SC_HANDLE service = OpenServiceW(manager, L"Barista", SERVICE_QUERY_STATUS);
        CloseServiceHandle(manager);
        if (!service)
            return 0;
        SERVICE_STATUS_PROCESS status{};
        DWORD n = 0;
        const BOOL queried = QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                                                  reinterpret_cast<BYTE*>(&status), sizeof(status), &n);
        CloseServiceHandle(service);
        return queried && status.dwCurrentState == SERVICE_RUNNING ? status.dwProcessId : 0;
    }

    bool query_service(std::string_view query, std::string& reply, const std::atomic_bool& stopping)
    {
        const DWORD pid = service_pid();
        if (!pid || stopping)
            return false;
        winrt::file_handle pipe(CreateFileW(LR"(\\.\pipe\Barista.Status.v1)",
                                           FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, 0, nullptr,
                                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
                                           SECURITY_IDENTIFICATION, nullptr));
        ULONG server = 0;
        if (!pipe || !GetNamedPipeServerProcessId(pipe.get(), &server) || server != pid)
            return false;

        winrt::handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event)
            return false;
        const auto deadline = Clock::now() + 2s;
        reply.clear();
        bool writing = true;
        char data[512];
        while (!stopping && Clock::now() < deadline && reply.size() < 4096)
        {
            OVERLAPPED op{};
            op.hEvent = event.get();
            ResetEvent(op.hEvent);
            DWORD n = 0;
            const BOOL done = writing ? WriteFile(pipe.get(), query.data(), static_cast<DWORD>(query.size()), &n, &op)
                                      : ReadFile(pipe.get(), data, sizeof(data), &n, &op);
            if (!done)
            {
                if (GetLastError() != ERROR_IO_PENDING)
                    return false;
                DWORD wait = WAIT_TIMEOUT;
                while (!stopping && Clock::now() < deadline && wait == WAIT_TIMEOUT)
                    wait = WaitForSingleObject(op.hEvent, 50);
                if (wait != WAIT_OBJECT_0)
                {
                    // Retain op and its buffers until cancellation completes.
                    CancelIoEx(pipe.get(), &op);
                    GetOverlappedResult(pipe.get(), &op, &n, TRUE);
                    return false;
                }
                if (!GetOverlappedResult(pipe.get(), &op, &n, FALSE))
                    return false;
            }
            if (writing)
            {
                if (n != query.size())
                    return false;
                writing = false;
                continue;
            }
            if (!n || reply.size() + n > 4096)
                return false;
            reply.append(data, n);
            if (const auto end = reply.find('\n'); end != std::string::npos)
                return end == reply.size() - 1;
        }
        return false;
    }

    struct Apartment
    {
        HRESULT status = RoInitialize(RO_INIT_MULTITHREADED);
        ~Apartment()
        {
            if (SUCCEEDED(status))
                RoUninitialize();
        }
    };
}

bool discover(Endpoint& endpoint, const std::atomic_bool& stopping)
{
    return discover(endpoint, stopping, query_service);
}

bool discover(Endpoint& endpoint, const std::atomic_bool& stopping, ServiceQuery request)
{
    std::string reply;
    constexpr auto query = "{\"method\":\"GetMediaSession\",\"args\":[]}\n";
    if (stopping || !request(query, reply, stopping) || stopping)
        return false;
    Apartment apartment;
    if (FAILED(apartment.status) && apartment.status != RPC_E_CHANGED_MODE)
        return false;
    try
    {
        // The worker may be the last MTA user. A cached WinRT factory can
        // outlive that apartment and become invalid on the next reconnect.
        using winrt::Windows::Data::Json::IJsonObjectStatics;
        IJsonObjectStatics parser{nullptr};
        const winrt::hstring name{L"Windows.Data.Json.JsonObject"};
        winrt::check_hresult(RoGetActivationFactory(static_cast<HSTRING>(winrt::get_abi(name)),
            winrt::guid_of<IJsonObjectStatics>(), winrt::put_abi(parser)));
        auto response = parser.Parse(winrt::to_hstring(reply));
        // Older installed services do not expose the new method name. Never
        // retry an account denial or a transport error through another route.
        if (!response.GetNamedBoolean(L"ok", false) &&
            response.GetNamedString(L"error", L"") == L"Unknown Windows backend method.")
        {
            constexpr auto legacy = "{\"method\":\"GetAppHook\",\"args\":[]}\n";
            if (!request(legacy, reply, stopping) || stopping)
                return false;
            response = parser.Parse(winrt::to_hstring(reply));
        }
        if (!response.GetNamedBoolean(L"ok", false))
            return false;
        const auto result = response.GetNamedObject(L"result");
        const double port = result.GetNamedNumber(L"port");
        if (!(port >= 1 && port <= 65535) || port != static_cast<int>(port))
            return false;
        const auto token = result.GetNamedString(L"token");
        if (token.size() != 64)
            return false;
        for (std::uint32_t i = 0; i < token.size(); ++i)
        {
            const wchar_t c = token[i];
            const int digit = c >= L'0' && c <= L'9' ? c - L'0' :
                              c >= L'a' && c <= L'f' ? c - L'a' + 10 : -1;
            if (digit < 0)
                return false;
            if (i % 2 == 0)
                endpoint.key[i / 2] = static_cast<std::uint8_t>(digit << 4);
            else
                endpoint.key[i / 2] |= static_cast<std::uint8_t>(digit);
        }
        endpoint.port = static_cast<std::uint16_t>(port);
        return true;
    }
    catch (const winrt::hresult_error&)
    {
        return false;
    }
}
}
