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
 * SpecBasedMatterDeviceDriver::MakeResFetcher tests.
 *
 * The resource-supplement fetcher reads a resource through
 * deviceServiceGetResourceById, which returns an owned copy the caller must
 * free with resourceDestroy. These tests replace the lookup through -Wl,--wrap
 * (see core/test/CMakeLists.txt) and check the fetched value. The unit tests
 * run under AddressSanitizer, so LeakSanitizer fails this binary if a returned
 * copy is not freed. resourceDestroy itself can't be counted through
 * -Wl,--wrap: scoped_icDeviceResource frees through resourceDestroy__auto,
 * whose out-of-line definition calls resourceDestroy inside icDeviceResource.c.
 */

#include "SbmdShippedSpecLoader.h"

#include "deviceDrivers/matter/sbmd/SbmdDriver.h"
#include "deviceDrivers/matter/sbmd/SpecBasedMatterDeviceDriver.h"
#include "deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.h"

#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

extern "C" {
#include <device/icDeviceResource.h>
#include <deviceServicePrivate.h>
}

namespace
{
    // Stored resources keyed "endpointId/resourceId" ("(null)/resourceId" when the
    // lookup passes a NULL endpoint, as for a device-level resource). A nullopt value
    // models a resource whose value is NULL.
    std::map<std::string, std::optional<std::string>> g_storedResources;
    std::vector<std::string> g_lookups;
} // namespace

extern "C" {
icDeviceResource *
__wrap_deviceServiceGetResourceById(const char *deviceUuid, const char *endpointId, const char *resourceId)
{
    std::string key = std::string(endpointId != nullptr ? endpointId : "(null)") + "/" + resourceId;
    g_lookups.push_back(key);

    auto it = g_storedResources.find(key);

    if (it == g_storedResources.end())
    {
        return nullptr;
    }

    auto *res = static_cast<icDeviceResource *>(calloc(1, sizeof(icDeviceResource)));
    res->id = strdup(resourceId);
    res->deviceUuid = strdup(deviceUuid);
    res->endpointId = endpointId != nullptr ? strdup(endpointId) : nullptr;
    res->value = it->second.has_value() ? strdup(it->second->c_str()) : nullptr;

    return res;
}
}

// -Wl,--wrap links the wrapper by name only; catch signature drift at compile time.
static_assert(std::is_same_v<decltype(&__wrap_deviceServiceGetResourceById), decltype(&deviceServiceGetResourceById)>);

namespace barton
{
    // Named to match the friend declaration in SpecBasedMatterDeviceDriver.h.
    class TestableSpecBasedMatterDeviceDriver : public SpecBasedMatterDeviceDriver
    {
    public:
        explicit TestableSpecBasedMatterDeviceDriver(SbmdDriver *driver) : SpecBasedMatterDeviceDriver(driver) {}

        std::optional<std::string> FetchResource(const std::string &deviceUuid, const std::string &path) const
        {
            return MakeResFetcher(deviceUuid)(path);
        }
    };
} // namespace barton

using namespace barton;
using namespace barton::test;

namespace
{
    class SbmdResourceFetcherTest : public ::testing::Test
    {
    protected:
        static std::unique_ptr<SbmdDriver> doorLock;

        static void SetUpTestSuite()
        {
            ASSERT_TRUE(MQuickJsRuntime::Instance().Initialize(512 * 1024));
            // The test drives the shared context from the test thread and never uses the idle
            // heap sampler; stop it so it can't walk GC-root lists while the test changes them.
            MQuickJsRuntime::Instance().GetMetrics().StopSampler();
            auto *ctx = MQuickJsRuntime::Instance().GetSharedContext();
            ASSERT_NE(ctx, nullptr);
            {
                std::lock_guard<std::mutex> lock(MQuickJsRuntime::Instance().GetMutex());
                ASSERT_TRUE(SbmdBundleLoader::LoadBundle(ctx));
                ASSERT_TRUE(SbmdLoader::InjectCaptureFunction(ctx));
            }

            // Any shipped spec works; the fetcher only needs a constructed driver.
            doorLock = loadShippedSpec("door-lock.sbmd.js");
        }

        static void TearDownTestSuite()
        {
            unloadShippedSpec(doorLock);
            MQuickJsRuntime::Instance().Shutdown();
        }

        void SetUp() override
        {
            ASSERT_NE(doorLock, nullptr) << "door-lock.sbmd.js failed to load";

            g_storedResources.clear();
            g_lookups.clear();
        }

        static std::optional<std::string> Fetch(const std::string &path)
        {
            TestableSpecBasedMatterDeviceDriver driver(doorLock.get());

            return driver.FetchResource("test-device-uuid", path);
        }
    };

    std::unique_ptr<SbmdDriver> SbmdResourceFetcherTest::doorLock;

    TEST_F(SbmdResourceFetcherTest, EndpointResourceValueIsReturned)
    {
        g_storedResources["1/jammed"] = "true";

        EXPECT_EQ(Fetch("1/jammed"), "true");
        EXPECT_EQ(g_lookups, std::vector<std::string> {"1/jammed"});
    }

    TEST_F(SbmdResourceFetcherTest, DeviceLevelResourceUsesNullEndpoint)
    {
        g_storedResources["(null)/firmwareVersion"] = "0x0102";

        EXPECT_EQ(Fetch("firmwareVersion"), "0x0102");
        EXPECT_EQ(g_lookups, std::vector<std::string> {"(null)/firmwareVersion"});
    }

    TEST_F(SbmdResourceFetcherTest, ResourceWithNullValueReturnsNullopt)
    {
        g_storedResources["1/jammed"] = std::nullopt;

        EXPECT_EQ(Fetch("1/jammed"), std::nullopt);
        EXPECT_EQ(g_lookups, std::vector<std::string> {"1/jammed"});
    }

    TEST_F(SbmdResourceFetcherTest, MissingResourceReturnsNullopt)
    {
        EXPECT_EQ(Fetch("1/jammed"), std::nullopt);
        EXPECT_EQ(g_lookups, std::vector<std::string> {"1/jammed"});
    }
} // namespace
