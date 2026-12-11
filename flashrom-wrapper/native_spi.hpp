// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace nvidia::software::updater::native_spi
{

inline std::string readSysfsLine(const std::filesystem::path& path)
{
    std::ifstream input(path);
    std::string value;
    std::getline(input, value);
    return value;
}

inline std::optional<uint32_t> dtReg(const std::filesystem::path& node)
{
    std::ifstream input(node / "reg", std::ios::binary);
    std::array<char, 5> reg{};
    input.read(reg.data(), reg.size());
    if (input.gcount() != 4)
    {
        return std::nullopt;
    }

    uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        value = (value << 8) | static_cast<unsigned char>(reg[i]);
    }
    return value;
}

inline bool dtCompatible(const std::filesystem::path& node,
                         std::string_view value)
{
    std::ifstream input(node / "compatible", std::ios::binary);
    for (std::string compatible; std::getline(input, compatible, '\0');)
    {
        if (compatible == value)
        {
            return true;
        }
    }
    return false;
}

inline bool isUsbDevice(const std::filesystem::path& path)
{
    return !readSysfsLine(path / "idVendor").empty();
}

struct SpiMatch
{
    std::filesystem::path deviceName;
    std::optional<uint32_t> channel;
    bool ambiguous = false;
};

inline SpiMatch findSpidev(const std::filesystem::path& spidevClass,
                           const std::filesystem::path& sma,
                           uint32_t chipSelect)
{
    namespace fs = std::filesystem;
    SpiMatch match;
    for (const auto& entry : fs::directory_iterator(spidevClass))
    {
        std::error_code ec;
        const auto device = fs::canonical(entry.path() / "device", ec);
        if (ec)
        {
            continue;
        }
        auto usbAncestor = device.parent_path();
        while (usbAncestor.has_relative_path() && !isUsbDevice(usbAncestor))
        {
            usbAncestor = usbAncestor.parent_path();
        }
        if (usbAncestor != sma)
        {
            continue;
        }

        const auto node = fs::canonical(device / "of_node", ec);
        const auto channelNode = node.parent_path();
        // VRU describes only its CPU flash as nvidia,lstp-spidev.
        // A second candidate for the same chip select is ambiguous.
        if (ec || !dtCompatible(node, "nvidia,lstp-spidev") ||
            dtReg(node) != chipSelect ||
            !dtCompatible(channelNode, "nvidia,lstp-spi"))
        {
            continue;
        }
        if (!match.deviceName.empty())
        {
            return {.deviceName = {}, .channel = {}, .ambiguous = true};
        }
        match.deviceName = entry.path().filename();
        match.channel = dtReg(channelNode);
    }
    return match;
}

} // namespace nvidia::software::updater::native_spi
