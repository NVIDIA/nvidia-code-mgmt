// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <phosphor-logging/lg2.hpp>

#include <exception>

// Read the current resource list at callback time, so late discovery is
// covered. Other resource types may perform blocking probes and must not delay
// this reply.
template <typename RecoveryResource, typename Resources>
void refreshRecoveryResourceHealth(Resources& resources)
{
    for (auto& resource : resources)
    {
        if (dynamic_cast<RecoveryResource*>(resource.get()) == nullptr)
        {
            continue;
        }
        try
        {
            resource->updateHealth();
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to refresh recovery health for {PATH}: {ERR}",
                       "PATH", resource->getObjectPath(), "ERR", e.what());
        }
    }
}
