// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.

#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/**
 * Thrown on a readiness timeout or exhausted CAK install retries.
 * runCakInstall() maps this to the "CAK_Install_Failed" status.
 */
class CakInstallFailedException : public std::runtime_error
{
  public:
    explicit CakInstallFailedException(const std::string& msg) :
        std::runtime_error(msg)
    {}
};

namespace dot
{
using Clock = std::chrono::steady_clock;

// Accept only a complete list of distinct local DOT object paths.
inline void validateTargets(const std::vector<std::string>& paths)
{
    constexpr std::string_view root = "/xyz/openbmc_project/DOT/";
    std::set<std::string_view> seen;
    if (paths.empty())
    {
        throw CakInstallFailedException("Empty DOTTargets.Paths");
    }
    for (std::string_view path : paths)
    {
        if (!path.starts_with(root) || path.size() == root.size() ||
            path.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_",
                                   root.size()) != std::string_view::npos ||
            !seen.insert(path).second)
        {
            throw CakInstallFailedException(
                "Invalid or duplicate DOT target: " + std::string(path));
        }
    }
}

// Recheck all paths on each pass. An earlier object may have vanished
// while another CPU was enumerating. Use one deadline for the whole set.
template <typename Probe>
boost::asio::awaitable<void>
    waitForTargets(const std::vector<std::string>& paths,
                   std::chrono::milliseconds timeout, Probe probe,
                   Clock::time_point start = Clock::now())
{
    if (paths.empty())
    {
        throw CakInstallFailedException("No DOT install targets");
    }

    const auto deadline = start + timeout;
    boost::asio::steady_timer timer(co_await boost::asio::this_coro::executor);
    auto pending = paths.begin();
    while (Clock::now() < deadline)
    {
        for (pending = paths.begin(); pending != paths.end(); ++pending)
        {
            if (Clock::now() >= deadline)
            {
                break;
            }
            const bool ready = co_await probe(*pending, deadline);
            if (!ready || Clock::now() >= deadline)
            {
                break;
            }
        }
        if (pending == paths.end())
        {
            co_return;
        }
        timer.expires_at(
            std::min(deadline, Clock::now() + std::chrono::seconds(1)));
        co_await timer.async_wait(boost::asio::use_awaitable);
    }
    throw CakInstallFailedException("Timed out waiting for DOT target " +
                                    *pending);
}

inline bool advertisesInstall(const std::string& body, const std::string& path)
{
    static const nlohmann::json::json_pointer targets[]{
        nlohmann::json::json_pointer("/Actions/#NvidiaDOT.Install/target"),
        nlohmann::json::json_pointer("/Actions/Oem/#NvidiaDOT.Install/target")};
    const auto resource = nlohmann::json::parse(body, nullptr, false);
    for (const auto& target : targets)
    {
        if (resource.contains(target) && resource.at(target) == path)
        {
            return true;
        }
    }
    return false;
}
} // namespace dot
