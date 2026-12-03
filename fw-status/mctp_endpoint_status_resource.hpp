/* SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
 */

#pragma once

#include "mctp_discovery_resource.hpp"

class MCTPEndpointStatusResource : public MCTPDiscoveryResource
{
  public:
    using MCTPDiscoveryResource::MCTPDiscoveryResource;

  private:
    void updateHealth() override
    {
        using Health = HealthServer::HealthType;
        using State = OperationalStatusServer::StateType;

        if (isDeviceEnumerated())
        {
            health(Health::OK);
            state(State::Enabled);
            return;
        }

        if (isChassisPoweredOff())
        {
            health(Health::Warning);
            state(State::UnavailableOffline);
            return;
        }

        if (isPowerOnSettling())
        {
            return;
        }

        health(Health::Critical);
        state(wasDeviceEnumeratedBefore() ? State::UnavailableOffline
                                          : State::Absent);
    }
};
