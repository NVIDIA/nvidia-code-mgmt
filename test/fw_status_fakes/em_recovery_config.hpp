#pragma once

#include "dbusutils.hpp"

namespace nvidia::software::updater::em_recovery
{

// Same test as src/em_recovery_config.hpp, against the fake InterfaceMap.
inline bool isConfigObject(const InterfaceMap& ifaces)
{
    if (ifaces.contains("xyz.openbmc_project.Configuration.USBDFURecovery"))
    {
        return true;
    }
    return ifaces.contains("xyz.openbmc_project.Configuration.NvDevice") &&
           ifaces.contains(
               "xyz.openbmc_project.Configuration.NvDevice.Recovery");
}

inline bool touchesConfig(const InterfaceMap& ifaces)
{
    return isConfigObject(ifaces) ||
           ifaces.contains(
               "xyz.openbmc_project.Configuration.NvDevice.Recovery") ||
           ifaces.contains(
               "xyz.openbmc_project.Configuration.NvDevice.Transport");
}

// The fake snapshot never withholds a record, so no retry is ever due.
constexpr size_t busRetryIntervalSeconds = 5;

inline size_t withheldRecords()
{
    return 0;
}

inline bool busRetryDue(size_t&)
{
    return false;
}

} // namespace nvidia::software::updater::em_recovery
