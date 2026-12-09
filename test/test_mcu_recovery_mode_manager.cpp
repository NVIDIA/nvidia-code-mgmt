// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0

#include "../fw-status/force_recovery/mcu_recovery_mode_manager.hpp"

#include <sdbusplus/test/sdbus_mock.hpp>

#include <gtest/gtest.h>

namespace
{

namespace fakeMcu = test::fw_status_fake_mcu;
using InternalFailure =
    sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure;

class MCURecoveryModeManagerTest : public ::testing::Test
{
  protected:
    ::testing::NiceMock<sdbusplus::SdBusMock> mock;
    sdbusplus::bus_t bus = sdbusplus::get_mocked_new(&mock);
    std::shared_ptr<mcu_recovery_manager::MCURecoveryManager> mcuManager =
        std::make_shared<mcu_recovery_manager::MCURecoveryManager>();
    nvidia::recovery::MCURecoveryModeManager manager{
        bus, "chassis0", "/nvidia/chassis0", mcuManager, "SMA"};
    bool callbackRan = false;

    void SetUp() override
    {
        fakeMcu::reset();
        manager.setRecoveryCompleteCallback([this] { callbackRan = true; });
    }
};

TEST_F(MCURecoveryModeManagerTest, SkippedEntryReturnsErrorAndReleasesGPIO)
{
    fakeMcu::enterResult = false;

    EXPECT_THROW(manager.setRecoveryMode(), InternalFailure);
    EXPECT_EQ(fakeMcu::enteredDevices, std::vector<std::string>{"SMA"});
    EXPECT_TRUE(fakeMcu::releaseCalled);
    EXPECT_FALSE(callbackRan);
}

TEST_F(MCURecoveryModeManagerTest, SuccessfulEntryRunsCompletionCallback)
{
    EXPECT_NO_THROW(manager.setRecoveryMode());
    EXPECT_EQ(fakeMcu::enteredDevices, std::vector<std::string>{"SMA"});
    EXPECT_TRUE(fakeMcu::releaseCalled);
    EXPECT_TRUE(callbackRan);
}

TEST_F(MCURecoveryModeManagerTest, GPIOInitializationFailureSkipsEntry)
{
    fakeMcu::initResult = false;

    EXPECT_THROW(manager.setRecoveryMode(), InternalFailure);
    EXPECT_TRUE(fakeMcu::enteredDevices.empty());
    EXPECT_TRUE(fakeMcu::releaseCalled);
    EXPECT_FALSE(callbackRan);
}

TEST_F(MCURecoveryModeManagerTest, MissingRecoveryManagerReturnsError)
{
    nvidia::recovery::MCURecoveryModeManager missingManager{
        bus, "chassis0", "/nvidia/missing", nullptr, "SMA"};

    EXPECT_THROW(missingManager.setRecoveryMode(), InternalFailure);
    EXPECT_FALSE(fakeMcu::releaseCalled);
}

} // namespace
