// SPDX-License-Identifier: Apache-2.0
#include "native_spi.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace
{
namespace fs = std::filesystem;
namespace spi = nvidia::software::updater::native_spi;

class NativeSpiTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto pattern =
            (fs::temp_directory_path() / "native-spi-XXXXXX").string();
        const char* path = mkdtemp(pattern.data());
        ASSERT_NE(path, nullptr);
        root = path;
        spidevClass = root / "class/spidev";
        fs::create_directories(spidevClass);
        sma = addUsbDevice(root / "usb" / "2-1.4");
    }

    void TearDown() override
    {
        if (!root.empty())
        {
            fs::remove_all(root);
        }
    }

    static fs::path addUsbDevice(const fs::path& path)
    {
        fs::create_directories(path);
        std::ofstream(path / "idVendor") << "0955\n";
        return fs::canonical(path);
    }

    fs::path addSpidev(const fs::path& usb, const std::string& name,
                       uint32_t channel, uint32_t cs)
    {
        const auto controller = root / "dt" / name;
        const auto node = controller / "flash";
        const auto device = usb / "spi_master" / name;
        fs::create_directories(node);
        fs::create_directories(device);
        fs::create_directory(spidevClass / name);
        fs::create_symlink(node, device / "of_node");
        fs::create_symlink(device, spidevClass / name / "device");
        constexpr char channelCompatible[] = "vendor,spi\0nvidia,lstp-spi";
        constexpr char childCompatible[] = "vendor,flash\0nvidia,lstp-spidev";
        writeBytes(controller / "compatible",
                   {channelCompatible, sizeof(channelCompatible)});
        writeBytes(node / "compatible",
                   {childCompatible, sizeof(childCompatible)});
        writeReg(controller, channel);
        writeReg(node, cs);
        return node;
    }

    static void writeBytes(const fs::path& path, std::string_view bytes)
    {
        std::ofstream(path, std::ios::binary).write(bytes.data(), bytes.size());
    }

    static void writeReg(const fs::path& node, uint32_t value)
    {
        const std::array<char, 4> bytes{
            static_cast<char>(value >> 24), static_cast<char>(value >> 16),
            static_cast<char>(value >> 8), static_cast<char>(value)};
        writeBytes(node / "reg", {bytes.data(), bytes.size()});
    }

    fs::path root;
    fs::path spidevClass;
    fs::path sma;
};

TEST_F(NativeSpiTest, MatchesSmaAndCsAfterChannelMoves)
{
    const auto otherSma = addUsbDevice(root / "usb" / "3-1.4");
    addSpidev(otherSma, "spidev2.0", 1, 0);
    addSpidev(sma, "spidev3.0", 17, 0);
    addSpidev(sma, "spidev3.1", 17, 1);

    const auto boot = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_FALSE(boot.ambiguous);
    EXPECT_EQ(boot.deviceName, "spidev3.0");
    EXPECT_EQ(boot.channel, 17U);

    const auto rw = spi::findSpidev(spidevClass, sma, 1);
    EXPECT_FALSE(rw.ambiguous);
    EXPECT_EQ(rw.deviceName, "spidev3.1");
    EXPECT_EQ(rw.channel, 17U);
}

TEST_F(NativeSpiTest, RejectsMultipleMatchingChannels)
{
    addSpidev(sma, "spidev3.0", 1, 0);
    addSpidev(sma, "spidev4.0", 17, 0);

    const auto match = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_TRUE(match.ambiguous);
    EXPECT_TRUE(match.deviceName.empty());
}

TEST_F(NativeSpiTest, IgnoresDevicesWithoutMatchingAncestryAndDt)
{
    const auto nestedUsb = addUsbDevice(sma / "downstream");
    addSpidev(nestedUsb, "spidev2.0", 1, 0);

    addSpidev(sma, "spidev3.0", 1, 0);
    fs::remove(sma / "spi_master/spidev3.0/of_node");
    const auto wrongCompatible = addSpidev(sma, "spidev4.0", 2, 0);
    writeBytes(wrongCompatible / "compatible", "nvidia,lstp-spidev-other");

    const auto wrongParent = addSpidev(sma, "spidev5.0", 3, 0);
    writeBytes(wrongParent.parent_path() / "compatible", "vendor,spi");

    const auto invalidCs = addSpidev(sma, "spidev6.0", 5, 0);
    const std::array<char, 5> oversizedReg{};
    writeBytes(invalidCs / "reg", {oversizedReg.data(), oversizedReg.size()});

    const auto match = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_FALSE(match.ambiguous);
    EXPECT_TRUE(match.deviceName.empty());
}

TEST_F(NativeSpiTest, IgnoresMissingAndNonUsbDeviceLinks)
{
    fs::create_directory(spidevClass / "spidev8.0");
    addSpidev(root / "platform" / "spi9", "spidev9.0", 3, 0);
    const auto match = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_FALSE(match.ambiguous);
    EXPECT_TRUE(match.deviceName.empty());
}
TEST_F(NativeSpiTest, MatchesWhenChannelRegIsMissing)
{
    const auto node = addSpidev(sma, "spidev3.0", 17, 0);
    fs::remove(node.parent_path() / "reg");

    const auto match = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_FALSE(match.ambiguous);
    EXPECT_EQ(match.deviceName, "spidev3.0");
    EXPECT_FALSE(match.channel.has_value());
}

TEST_F(NativeSpiTest, HandlesAnEmptySpidevClass)
{
    const auto match = spi::findSpidev(spidevClass, sma, 0);
    EXPECT_FALSE(match.ambiguous);
    EXPECT_TRUE(match.deviceName.empty());
}

} // namespace
