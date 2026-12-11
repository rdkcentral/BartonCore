//------------------------------ tabstop = 4 ----------------------------------
//
// If not stated otherwise in this file or this component's LICENSE file the
// following copyright and licenses apply:
//
// Copyright 2026 Comcast Cable Communications Management, LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0
//
//------------------------------ tabstop = 4 ----------------------------------

/*
 * Loads and unloads shipped SBMD driver specs for tests that exercise real
 * drivers. Header-only so test targets that compile the SBMD sources directly
 * and test targets that link BartonCoreStatic can both use it.
 *
 * Requires SBMD_SPEC_DIR to be defined by the test target, and the shared
 * MQuickJS runtime to be initialized with the SBMD bundle loaded.
 */

#pragma once

#include "deviceDrivers/matter/sbmd/SbmdDriver.h"
#include "deviceDrivers/matter/sbmd/SbmdRegistration.h"
#include "deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.h"

#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <string>

namespace barton::test
{
    /**
     * Load and activate the shipped spec SBMD_SPEC_DIR/filename. Records a test
     * failure and returns nullptr if it cannot be read, parsed, or activated.
     */
    inline std::unique_ptr<SbmdDriver> loadShippedSpec(const char *filename)
    {
        auto *ctx = MQuickJsRuntime::Instance().GetSharedContext();
        std::string path = std::string(SBMD_SPEC_DIR) + filename;

        std::ifstream file(path, std::ios::binary | std::ios::ate);

        if (!file.is_open())
        {
            ADD_FAILURE() << "Failed to open " << path;

            return nullptr;
        }

        auto size = file.tellg();
        file.seekg(0, std::ios::beg);
        std::string source(static_cast<size_t>(size), '\0');
        file.read(source.data(), size);
        file.close();

        // SbmdLoader::LoadDriver, SbmdDriver construction, and Activate touch the
        // shared JS runtime; hold the runtime mutex per their contracts. Scope the
        // lock so it is released before a failed driver is destroyed below
        // (~SbmdDriver re-acquires this non-recursive mutex).
        std::unique_ptr<SbmdDriver> driver;
        bool activated = false;

        {
            std::lock_guard<std::mutex> lock(MQuickJsRuntime::Instance().GetMutex());

            auto reg = SbmdLoader::LoadDriver(ctx, path, source.c_str(), source.size());

            if (!reg)
            {
                ADD_FAILURE() << "LoadDriver failed for " << filename;

                return nullptr;
            }

            driver = std::make_unique<SbmdDriver>(std::move(reg), std::move(source));
            activated = driver->Activate(ctx);
        }

        if (!activated)
        {
            ADD_FAILURE() << "Activate failed for " << filename;

            return nullptr;
        }

        return driver;
    }

    /**
     * Deactivate and destroy a driver from loadShippedSpec. Safe on nullptr.
     */
    inline void unloadShippedSpec(std::unique_ptr<SbmdDriver> &driver)
    {
        if (!driver)
        {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(MQuickJsRuntime::Instance().GetMutex());
            driver->Deactivate(MQuickJsRuntime::Instance().GetSharedContext());
        }

        // Release the mutex before reset(): ~SbmdDriver re-acquires this
        // non-recursive mutex.
        driver.reset();
    }

    /**
     * Find a resource by endpoint and resource ID in a loaded driver's registration.
     */
    inline const SbmdResource *
    findShippedResource(const SbmdDriver &driver, const std::string &endpointId, const std::string &resourceId)
    {
        for (const auto &ep : driver.GetRegistration().endpoints)
        {
            if (ep.id != endpointId)
            {
                continue;
            }

            for (const auto &res : ep.resources)
            {
                if (res.id == resourceId)
                {
                    return &res;
                }
            }
        }

        return nullptr;
    }
} // namespace barton::test
