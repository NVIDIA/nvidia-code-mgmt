#include "base_resource.hpp"

#include <string>
#include <vector>

namespace test::fw_status_fake_base
{
int recoveryModeErrorCommits = 0;
std::vector<std::string> committedEvents;
} // namespace test::fw_status_fake_base

void BaseResource::commitRecoveryModeError(uint8_t)
{
    ++test::fw_status_fake_base::recoveryModeErrorCommits;
}

void BaseResource::commitRecoveryModeEvent(const std::string& name)
{
    test::fw_status_fake_base::committedEvents.push_back(name);
}
