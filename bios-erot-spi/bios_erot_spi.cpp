// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// All rights reserved.

#include "constants.hpp"
#include "dbusutils.hpp"
#include "handler.hpp"
#include "instance_id.hpp"
#include "socket_handler.hpp"
#include "socket_manager.hpp"
#include "types.hpp"

#include <endian.h>
#include <sys/socket.h>
#include <systemd/sd-bus.h>

#include <com/nvidia/Async/Set/server.hpp>
#include <com/nvidia/Async/Status/server.hpp>
#include <com/nvidia/Async/Value/server.hpp>
#include <com/nvidia/ImageCopy/server.hpp>
#include <com/nvidia/ImageCopyPolicy/server.hpp>
#include <com/nvidia/ImageCopyState/server.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/server.hpp>
#include <sdbusplus/server/interface.hpp>
#include <sdbusplus/server/manager.hpp>
#include <sdbusplus/timer.hpp>
#include <sdbusplus/vtable.hpp>
#include <sdeventplus/event.hpp>
#include <xyz/openbmc_project/Common/Progress/server.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace
{

using ProgressInterface = sdbusplus::server::object_t<
    sdbusplus::server::xyz::openbmc_project::common::Progress>;
using ImageCopyServer = sdbusplus::server::com::nvidia::ImageCopy;
using ImageCopyPolicyServer = sdbusplus::server::com::nvidia::ImageCopyPolicy;
using ImageCopyStateServer = sdbusplus::server::com::nvidia::ImageCopyState;
using ImageCopyPolicyState = ImageCopyPolicyServer::ImageCopyPolicyState;
using ImageCopyProviderInterface =
    sdbusplus::server::object_t<ImageCopyServer, ImageCopyStateServer,
                                ImageCopyPolicyServer>;
using ImageCopyStateStatus = ImageCopyStateServer::Status;
using AsyncStatusInterface =
    sdbusplus::server::object_t<sdbusplus::com::nvidia::Async::server::Status>;
using AsyncValueInterface =
    sdbusplus::server::object_t<sdbusplus::com::nvidia::Async::server::Value>;
using AsyncOperationStatus =
    sdbusplus::common::com::nvidia::async::Status::AsyncOperationStatus;
using AsyncOperationValue = std::tuple<uint16_t, std::string>;

constexpr auto serviceName = "com.Nvidia.BiosEroTSpi";
constexpr auto objectManagerPath = "/xyz/openbmc_project/bios";
constexpr auto clearNVRAMPath = "/xyz/openbmc_project/bios/clear_nvram";
constexpr auto clearNVRAMInterface = "com.nvidia.BIOS.ClearNVRAM";
constexpr auto clearProgressPath =
    "/xyz/openbmc_project/status/BIOS_ClearNVRAM";
constexpr auto asyncOperationPath = "/xyz/openbmc_project/bios/async_operation";
constexpr auto inventoryRootPath = "/xyz/openbmc_project/inventory";
constexpr auto chassisInventoryPath =
    "/xyz/openbmc_project/inventory/system/chassis/";
constexpr auto entityManagerService = "xyz.openbmc_project.EntityManager";
constexpr auto configInterface =
    "xyz.openbmc_project.Configuration.BIOSClearNVRAM";

constexpr uint8_t spiRegionCommand = 0x0E;
constexpr uint8_t commitImageCommand = 0x09;
constexpr uint8_t queryAction = 0x01;
constexpr uint8_t clearAction = 0x02;
constexpr uint8_t commitImageAction = 0x04;
constexpr uint8_t immediateClearMode = 0x01;
// ERoT ignores Param#1 for Query. Preserve the hardware-validated value.
constexpr uint8_t ignoredQueryParameter = 0x01;
constexpr uint8_t completionSuccess = 0x00;
constexpr uint8_t copySuccess = 0x01;
constexpr uint8_t copySent = 0x02;
constexpr uint8_t querySuccess = 0x01;
constexpr uint8_t queryInProgress = 0x03;
constexpr size_t spiResponseSize = 2;
constexpr size_t commitImageResponseSize = 1;
constexpr size_t maxProgressHistory = 3;
constexpr size_t maxAsyncResultHistory = 3;
constexpr std::size_t maxImageCopyNotTriggeredQueries = 5;
constexpr auto initialRequestDelay = std::chrono::milliseconds(10);
constexpr auto statusQueryInterval = std::chrono::seconds(1);
constexpr auto backgroundRefreshInterval = std::chrono::seconds(30);
constexpr auto clearNVRAMStatusTimeout = std::chrono::seconds(30);
// Bounds image-copy polling only while status queries fail. A reported
// non-terminal state is polled until the ERoT reports a terminal state.
// Clearing a stuck non-terminal state requires a BMC reset or an AUX
// power cycle.
constexpr auto imageCopyStateTimeout = std::chrono::minutes(5);
constexpr uint8_t queryBootStatusCommand = 0x05;
constexpr size_t bootStatusResponseSize = 9;
constexpr size_t ap0BootCompleteBit = 5;
constexpr uint8_t imageCopyStateQueryAction = 0x06;
constexpr uint8_t imageCopyPendingQueryAction = 0x07;
constexpr size_t imageCopyPendingResponseSize = 2;
constexpr uint8_t erotNoImageCopyPending = 0x01;
constexpr uint8_t maxOperationProgress = 90;
constexpr uint8_t operationProgressIncrement = 15;
constexpr uint8_t imageCopyProgressNotSupported = 0x65;
constexpr uint8_t erotImageCopyNotTriggered = 0x01;
constexpr uint8_t erotImageCopyInProgress = 0x02;
constexpr uint8_t erotImageCopyComplete = 0x03;
constexpr uint8_t erotImageCopyUndefinedFailure = 0x04;
constexpr uint8_t erotImageCopyNoValidImage = 0x05;
constexpr uint8_t erotImageCopyDestinationWriteProtected = 0x06;
constexpr uint8_t erotImageCopyFailFlashAccess = 0x07;
constexpr uint8_t erotImageCopyFailedVerify = 0x08;
constexpr uint8_t imageCopyPolicyQueryAction = 0x05;
constexpr size_t imageCopyPolicyResponseSize = 2;
constexpr uint8_t imageCopyPolicyDisabled = 0x00;
constexpr uint8_t imageCopyPolicyEnabled = 0x01;
constexpr size_t imageCopyPolicySetResponseSize = 1;
constexpr auto imageCopyPolicyInterfaceName = "com.nvidia.ImageCopyPolicy";
constexpr auto imageCopyPolicyPropertyName = "ImageCopyPolicy";
constexpr auto imageCopyPolicyManual =
    "com.nvidia.ImageCopyPolicy.ImageCopyPolicyState.Manual";
constexpr auto imageCopyPolicyAutomatic =
    "com.nvidia.ImageCopyPolicy.ImageCopyPolicyState.Automatic";
constexpr uint8_t imageCopyPolicyDisabledThisBoot = 0x02;
constexpr uint8_t imageCopyPolicyEnabledThisBoot = 0x03;
constexpr uint16_t asyncOperationSuccess = 0;
constexpr uint16_t asyncOperationFailure = 1;

struct VdmCommand
{
    uint8_t code;
    std::span<const uint8_t> payload;
    size_t responseSize;
    uint8_t version = mctp_vdm::nvidiaMsgVersion;
    bool validateResponseHeader = false;
};

struct OperationConfig
{
    const char* progressPath;
    VdmCommand request;
    std::span<const uint8_t> acceptedRequestStatuses;
    uint8_t initialProgress;
    VdmCommand query;
    uint8_t completeStatus;
    uint8_t inProgressStatus;
};

enum class PollDecision
{
    continuePolling,
    stop,
};

enum class PollResult
{
    stopped,
    queryFailed,
    timedOut,
};

using PollHandler =
    std::function<PollDecision(const std::vector<uint8_t>& response)>;
using PollCompletion = std::function<void(PollResult result)>;
using PollPause = std::function<bool()>;

static bool apBootCompleteReceived(const std::vector<uint8_t>& payload)
{
    if (payload.size() < 2)
    {
        return false;
    }

    const size_t byteOffset = ap0BootCompleteBit / 8;
    const size_t statusBytes = payload.size() - 1;
    if (byteOffset >= statusBytes)
    {
        return false;
    }

    // Query Boot Status is a 64-bit value after the completion code.
    // Bit 0 is the least significant bit of the last byte.
    const uint8_t statusByte = payload[payload.size() - 1 - byteOffset];
    return ((statusByte >> (ap0BootCompleteBit % 8)) & 0x1) != 0;
}

static std::optional<std::pair<uint8_t, ImageCopyPolicyState>>
    imageCopyPolicyUpdate(std::string_view value)
{
    if (value == imageCopyPolicyManual)
    {
        return std::pair{imageCopyPolicyDisabled, ImageCopyPolicyState::Manual};
    }
    if (value == imageCopyPolicyAutomatic)
    {
        return std::pair{imageCopyPolicyEnabled,
                         ImageCopyPolicyState::Automatic};
    }
    return std::nullopt;
}

static std::optional<ImageCopyPolicyState>
    imageCopyPolicyFromStatus(uint8_t status)
{
    switch (status)
    {
        case imageCopyPolicyDisabled:
        case imageCopyPolicyDisabledThisBoot:
            return ImageCopyPolicyState::Manual;
        case imageCopyPolicyEnabled:
        case imageCopyPolicyEnabledThisBoot:
            return ImageCopyPolicyState::Automatic;
        default:
            break;
    }
    return std::nullopt;
}

class BiosEroTSpi
{
    class ImageCopyProvider;

  public:
    /**
     * @brief Construct a BIOS NVRAM clear provider.
     *
     * @param bus D-Bus connection used to publish the provider and progress.
     * @param event Event loop used by operation timers and MCTP requests.
     * @param requestHandler NVIDIA VDM request handler.
     * @param socketHandler Kernel MCTP socket handler.
     * @param instanceIdManager NVIDIA VDM instance ID manager.
     * @param eid MCTP endpoint ID of the SBIOS ERoT.
     */
    BiosEroTSpi(sdbusplus::bus_t& bus, sdeventplus::Event& event,
                mctp_vdm::requester::Handler& requestHandler,
                mctp_socket::Handler& socketHandler,
                mctp_vdm::InstanceIdMgr& instanceIdManager, uint8_t eid,
                const std::string& target) :
        bus(bus), clearInterface(bus, clearNVRAMPath, clearNVRAMInterface,
                                 clearNVRAMVtable, this),
        requestHandler(requestHandler), socketHandler(socketHandler),
        instanceIdManager(instanceIdManager), eid(eid), imageCopyTarget(target),
        operationTimer(event.get()), imageCopyStateTimer(event.get()),
        backgroundRefreshTimer(event.get())
    {
        socketHandler.registerMctpEndpoint(eid, SOCK_DGRAM, 0, {});
        clearInterface.emit_added();
        if (!target.empty())
        {
            const std::string chassisPath =
                std::string(chassisInventoryPath) + target;
            imageCopyProvider =
                std::make_unique<ImageCopyProvider>(bus, *this, target);
            imageCopyProvider->emit_object_added();
            imageCopyPolicySet =
                std::make_unique<ImageCopyPolicySet>(bus, chassisPath, *this);
            monitorImageCopyBackground();
        }
        lg2::info("Created BIOS ERoT SPI provider", "EID", eid);
    }

    BiosEroTSpi(const BiosEroTSpi&) = delete;
    BiosEroTSpi& operator=(const BiosEroTSpi&) = delete;

    /**
     * @brief Start a clear and defer the D-Bus reply until it completes.
     */
    static int dispatchClear(sd_bus_message* message, void* userdata,
                             sd_bus_error* error);

  private:
    using OperationCompletion = std::function<void(bool)>;

    static const sdbusplus::vtable_t clearNVRAMVtable[];

    enum class Operation
    {
        clear,
        commitImage
    };

    enum class ClientRequestKind
    {
        clear,
        commitImage,
        policyWrite
    };

    struct AsyncOperationResult;

    struct ClearRequest
    {
        OperationCompletion completion;
    };

    struct CommitImageRequest
    {
        std::vector<sdbusplus::object_path> targets;
    };

    struct PolicyWriteRequest
    {
        uint8_t action = 0;
        ImageCopyPolicyState policy = ImageCopyPolicyState::Manual;
        std::shared_ptr<AsyncOperationResult>* result = nullptr;
    };

    using ClientRequest =
        std::variant<ClearRequest, CommitImageRequest, PolicyWriteRequest>;

    struct AsyncOperationResult
    {
        AsyncOperationResult(sdbusplus::bus_t& bus, std::string pathIn) :
            path(std::move(pathIn)), status(bus, path.c_str()),
            value(bus, path.c_str())
        {}

        std::string path;
        AsyncStatusInterface status;
        AsyncValueInterface value;
    };

    /**
     * @brief Describe each operation's commands and response format.
     *
     * Payloads have static storage so their spans remain valid across
     * coroutine suspension.
     */
    static const OperationConfig& getOperationConfig(Operation operation)
    {
        static constexpr std::array<uint8_t, 3> clearPayload{
            clearAction, immediateClearMode, 0};
        static constexpr std::array<uint8_t, 3> clearQueryPayload{
            queryAction, ignoredQueryParameter, 0};
        static constexpr std::array<uint8_t, 2> clearAcceptedStatuses{
            copySuccess, copySent};
        static constexpr std::array<uint8_t, 1> commitImagePayload{
            commitImageAction};
        static constexpr OperationConfig clearConfig{
            .progressPath = clearProgressPath,
            .request = {.code = spiRegionCommand,
                        .payload = clearPayload,
                        .responseSize = spiResponseSize},
            .acceptedRequestStatuses = clearAcceptedStatuses,
            .initialProgress = 30,
            .query = {.code = spiRegionCommand,
                      .payload = clearQueryPayload,
                      .responseSize = spiResponseSize},
            .completeStatus = querySuccess,
            .inProgressStatus = queryInProgress,
        };
        static constexpr OperationConfig commitImageConfig{
            .progressPath = "",
            .request = {.code = commitImageCommand,
                        .payload = commitImagePayload,
                        .responseSize = commitImageResponseSize},
            .acceptedRequestStatuses = {},
            .initialProgress = 0,
            .query = {},
            .completeStatus = 0,
            .inProgressStatus = 0,
        };

        switch (operation)
        {
            case Operation::clear:
                return clearConfig;
            case Operation::commitImage:
                return commitImageConfig;
        }
        throw std::invalid_argument("Unsupported SBIOS ERoT operation");
    }

    class ImageCopyProvider : public ImageCopyProviderInterface
    {
      public:
        ImageCopyProvider(sdbusplus::bus_t& bus, BiosEroTSpi& providerBackend,
                          const std::string& target) :
            ImageCopyProviderInterface(
                bus, (std::string(chassisInventoryPath) + target).c_str(),
                ImageCopyProviderInterface::action::defer_emit),
            providerBackend(providerBackend)
        {
            ImageCopyServer::imageCopyRequestStatus(
                ImageCopyServer::ImageCopyRequestStatus::None, true);
            ImageCopyServer::errorCode(ImageCopyServer::ErrorCode::None, true);
            ImageCopyStateServer::status(
                ImageCopyStateStatus::ImageCopyNotTriggered, true);
            ImageCopyStateServer::progress(imageCopyProgressNotSupported, true);
            ImageCopyPolicyServer::imageCopyPolicy(ImageCopyPolicyState::Manual,
                                                   true);
        }

        void requestImageCopy(
            std::vector<sdbusplus::object_path> objectPaths) override
        {
            providerBackend.requestImageCopy(std::move(objectPaths));
        }

        void processing()
        {
            ImageCopyServer::errorCode(ImageCopyServer::ErrorCode::None);
            ImageCopyServer::imageCopyRequestStatus(
                ImageCopyServer::ImageCopyRequestStatus::Processing);
        }

        void reject(ImageCopyServer::ErrorCode error)
        {
            ImageCopyServer::errorCode(error);
            ImageCopyServer::imageCopyRequestStatus(
                ImageCopyServer::ImageCopyRequestStatus::Rejected);
        }

        bool isProcessing() const
        {
            return ImageCopyServer::imageCopyRequestStatus() ==
                   ImageCopyServer::ImageCopyRequestStatus::Processing;
        }

        bool isCopyInProgress() const
        {
            return ImageCopyStateServer::status() ==
                   ImageCopyStateStatus::InProgress;
        }

        void complete(bool accepted, ImageCopyServer::ErrorCode error)
        {
            ImageCopyServer::errorCode(error);
            ImageCopyServer::imageCopyRequestStatus(
                accepted ? ImageCopyServer::ImageCopyRequestStatus::Accepted
                         : ImageCopyServer::ImageCopyRequestStatus::Rejected);
        }

        void updateCopyState(ImageCopyStateStatus status, uint8_t progress)
        {
            ImageCopyStateServer::status(status);
            ImageCopyStateServer::progress(progress);
        }

        void setImageCopyPolicy(ImageCopyPolicyState policy)
        {
            if (reportedPolicy == policy)
            {
                return;
            }
            ImageCopyPolicyServer::imageCopyPolicy(policy);
            reportedPolicy = policy;
        }

      private:
        BiosEroTSpi& providerBackend;
        std::optional<ImageCopyPolicyState> reportedPolicy;
    };

    using ImageCopyPolicySetValue = std::variant<
        bool, uint8_t, uint16_t, int16_t, uint32_t, int32_t, uint64_t, int64_t,
        double, std::string, std::vector<uint8_t>, std::tuple<bool, uint32_t>,
        std::vector<std::tuple<std::string, uint32_t>>,
        std::vector<
            std::tuple<std::string, std::variant<bool, uint32_t, double,
                                                 std::vector<uint8_t>>>>>;

    class ImageCopyPolicySet : public sdbusplus::server::com::nvidia::async::Set
    {
      public:
        ImageCopyPolicySet(sdbusplus::bus_t& bus, const std::string& path,
                           BiosEroTSpi& providerBackend) :
            sdbusplus::server::com::nvidia::async::Set(bus, path.c_str()),
            providerBackend(providerBackend)
        {}

        sdbusplus::object_path set(std::string interface, std::string property,
                                   ImageCopyPolicySetValue value) override;

      private:
        BiosEroTSpi& providerBackend;
    };

    sdbusplus::object_path updateImageCopyPolicy(std::string interface,
                                                 std::string property,
                                                 ImageCopyPolicySetValue value)
    {
        if (interface != imageCopyPolicyInterfaceName ||
            property != imageCopyPolicyPropertyName)
        {
            throw sdbusplus::xyz::openbmc_project::Common::Error::
                InvalidArgument();
        }
        const auto* requested = std::get_if<std::string>(&value);
        const auto update =
            requested ? imageCopyPolicyUpdate(*requested) : std::nullopt;
        if (!update)
        {
            throw sdbusplus::xyz::openbmc_project::Common::Error::
                InvalidArgument();
        }
        std::shared_ptr<AsyncOperationResult> result;
        startOperation(
            PolicyWriteRequest{update->first, update->second, &result});
        return {result->path};
    }

    std::string expectedImageCopyPath() const
    {
        constexpr std::string_view erotPrefix = "ERoT_";
        if (!imageCopyTarget.starts_with(erotPrefix))
        {
            return {};
        }
        return "/xyz/openbmc_project/software/FW_" +
               imageCopyTarget.substr(erotPrefix.size());
    }

    bool validateImageCopyTargets(
        const std::vector<sdbusplus::object_path>& objectPaths) const
    {
        if (objectPaths.empty())
        {
            return true;
        }
        const std::string expected = expectedImageCopyPath();
        if (expected.empty())
        {
            return false;
        }
        return std::all_of(
            objectPaths.begin(), objectPaths.end(),
            [&expected](const auto& path) { return path.str == expected; });
    }

    bool hasExclusiveWork() const
    {
        return clientRequestBusy || operationActive || imageCopyStatePolling ||
               imageCopyPolicyUpdateRunning || imageCopyRequestAccepted ||
               backgroundQueryActive ||
               (imageCopyProvider && (imageCopyProvider->isProcessing() ||
                                      imageCopyProvider->isCopyInProgress()));
    }

    /**
     * @brief Return whether the 30-second refresh must not send VDM.
     *
     * A client request owns the ERoT until clientRequestBusy clears. An
     * in-progress copy stays visible through ImageCopyState and does not
     * pause this refresh.
     */
    bool backgroundRefreshPaused() const
    {
        return clientRequestBusy || operationActive || imageCopyStatePolling ||
               imageCopyPolicyUpdateRunning || imageCopyRequestAccepted;
    }

    void releaseClientRequest()
    {
        clientRequestBusy = false;
    }

    /**
     * @brief Preserve CommitImage's existing busy rejection.
     *
     * An active copy is reported through ErrorCode. Every other busy
     * condition, including a policy write, is Unavailable.
     */
    void rejectExclusiveRequest(const ClientRequest& request)
    {
        if (std::holds_alternative<CommitImageRequest>(request) &&
            imageCopyProvider && !imageCopyProvider->isProcessing() &&
            (operationActive || imageCopyRequestAccepted ||
             imageCopyStatePolling || imageCopyProvider->isCopyInProgress()))
        {
            imageCopyProvider->reject(
                ImageCopyServer::ErrorCode::ImageCopyInProgress);
            return;
        }
        throw sdbusplus::xyz::openbmc_project::Common::Error::Unavailable();
    }

    void requestClearNVRAM(OperationCompletion completion)
    {
        auto wrapped = [this,
                        completion = std::move(completion)](bool success) {
            releaseClientRequest();
            if (completion)
            {
                completion(success);
            }
        };
        executeOperation(Operation::clear, std::move(wrapped));
    }

    void requestCommitImage(std::vector<sdbusplus::object_path> objectPaths)
    {
        if (!validateImageCopyTargets(objectPaths))
        {
            releaseClientRequest();
            imageCopyProvider->reject(
                ImageCopyServer::ErrorCode::IncompleteComponentSet);
            return;
        }

        auto result = createAsyncOperationResult();
        imageCopyProvider->processing();
        requestImageCopyAfterBootCheck(result);
    }

    void requestPolicyWrite(uint8_t action, ImageCopyPolicyState policy,
                            std::shared_ptr<AsyncOperationResult>* result)
    {
        *result = createAsyncOperationResult();
        imageCopyPolicyUpdateRunning = true;
        applyImageCopyPolicy(action, policy, *result);
    }

    /**
     * @brief Accept one client request when the ERoT path is idle.
     *
     * ClearNVRAM, CommitImage, and policy write share this gate. The VDM
     * sequence of the selected request is unchanged after the gate.
     */
    void startOperation(ClientRequest request)
    {
        if (hasExclusiveWork())
        {
            rejectExclusiveRequest(request);
            return;
        }

        clientRequestBusy = true;
        try
        {
            switch (clientRequestKind(request))
            {
                case ClientRequestKind::clear:
                    requestClearNVRAM(
                        std::move(std::get<ClearRequest>(request).completion));
                    break;
                case ClientRequestKind::commitImage:
                    requestCommitImage(std::move(
                        std::get<CommitImageRequest>(request).targets));
                    break;
                case ClientRequestKind::policyWrite:
                {
                    auto& policy = std::get<PolicyWriteRequest>(request);
                    requestPolicyWrite(policy.action, policy.policy,
                                       policy.result);
                    break;
                }
            }
        }
        catch (...)
        {
            releaseClientRequest();
            throw;
        }
    }

    static ClientRequestKind clientRequestKind(const ClientRequest& request)
    {
        switch (request.index())
        {
            case 0:
                return ClientRequestKind::clear;
            case 1:
                return ClientRequestKind::commitImage;
            default:
                return ClientRequestKind::policyWrite;
        }
    }

    std::shared_ptr<AsyncOperationResult> createAsyncOperationResult()
    {
        if (asyncResultHistory.size() >= maxAsyncResultHistory)
        {
            asyncResultHistory.pop_front();
        }

        const std::string path = std::string(asyncOperationPath) + "/" +
                                 std::to_string(asyncOperationIndex++);
        auto result = std::make_shared<AsyncOperationResult>(bus, path);
        result->status.status(AsyncOperationStatus::InProgress);
        asyncResultHistory.push_back(result);
        return result;
    }

    void requestImageCopy(std::vector<sdbusplus::object_path> objectPaths)
    {
        startOperation(CommitImageRequest{std::move(objectPaths)});
    }

    void finishImageCopyRequest(
        const std::shared_ptr<AsyncOperationResult>& result, bool accepted,
        ImageCopyServer::ErrorCode error = ImageCopyServer::ErrorCode::None)
    {
        imageCopyProvider->complete(accepted, error);
        result->value.value(AsyncOperationValue{
            accepted ? asyncOperationSuccess : asyncOperationFailure,
            accepted ? "Success" : "InternalFailure"});
        result->status.status(accepted ? AsyncOperationStatus::Success
                                       : AsyncOperationStatus::InternalFailure);
    }

    /**
     * @brief Send one configured VDM request and optionally poll it.
     *
     * ClearNVRAM uses the request and its status poll. CommitImage uses
     * only the request; its copy-status poll stays outside this function.
     */
    void executeOperation(Operation operation, OperationCompletion completion)
    {
        if (operationActive ||
            (operation == Operation::clear && imageCopyStatePolling))
        {
            lg2::error("SBIOS ERoT operation unavailable. EID={EID}, busy=true",
                       "EID", eid);
            throw sdbusplus::xyz::openbmc_project::Common::Error::Unavailable();
        }

        const auto& config = getOperationConfig(operation);
        activeProgress = nullptr;
        if (config.progressPath[0] != '\0')
        {
            if (progressHistory.size() >= maxProgressHistory)
            {
                progressHistory.pop_front();
            }

            const std::string path = std::string(config.progressPath) + "_" +
                                     std::to_string(operationIndex++);
            auto progress =
                std::make_unique<ProgressInterface>(bus, path.c_str());
            progress->startTime(nowMicroseconds());
            progress->status(ProgressInterface::OperationStatus::InProgress);
            progress->progress(0);
            activeProgress = progress.get();
            progressHistory.push_back(std::move(progress));
        }

        currentProgress = 0;
        operationCompletion = std::move(completion);
        operationActive = true;
        try
        {
            runOperation(operation);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to start SBIOS ERoT operation: {ERROR}", "ERROR",
                       e.what());
            finishOperation(false);
        }
        catch (...)
        {
            lg2::error(
                "Failed to start SBIOS ERoT operation: unknown exception");
            finishOperation(false);
        }
    }

    /**
     * @brief Get the current wall-clock time in microseconds.
     *
     * @return Microseconds elapsed since the Unix epoch.
     */
    static uint64_t nowMicroseconds()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    /**
     * @brief Get the progress object for the active operation.
     *
     * @return Active progress object, or nullptr when history is empty.
     */
    ProgressInterface* currentProgressObject()
    {
        return activeProgress;
    }

    /**
     * @brief Validate an ERoT response and extract its operation status.
     *
     * @param response Response returned by the MCTP requester.
     * @param responseLength Length of the returned response.
     * @param command Expected response payload size and header policy.
     * @return Response payload, or nullopt for an invalid response.
     */
    static std::optional<std::vector<uint8_t>>
        parseResponse(const mctp_vdm::Message* response, size_t responseLength,
                      const VdmCommand& command)
    {
        if (response == nullptr)
        {
            lg2::error("BIOS ERoT VDM response is missing");
            return std::nullopt;
        }
        if (responseLength != command.responseSize)
        {
            lg2::error(
                "Unexpected BIOS ERoT VDM response length={LENGTH}, expected={EXPECTED}",
                "LENGTH", responseLength, "EXPECTED", command.responseSize);
            return std::nullopt;
        }
        if (command.validateResponseHeader &&
            (be32toh(response->hdr.iana) != mctp_vdm::nvidiaIANA ||
             response->hdr.msgVersion != command.version))
        {
            lg2::error("Unexpected BIOS ERoT VDM response header", "IANA",
                       be32toh(response->hdr.iana), "VERSION",
                       response->hdr.msgVersion, "EXPECTED", command.version);
            return std::nullopt;
        }
        if (response->payload[0] != completionSuccess)
        {
            lg2::error("BIOS ERoT VDM completion code={CODE}", "CODE",
                       response->payload[0]);
            return std::nullopt;
        }
        return std::vector<uint8_t>(response->payload,
                                    response->payload + responseLength);
    }

    /**
     * @brief Eager, self-destroying coroutine for one ERoT operation.
     */
    struct OperationCoroutine
    {
        struct promise_type
        {
            OperationCoroutine get_return_object() noexcept
            {
                return {};
            }

            std::suspend_never initial_suspend() const noexcept
            {
                return {};
            }

            std::suspend_never final_suspend() const noexcept
            {
                return {};
            }

            void return_void() const noexcept
            {}

            [[noreturn]] void unhandled_exception() const noexcept
            {
                std::terminate();
            }
        };
    };

    /**
     * @brief One-shot timer that resumes one suspended coroutine.
     */
    class CoroutineTimer
    {
      public:
        explicit CoroutineTimer(sd_event* event) :
            timer(event, [this]() { resume(); })
        {}

        void suspend(std::coroutine_handle<> handle,
                     std::chrono::microseconds delay)
        {
            if (sleeper)
            {
                throw std::logic_error(
                    "BIOS ClearNVRAM timer already has a waiter");
            }
            timer.start(delay, false);
            sleeper = handle;
        }

        void clearWaiter() noexcept
        {
            sleeper = {};
        }

        bool isRunning() const
        {
            return timer.isRunning();
        }

        int stop()
        {
            return timer.stop();
        }

      private:
        void resume()
        {
            if (auto handle = std::exchange(sleeper, {}))
            {
                handle.resume();
            }
        }

        sdbusplus::Timer timer;
        std::coroutine_handle<> sleeper;
    };

    /**
     * @brief Awaitable backed by the class-owned one-shot operation timer.
     */
    struct Sleep
    {
        template <typename Rep, typename Period>
        Sleep(CoroutineTimer& timer, std::chrono::duration<Rep, Period> delay) :
            timer(timer),
            delay(std::chrono::duration_cast<std::chrono::microseconds>(delay))
        {}

        bool await_ready() const noexcept
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> handle)
        {
            timer.suspend(handle, delay);
        }

        void await_resume() const noexcept
        {}

        CoroutineTimer& timer;
        std::chrono::microseconds delay;
    };

    /**
     * @brief Awaitable for one SBIOS ERoT VDM command.
     */
    struct ErotCommand
    {
        ErotCommand(BiosEroTSpi& self, VdmCommand command) :
            self(self), command(command),
            activationRc(self.socketHandler.activateSockets({self.eid})),
            inner(self.requestHandler, self.eid, request, &response,
                  &responseLength)
        {
            if (activationRc < 0)
            {
                lg2::error(
                    "Failed to activate MCTP socket for EID={EID}, RC={RC}",
                    "EID", self.eid, "RC", activationRc);
                return;
            }

            request.resize(sizeof(mctp_vdm::MsgHeader) +
                           command.payload.size());
            auto* requestMessage =
                reinterpret_cast<mctp_vdm::Message*>(request.data());
            requestMessage->hdr.iana = htobe32(mctp_vdm::nvidiaIANA);
            requestMessage->hdr.request = 1;
            requestMessage->hdr.instanceId =
                self.instanceIdManager.getInstanceId(self.eid);
            requestMessage->hdr.msgType = mctp_vdm::nvidiaMsgType;
            requestMessage->hdr.commandCode = command.code;
            requestMessage->hdr.msgVersion = command.version;
            std::copy(command.payload.begin(), command.payload.end(),
                      request.begin() + sizeof(mctp_vdm::MsgHeader));
        }

        ErotCommand(const ErotCommand&) = delete;
        ErotCommand& operator=(const ErotCommand&) = delete;
        ErotCommand(ErotCommand&&) = delete;
        ErotCommand& operator=(ErotCommand&&) = delete;

        bool await_ready() noexcept
        {
            return activationRc < 0 || inner.await_ready();
        }

        bool await_suspend(std::coroutine_handle<> handle) noexcept
        {
            return inner.await_suspend(handle);
        }

        std::optional<std::vector<uint8_t>> await_resume()
        {
            self.lastCommandAnswered = false;
            if (activationRc < 0)
            {
                return std::nullopt;
            }

            const auto rc = inner.await_resume();
            if (rc != 0)
            {
                lg2::error(
                    "SBIOS ERoT VDM command failed. EID={EID}, COMMAND={COMMAND}, RC={RC}",
                    "EID", self.eid, "COMMAND", command.code, "RC", rc);
                return std::nullopt;
            }
            self.lastCommandAnswered = response != nullptr;
            return BiosEroTSpi::parseResponse(response, responseLength,
                                              command);
        }

      private:
        BiosEroTSpi& self;
        VdmCommand command;
        int activationRc;
        mctp::Request request;
        const mctp_vdm::Message* response = nullptr;
        size_t responseLength = 0;
        mctp_vdm::requester::SendRecvMctpVdmMsg inner;
    };

    OperationCoroutine
        applyImageCopyPolicy(uint8_t action, ImageCopyPolicyState policy,
                             std::shared_ptr<AsyncOperationResult> result)
    {
        bool success = false;
        try
        {
            const std::array<uint8_t, 1> payload{action};
            const VdmCommand command{
                .code = commitImageCommand,
                .payload = payload,
                .responseSize = imageCopyPolicySetResponseSize,
            };
            const auto response = co_await ErotCommand{*this, command};
            success = response.has_value();
            if (success)
            {
                imageCopyProvider->setImageCopyPolicy(policy);
            }
            else
            {
                lg2::error(
                    "SBIOS ERoT image copy policy update failed. EID={EID}, ACTION={ACTION}",
                    "EID", eid, "ACTION", action);
            }
        }
        catch (const std::exception& e)
        {
            lg2::error("SBIOS ERoT image copy policy update failed: {ERROR}",
                       "ERROR", e.what());
        }
        catch (...)
        {
            lg2::error(
                "SBIOS ERoT image copy policy update failed: unknown exception");
        }

        result->value.value(AsyncOperationValue{
            success ? asyncOperationSuccess : asyncOperationFailure,
            success ? "Success" : "WriteFailure"});
        result->status.status(success ? AsyncOperationStatus::Success
                                      : AsyncOperationStatus::WriteFailure);
        imageCopyPolicyUpdateRunning = false;
        releaseClientRequest();
    }

    /**
     * @brief Check that the ERoT can accept CommitImage, then send it.
     *
     * The Automatic policy and a missing AP boot complete reject the request.
     * A failed check query does not. The initiate request is rejected as soon
     * as the ERoT does not accept it.
     */
    OperationCoroutine requestImageCopyAfterBootCheck(
        std::shared_ptr<AsyncOperationResult> result)
    {
        try
        {
            static constexpr std::array<uint8_t, 1> policyPayload{
                imageCopyPolicyQueryAction};
            static constexpr VdmCommand policyQuery{
                .code = commitImageCommand,
                .payload = policyPayload,
                .responseSize = imageCopyPolicyResponseSize,
            };
            const auto policy = co_await ErotCommand{*this, policyQuery};
            const auto copyPolicy =
                (policy && policy->size() >= 2)
                    ? imageCopyPolicyFromStatus(policy->at(1))
                    : std::nullopt;
            if (copyPolicy)
            {
                imageCopyProvider->setImageCopyPolicy(*copyPolicy);
            }
            // Initiate is a no-op unless background copy is disabled. Report
            // what an NSM RoT returns with the automatic policy: the copy is
            // either running or already completed by the RoT itself.
            if (imageCopyProvider->imageCopyPolicy() ==
                ImageCopyPolicyState::Automatic)
            {
                static constexpr std::array<uint8_t, 1> progressPayload{
                    imageCopyStateQueryAction};
                static constexpr VdmCommand progressQuery{
                    .code = commitImageCommand,
                    .payload = progressPayload,
                    .responseSize = 3,
                    .version = 0x02,
                };
                const auto progress =
                    co_await ErotCommand{*this, progressQuery};
                const bool copying =
                    progress ? progress->at(1) == erotImageCopyInProgress
                             : imageCopyProvider->isCopyInProgress();
                lg2::error(
                    "SBIOS ERoT automatic background copy is enabled. EID={EID}, COPYING={COPYING}",
                    "EID", eid, "COPYING", copying);
                rejectImageCopyRequest(
                    result,
                    copying ? ImageCopyServer::ErrorCode::ImageCopyInProgress
                            : ImageCopyServer::ErrorCode::ImageCopyCompleted);
                co_return;
            }

            static constexpr VdmCommand bootStatusQuery{
                .code = queryBootStatusCommand,
                .payload = {},
                .responseSize = bootStatusResponseSize,
            };
            auto response = co_await ErotCommand{*this, bootStatusQuery};
            if (response && !apBootCompleteReceived(*response))
            {
                lg2::error(
                    "SBIOS ERoT has not received AP boot complete. EID={EID}",
                    "EID", eid);
                rejectImageCopyRequest(
                    result, ImageCopyServer::ErrorCode::NoBootComplete);
                co_return;
            }
            if (!response)
            {
                lg2::warning(
                    "SBIOS ERoT boot status query failed. EID={EID}. Continuing CommitImage",
                    "EID", eid);
            }

            executeOperation(Operation::commitImage, [this,
                                                      result](bool success) {
                if (!success)
                {
                    rejectImageCopyRequest(
                        result, lastCommandAnswered
                                    ? ImageCopyServer::ErrorCode::None
                                    : ImageCopyServer::ErrorCode::TimedOut);
                    return;
                }
                try
                {
                    finishImageCopyRequest(result, true);
                    startImageCopyStatePolling();
                }
                catch (...)
                {
                    lg2::error(
                        "Failed to start SBIOS ERoT image copy polling. EID={EID}",
                        "EID", eid);
                    imageCopyRequestAccepted = false;
                    imageCopyStatePolling = false;
                    releaseClientRequest();
                }
            });
        }
        catch (...)
        {
            rejectImageCopyRequest(result, ImageCopyServer::ErrorCode::None);
        }
    }

    void rejectImageCopyRequest(
        const std::shared_ptr<AsyncOperationResult>& result,
        ImageCopyServer::ErrorCode error)
    {
        releaseClientRequest();
        finishImageCopyRequest(result, false, error);
    }

    OperationCoroutine
        pollStatus(CoroutineTimer& timer, const VdmCommand& query,
                   std::chrono::steady_clock::duration timeout,
                   std::string_view operationName, PollHandler handler,
                   PollCompletion completion, PollPause pause = {},
                   bool timeoutOnQueryFailure = false)
    {
        std::size_t queryCount = 0;
        bool lastQueryFailed = false;
        const auto started = std::chrono::steady_clock::now();
        auto lastResponse = started;
        const auto deadline = started + timeout;
        PollResult result = PollResult::timedOut;

        auto wallClockExceeded = [&] {
            return !timeoutOnQueryFailure &&
                   std::chrono::steady_clock::now() >= deadline;
        };
        auto querySilenceExceeded = [&] {
            return timeoutOnQueryFailure &&
                   std::chrono::steady_clock::now() - lastResponse >= timeout;
        };

        try
        {
            while (!wallClockExceeded())
            {
                co_await Sleep{timer, statusQueryInterval};
                if (wallClockExceeded() || querySilenceExceeded())
                {
                    break;
                }
                if (pause && pause())
                {
                    continue;
                }

                ++queryCount;
                auto response = co_await ErotCommand{*this, query};
                if (!response)
                {
                    lastQueryFailed = true;
                    if (querySilenceExceeded())
                    {
                        break;
                    }
                    continue;
                }

                lastQueryFailed = false;
                lastResponse = std::chrono::steady_clock::now();
                if (handler(*response) == PollDecision::stop)
                {
                    result = PollResult::stopped;
                    break;
                }
            }
            if (result == PollResult::timedOut)
            {
                if (lastQueryFailed)
                {
                    result = PollResult::queryFailed;
                }
                lg2::error(
                    "SBIOS ERoT {OPERATION} status query timed out after {ATTEMPTS} attempts",
                    "OPERATION", operationName, "ATTEMPTS", queryCount);
            }
        }
        catch (const std::exception& e)
        {
            lg2::error(
                "Failed to monitor SBIOS ERoT {OPERATION} status: {ERROR}",
                "OPERATION", operationName, "ERROR", e.what());
            throw;
        }
        catch (...)
        {
            lg2::error(
                "Failed to monitor SBIOS ERoT {OPERATION} status: unknown exception",
                "OPERATION", operationName);
            throw;
        }

        timer.clearWaiter();
        try
        {
            completion(result);
        }
        catch (const std::exception& e)
        {
            lg2::error(
                "Failed to complete SBIOS ERoT {OPERATION} status monitoring: {ERROR}",
                "OPERATION", operationName, "ERROR", e.what());
            throw;
        }
        catch (...)
        {
            lg2::error(
                "Failed to complete SBIOS ERoT {OPERATION} status monitoring: unknown exception",
                "OPERATION", operationName);
            throw;
        }
    }

    void startImageCopyStatePolling()
    {
        imageCopyRequestAccepted = true;
        if (imageCopyStatePolling)
        {
            return;
        }

        imageCopyNotTriggeredQueries = 0;
        imageCopyStatePolling = true;
        pollImageCopyState();
    }

    void pollImageCopyState()
    {
        static constexpr std::array<uint8_t, 1> queryPayload{
            imageCopyStateQueryAction};
        static constexpr VdmCommand query{
            .code = commitImageCommand,
            .payload = queryPayload,
            .responseSize = 3,
            .version = 0x02,
        };

        pollStatus(
            imageCopyStateTimer, query, imageCopyStateTimeout, "image copy",
            [this](const auto& response) {
                return handleImageCopyState(response);
            },
            [this](PollResult result) {
                imageCopyRequestAccepted = false;
                imageCopyStatePolling = false;
                if (result != PollResult::stopped)
                {
                    lg2::error(
                        "SBIOS ERoT image copy state monitoring timed out");
                    setImageCopyState(ImageCopyStateStatus::UndefinedFailure,
                                      imageCopyProgressNotSupported);
                }
                releaseClientRequest();
            },
            [this]() { return operationActive; }, true);
    }

    PollDecision handleImageCopyState(const std::vector<uint8_t>& response)
    {
        const uint8_t state = response.at(1);
        uint8_t progress = response.at(2);
        if (progress > imageCopyProgressNotSupported)
        {
            lg2::error("Invalid SBIOS ERoT image copy progress", "STATE", state,
                       "PROGRESS", progress);
            progress = imageCopyProgressNotSupported;
        }

        bool terminal = true;
        ImageCopyStateStatus status = ImageCopyStateStatus::UndefinedFailure;
        switch (state)
        {
            case erotImageCopyNotTriggered:
                status = ImageCopyStateStatus::ImageCopyNotTriggered;
                terminal = !imageCopyRequestAccepted ||
                           ++imageCopyNotTriggeredQueries >=
                               maxImageCopyNotTriggeredQueries;
                break;
            case erotImageCopyInProgress:
                status = ImageCopyStateStatus::InProgress;
                terminal = false;
                imageCopyNotTriggeredQueries = 0;
                break;
            case erotImageCopyComplete:
                status = ImageCopyStateStatus::Complete;
                progress = 100;
                break;
            case erotImageCopyUndefinedFailure:
                status = ImageCopyStateStatus::UndefinedFailure;
                break;
            case erotImageCopyNoValidImage:
                status = ImageCopyStateStatus::NoValidImage;
                break;
            case erotImageCopyDestinationWriteProtected:
                status = ImageCopyStateStatus::DestinationWriteProtected;
                break;
            case erotImageCopyFailFlashAccess:
                status = ImageCopyStateStatus::FailFlashAccess;
                break;
            case erotImageCopyFailedVerify:
                status = ImageCopyStateStatus::FailedVerify;
                break;
            default:
                lg2::error("Invalid SBIOS ERoT image copy state", "STATE",
                           state, "PROGRESS", progress);
                break;
        }

        setImageCopyState(status, progress);
        return terminal ? PollDecision::stop : PollDecision::continuePolling;
    }

    void setImageCopyState(ImageCopyStateStatus status, uint8_t progress)
    {
        if (imageCopyProvider)
        {
            imageCopyProvider->updateCopyState(status, progress);
        }
    }

    /**
     * @brief Update the active operation's progress.
     *
     * @param value New progress percentage.
     */
    void setProgress(uint8_t value)
    {
        currentProgress = value;
        if (auto* progress = currentProgressObject())
        {
            progress->progress(currentProgress);
        }
    }

    /**
     * @brief Run one SBIOS ERoT operation from request through polling.
     *
     * @param operation Operation to execute.
     */
    OperationCoroutine runOperation(Operation operation)
    {
        bool success = false;
        try
        {
            const auto& config = getOperationConfig(operation);
            co_await Sleep{operationTimer, initialRequestDelay};
            auto response = co_await ErotCommand{*this, config.request};
            const auto acceptedStatuses = config.acceptedRequestStatuses;
            if (response.has_value() &&
                (acceptedStatuses.empty() ||
                 std::find(acceptedStatuses.begin(), acceptedStatuses.end(),
                           response->at(1)) != acceptedStatuses.end()))
            {
                setProgress(config.initialProgress);
                if (config.query.responseSize == 0)
                {
                    success = true;
                    finishOperation(success);
                    co_return;
                }
                operationPollSucceeded = false;
                const uint8_t completeStatus = config.completeStatus;
                const uint8_t inProgressStatus = config.inProgressStatus;
                pollStatus(
                    operationTimer, config.query, clearNVRAMStatusTimeout,
                    "operation",
                    [this, completeStatus,
                     inProgressStatus](const auto& queryResponse) {
                        const uint8_t status = queryResponse.at(1);
                        if (status == completeStatus)
                        {
                            operationPollSucceeded = true;
                            return PollDecision::stop;
                        }
                        if (status != inProgressStatus)
                        {
                            lg2::error("SBIOS ERoT operation status failed",
                                       "STATUS", status);
                            return PollDecision::stop;
                        }

                        setProgress(std::min<uint8_t>(
                            maxOperationProgress,
                            static_cast<uint8_t>(currentProgress +
                                                 operationProgressIncrement)));
                        return PollDecision::continuePolling;
                    },
                    [this](PollResult result) {
                        finishOperation(result == PollResult::stopped &&
                                        operationPollSucceeded);
                    });
                co_return;
            }
            else if (response.has_value())
            {
                lg2::error("SBIOS ERoT rejected operation, command={COMMAND}",
                           "COMMAND", config.request.code);
            }
        }
        catch (const std::exception& e)
        {
            lg2::error("SBIOS ERoT operation failed: {ERROR}", "ERROR",
                       e.what());
        }
        catch (...)
        {
            lg2::error("SBIOS ERoT operation failed: unknown exception");
        }
        finishOperation(success);
    }

    /**
     * @brief Complete the active operation and publish its final status.
     *
     * @param success Whether the ERoT reported successful completion.
     */
    void finishOperation(bool success) noexcept
    {
        operationActive = false;
        operationTimer.clearWaiter();

        try
        {
            if (operationTimer.isRunning())
            {
                const auto rc = operationTimer.stop();
                if (rc)
                {
                    lg2::error(
                        "Failed to stop SBIOS ERoT operation timer. RC={RC}",
                        "RC", rc);
                }
            }
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to stop SBIOS ERoT timer: {ERROR}", "ERROR",
                       e.what());
        }
        catch (...)
        {
            lg2::error("Failed to stop SBIOS ERoT timer: unknown exception");
        }

        try
        {
            socketHandler.deactivateSocket(eid);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to deactivate BIOS ERoT socket: {ERROR}",
                       "ERROR", e.what());
        }
        catch (...)
        {
            lg2::error(
                "Failed to deactivate BIOS ERoT socket: unknown exception");
        }

        auto* progress = currentProgressObject();
        if (progress == nullptr)
        {
            completeOperation(success);
            return;
        }

        try
        {
            progress->progress(100);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to finalize SBIOS ERoT Progress: {ERROR}",
                       "ERROR", e.what());
        }
        catch (...)
        {
            lg2::error(
                "Failed to finalize SBIOS ERoT Progress: unknown exception");
        }

        try
        {
            progress->completedTime(nowMicroseconds());
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to set SBIOS ERoT completion time: {ERROR}",
                       "ERROR", e.what());
        }
        catch (...)
        {
            lg2::error(
                "Failed to set SBIOS ERoT completion time: unknown exception");
        }

        try
        {
            progress->status(success
                                 ? ProgressInterface::OperationStatus::Completed
                                 : ProgressInterface::OperationStatus::Failed);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to set SBIOS ERoT status: {ERROR}", "ERROR",
                       e.what());
        }
        catch (...)
        {
            lg2::error("Failed to set SBIOS ERoT status: unknown exception");
        }

        completeOperation(success);
    }

    void completeOperation(bool success) noexcept
    {
        auto completion = std::exchange(operationCompletion, {});
        if (!completion)
        {
            return;
        }

        try
        {
            completion(success);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to complete SBIOS ERoT operation: {ERROR}",
                       "ERROR", e.what());
        }
        catch (...)
        {
            lg2::error(
                "Failed to complete SBIOS ERoT operation: unknown exception");
        }
    }

    /**
     * @brief Publish one ImageCopyState and ImageCopyPolicy sample.
     */
    void applyBackgroundImageCopySample(
        const std::optional<std::vector<uint8_t>>& progress,
        const std::optional<std::vector<uint8_t>>& policy, bool noCopyPending)
    {
        if (!imageCopyProvider || backgroundRefreshPaused())
        {
            return;
        }

        if (noCopyPending)
        {
            // Progress resets across AC cycles even when the slots are synced.
            // Match legacy Redfish behavior without changing CommitImage
            // polling.
            setImageCopyState(ImageCopyStateStatus::Complete, 100);
        }
        else if (progress && progress->size() >= 3)
        {
            handleImageCopyState(*progress);
        }

        if (!policy || policy->size() < 2)
        {
            return;
        }
        const auto copyPolicy = imageCopyPolicyFromStatus(policy->at(1));
        if (copyPolicy)
        {
            imageCopyProvider->setImageCopyPolicy(*copyPolicy);
        }
        else
        {
            lg2::warning(
                "SBIOS ERoT image copy policy status {STATUS} is unknown. EID={EID}",
                "STATUS", policy->at(1), "EID", eid);
        }
    }

    /**
     * @brief Query ImageCopyState and ImageCopyPolicy at startup and every
     * 30 seconds.
     *
     * If the ERoT reports no copy started, also check whether one is pending.
     * The poll waits while a client request is sending VDM.
     * backgroundQueryActive makes an in-flight sample block startOperation.
     */
    OperationCoroutine monitorImageCopyBackground()
    {
        static constexpr std::array<uint8_t, 1> progressPayload{
            imageCopyStateQueryAction};
        static constexpr VdmCommand progressQuery{
            .code = commitImageCommand,
            .payload = progressPayload,
            .responseSize = 3,
            .version = 0x02,
        };
        static constexpr std::array<uint8_t, 1> pendingPayload{
            imageCopyPendingQueryAction};
        static constexpr VdmCommand pendingQuery{
            .code = commitImageCommand,
            .payload = pendingPayload,
            .responseSize = imageCopyPendingResponseSize,
            .validateResponseHeader = true,
        };
        static constexpr std::array<uint8_t, 1> policyPayload{
            imageCopyPolicyQueryAction};
        static constexpr VdmCommand policyQuery{
            .code = commitImageCommand,
            .payload = policyPayload,
            .responseSize = imageCopyPolicyResponseSize,
        };

        while (true)
        {
            while (backgroundRefreshPaused())
            {
                co_await Sleep{backgroundRefreshTimer, statusQueryInterval};
            }

            backgroundQueryActive = true;
            std::optional<std::vector<uint8_t>> progress;
            std::optional<std::vector<uint8_t>> policy;
            bool noCopyPending = false;
            try
            {
                progress = co_await ErotCommand{*this, progressQuery};
                policy = co_await ErotCommand{*this, policyQuery};
                if (progress && progress->at(1) == erotImageCopyNotTriggered)
                {
                    const auto pending =
                        co_await ErotCommand{*this, pendingQuery};
                    noCopyPending =
                        pending && pending->at(1) == erotNoImageCopyPending;
                }
            }
            catch (const std::exception& e)
            {
                lg2::error(
                    "SBIOS ERoT background image copy refresh failed: {ERROR}",
                    "ERROR", e.what());
            }
            catch (...)
            {
                lg2::error(
                    "SBIOS ERoT background image copy refresh failed: unknown exception");
            }
            backgroundQueryActive = false;
            applyBackgroundImageCopySample(progress, policy, noCopyPending);
            co_await Sleep{backgroundRefreshTimer, backgroundRefreshInterval};
        }
    }

    sdbusplus::bus_t& bus;
    sdbusplus::server::interface_t clearInterface;
    mctp_vdm::requester::Handler& requestHandler;
    mctp_socket::Handler& socketHandler;
    mctp_vdm::InstanceIdMgr& instanceIdManager;
    uint8_t eid;
    std::string imageCopyTarget;
    bool lastCommandAnswered = false;
    uint8_t currentProgress = 0;
    std::size_t operationIndex = 0;
    std::size_t asyncOperationIndex = 0;
    bool operationActive = false;
    bool clientRequestBusy = false;
    bool operationPollSucceeded = false;
    bool imageCopyRequestAccepted = false;
    bool imageCopyStatePolling = false;
    bool backgroundQueryActive = false;
    std::size_t imageCopyNotTriggeredQueries = 0;
    CoroutineTimer operationTimer;
    CoroutineTimer imageCopyStateTimer;
    CoroutineTimer backgroundRefreshTimer;
    std::deque<std::unique_ptr<ProgressInterface>> progressHistory;
    ProgressInterface* activeProgress = nullptr;
    std::deque<std::shared_ptr<AsyncOperationResult>> asyncResultHistory;
    OperationCompletion operationCompletion;
    bool imageCopyPolicyUpdateRunning = false;
    std::unique_ptr<ImageCopyProvider> imageCopyProvider;
    std::unique_ptr<ImageCopyPolicySet> imageCopyPolicySet;
};

sdbusplus::object_path BiosEroTSpi::ImageCopyPolicySet::set(
    std::string interface, std::string property, ImageCopyPolicySetValue value)
{
    return providerBackend.updateImageCopyPolicy(
        std::move(interface), std::move(property), std::move(value));
}

const sdbusplus::vtable_t BiosEroTSpi::clearNVRAMVtable[] = {
    sdbusplus::vtable::start(),
    sdbusplus::vtable::method("Clear", "", "", &BiosEroTSpi::dispatchClear),
    sdbusplus::vtable::end(),
};

int BiosEroTSpi::dispatchClear(sd_bus_message* message, void* userdata,
                               sd_bus_error* error)
{
    auto* self = static_cast<BiosEroTSpi*>(userdata);
    sdbusplus::message_t request(message);
    try
    {
        self->startOperation(ClearRequest{[request = std::move(request)](
                                              bool success) mutable {
            try
            {
                auto reply = success
                                 ? request.new_method_return()
                                 : request.new_method_error(
                                       sdbusplus::xyz::openbmc_project::Common::
                                           Error::InternalFailure());
                reply.method_return();
            }
            catch (const std::exception& e)
            {
                lg2::error("Failed to reply to BIOS ClearNVRAM: {ERROR}",
                           "ERROR", e.what());
            }
            catch (...)
            {
                lg2::error(
                    "Failed to reply to BIOS ClearNVRAM: unknown exception");
            }
        }});
    }
    catch (const sdbusplus::xyz::openbmc_project::Common::Error::Unavailable& e)
    {
        return e.set_error(error);
    }
    catch (const std::exception& e)
    {
        lg2::error("Failed to start BIOS NVRAM clear: {ERROR}", "ERROR",
                   e.what());
        const sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure
            internalFailure;
        return internalFailure.set_error(error);
    }
    return 1;
}

/**
 * @brief Read an unsigned byte property from Entity Manager configuration.
 *
 * @param interfaces Entity Manager interface map.
 * @param property Property name to read.
 * @return Property value, or nullopt when missing, invalid, or out of range.
 */
std::optional<uint8_t> getByteProperty(const dbus::InterfaceMap& interfaces,
                                       const std::string& property)
{
    try
    {
        const auto value =
            std::get<uint64_t>(interfaces.at(configInterface).at(property));
        if (value > UINT8_MAX)
        {
            lg2::error("BIOS ClearNVRAM {PROPERTY} is out of range", "PROPERTY",
                       property);
            return std::nullopt;
        }
        return static_cast<uint8_t>(value);
    }
    catch (const std::out_of_range& e)
    {
        lg2::error("Failed to read BIOS ClearNVRAM {PROPERTY}: {ERROR}",
                   "PROPERTY", property, "ERROR", e.what());
        return std::nullopt;
    }
    catch (const std::bad_variant_access& e)
    {
        lg2::error("Failed to read BIOS ClearNVRAM {PROPERTY}: {ERROR}",
                   "PROPERTY", property, "ERROR", e.what());
        return std::nullopt;
    }
}

std::optional<std::string>
    getStringProperty(const dbus::InterfaceMap& interfaces,
                      const std::string& property)
{
    try
    {
        return std::get<std::string>(
            interfaces.at(configInterface).at(property));
    }
    catch (const std::out_of_range& e)
    {
        lg2::error("Failed to read BIOS ClearNVRAM {PROPERTY}: {ERROR}",
                   "PROPERTY", property, "ERROR", e.what());
        return std::nullopt;
    }
    catch (const std::bad_variant_access& e)
    {
        lg2::error("Failed to read BIOS ClearNVRAM {PROPERTY}: {ERROR}",
                   "PROPERTY", property, "ERROR", e.what());
        return std::nullopt;
    }
}

/**
 * @brief Create the ClearNVRAM provider from Entity Manager configuration.
 *
 * @param bus D-Bus connection used by the provider.
 * @param event Event loop used by timers and requests.
 * @param requestHandler NVIDIA VDM request handler.
 * @param socketHandler Kernel MCTP socket handler.
 * @param instanceIdManager NVIDIA VDM instance ID manager.
 * @param provider Provider instance to populate.
 */
void populateProvider(sdbusplus::bus_t& bus, sdeventplus::Event& event,
                      mctp_vdm::requester::Handler& requestHandler,
                      mctp_socket::Handler& socketHandler,
                      mctp_vdm::InstanceIdMgr& instanceIdManager,
                      std::unique_ptr<BiosEroTSpi>& provider)
{
    if (provider)
    {
        return;
    }

    nvidia::software::updater::DBUSUtils dbusUtils(bus);
    const auto objects =
        dbusUtils.getManagedObjects(entityManagerService, inventoryRootPath);
    for (const auto& [unused, interfaces] : objects)
    {
        if (!interfaces.contains(configInterface))
        {
            continue;
        }

        const auto eid = getByteProperty(interfaces, "MctpEID");
        if (!eid.has_value())
        {
            continue;
        }

        const auto target = getStringProperty(interfaces, "Target");
        provider = std::make_unique<BiosEroTSpi>(
            bus, event, requestHandler, socketHandler, instanceIdManager, *eid,
            target.value_or(""));
        return;
    }
}

} // namespace

/**
 * @brief Run the BIOS ERoT SPI NVRAM clear service.
 *
 * @return EXIT_SUCCESS on normal shutdown, otherwise EXIT_FAILURE.
 */
int main()
{
    try
    {
        auto bus = sdbusplus::bus::new_default();
        auto event = sdeventplus::Event::get_default();
        bus.attach_event(event.get(), SD_EVENT_PRIORITY_NORMAL);
        bus.request_name(serviceName);
        sdbusplus::server::manager_t manager(bus, objectManagerPath);
        sdbusplus::server::manager_t inventoryManager(bus, inventoryRootPath);

        mctp_socket::Manager socketManager;
        mctp_vdm::InstanceIdMgr instanceIdManager;
        mctp_vdm::requester::Handler requestHandler(event, instanceIdManager,
                                                    socketManager);
        mctp_socket::Handler socketHandler(event, requestHandler,
                                           socketManager);

        std::unique_ptr<BiosEroTSpi> provider;
        auto inventoryObjectMatch = std::make_unique<sdbusplus::bus::match_t>(
            bus,
            sdbusplus::bus::match::rules::interfacesAdded(inventoryRootPath),
            [&bus, &event, &requestHandler, &socketHandler, &instanceIdManager,
             &provider](sdbusplus::message::message& message) {
                sdbusplus::object_path path;
                dbus::InterfaceMap interfaces;
                message.read(path, interfaces);
                if (interfaces.contains(configInterface))
                {
                    populateProvider(bus, event, requestHandler, socketHandler,
                                     instanceIdManager, provider);
                }
            });

        populateProvider(bus, event, requestHandler, socketHandler,
                         instanceIdManager, provider);
        event.loop();
        return EXIT_SUCCESS;
    }
    catch (const std::exception& e)
    {
        lg2::error("BiosEroTSpi terminated: {ERROR}", "ERROR", e.what());
        return EXIT_FAILURE;
    }
}
