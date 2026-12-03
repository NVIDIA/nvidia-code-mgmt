#include "base_resource.hpp"

namespace test::fw_status_fake_base
{
int recoveryModeErrorCommits = 0;
} // namespace test::fw_status_fake_base

void BaseResource::commitRecoveryModeError(uint8_t)
{
    ++test::fw_status_fake_base::recoveryModeErrorCommits;
}
