#pragma once

#include <cerrno>
#include <deque>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace test::fw_status_fake_ocp
{

struct StatusReply
{
    bool success = true;
    std::vector<uint8_t> output{};
    std::string error{};
    /** Throw as the real command does when /dev/i2c-<bus> cannot be opened. */
    bool throwOpenError = false;
};

inline std::deque<StatusReply> statusReplies{};
inline std::pair<bool, std::string> forceRecoveryResult{
    true,
    "success",
};
inline int forceRecoveryCalls = 0;
inline bool forceRecoveryThrowsOpenError = false;
inline std::vector<std::tuple<int, int, bool, bool>> constructors{};

inline void reset()
{
    statusReplies.clear();
    forceRecoveryResult = {true, "success"};
    forceRecoveryCalls = 0;
    forceRecoveryThrowsOpenError = false;
    constructors.clear();
}

inline void pushStatusReply(StatusReply reply)
{
    statusReplies.push_back(std::move(reply));
}

} // namespace test::fw_status_fake_ocp

namespace recovery_tool::recovery_commands
{

class OCPRecoveryCommands
{
  public:
    OCPRecoveryCommands(int busAddr, int slaveAddr, bool verbose, bool emul) :
        busAddress(busAddr)
    {
        test::fw_status_fake_ocp::constructors.emplace_back(busAddr, slaveAddr,
                                                            verbose, emul);
    }

    std::pair<bool, std::string> setForceRecoveryMode()
    {
        ++test::fw_status_fake_ocp::forceRecoveryCalls;
        if (test::fw_status_fake_ocp::forceRecoveryThrowsOpenError)
        {
            throw std::system_error(ENOENT, std::generic_category(),
                                    "Failed to open I2C adapter");
        }
        return test::fw_status_fake_ocp::forceRecoveryResult;
    }

    std::tuple<bool, std::vector<uint8_t>, std::string> getDeviceStatusCommand()
    {
        if (test::fw_status_fake_ocp::statusReplies.empty())
        {
            return {true, {0, 0, 0, 0}, ""};
        }

        auto reply = std::move(test::fw_status_fake_ocp::statusReplies.front());
        test::fw_status_fake_ocp::statusReplies.pop_front();
        if (reply.throwOpenError)
        {
            throw std::system_error(ENOENT, std::generic_category(),
                                    "Failed to open I2C adapter /dev/i2c-" +
                                        std::to_string(busAddress));
        }
        return {reply.success, std::move(reply.output), std::move(reply.error)};
    }

  private:
    int busAddress;
};

} // namespace recovery_tool::recovery_commands
