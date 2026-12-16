// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

#include "../dot-keyd/src/dot_readiness.hpp"

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>

#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
namespace asio = boost::asio;
using namespace std::chrono_literals;

TEST(DotReadiness, ValidatesTheEntireTargetList)
{
    const std::string cpu0 = "/xyz/openbmc_project/DOT/IRoT_CPU_0";
    const std::string cpu1 = "/xyz/openbmc_project/DOT/IRoT_CPU_1";
    EXPECT_NO_THROW(dot::validateTargets({cpu0}));
    EXPECT_NO_THROW(dot::validateTargets({cpu0, cpu1}));
    EXPECT_THROW(dot::validateTargets({}), CakInstallFailedException);
    EXPECT_THROW(dot::validateTargets({cpu0, cpu0}), CakInstallFailedException);
    for (const auto* path :
         {"", "/bad", "/xyz/openbmc_project/DOT/",
          "/xyz/openbmc_project/DOT/bad-path", "/xyz/openbmc_project/DOT/a/b"})
    {
        EXPECT_THROW(dot::validateTargets({cpu0, path}),
                     CakInstallFailedException);
    }
}

TEST(DotReadiness, DiscoveryCannotRestartTheDeadline)
{
    asio::io_context io;
    const std::vector<std::string> paths{"cpu0"};
    auto probe = [](const std::string&,
                    dot::Clock::time_point) -> asio::awaitable<bool> {
        ADD_FAILURE() << "Read after expiration";
        co_return true;
    };
    auto wait = dot::waitForTargets(paths, 1s, probe, dot::Clock::now() - 2s);
    auto result = asio::co_spawn(io, std::move(wait), asio::use_future);
    io.run();
    EXPECT_THROW(result.get(), CakInstallFailedException);
}

TEST(DotReadiness, ChecksEveryTargetAgainWhenPeerAppears)
{
    asio::io_context io;
    const std::vector<std::string> paths{"cpu0", "cpu1"};
    std::vector<std::string> calls;
    dot::Clock::time_point deadline;
    auto wait = dot::waitForTargets(
        paths, 10s,
        [&](const std::string& path,
            dot::Clock::time_point end) -> asio::awaitable<bool> {
            if (calls.empty())
            {
                deadline = end;
            }
            EXPECT_EQ(end, deadline);
            calls.push_back(path);
            co_return calls.size() != 2;
        });
    auto result = asio::co_spawn(io, std::move(wait), asio::use_future);
    io.run();
    EXPECT_NO_THROW(result.get());
    EXPECT_EQ(calls,
              (std::vector<std::string>{"cpu0", "cpu1", "cpu0", "cpu1"}));
}

TEST(DotReadiness, RejectsEmptyOrUnavailableTargets)
{
    auto probe = [](const std::string&,
                    dot::Clock::time_point) -> asio::awaitable<bool> {
        co_return false;
    };
    for (const auto& paths :
         std::vector<std::vector<std::string>>{{}, {"cpu1"}})
    {
        asio::io_context io;
        auto result = asio::co_spawn(io, dot::waitForTargets(paths, 5ms, probe),
                                     asio::use_future);
        io.run();
        EXPECT_THROW(result.get(), CakInstallFailedException);
    }
}

TEST(DotReadiness, RejectsReplyAfterDeadline)
{
    asio::io_context io;
    const std::vector<std::string> paths{"cpu0"};
    auto result = asio::co_spawn(
        io,
        dot::waitForTargets(paths, 10ms,
                            [&](const std::string&, dot::Clock::time_point end)
                                -> asio::awaitable<bool> {
                                asio::steady_timer timer(io, end);
                                co_await timer.async_wait(asio::use_awaitable);
                                co_return true;
                            }),
        asio::use_future);
    io.run();
    EXPECT_THROW(result.get(), CakInstallFailedException);
}

TEST(DotReadiness, HostOffCancelsWait)
{
    asio::io_context io;
    asio::cancellation_signal cancel;
    const std::vector<std::string> paths{"cpu0"};
    auto wait = dot::waitForTargets(
        paths, 5s,
        [&](const std::string&,
            dot::Clock::time_point) -> asio::awaitable<bool> {
            asio::post(io,
                       [&] { cancel.emit(asio::cancellation_type::terminal); });
            co_return false;
        });
    auto result = asio::co_spawn(
        io, std::move(wait),
        asio::bind_cancellation_slot(cancel.slot(), asio::use_future));
    io.run();
    EXPECT_THROW(result.get(), boost::system::system_error);
}

TEST(DotReadiness, RequiresExactRedfishActionTarget)
{
    const std::string path = "/cpu0/DOT/Actions/NvidiaDOT.Install";
    const std::string body =
        R"({"Actions":{"#NvidiaDOT.Install":{"target":"/cpu0/DOT/Actions/NvidiaDOT.Install"}}})";
    EXPECT_TRUE(dot::advertisesInstall(body, path));
    EXPECT_FALSE(
        dot::advertisesInstall(body, "/cpu1/DOT/Actions/NvidiaDOT.Install"));
    EXPECT_FALSE(dot::advertisesInstall(
        R"({"Actions":{"#NvidiaDOT.Install":{}}})", path));
    EXPECT_FALSE(dot::advertisesInstall("{}", path));
    EXPECT_FALSE(dot::advertisesInstall("<unavailable>", path));
}

TEST(DotReadiness, AcceptsExactOemRedfishActionTarget)
{
    const std::string path = "/cpu0/DOT/Actions/Oem/NvidiaDOT.Install";
    const std::string body =
        R"({"Actions":{"Oem":{"#NvidiaDOT.Install":{"target":"/cpu0/DOT/Actions/Oem/NvidiaDOT.Install"}}}})";
    EXPECT_TRUE(dot::advertisesInstall(body, path));
    EXPECT_FALSE(dot::advertisesInstall(
        body, "/cpu1/DOT/Actions/Oem/NvidiaDOT.Install"));
    EXPECT_FALSE(
        dot::advertisesInstall(body, "/cpu0/DOT/Actions/NvidiaDOT.Install"));
}

TEST(DotReadiness, ChecksBothRedfishActionLocations)
{
    const std::string body =
        R"({"Actions":{"#NvidiaDOT.Install":{"target":"/cpu0/DOT/Actions/NvidiaDOT.Install"},"Oem":{"#NvidiaDOT.Install":{"target":"/cpu0/DOT/Actions/Oem/NvidiaDOT.Install"}}}})";
    EXPECT_TRUE(
        dot::advertisesInstall(body, "/cpu0/DOT/Actions/NvidiaDOT.Install"));
    EXPECT_TRUE(dot::advertisesInstall(
        body, "/cpu0/DOT/Actions/Oem/NvidiaDOT.Install"));
}

TEST(DotReadiness, RejectsMissingOrMalformedOemRedfishAction)
{
    const std::string path = "/cpu0/DOT/Actions/Oem/NvidiaDOT.Install";
    for (
        const auto* body :
        {R"({"Actions":{"Oem":{}}})",
         R"({"Actions":{"Oem":{"#NvidiaDOT.Install":{}}}})",
         R"({"Actions":{"Oem":{"#NvidiaDOT.Install":{"target":null}}}})",
         R"({"Actions":{"Oem":{"#NvidiaDOT.Install":{"target":42}}}})",
         R"({"Actions":{"Oem":{"#NvidiaDOT.Install":{"target":["/cpu0/DOT/Actions/Oem/NvidiaDOT.Install"]}}}})",
         R"({"Actions":{"Oem":{"#NvidiaDOT.Lock":{"target":"/cpu0/DOT/Actions/Oem/NvidiaDOT.Install"}}}})",
         R"({"Actions":{"Oem":"unavailable"}})", "null", "[]", "<unavailable>"})
    {
        EXPECT_FALSE(dot::advertisesInstall(body, path));
    }
}
} // namespace
