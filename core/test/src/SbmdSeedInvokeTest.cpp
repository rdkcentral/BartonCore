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
 * SpecBasedMatterDeviceDriver::InvokeSeedHandler regression tests.
 *
 * InvokeSeedHandler can run without a live MatterDevice (the device left the
 * driver mid-synchronize). Resource supplements come from device-service
 * storage, not the device, so they must still be fetched; otherwise the seed
 * sees no existing value and overwrites it with the commission default (a
 * locked door reported unlocked, a live fault cleared).
 *
 * SbmdSeedHandlerTest covers the seed handlers' own logic but calls the invoker
 * directly. These tests drive the real InvokeSeedHandler, with the device-service
 * calls it makes replaced through -Wl,--wrap (see core/test/CMakeLists.txt).
 */

#include "SbmdShippedSpecLoader.h"

#include "deviceDrivers/matter/sbmd/SbmdDriver.h"
#include "deviceDrivers/matter/sbmd/SbmdRegistration.h"
#include "deviceDrivers/matter/sbmd/SpecBasedMatterDeviceDriver.h"
#include "deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.h"

#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

extern "C" {
#include <cjson/cJSON.h>
#include <device/icDeviceResource.h>
#include <deviceService.h>
#include <deviceServicePrivate.h>
}

namespace
{
    // Stored resource values keyed "endpointId/resourceId", served by the
    // deviceServiceGetResourceById wrapper.
    std::map<std::string, std::string> g_storedResources;
    std::vector<std::string> g_resourceLookups;
    std::vector<std::string> g_updatedValues;
} // namespace

extern "C" {
icDeviceResource *
__wrap_deviceServiceGetResourceById(const char *deviceUuid, const char *endpointId, const char *resourceId)
{
    std::string key = std::string(endpointId != nullptr ? endpointId : "") + "/" + resourceId;
    g_resourceLookups.push_back(key);

    auto it = g_storedResources.find(key);

    if (it == g_storedResources.end())
    {
        return nullptr;
    }

    // The caller frees the result with resourceDestroy().
    auto *res = static_cast<icDeviceResource *>(calloc(1, sizeof(icDeviceResource)));
    res->id = strdup(resourceId);
    res->deviceUuid = strdup(deviceUuid);
    res->endpointId = endpointId != nullptr ? strdup(endpointId) : nullptr;
    res->value = strdup(it->second.c_str());

    return res;
}

bool __wrap_deviceServiceGetMetadata(const char *, char **value)
{
    *value = nullptr;

    return false;
}

void __wrap_updateResource(const char *, const char *, const char *, const char *newValue, cJSON *)
{
    g_updatedValues.emplace_back(newValue != nullptr ? newValue : "");
}

void __wrap_setMetadata(const char *, const char *, const char *, const char *) {}

bool __wrap_deviceServiceSetMetadata(const char *, const char *)
{
    return true;
}
}

// -Wl,--wrap links each wrapper by name only; catch signature drift at compile time.
static_assert(std::is_same_v<decltype(&__wrap_deviceServiceGetResourceById), decltype(&deviceServiceGetResourceById)>);
static_assert(std::is_same_v<decltype(&__wrap_deviceServiceGetMetadata), decltype(&deviceServiceGetMetadata)>);
static_assert(std::is_same_v<decltype(&__wrap_updateResource), decltype(&updateResource)>);
static_assert(std::is_same_v<decltype(&__wrap_setMetadata), decltype(&setMetadata)>);
static_assert(std::is_same_v<decltype(&__wrap_deviceServiceSetMetadata), decltype(&deviceServiceSetMetadata)>);

namespace barton
{
    // Named to match the friend declaration in SpecBasedMatterDeviceDriver.h.
    class TestableSpecBasedMatterDeviceDriver : public SpecBasedMatterDeviceDriver
    {
    public:
        explicit TestableSpecBasedMatterDeviceDriver(SbmdDriver *driver) : SpecBasedMatterDeviceDriver(driver) {}

        std::string Seed(const std::string &deviceId, const std::string &endpointId, const SbmdResource &resource)
        {
            return InvokeSeedHandler(deviceId, endpointId, resource, nullptr);
        }
    };
} // namespace barton

using namespace barton;
using namespace barton::test;

namespace
{
    class SbmdSeedInvokeTest : public ::testing::Test
    {
    protected:
        static std::unique_ptr<SbmdDriver> s_doorLock;
        static std::unique_ptr<SbmdDriver> s_contact;
        static std::unique_ptr<SbmdDriver> s_waterLeak;

        static void SetUpTestSuite()
        {
            ASSERT_TRUE(MQuickJsRuntime::Instance().Initialize(512 * 1024));
            auto *ctx = MQuickJsRuntime::Instance().GetSharedContext();
            ASSERT_NE(ctx, nullptr);
            ASSERT_TRUE(SbmdBundleLoader::LoadBundle(ctx));
            ASSERT_TRUE(SbmdLoader::InjectCaptureFunction(ctx));

            s_doorLock = LoadShippedSpec("door-lock.sbmd.js");
            s_contact = LoadShippedSpec("contact-sensor.sbmd.js");
            s_waterLeak = LoadShippedSpec("water-leak-detector.sbmd.js");
        }

        static void TearDownTestSuite()
        {
            UnloadShippedSpec(s_doorLock);
            UnloadShippedSpec(s_contact);
            UnloadShippedSpec(s_waterLeak);
            MQuickJsRuntime::Instance().Shutdown();
        }

        void SetUp() override
        {
            ASSERT_NE(s_doorLock, nullptr) << "door-lock.sbmd.js failed to load";
            ASSERT_NE(s_contact, nullptr) << "contact-sensor.sbmd.js failed to load";
            ASSERT_NE(s_waterLeak, nullptr) << "water-leak-detector.sbmd.js failed to load";

            g_storedResources.clear();
            g_resourceLookups.clear();
            g_updatedValues.clear();
        }

        // Seeds endpoint 1's resource with no live MatterDevice. storedValue is the
        // resource's existing value in device-service storage (nullopt: none yet, as
        // at commission). Returns the seeded value.
        static std::string SeedWithoutDevice(SbmdDriver &driver,
                                             const std::string &resourceId,
                                             const std::optional<std::string> &storedValue)
        {
            if (storedValue.has_value())
            {
                g_storedResources["1/" + resourceId] = *storedValue;
            }

            const SbmdResource *resource = FindShippedResource(driver, "1", resourceId);

            if (resource == nullptr || !resource->seed.has_value())
            {
                ADD_FAILURE() << "No seed handler for 1/" << resourceId;
                return "";
            }

            TestableSpecBasedMatterDeviceDriver specDriver(&driver);

            return specDriver.Seed("test-device-uuid", "1", *resource);
        }
    };

    std::unique_ptr<SbmdDriver> SbmdSeedInvokeTest::s_doorLock;
    std::unique_ptr<SbmdDriver> SbmdSeedInvokeTest::s_contact;
    std::unique_ptr<SbmdDriver> SbmdSeedInvokeTest::s_waterLeak;

    TEST_F(SbmdSeedInvokeTest, DoorLockWithoutDevicePreservesLocked)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_doorLock, "locked", "true"), "true");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/locked"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"true"});
    }

    TEST_F(SbmdSeedInvokeTest, DoorLockWithoutDeviceDefaultsUnlockedAtCommission)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_doorLock, "locked", std::nullopt), "false");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/locked"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"false"});
    }

    TEST_F(SbmdSeedInvokeTest, ContactSensorWithoutDevicePreservesNotFaulted)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_contact, "faulted", "false"), "false");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/faulted"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"false"});
    }

    TEST_F(SbmdSeedInvokeTest, ContactSensorWithoutDeviceFailsSafeToFaultedAtCommission)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_contact, "faulted", std::nullopt), "true");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/faulted"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"true"});
    }

    TEST_F(SbmdSeedInvokeTest, WaterLeakWithoutDevicePreservesFaulted)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_waterLeak, "faulted", "true"), "true");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/faulted"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"true"});
    }

    TEST_F(SbmdSeedInvokeTest, WaterLeakWithoutDeviceDefaultsNotFaultedAtCommission)
    {
        EXPECT_EQ(SeedWithoutDevice(*s_waterLeak, "faulted", std::nullopt), "false");
        EXPECT_EQ(g_resourceLookups, std::vector<std::string> {"1/faulted"});
        EXPECT_EQ(g_updatedValues, std::vector<std::string> {"false"});
    }
} // namespace
