/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 */

#include "config.h"

#include <libpldm/edac.h>
#include <libpldm/firmware_update.h>
#include <sys/mman.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include <sdbusplus/test/sdbus_mock.hpp>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#undef FAIL

#define private public
#define protected public
#include "../src/base_item_updater.hpp"
#include "../src/version.hpp"
#undef private
#undef protected

#include <xyz/openbmc_project/Common/error.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using ::testing::_;
using ::testing::NiceMock;
using namespace nvidia::software::updater;
namespace softwareServer = sdbusplus::xyz::openbmc_project::Software::server;
namespace commonError = sdbusplus::xyz::openbmc_project::Common::Error;
namespace updateError =
    sdbusplus::xyz::openbmc_project::Software::Update::Error;

namespace
{

struct OwnedMessage
{
    sdbusplus::message::message msg;
};

template <typename... Args>
OwnedMessage makeSignalMessage(sdbusplus::bus_t& bus, const char* path,
                               Args&&... args)
{
    OwnedMessage owned;
    auto raw = bus.new_signal(path, "a.b", "TestSignal");
    auto* rawMsg = raw.release();
    owned.msg = sdbusplus::message::message(rawMsg, std::false_type{});
    owned.msg.append(std::forward<Args>(args)...);
    sd_bus_message_seal(rawMsg, 0, 0);
    sd_bus_message_rewind(rawMsg, true);
    return owned;
}

std::string le(uint64_t value, size_t size)
{
    std::string bytes;
    for (; size > 0; --size, value >>= 8)
    {
        bytes += static_cast<char>(value & 0xFF);
    }
    return bytes;
}

std::string unhex(const std::string& hex)
{
    std::string bytes;
    for (size_t i = 0; i < hex.size(); i += 2)
    {
        bytes += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
    }
    return bytes;
}

struct Record
{
    std::string uuid;               // hex
    std::vector<size_t> components; // applicable component indexes
    std::string apsku{};            // data of an APSKU descriptor, if any
};

struct Image
{
    uint16_t id;
    std::string version;
    std::string data;
};

/* A PLDM firmware package with header format revision FR0<rev>H, laid out as
 * pldmd reads it: from FR03H on with a downstream device, and on FR04H with
 * reference manifests and ComponentOpaqueDataLength, which StartUpdate must
 * all skip. */
std::string pldmPackage(uint8_t rev, const std::vector<Record>& records,
                        const std::vector<Image>& images)
{
    const uint8_t identifiers[][16] = {PLDM_PACKAGE_HEADER_IDENTIFIER_V1_0,
                                       PLDM_PACKAGE_HEADER_IDENTIFIER_V1_1,
                                       PLDM_PACKAGE_HEADER_IDENTIFIER_V1_2,
                                       PLDM_PACKAGE_HEADER_IDENTIFIER_V1_3};
    // A firmware or downstream device record: both have this layout
    auto record = [&](const Record& r) {
        uint16_t bitmap = 0;
        for (auto c : r.components)
        {
            bitmap |= 1 << c;
        }
        auto descriptors = le(2, 2) + le(r.uuid.size() / 2, 2) + unhex(r.uuid);
        if (!r.apsku.empty())
        {
            descriptors += le(0xFFFF, 2) + le(7 + r.apsku.size(), 2) +
                           le(1, 1) + le(5, 1) + "APSKU" + r.apsku;
        }
        auto body = le(1 + !r.apsku.empty(), 1) + le(0, 4) + le(1, 1) +
                    le(1, 1) + le(2, 2) + (rev >= 4 ? le(2, 4) : "") +
                    le(bitmap, 2) + "s" + descriptors + "pd" +
                    (rev >= 4 ? "rm" : "");
        return le(body.size() + 2, 2) + body;
    };
    auto header = [&](size_t size) {
        auto h = std::string(identifiers[rev - 1], identifiers[rev - 1] + 16) +
                 le(rev, 1) + le(size, 2) + std::string(13, '\0') + le(16, 2) +
                 le(1, 1) + le(3, 1) + "pkg" + le(records.size(), 1);
        for (const auto& r : records)
        {
            h += record(r);
        }
        if (rev >= 3)
        {
            h += le(1, 1) + record({std::string(32, 'd'), {0}});
        }
        h += le(images.size(), 2);
        auto offset = size;
        for (const auto& [id, version, data] : images)
        {
            h += le(0, 2) + le(id, 2) + le(0xFFFFFFFF, 4) + le(0, 4) +
                 le(offset, 4) + le(data.size(), 4) + le(1, 1) +
                 le(version.size(), 1) + version + (rev >= 4 ? le(0, 4) : "");
            offset += data.size();
        }
        return h + le(0, rev >= 4 ? 8 : 4); // the checksums, set below
    };
    auto size = header(0).size();
    auto package = header(size);
    for (const auto& image : images)
    {
        package += image.data;
    }
    auto crc = [&](size_t from, size_t to) {
        return le(pldm_edac_crc32(package.data() + from, to - from), 4);
    };
    auto checksums = rev >= 4 ? crc(0, size - 8) + crc(size, package.size())
                              : crc(0, size - 4);
    return package.replace(size - checksums.size(), checksums.size(),
                           checksums);
}

class FakeItemUpdater : public BaseItemUpdater
{
  public:
    explicit FakeItemUpdater(sdbusplus::bus_t& bus) :
        BaseItemUpdater(bus, "", ITEM_IFACE, "TestUpdater", "bus",
                        "svc@.service", false, "inventory.bus")
    {}

    std::vector<std::string> inventoryPaths{};
    std::string serviceName{"xyz.openbmc_project.FakeUpdater"};
    std::string updaterName{"TestUpdater"};
    std::string sku;
    std::string dbusService{"xyz.openbmc_project.FakeInventory"};
    std::filesystem::path uploadDir{
        std::filesystem::temp_directory_path() /
        ("version-test-" + std::to_string(getpid()) + "/")};
    TargetFilter filter{TargetFilterType::UpdateAll, {}};
    std::vector<sdbusplus::object_path> lastTargets;
    mutable int cleanupCalls = 0;
    std::vector<std::string> readDeviceCalls;
    mutable std::string lastCleanupPath;
    std::string lastUpdateInventoryPath;
    std::string lastUpdateImagePath;
    std::string lastUpdateVersion;
    TargetFilter lastUpdateFilter{TargetFilterType::UpdateNone, {}};
    bool updateTogether = false;
    bool inventorySupportedValue = false;
    bool verifyNeeded = false;
    bool requiresActivationCycleValue = false;
    bool reportsTaskMessagesValue = false;
    std::set<std::string> skippedDevices;
    std::map<std::string, std::string> deviceNames;
    uint32_t timeout = 5;

    std::vector<std::string> getItemUpdaterInventoryPaths() override
    {
        return inventoryPaths;
    }

    std::string getServiceName() const override
    {
        return serviceName;
    }

    std::string getImageUploadDir() const override
    {
        return uploadDir;
    }

    void cleanupImageUploadDir(const std::filesystem::path& path) const override
    {
        ++cleanupCalls;
        lastCleanupPath = path.string();
    }

    bool updateAllTogether() const override
    {
        return updateTogether;
    }

    std::string getUpdateServiceWithArgs(
        const std::string& inventoryPath, const std::string& imagePath,
        const std::string& version,
        const TargetFilter& targetFilter) const override
    {
        auto* self = const_cast<FakeItemUpdater*>(this);
        self->lastUpdateInventoryPath = inventoryPath;
        self->lastUpdateImagePath = imagePath;
        self->lastUpdateVersion = version;
        self->lastUpdateFilter = targetFilter;
        return serviceName;
    }

    std::string getName() const override
    {
        return updaterName;
    }

    void readDeviceDetails(std::string& path) override
    {
        readDeviceCalls.push_back(path);
    }

    std::string getDbusService(const std::string&, const std::string&) override
    {
        return dbusService;
    }

    TargetFilter applyTargetFilters(
        const std::vector<sdbusplus::object_path>& targets) override
    {
        lastTargets = targets;
        return filter;
    }

    uint32_t getTimeout() override
    {
        return timeout;
    }

    bool inventorySupported() override
    {
        return inventorySupportedValue;
    }

    bool needVerify() const override
    {
        return verifyNeeded;
    }

    bool requiresActivationCycle() const override
    {
        return requiresActivationCycleValue;
    }

    bool reportsTaskMessages() const override
    {
        return reportsTaskMessagesValue;
    }

    bool deviceWillBeUpdated(const std::string& inventoryPath,
                             const TargetFilter&) const override
    {
        return skippedDevices.find(inventoryPath) == skippedDevices.end();
    }

    std::string getDeviceName(const std::string& inventoryPath) const override
    {
        auto it = deviceNames.find(inventoryPath);
        return it == deviceNames.end() ? updaterName : it->second;
    }

    std::string getSKU() const override
    {
        return sku;
    }

    std::string getVersion(const std::string&) const override
    {
        return {};
    }

    std::string getManufacturer(const std::string&) const override
    {
        return {};
    }

    std::string getModel(const std::string&) const override
    {
        return {};
    }

    std::string getServiceArgs(const std::string&, const std::string&,
                               const std::string&,
                               const TargetFilter&) const override
    {
        return {};
    }
};

class VersionTest : public testing::Test
{
  protected:
    NiceMock<sdbusplus::SdBusMock> sdbusMock;
    sdbusplus::bus_t bus = sdbusplus::get_mocked_new(&sdbusMock);
    FakeItemUpdater itemUpdaterUtils{bus};
    std::vector<int> fds;
    std::string uuid{"00112233445566778899aabbccddeeff"};

    void TearDown() override
    {
        std::filesystem::remove_all(itemUpdaterUtils.uploadDir);
        for (int fd : fds)
        {
            close(fd);
        }
    }

    std::unique_ptr<Version> makeVersion()
    {
        return std::make_unique<Version>(
            bus, "1.2.3", "/xyz/openbmc_project/software/test", uuid, "Model-A",
            "NVIDIA", itemUpdaterUtils.timeout, &itemUpdaterUtils);
    }

    /* A package fd holding the given bytes, as pldmd passes it */
    sdbusplus::message::unix_fd package(const std::string& bytes)
    {
        int fd = memfd_create("package", 0);
        fds.push_back(fd);
        EXPECT_EQ(write(fd, bytes.data(), bytes.size()),
                  static_cast<ssize_t>(bytes.size()));
        return fd;
    }

    sdbusplus::object_path
        startUpdate(Version& version, const std::string& bytes,
                    std::vector<sdbusplus::object_path> targets = {})
    {
        return version.startUpdate(
            package(bytes),
            sdbusplus::common::xyz::openbmc_project::software::ApplyTime::
                RequestedApplyTimes::Immediate,
            false, targets, false);
    }

    std::string staged(const std::string& file = "image") const
    {
        return readFile(itemUpdaterUtils.uploadDir / uuid / file);
    }

    static std::string readFile(const std::filesystem::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    std::vector<std::string> appendedStrings;

    /* Each createLog() appends the message ID twice: once as the Create
     * call's message argument and once as the REDFISH_MESSAGE_ID value. */
    size_t countEmissions(const std::string& messageID) const
    {
        return static_cast<size_t>(std::count(
                   appendedStrings.begin(), appendedStrings.end(), messageID)) /
               2;
    }

    void captureAppendedStrings()
    {
        EXPECT_CALL(sdbusMock, sd_bus_message_append_basic(
                                   testing::_, testing::_, testing::_))
            .WillRepeatedly(
                [this](sd_bus_message*, char type, const void* value) {
                    if (type == 's' && value != nullptr)
                    {
                        appendedStrings.emplace_back(
                            static_cast<const char*>(value));
                    }
                    return 0;
                });
    }
};

} // namespace

// ========================== ActivationProgress ==========================

TEST_F(VersionTest, ActivationProgressConstruct)
{
    ActivationProgress progress(bus, "/xyz/openbmc_project/software/test");
    EXPECT_EQ(progress.progress(), 0);
}

TEST_F(VersionTest, ActivationProgressSetGet)
{
    ActivationProgress progress(bus, "/xyz/openbmc_project/software/test2");
    progress.progress(50);
    EXPECT_EQ(progress.progress(), 50);
}

// ========================== Inline helper classes ==========================

TEST_F(VersionTest, SoftwareVersionSetsPurpose)
{
    SoftwareVersion version(bus, "/xyz/openbmc_project/software/sw");
    EXPECT_EQ(version.purpose(),
              softwareServer::Version::VersionPurpose::Other);
}

TEST_F(VersionTest, HelperObjectsConstructWithoutThrowing)
{
    SoftwareSettings settings(bus, "/xyz/openbmc_project/software/settings");
    DeviceSKU sku(bus, "/xyz/openbmc_project/software/sku");

    (void)settings;
    (void)sku;
}

// ========================== activation ==========================

TEST_F(VersionTest, ActivationResetsProgressForNonActivatingStates)
{
    auto version = makeVersion();
    version->activationProgress =
        std::make_unique<ActivationProgress>(bus, version->objPath);

    EXPECT_EQ(version->activation(Version::Status::Ready),
              Version::Status::Ready);
    EXPECT_EQ(version->activationProgress, nullptr);
}

TEST_F(VersionTest, ConstructorPublishesActiveWithoutASignal)
{
    // pldmd waits for Activation=Active on this object; an updater that
    // restarts during an activation must not look like a finished update.
    EXPECT_CALL(sdbusMock, sd_bus_emit_properties_changed_strv(_, _, _, _))
        .Times(testing::AnyNumber());
    EXPECT_CALL(
        sdbusMock,
        sd_bus_emit_properties_changed_strv(
            _, _, testing::StrEq("xyz.openbmc_project.Software.Activation"), _))
        .Times(0);

    auto version = makeVersion();
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_EQ(version->uuid(), uuid);
    EXPECT_EQ(version->extendedVersion(), "1.2.3");
    EXPECT_EQ(version->timeout(), itemUpdaterUtils.timeout);
}

TEST_F(VersionTest, ActivationFailsWhenVerificationFails)
{
    itemUpdaterUtils.verifyNeeded = true;

    auto version = makeVersion();
    version->imagePath = "/tmp/to-verify.bin";
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Failed);
    EXPECT_EQ(itemUpdaterUtils.lastCleanupPath, "/tmp/to-verify.bin");
}

TEST_F(VersionTest, ActivationFailsWhenNoInventoryPathExists)
{
    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Failed);
}

TEST_F(VersionTest, StartActivationHonorsUpdateAllTogether)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0",
                                       "/xyz/openbmc_project/inventory/gpu1"};
    itemUpdaterUtils.updateTogether = true;
    itemUpdaterUtils.inventorySupportedValue = false;

    auto version = makeVersion();
    EXPECT_EQ(version->startActivation(), Version::Status::Activating);
    ASSERT_NE(version->activationProgress, nullptr);
    EXPECT_EQ(version->activationProgress->progress(), 10);
    EXPECT_EQ(version->deviceQueue.size(), 1u);
    EXPECT_EQ(version->progressStep, 80u);
}

TEST_F(VersionTest, ActivationProcessesMultipleDevicesAndCompletes)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0",
                                       "/xyz/openbmc_project/inventory/gpu1"};

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);
    ASSERT_NE(version->activationProgress, nullptr);
    EXPECT_EQ(version->activationProgress->progress(), 10);
    EXPECT_EQ(version->deviceQueue.size(), 2u);

    version->onUpdateDone();
    ASSERT_NE(version->activationProgress, nullptr);
    EXPECT_EQ(version->activationProgress->progress(), 50);
    EXPECT_EQ(version->deviceQueue.size(), 1u);

    version->onUpdateDone();
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_EQ(version->activationProgress, nullptr);
    EXPECT_EQ(version->deviceQueue.size(), 0u);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);
}

TEST_F(VersionTest, ActivationLogsTaskMessagesWhenUpdaterReportsThem)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);
    EXPECT_EQ(version->deviceQueue.size(), 1u);
    EXPECT_THAT(appendedStrings,
                testing::Contains("Update.1.0.TargetDetermined"));
    EXPECT_THAT(appendedStrings,
                testing::Contains("Update.1.0.TransferringToComponent"));

    EXPECT_NO_THROW(version->onUpdateDone());
    EXPECT_EQ(version->deviceQueue.size(), 0u);
    EXPECT_THAT(appendedStrings,
                testing::Contains("Update.1.0.UpdateSuccessful"));
}

TEST_F(VersionTest, ActivationLogsNoTaskMessagesWhenUpdaterDoesNotReportThem)
{
    // The default for every item updater. Version is shared by all of them,
    // so an updater that has not opted in must stay silent.
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.reportsTaskMessagesValue = false;
    itemUpdaterUtils.requiresActivationCycleValue = true;
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);

    EXPECT_NO_THROW(version->onUpdateDone());
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.TargetDetermined")));
    EXPECT_THAT(appendedStrings, testing::Not(testing::Contains(
                                     "Update.1.0.TransferringToComponent")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.UpdateSuccessful")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.AwaitToActivate")));
}

TEST_F(VersionTest, ActivationLogsNoTaskMessagesForFilteredOutDevice)
{
    // The device is queued because it is compatible, but target filtering
    // makes the item updater skip it, so no message may claim otherwise.
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    itemUpdaterUtils.requiresActivationCycleValue = true;
    itemUpdaterUtils.skippedDevices = {"/xyz/openbmc_project/inventory/gpu0"};
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);

    EXPECT_NO_THROW(version->onUpdateDone());
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.TargetDetermined")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.UpdateSuccessful")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.AwaitToActivate")));
}

TEST_F(VersionTest, FilteredOutDeviceAddsNoSuccessOnAMultiDeviceUpdate)
{
    // POST with Targets naming only the first of two CPLDs. The second is
    // still queued and its update unit still exits zero, so the task must
    // not gain a second success or a second activation notice.
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/cpld_1",
                                       "/xyz/openbmc_project/inventory/cpld_2"};
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    itemUpdaterUtils.requiresActivationCycleValue = true;
    itemUpdaterUtils.skippedDevices = {"/xyz/openbmc_project/inventory/cpld_2"};
    itemUpdaterUtils.deviceNames = {
        {"/xyz/openbmc_project/inventory/cpld_1", "FW_CPLD_1"},
        {"/xyz/openbmc_project/inventory/cpld_2", "FW_CPLD_2"}};
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);
    EXPECT_EQ(version->deviceQueue.size(), 2u);

    version->onUpdateDone(); // cpld_1, which the filter selected
    version->onUpdateDone(); // cpld_2, which the filter turned into IGNORE
    EXPECT_EQ(version->activation(), Version::Status::Active);

    EXPECT_EQ(countEmissions("Update.1.0.TargetDetermined"), 1u);
    EXPECT_EQ(countEmissions("Update.1.0.TransferringToComponent"), 1u);
    EXPECT_EQ(countEmissions("Update.1.0.UpdateSuccessful"), 1u);
    EXPECT_EQ(countEmissions("Update.1.0.AwaitToActivate"), 1u);
    EXPECT_THAT(appendedStrings,
                testing::Contains(testing::HasSubstr("FW_CPLD_1")));
    EXPECT_THAT(appendedStrings, testing::Not(testing::Contains(
                                     testing::HasSubstr("FW_CPLD_2"))));
}

TEST_F(VersionTest, TaskMessagesNameTheDeviceNotTheItemUpdater)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/cpld_1"};
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    itemUpdaterUtils.deviceNames = {
        {"/xyz/openbmc_project/inventory/cpld_1", "FW_CPLD_1"}};
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);
    EXPECT_NO_THROW(version->onUpdateDone());

    // The device name reaches the message arguments, which are joined into
    // a single REDFISH_MESSAGE_ARGS string.
    EXPECT_THAT(appendedStrings,
                testing::Contains(testing::HasSubstr("FW_CPLD_1")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains(
                    testing::HasSubstr(itemUpdaterUtils.updaterName))));
}

TEST_F(VersionTest,
       FinishActivationLogsAwaitToActivateWhenRequiresActivationCycle)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    itemUpdaterUtils.requiresActivationCycleValue = true;
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);
    EXPECT_EQ(version->deviceQueue.size(), 1u);

    EXPECT_NO_THROW(version->onUpdateDone());
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_THAT(appendedStrings,
                testing::Contains("Update.1.0.AwaitToActivate"));
}

TEST_F(VersionTest, FinishActivationSkipsAwaitToActivateWhenNoDeviceUpdated)
{
    itemUpdaterUtils.reportsTaskMessagesValue = true;
    itemUpdaterUtils.requiresActivationCycleValue = true;
    captureAppendedStrings();

    // finishActivation() also runs when target filtering selected no device.
    // updatedDevices stays empty there, so no activation cycle is claimed.
    auto version = makeVersion();
    version->activationProgress =
        std::make_unique<ActivationProgress>(bus, version->objPath);

    version->finishActivation();
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains("Update.1.0.AwaitToActivate")));
}

TEST_F(VersionTest, TransferFailedNamesTheDeviceNotTheItemUpdater)
{
    // The failure message is not gated on reportsTaskMessages(); it is
    // emitted for every item updater. getDeviceName() defaults to
    // getName(), so only an updater that overrides it sees a change.
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/cpld_1"};
    itemUpdaterUtils.deviceNames = {
        {"/xyz/openbmc_project/inventory/cpld_1", "FW_CPLD_1"}};
    captureAppendedStrings();

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Activating);

    EXPECT_NO_THROW(version->onUpdateFailed());
    EXPECT_EQ(version->activation(), Version::Status::Failed);
    EXPECT_THAT(appendedStrings,
                testing::Contains(testing::HasSubstr("FW_CPLD_1")));
    EXPECT_THAT(appendedStrings,
                testing::Not(testing::Contains(
                    testing::HasSubstr(itemUpdaterUtils.updaterName))));
}

TEST_F(VersionTest, OnUpdateFailedClearsQueueAndCleansUp)
{
    // The queue and progress are set up by hand to isolate the single
    // cleanup performed by onUpdateFailed().
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    auto version = makeVersion();
    version->activationProgress =
        std::make_unique<ActivationProgress>(bus, version->objPath);
    version->deviceQueue.push("/xyz/openbmc_project/inventory/gpu0");

    version->onUpdateFailed();

    EXPECT_EQ(version->activation(), Version::Status::Failed);
    EXPECT_EQ(version->activationProgress, nullptr);
    EXPECT_EQ(version->deviceQueue.size(), 0u);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);
    EXPECT_EQ(itemUpdaterUtils.readDeviceCalls.size(), 1u);
}

TEST_F(VersionTest, DoUpdateWithEmptyQueueFinishesActivation)
{
    auto version = makeVersion();
    version->activationProgress =
        std::make_unique<ActivationProgress>(bus, version->objPath);

    EXPECT_TRUE(version->doUpdate());
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);
}

TEST_F(VersionTest, OnUpdateDoneWithoutProgressDoesNothing)
{
    auto version = makeVersion();

    version->onUpdateDone();
    EXPECT_EQ(version->activation(), Version::Status::Active);
}

TEST_F(VersionTest, ActivationFailsWhenSystemdStartFails)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;

    EXPECT_CALL(sdbusMock, sd_bus_call(nullptr, nullptr, _, _, nullptr))
        .WillRepeatedly(::testing::Return(-EIO));

    auto version = makeVersion();
    EXPECT_EQ(version->activation(Version::Status::Activating),
              Version::Status::Failed);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);
    EXPECT_EQ(itemUpdaterUtils.readDeviceCalls.size(), 1u);
}

TEST_F(VersionTest, DoUpdateReturnsTrueWhenSystemdStartSucceeds)
{
    itemUpdaterUtils.inventorySupportedValue = false;

    auto version = makeVersion();
    EXPECT_TRUE(version->doUpdate("/xyz/openbmc_project/inventory/gpu0"));
    EXPECT_EQ(version->currentUpdatingDevice,
              "/xyz/openbmc_project/inventory/gpu0");
}

TEST_F(VersionTest, StartActivationReusesExistingActivationProgress)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;

    auto version = makeVersion();
    version->activationProgress =
        std::make_unique<ActivationProgress>(bus, version->objPath);
    auto* progress = version->activationProgress.get();

    EXPECT_EQ(version->startActivation(), Version::Status::Activating);
    EXPECT_EQ(version->activationProgress.get(), progress);
    EXPECT_EQ(version->activationProgress->progress(), 10);
}

// ========================== StartUpdate ==========================

TEST_F(VersionTest, StartUpdateStagesOneComponentAsAFile)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;
    itemUpdaterUtils.filter = {TargetFilterType::UpdateSelected, {"gpu0"}};
    auto stale = itemUpdaterUtils.uploadDir / uuid / "stale";
    std::filesystem::create_directories(stale);
    std::vector<sdbusplus::object_path> targets{
        sdbusplus::object_path("/xyz/openbmc_project/inventory/gpu0")};

    auto version = makeVersion();
    EXPECT_EQ(
        startUpdate(*version,
                    pldmPackage(1, {{uuid, {1}}},
                                {{1, "1.0", "other"}, {7, "2.0", "image"}}),
                    targets),
        sdbusplus::object_path("/xyz/openbmc_project/software/test"));

    EXPECT_EQ(staged(), "image");
    EXPECT_FALSE(std::filesystem::exists(stale));
    EXPECT_EQ(version->extendedVersion(), "2.0");
    EXPECT_EQ(itemUpdaterUtils.lastTargets, targets);
    EXPECT_EQ(itemUpdaterUtils.lastUpdateFilter.type,
              TargetFilterType::UpdateSelected);
    EXPECT_EQ(itemUpdaterUtils.lastUpdateImagePath,
              (itemUpdaterUtils.uploadDir / uuid / "image").string());
    EXPECT_EQ(version->activation(), Version::Status::Activating);
}

TEST_F(VersionTest, StartUpdateStagesSeveralComponentsInIdDirectories)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;

    auto version = makeVersion();
    startUpdate(
        *version,
        pldmPackage(4, {{uuid, {0, 2}}},
                    {{10, "1", "abc"}, {15, "x", "z"}, {20, "\t2", "de"}}));

    EXPECT_EQ(staged("10/image"), "abc");
    EXPECT_EQ(staged("20/image"), "de");
    EXPECT_EQ(version->extendedVersion(), " 2");
    EXPECT_EQ(itemUpdaterUtils.lastUpdateImagePath,
              (itemUpdaterUtils.uploadDir / uuid).string());
    EXPECT_EQ(version->activation(), Version::Status::Activating);
}

TEST_F(VersionTest, StartUpdateTakesTheLastRecordForItsUuidAndSku)
{
    // A record with an APSKU only matches an updater with that SKU
    auto pkg = pldmPackage(4,
                           {{uuid, {0}},
                            {uuid, {1}, unhex("0102030A")},
                            {uuid, {2}, unhex("05060708")},
                            {std::string(32, 'f'), {2}}},
                           {{1, "1", "a"}, {2, "2", "b"}, {3, "3", "c"}});

    auto version = makeVersion();
    startUpdate(*version, pkg);
    EXPECT_EQ(staged(), "a");
    itemUpdaterUtils.sku = "0x0102030a";
    startUpdate(*version, pkg);
    EXPECT_EQ(staged(), "b");
}

TEST_F(VersionTest, StartUpdateLeavesTheDebugTokenToTheInstallUpdater)
{
    auto pkg =
        pldmPackage(1, {{uuid, {0}}, {uuid, {1, 2}}},
                    {{1, "1", "a"}, {0xDEAD, "t", "token"}, {3, "3", "c"}});

    auto version = makeVersion();
    startUpdate(*version, pkg);
    EXPECT_EQ(staged(), "a");
    itemUpdaterUtils.updaterName = DEBUG_TOKEN_INSTALL_NAME;
    startUpdate(*version, pkg);
    EXPECT_EQ(staged(), "token");
    EXPECT_EQ(version->extendedVersion(), "t");
}

TEST_F(VersionTest, StartUpdateOfDebugTokenEraseIgnoresThePackage)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;
    itemUpdaterUtils.updaterName = DEBUG_TOKEN_ERASE_NAME;

    auto version = makeVersion();
    startUpdate(*version, "no package");
    EXPECT_EQ(version->activation(), Version::Status::Activating);
    EXPECT_EQ(version->extendedVersion(), "1.2.3");
    EXPECT_FALSE(std::filesystem::exists(itemUpdaterUtils.uploadDir / uuid));
}

TEST_F(VersionTest, StartUpdateIsRefusedWhileActivating)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;

    auto version = makeVersion();
    startUpdate(*version, pldmPackage(1, {{uuid, {0}}}, {{1, "1", "abc"}}));
    ASSERT_EQ(version->activation(), Version::Status::Activating);

    EXPECT_THROW(
        startUpdate(*version, pldmPackage(1, {{uuid, {0}}}, {{1, "2", "xyz"}})),
        commonError::Unavailable);
    EXPECT_EQ(staged(), "abc");
    EXPECT_EQ(version->extendedVersion(), "1");
}

TEST_F(VersionTest, StartUpdateRejectsAPackageWithoutItsRecord)
{
    auto version = makeVersion();
    EXPECT_THROW(
        startUpdate(*version, pldmPackage(1, {{std::string(32, 'f'), {0}}},
                                          {{1, "1", "a"}})),
        updateError::Incompatible);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 0);
    EXPECT_EQ(version->activation(), Version::Status::Active);
}

TEST_F(VersionTest, StartUpdateRejectsAMalformedPackage)
{
    auto pkg = pldmPackage(1, {{uuid, {0}}}, {{1, "1", "abc"}});

    auto version = makeVersion();
    // A truncated header and a component past the end
    for (const auto& bad : {pkg.substr(0, 40), pkg.substr(0, pkg.size() - 1)})
    {
        EXPECT_THROW(startUpdate(*version, bad), updateError::InvalidImage);
    }
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 0);
    EXPECT_EQ(version->activation(), Version::Status::Active);
}

TEST_F(VersionTest, StartUpdateAnswersAStagingFailureWithUnavailable)
{
    itemUpdaterUtils.uploadDir = "/proc/version-test/"; // mkdir fails there

    auto version = makeVersion();
    EXPECT_THROW(
        startUpdate(*version, pldmPackage(1, {{uuid, {0}}}, {{1, "1", "a"}})),
        commonError::Unavailable);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);
    EXPECT_EQ(version->activation(), Version::Status::Active);
}

TEST_F(VersionTest, StartUpdateAfterUpdateNoneRunsTheWorkerOnce)
{
    // A previous activation the targets turned into UpdateNone must not
    // leave its device queued for the next one.
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;
    itemUpdaterUtils.filter = {TargetFilterType::UpdateNone, {}};
    auto pkg = pldmPackage(1, {{uuid, {0}}}, {{1, "1", "abc"}});

    auto version = makeVersion();
    startUpdate(*version, pkg);
    EXPECT_EQ(version->activation(), Version::Status::Active);
    EXPECT_EQ(itemUpdaterUtils.cleanupCalls, 1);

    itemUpdaterUtils.filter = {TargetFilterType::UpdateAll, {}};
    startUpdate(*version, pkg);
    EXPECT_EQ(version->activation(), Version::Status::Activating);
    EXPECT_EQ(version->deviceQueue.size(), 1u);
}

TEST_F(VersionTest, StartUpdateSignalsAnEndStateEqualToTheLastOne)
{
    itemUpdaterUtils.inventoryPaths = {"/xyz/openbmc_project/inventory/gpu0"};
    itemUpdaterUtils.inventorySupportedValue = false;
    itemUpdaterUtils.filter = {TargetFilterType::UpdateNone, {}};
    EXPECT_CALL(sdbusMock, sd_bus_emit_properties_changed_strv(_, _, _, _))
        .Times(testing::AnyNumber());

    auto version = makeVersion();
    EXPECT_CALL(
        sdbusMock,
        sd_bus_emit_properties_changed_strv(
            _, _, testing::StrEq("xyz.openbmc_project.Software.Activation"), _))
        .Times(1);
    startUpdate(*version, pldmPackage(1, {{uuid, {0}}}, {{1, "1", "abc"}}));
    EXPECT_EQ(version->activation(), Version::Status::Active);
}

// ========================== compatibility / service helpers
// ==========================

TEST_F(VersionTest, IsCompatibleReturnsTrueWhenInventoryIsUnsupported)
{
    auto version = makeVersion();
    EXPECT_TRUE(version->isCompatible("/xyz/openbmc_project/inventory/gpu0"));
}

TEST_F(VersionTest, IsCompatibleFallsBackToTrueWhenPropertyReadFails)
{
    itemUpdaterUtils.inventorySupportedValue = true;

    EXPECT_CALL(sdbusMock, sd_bus_call(nullptr, nullptr, _, _, _))
        .WillRepeatedly([](sd_bus*, sd_bus_message*, uint64_t, sd_bus_error*,
                           sd_bus_message** reply) {
            *reply = nullptr;
            return 0;
        });
    EXPECT_CALL(sdbusMock,
                sd_bus_message_enter_container(nullptr, testing::_, testing::_))
        .WillRepeatedly(testing::Return(0));
    EXPECT_CALL(sdbusMock, sd_bus_message_exit_container(nullptr))
        .WillRepeatedly(testing::Return(0));
    EXPECT_CALL(sdbusMock, sd_bus_message_at_end(nullptr, testing::_))
        .WillRepeatedly(testing::Return(1));
    EXPECT_CALL(sdbusMock,
                sd_bus_message_verify_type(nullptr, testing::_, testing::_))
        .WillRepeatedly(testing::Return(1));

    int stringReads = 0;
    EXPECT_CALL(sdbusMock,
                sd_bus_message_read_basic(nullptr, testing::_, testing::_))
        .WillRepeatedly(
            [&stringReads](sd_bus_message*, char type, void* output) {
                if (type == 's')
                {
                    static const char* manufacturer = "NVIDIA";
                    static const char* model = "OtherModel";
                    *static_cast<const char**>(output) =
                        (stringReads++ == 0) ? manufacturer : model;
                }
                return 0;
            });

    auto version = makeVersion();
    EXPECT_TRUE(version->isCompatible("/xyz/openbmc_project/inventory/gpu0"));
}

TEST_F(VersionTest, IsCompatibleFallsBackToTrueWhenManufacturerReadFails)
{
    itemUpdaterUtils.inventorySupportedValue = true;

    EXPECT_CALL(sdbusMock, sd_bus_call(nullptr, nullptr, _, _, _))
        .WillRepeatedly([](sd_bus*, sd_bus_message*, uint64_t, sd_bus_error*,
                           sd_bus_message** reply) {
            *reply = nullptr;
            return 0;
        });
    EXPECT_CALL(sdbusMock,
                sd_bus_message_enter_container(nullptr, testing::_, testing::_))
        .WillRepeatedly(testing::Return(0));
    EXPECT_CALL(sdbusMock, sd_bus_message_exit_container(nullptr))
        .WillRepeatedly(testing::Return(0));
    EXPECT_CALL(sdbusMock, sd_bus_message_at_end(nullptr, testing::_))
        .WillRepeatedly(testing::Return(1));
    EXPECT_CALL(sdbusMock,
                sd_bus_message_verify_type(nullptr, testing::_, testing::_))
        .WillRepeatedly(testing::Return(1));

    int stringReads = 0;
    EXPECT_CALL(sdbusMock,
                sd_bus_message_read_basic(nullptr, testing::_, testing::_))
        .WillRepeatedly(
            [&stringReads](sd_bus_message*, char type, void* output) {
                if (type == 's')
                {
                    static const char* manufacturer = "ACME";
                    static const char* model = "Model-A";
                    *static_cast<const char**>(output) =
                        (stringReads++ == 0) ? manufacturer : model;
                }
                return 0;
            });

    auto version = makeVersion();
    EXPECT_TRUE(version->isCompatible("/xyz/openbmc_project/inventory/gpu0"));
}

TEST_F(VersionTest, GetUpdateServiceDelegatesToItemUpdaterUtils)
{
    auto version = makeVersion();
    version->imagePath = "/tmp/test-image.bin";
    itemUpdaterUtils.filter = {TargetFilterType::UpdateSelected, {"gpu0"}};
    version->targetFilter = itemUpdaterUtils.filter;

    EXPECT_EQ(version->getUpdateService("/xyz/openbmc_project/inventory/gpu0"),
              itemUpdaterUtils.serviceName);
    EXPECT_EQ(itemUpdaterUtils.lastUpdateInventoryPath,
              "/xyz/openbmc_project/inventory/gpu0");
    EXPECT_EQ(itemUpdaterUtils.lastUpdateImagePath, "/tmp/test-image.bin");
    EXPECT_EQ(itemUpdaterUtils.lastUpdateVersion, "1.2.3");
    EXPECT_EQ(itemUpdaterUtils.lastUpdateFilter.type,
              TargetFilterType::UpdateSelected);
}

// ========================== logging helpers ==========================

TEST_F(VersionTest, CreateLogDoesNotThrow)
{
    auto version = makeVersion();
    std::map<std::string, std::string> addData{
        {"REDFISH_MESSAGE_ID", "Update.1.0.TransferFailed"},
        {"REDFISH_MESSAGE_ARGS", "1.2.3,TestUpdater"},
        {"namespace", "FWUpdate"}};
    Level level = Level::Critical;

    EXPECT_NO_THROW(
        version->createLog("Update.1.0.TransferFailed", addData, level));
}

TEST_F(VersionTest, CreateLogHandlesSendFailure)
{
    EXPECT_CALL(sdbusMock, sd_bus_send(nullptr, nullptr, _))
        .WillRepeatedly(::testing::Return(-EIO));

    auto version = makeVersion();
    std::map<std::string, std::string> addData{
        {"REDFISH_MESSAGE_ID", "Update.1.0.TransferFailed"},
        {"REDFISH_MESSAGE_ARGS", "1.2.3,TestUpdater"},
        {"namespace", "FWUpdate"}};
    Level level = Level::Critical;

    EXPECT_NO_THROW(
        version->createLog("Update.1.0.TransferFailed", addData, level));
}

TEST_F(VersionTest, LogTransferFailedDoesNotThrow)
{
    auto version = makeVersion();
    EXPECT_NO_THROW(version->logTransferFailed("TestUpdater", "1.2.3"));
}

TEST_F(VersionTest, LogTransferFailedUsesDebugTokenEraseMessage)
{
    itemUpdaterUtils.updaterName = DEBUG_TOKEN_ERASE_NAME;

    auto version = makeVersion();
    EXPECT_NO_THROW(
        version->logTransferFailed(DEBUG_TOKEN_ERASE_NAME, "1.2.3"));
}
