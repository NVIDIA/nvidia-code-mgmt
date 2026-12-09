// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0
#include "recovery_resource_refresh.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
class Resource
{
  public:
    virtual ~Resource() = default;
    int calls = 0;
    bool fail = false;
    virtual void updateHealth()
    {
        ++calls;
        if (fail)
        {
            throw std::runtime_error("probe failure");
        }
    }
    std::string getObjectPath() const
    {
        return "/test/resource";
    }
};
class CPUResource : public Resource
{};

TEST(RecoveryResourceRefresh, SkipsUnrelatedProbes)
{
    std::vector<std::unique_ptr<Resource>> resources;
    auto other = std::make_unique<Resource>();
    auto* otherPtr = other.get();
    other->fail = true;
    resources.push_back(std::move(other));
    auto cpu = std::make_unique<CPUResource>();
    auto* cpuPtr = cpu.get();
    resources.push_back(std::move(cpu));

    refreshRecoveryResourceHealth<CPUResource>(resources);

    EXPECT_EQ(otherPtr->calls, 0);
    EXPECT_EQ(cpuPtr->calls, 1);
}

TEST(RecoveryResourceRefresh, IncludesLateCPUAndContinuesAfterProbeFailure)
{
    std::vector<std::unique_ptr<Resource>> resources;
    auto first = std::make_unique<CPUResource>();
    auto* firstPtr = first.get();
    first->fail = true;
    resources.push_back(std::move(first));
    refreshRecoveryResourceHealth<CPUResource>(resources);

    auto second = std::make_unique<CPUResource>();
    auto* secondPtr = second.get();
    resources.push_back(std::move(second));
    refreshRecoveryResourceHealth<CPUResource>(resources);

    EXPECT_EQ(firstPtr->calls, 2);
    EXPECT_EQ(secondPtr->calls, 1);
}
} // namespace
