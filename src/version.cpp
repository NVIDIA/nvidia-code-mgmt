/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "config.h"

#include "version.hpp"

#include "base_item_updater.hpp"
#include "xyz/openbmc_project/Common/error.hpp"

#include <libpldm/firmware_update.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <iostream>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>

namespace nvidia
{
namespace software
{
namespace updater
{

using namespace sdbusplus::xyz::openbmc_project::Common::Error;
using namespace sdbusplus::xyz::openbmc_project::Software::Update::Error;

const std::string transferFailed{"Update.1.0.TransferFailed"};
const std::string debugTokenEraseFailed{
    "NvidiaUpdate.1.0.DebugTokenEraseFailed"};
const std::string verificationFailed{"Update.1.0.VerificationFailed"};
const std::string targetDetermined{"Update.1.0.TargetDetermined"};
const std::string transferringToComponent{"Update.1.0.TransferringToComponent"};
const std::string updateSuccessful{"Update.1.0.UpdateSuccessful"};
const std::string awaitToActivate{"Update.1.0.AwaitToActivate"};

////////////////////////////////Activation

namespace softwareServer = sdbusplus::xyz::openbmc_project::Software::server;
namespace LoggingServer = sdbusplus::xyz::openbmc_project::Logging::server;
using sdbusplus::exception::SdBusError;
using SoftwareActivation = softwareServer::Activation;

auto Version::activation(Activations value) -> Activations
{
    if (value == Status::Activating)
    {
        value = startActivation();
    }
    else
    {
        activationProgress.reset();
    }

    return SoftwareActivation::activation(value);
}

using Components =
    std::vector<std::tuple<uint16_t, uint64_t, uint64_t, std::string>>;

/* The components pldmd picks for an updater from a PLDM firmware package:
 * those of the last record with its UUID and, if the record has an APSKU,
 * its SKU. Only the install token updater takes the records that start
 * with a debug token (0xDEAD), and from them only the token. The package is
 * read with the libpldm calls and revision rules of pldmd's PackageParser. */
static Components readComponents(int fd, const std::string& uuid,
                                 const std::string& sku, bool token)
{
    // pldmd shares the fd and its offset: pread the header only
    std::vector<uint8_t> hdr(UINT16_MAX);
    hdr.resize(std::max<ssize_t>(pread(fd, hdr.data(), hdr.size(), 0), 0));
    auto check = [](int rc) {
        if (rc != PLDM_SUCCESS)
        {
            throw InvalidImage();
        }
    };
    struct stat st{};
    pldm_package_header_information header{};
    variable_field field{};
    check(fstat(fd, &st));
    check(decode_pldm_package_header_info(hdr.data(), hdr.size(), &header,
                                          &field));
    auto revision = header.package_header_format_version;
    std::span<const uint8_t> rest(field.ptr + field.length,
                                  hdr.data() + header.package_header_size);
    auto take = [&](size_t len) {
        if (len > rest.size())
        {
            throw InvalidImage();
        }
        rest = rest.subspan(len);
        return rest.data() - len;
    };
    auto le = [&](size_t len) {
        auto* p = take(len);
        size_t value = 0;
        while (len-- > 0)
        {
            value = (value << 8) | p[len];
        }
        return value;
    };

    std::vector<const uint8_t*> bitmaps; // of the matching records
    for (auto records = le(1); records > 0; --records)
    {
        pldm_firmware_device_id_record record{};
        variable_field bitmap{};
        variable_field version{};
        variable_field descriptors{};
        variable_field data{};
        check(decode_firmware_device_id_record(
            rest.data(), rest.size(), header.component_bitmap_bit_length,
            &record, &bitmap, &version, &descriptors, &data, revision));
        take(record.record_length);
        std::string recordUuid;
        std::string recordSku;
        bool badSku = false;
        for (auto count = record.descriptor_count;
             count > 0 && descriptors.length > 0; --count)
        {
            uint16_t type = 0;
            variable_field value{};
            check(decode_descriptor_type_length_value(
                descriptors.ptr, descriptors.length, &type, &value));
            auto next = 2 * sizeof(uint16_t) + value.length; // type, length
            descriptors.ptr += next;
            descriptors.length -= next;
            if (type == PLDM_FWUP_UUID)
            {
                recordUuid.clear();
                for (auto byte : std::span(value.ptr, value.length))
                {
                    recordUuid += std::format("{:02X}", byte);
                }
                continue;
            }
            if (type != PLDM_FWUP_VENDOR_DEFINED)
            {
                continue;
            }
            uint8_t titleType = 0;
            variable_field title{};
            variable_field skuData{};
            check(decode_vendor_defined_descriptor_value(
                value.ptr, value.length, &titleType, &title, &skuData));
            if (std::string(title.ptr, title.ptr + title.length) == "APSKU")
            {
                // pldmd drops a record with an APSKU that is not 4 bytes
                badSku |= skuData.length != 4;
                recordSku = badSku
                                ? ""
                                : std::format("0X{:02X}{:02X}{:02X}{:02X}",
                                              skuData.ptr[0], skuData.ptr[1],
                                              skuData.ptr[2], skuData.ptr[3]);
            }
        }
        if (recordUuid == uuid &&
            (token || (!badSku && (recordSku.empty() || recordSku == sku))))
        {
            bitmaps.push_back(bitmap.ptr);
        }
    }
    // pldmd reads downstream devices from FR03H on, and not with libpldm
    for (auto records =
             revision >= PLDM_PACKAGE_HEADER_FORMAT_REVISION_FR03H ? le(1) : 0;
         records > 0; --records)
    {
        take(le(2) - 2); // an overrun wraps around and throws
    }

    Components all;
    for (auto count = le(2); count > 0; --count)
    {
        pldm_component_image_information info{};
        variable_field version{};
        check(decode_pldm_comp_image_info(rest.data(), rest.size(), &info,
                                          &version));
        // pldmd skips only the FR04H ComponentOpaqueDataLength
        take(sizeof(info) + version.length +
             (revision >= PLDM_PACKAGE_HEADER_FORMAT_REVISION_FR04H ? 4 : 0));
        std::string text(version.ptr, version.ptr + version.length);
        std::ranges::replace_if(
            text, [](unsigned char c) { return !std::isprint(c); }, ' ');
        if (uint64_t{info.comp_location_offset} + info.comp_size >
            static_cast<uint64_t>(st.st_size))
        {
            throw InvalidImage();
        }
        // copies: the packed fields cannot bind to references
        all.emplace_back(uint16_t{info.comp_identifier},
                         uint64_t{info.comp_location_offset},
                         uint64_t{info.comp_size}, text);
    }

    auto bits =
        std::min<size_t>(all.size(), header.component_bitmap_bit_length);
    for (const auto* bitmap : std::views::reverse(bitmaps))
    {
        Components components;
        for (size_t i = 0; i < bits; ++i)
        {
            if ((bitmap[i / 8] >> (i % 8)) & 1)
            {
                components.push_back(all[i]);
            }
        }
        if (!components.empty() &&
            (std::get<0>(components[0]) == 0xDEAD) == token)
        {
            components.resize(token ? 1 : components.size());
            return components;
        }
    }
    throw Incompatible();
}

sdbusplus::object_path
    Version::startUpdate(sdbusplus::message::unix_fd image,
                         sdbusplus::common::xyz::openbmc_project::software::
                             ApplyTime::RequestedApplyTimes,
                         bool, std::vector<sdbusplus::object_path> targets,
                         bool)
{
    if (activation() == Status::Activating)
    {
        throw Unavailable();
    }
    // pldmd hands Debug Token Erase the package of the update it runs
    auto name = itemUpdaterUtils->getName();
    auto components =
        name == DEBUG_TOKEN_ERASE_NAME
            ? Components{}
            : readComponents(image, boost::to_upper_copy(uniqueId),
                             boost::to_upper_copy(itemUpdaterUtils->getSKU()),
                             name == DEBUG_TOKEN_INSTALL_NAME);
    try
    {
        std::filesystem::path dir = itemUpdaterUtils->getImageUploadDir();
        dir /= uniqueId;
        std::filesystem::remove_all(dir);
        // The units take one component as a file, several as <id>/ dirs
        imagePath = components.size() > 1 ? dir : dir / "image";
        for (const auto& [id, offset, length, version] : components)
        {
            auto file = components.size() > 1 ? dir / std::to_string(id) : dir;
            std::filesystem::create_directories(file);
            std::vector<char> data(length);
            std::ofstream out(file / "image", std::ios::binary);
            if (pread(image, data.data(), length, offset) != ssize_t(length) ||
                !out.write(data.data(), length).flush())
            {
                throw InternalFailure();
            }
            extendedVersion(version);
        }
        targetFilter = itemUpdaterUtils->applyTargetFilters(targets);
        // pldmd learns the end state only from its signal: make it a change
        activation(Status::Ready, true);
        activation(Status::Activating);
    }
    catch (const std::exception& e)
    {
        lg2::error("StartUpdate failed: {ERR}", "ERR", e.what());
        itemUpdaterUtils->cleanupImageUploadDir(imagePath);
        // sdbus++ sends no reply for an error the interface does not list
        throw Unavailable();
    }
    return objPath;
}

void Version::unitStateChange(sdbusplus::message::message& msg)
{
    uint32_t newStateID{};
    sdbusplus::object_path newStateObjPath;
    std::string newStateUnit{};
    std::string newStateResult{};

    // Read the msg and populate each variable
    msg.read(newStateID, newStateObjPath, newStateUnit, newStateResult);

    if (newStateUnit == deviceUpdateUnit)
    {
        if (newStateResult == "done")
        {
            onUpdateDone();
        }
        if (newStateResult == "failed" || newStateResult == "dependency")
        {
            onUpdateFailed();
        }
    }
}

bool Version::doUpdate(const std::string& inventoryPath)
{
    currentUpdatingDevice = inventoryPath;
    deviceUpdateUnit = getUpdateService(currentUpdatingDevice);
    try
    {
        auto method = bus.new_method_call(SYSTEMD_BUSNAME, SYSTEMD_PATH,
                                          SYSTEMD_INTERFACE, "StartUnit");
        method.append(deviceUpdateUnit, "replace");
        bus.call_noreply(method);
        if (reportsDeviceMessages(inventoryPath))
        {
            auto deviceName = itemUpdaterUtils->getDeviceName(inventoryPath);
            logUpdateMessage(targetDetermined, deviceName, extendedVersion());
            logUpdateMessage(transferringToComponent, extendedVersion(),
                             deviceName);
        }
        startTimer(itemUpdaterUtils->getTimeout());
        return true;
    }
    catch (const SdBusError& e)
    {
        log<level::ERR>("Error staring service", entry("ERROR=%s", e.what()));
        onUpdateFailed();
        return false;
    }
}

bool Version::doUpdate()
{
    // When the queue is empty, all updates are done
    if (deviceQueue.empty())
    {
        finishActivation();
        return true;
    }

    // Do the update on a device
    const auto& device = deviceQueue.front();
    return doUpdate(device);
}

void Version::onUpdateDone()
{
    if (deviceQueue.empty())
    {
        return;
    }
    if (activationProgress)
    {
        auto progress = activationProgress->progress() + progressStep;
        activationProgress->progress(progress);

        if (itemUpdaterUtils->deviceWillBeUpdated(currentUpdatingDevice,
                                                  targetFilter))
        {
            auto deviceName =
                itemUpdaterUtils->getDeviceName(currentUpdatingDevice);
            updatedDevices.emplace_back(deviceName);
            if (itemUpdaterUtils->reportsTaskMessages())
            {
                logUpdateMessage(updateSuccessful, deviceName,
                                 extendedVersion());
            }
        }

        deviceQueue.pop();
        doUpdate(); // Update the next device
    }
}

void Version::onUpdateFailed()
{
    if (deviceQueue.empty())
    {
        return;
    }
    logTransferFailed(itemUpdaterUtils->getDeviceName(currentUpdatingDevice),
                      extendedVersion());
    log<level::ERR>("Failed to udpate device",
                    entry("device=%s", deviceQueue.front().c_str()));
    std::queue<std::string>().swap(deviceQueue); // Clear the queue
    activation(Status::Failed);
    itemUpdaterUtils->cleanupImageUploadDir(imagePath);
    itemUpdaterUtils->readExistingFirmWare();
}

void Version::cancelInProgressUpdate()
{
    if (!deviceUpdateUnit.empty())
    {
        try
        {
            auto method = bus.new_method_call(SYSTEMD_BUSNAME, SYSTEMD_PATH,
                                              SYSTEMD_INTERFACE, "StopUnit");
            method.append(deviceUpdateUnit, "replace");
            bus.call_noreply(method);
        }
        catch (const SdBusError& e)
        {
            log<level::ERR>("Failed to stop update service",
                            entry("UNIT=%s", deviceUpdateUnit.c_str()),
                            entry("ERROR=%s", e.what()));
        }
        deviceUpdateUnit.clear();
    }

    std::map<std::string, std::string> addData;
    addData["REDFISH_MESSAGE_ID"] = resourceErrorsDetected;
    addData["REDFISH_MESSAGE_ARGS"] =
        (itemUpdaterUtils->getDeviceName(currentUpdatingDevice) + "," +
         "Update timed out");
    addData["xyz.openbmc_project.Logging.Entry.Resolution"] =
        "Retry firmware update operation";
    addData["namespace"] = "FWUpdate";
    Level level = Level::Critical;
    createLog(resourceErrorsDetected, addData, level);

    onUpdateFailed();
}

Version::Status Version::startActivation()
{
    updatedDevices.clear();
    std::queue<std::string>().swap(deviceQueue);

    if (itemUpdaterUtils->needVerify())
    {
        if (!itemUpdaterUtils->doVerify(imagePath))
        {
            std::map<std::string, std::string> addData;
            addData["REDFISH_MESSAGE_ID"] = verificationFailed;
            addData["REDFISH_MESSAGE_ARGS"] =
                (extendedVersion() + "," + itemUpdaterUtils->getName());
            addData["namespace"] = "FWUpdate";
            Level level = Level::Critical;
            createLog(verificationFailed, addData, level);
            itemUpdaterUtils->cleanupImageUploadDir(imagePath);
            return Status::Failed;
        }
    }

    auto devicePaths = itemUpdaterUtils->getItemUpdaterInventoryPaths();
    if (devicePaths.empty())
    {
        log<level::WARNING>("No device inventory found");
        itemUpdaterUtils->cleanupImageUploadDir(imagePath);
        return Status::Failed;
    }
    for (const auto& p : devicePaths)
    {
        if (isCompatible(p))
        {
            deviceQueue.push(p);
            if (itemUpdaterUtils->updateAllTogether())
            {
                log<level::NOTICE>("Updating all devices under",
                                   entry("device=%s", p.c_str()));
                break;
            }
        }
        else
        {
            log<level::NOTICE>("device not compatible",
                               entry("device=%s", p.c_str()));
        }
    }
    if (deviceQueue.empty())
    {
        log<level::WARNING>("No device compatible with the software");
    }
    else
    {
        progressStep = 80 / deviceQueue.size();
    }

    if (!activationProgress)
    {
        activationProgress = std::make_unique<ActivationProgress>(bus, objPath);
    }
    if (targetFilter.type == TargetFilterType::UpdateNone ||
        deviceQueue.empty())
    {
        finishActivation();
        return Status::Active;
    }
    if (doUpdate())
    {
        activationProgress->progress(10);
        return Status::Activating;
    }
    else
    {
        return Status::Failed;
    }
}

void Version::finishActivation()
{
    activationProgress->progress(100);
    if (itemUpdaterUtils->reportsTaskMessages() &&
        itemUpdaterUtils->requiresActivationCycle())
    {
        for (const auto& deviceName : updatedDevices)
        {
            logUpdateMessage(awaitToActivate, extendedVersion(), deviceName);
        }
    }
    activation(Status::Active);
    // remove file
    itemUpdaterUtils->cleanupImageUploadDir(imagePath);
}
bool Version::isCompatible(const std::string& inventoryPath)
{
    std::string deviceManufacturer;
    std::string deviceModel;
    // few other device updater like retimer, debug token does not have
    // inventory, skip compatibility check for those
    if (!itemUpdaterUtils->inventorySupported())
    {
        return true;
    }
    try
    {
        auto service =
            itemUpdaterUtils->getDbusService(inventoryPath, ASSET_IFACE);
        deviceManufacturer = getProperty<std::string>(
            service.c_str(), inventoryPath.c_str(), ASSET_IFACE, MANUFACTURER);
        deviceModel = getProperty<std::string>(
            service.c_str(), inventoryPath.c_str(), ASSET_IFACE, MODEL);
    }
    // For Retimer model is hardcoded by GpuMgr. Ignore for retimer
    // For Retimer manufacturer is not populated by GpuMgr. Ignore for retimer
    catch (const std::exception& e)
    {
        log<level::INFO>("Error while getting inventory properties",
                         entry("ERROR=%s", e.what()));
        std::cerr << e.what() << '\n';
    }

    // ignore if deviceModel is empty from GPU manager else it should match
    if (!deviceModel.empty() && deviceModel != model)
    {
        // The model shall match
        log<level::ERR>("Device model not matching",
                        entry("SYSMODEL=%s", deviceModel.c_str()),
                        entry("CFGMODEL=%s", model.c_str()));
        ;
        return false;
    }
    if (!deviceManufacturer.empty())
    {
        // If device inventory has manufacturer property, it shall match
        log<level::ERR>("Device manufacturer not matching",
                        entry("SYSMNFCTR=%s", deviceManufacturer.c_str()),
                        entry("CFGMNFCTR=%s", manufacturer.c_str()));
        ;
        return deviceManufacturer == manufacturer;
    }
    return true;
}

std::string Version::getUpdateService(const std::string& inventoryPath)
{
    return itemUpdaterUtils->getUpdateServiceWithArgs(
        inventoryPath, imagePath, extendedVersion(), targetFilter);
}

void Version::createLog(const std::string& messageID,
                        std::map<std::string, std::string>& addData,
                        Level& level)
{
    static constexpr auto logObjPath = "/xyz/openbmc_project/logging";
    static constexpr auto logInterface = "xyz.openbmc_project.Logging.Create";
    static constexpr auto service = "xyz.openbmc_project.Logging";
    try
    {
        auto severity = LoggingServer::convertForMessage(level);
        auto method =
            bus.new_method_call(service, logObjPath, logInterface, "Create");
        method.append(messageID, severity, addData);
        bus.call_noreply(method);
    }
    catch (const std::exception& e)
    {
        std::cerr
            << "Failed to create D-Bus log entry for message registry, ERROR="
            << e.what() << "\n";
    }
}

bool Version::reportsDeviceMessages(const std::string& inventoryPath) const
{
    return itemUpdaterUtils->reportsTaskMessages() &&
           itemUpdaterUtils->deviceWillBeUpdated(inventoryPath, targetFilter);
}

void Version::logUpdateMessage(const std::string& messageID,
                               const std::string& arg1, const std::string& arg2)
{
    std::map<std::string, std::string> addData;
    addData["REDFISH_MESSAGE_ID"] = messageID;
    addData["REDFISH_MESSAGE_ARGS"] = (arg1 + "," + arg2);
    addData["namespace"] = "FWUpdate";
    Level level = Level::Informational;
    createLog(messageID, addData, level);
}

void Version::logTransferFailed(const std::string& compName,
                                [[maybe_unused]] const std::string& compVersion)
{
    std::map<std::string, std::string> addData;
#ifdef DEBUG_TOKEN_SUPPORT
    if (compName == DEBUG_TOKEN_ERASE_NAME)
    {
        addData["REDFISH_MESSAGE_ID"] = debugTokenEraseFailed;
        addData["REDFISH_MESSAGE_ARGS"] = (compName + "," + "InternalError");
        // use separate container for fwupdate message registry
        addData["namespace"] = "FWUpdate";
        Level level = Level::Informational;
        createLog(debugTokenEraseFailed, addData, level);
    }
    else
#endif
    {
        addData["REDFISH_MESSAGE_ID"] = transferFailed;
        addData["REDFISH_MESSAGE_ARGS"] = (compVersion + "," + compName);
        // use separate container for fwupdate message registry
        addData["namespace"] = "FWUpdate";
        Level level = Level::Critical;
        createLog(transferFailed, addData, level);
    }
    return;
}
} // namespace updater
} // namespace software
} // namespace nvidia
