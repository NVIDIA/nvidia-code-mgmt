// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0
#include "mcu_recovery_manager.hpp"

#include <map>
#include <string>

#include <gtest/gtest.h>

namespace mcu_recovery_manager
{
struct MCURecoveryManagerTestAccess
{
    static const auto& config(const MCURecoveryManager& manager)
    {
        return manager.mcuMap;
    }
    static auto* context(const MCURecoveryManager& manager)
    {
        return manager.context;
    }
    static size_t cachedDevices(const MCURecoveryManager& manager)
    {
        return manager.mcuDevices.size();
    }
    static void markHealthy(MCURecoveryManager& manager, const std::string& id)
    {
        manager.mcuDevices[id].i2cHealthy = true;
    }
    static bool cachedHealthy(const MCURecoveryManager& manager,
                              const std::string& id)
    {
        return manager.mcuDevices.at(id).i2cHealthy;
    }
};
} // namespace mcu_recovery_manager

using namespace mcu_recovery_manager;

namespace
{
bool failUsbInit = false;
int fakeUsbContext = 0;
} // namespace

extern "C" int __wrap_libusb_init(libusb_context** context)
{
    *context = failUsbInit ? nullptr
                           : reinterpret_cast<libusb_context*>(&fakeUsbContext);
    return failUsbInit ? LIBUSB_ERROR_NO_DEVICE : LIBUSB_SUCCESS;
}

extern "C" void __wrap_libusb_exit(libusb_context*)
{}

TEST(MCURecoveryConfiguration, MergesLateDiscoveryAndPreservesCachedState)
{
    MCURecoveryManager manager;
    MCUInfo first;
    first.device = "HPM";
    first.interfaceType = MCUInfo::InterfaceType::I2C;
    ASSERT_TRUE(manager.initialize({{"HPM", first}}));
    MCURecoveryManagerTestAccess::markHealthy(manager, "HPM");

    MCUInfo late = first;
    late.device = "GPU0";
    ASSERT_TRUE(manager.updateConfiguration({{"GPU0", late}}));
    ASSERT_EQ(MCURecoveryManagerTestAccess::config(manager).size(), 2u);
    EXPECT_EQ(MCURecoveryManagerTestAccess::config(manager).at("GPU0").device,
              "GPU0");
    EXPECT_TRUE(MCURecoveryManagerTestAccess::cachedHealthy(manager, "HPM"));

    late.i2cBus = 9;
    ASSERT_TRUE(manager.updateConfiguration({{"GPU0", late}}));
    EXPECT_EQ(MCURecoveryManagerTestAccess::config(manager).at("GPU0").i2cBus,
              9);
    EXPECT_EQ(MCURecoveryManagerTestAccess::config(manager).size(), 2u);
}

TEST(MCURecoveryConfiguration, InitializesUSBOnceAfterI2COnlyDiscovery)
{
    MCURecoveryManager manager;
    MCUInfo first;
    first.interfaceType = MCUInfo::InterfaceType::I2C;
    ASSERT_TRUE(manager.initialize({{"HPM", first}}));
    EXPECT_EQ(MCURecoveryManagerTestAccess::context(manager), nullptr);

    MCUInfo usb;
    usb.interfaceType = MCUInfo::InterfaceType::USB;
    usb.usbPort = "1-1.2.1.3.1";
    ASSERT_TRUE(manager.updateConfiguration({{"GPU0", usb}}));
    const auto* context = MCURecoveryManagerTestAccess::context(manager);
    ASSERT_NE(context, nullptr);
    ASSERT_TRUE(manager.updateConfiguration({{"GPU0", usb}}));
    EXPECT_EQ(MCURecoveryManagerTestAccess::context(manager), context);
}

TEST(MCURecoveryConfiguration, UnknownDeviceDoesNotCreateDefaultUSBEntry)
{
    MCURecoveryManager manager;
    ASSERT_TRUE(manager.initialize({}));
    EXPECT_FALSE(manager.updateDevInfo("GPU0"));
    EXPECT_TRUE(MCURecoveryManagerTestAccess::config(manager).empty());
    EXPECT_EQ(MCURecoveryManagerTestAccess::cachedDevices(manager), 0);
}

TEST(MCURecoveryConfiguration, EmptyUSBPortAndUnknownTransportFailBeforeProbe)
{
    MCURecoveryManager manager;
    MCUInfo emptyUSB;
    emptyUSB.interfaceType = MCUInfo::InterfaceType::USB;
    MCUInfo unknown;
    ASSERT_TRUE(
        manager.initialize({{"empty", emptyUSB}, {"unknown", unknown}}));
    EXPECT_FALSE(manager.updateDevInfo("empty"));
    EXPECT_FALSE(manager.updateDevInfo("unknown"));
    EXPECT_EQ(MCURecoveryManagerTestAccess::cachedDevices(manager), 0);
}

TEST(MCURecoveryConfiguration, RetainsMixedConfigurationAfterUSBInitFailure)
{
    MCURecoveryManager manager;
    MCUInfo i2c;
    i2c.interfaceType = MCUInfo::InterfaceType::I2C;
    MCUInfo usb;
    usb.interfaceType = MCUInfo::InterfaceType::USB;
    usb.usbPort = "1-2";

    failUsbInit = true;
    const bool initialized = manager.initialize({{"HPM", i2c}, {"GPU0", usb}});
    const bool i2cUpdated = manager.updateConfiguration({{"HPM", i2c}});
    const bool usbProbeSucceeded = manager.updateDevInfo("GPU0");
    failUsbInit = false;

    EXPECT_FALSE(initialized);
    EXPECT_TRUE(i2cUpdated);
    EXPECT_FALSE(usbProbeSucceeded);
    EXPECT_TRUE(MCURecoveryManagerTestAccess::config(manager).contains("HPM"));
    EXPECT_TRUE(MCURecoveryManagerTestAccess::config(manager).contains("GPU0"));
    EXPECT_EQ(MCURecoveryManagerTestAccess::context(manager), nullptr);
    EXPECT_TRUE(manager.updateConfiguration({{"GPU0", usb}}));
    EXPECT_NE(MCURecoveryManagerTestAccess::context(manager), nullptr);
}

TEST(MCURecoveryConfiguration, FailsRecoveryEntryWithoutConfigOrGpio)
{
    MCURecoveryManager manager;
    MCUInfo info;
    info.interfaceType = MCUInfo::InterfaceType::I2C;
    ASSERT_TRUE(manager.initialize({{"HPM", info}}));

    EXPECT_FALSE(manager.enterRecoveryMode("missing"));
    EXPECT_FALSE(manager.enterRecoveryMode("HPM"));
    EXPECT_EQ(MCURecoveryManagerTestAccess::config(manager).size(), 1u);
    EXPECT_EQ(MCURecoveryManagerTestAccess::cachedDevices(manager), 0u);
}
