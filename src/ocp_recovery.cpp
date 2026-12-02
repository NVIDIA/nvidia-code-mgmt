
#include "config.h"

#include "ocp_recovery.hpp"

namespace nvidia
{
namespace software
{
namespace updater
{

std::string OCPRecovery::getVersion(
    [[maybe_unused]] const std::string& inventoryPath) const
{
    return "";
}

std::string OCPRecovery::getManufacturer(
    [[maybe_unused]] const std::string& inventoryPath) const
{
    return "OCPRecovery";
}

std::string OCPRecovery::getModel(
    [[maybe_unused]] const std::string& inventoryPath) const
{
    return "Nvidia";
}

} // namespace updater
} // namespace software
} // namespace nvidia
