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
 * Seed-handler tests for the shipped door-lock, contact-sensor, and
 * water-leak drivers.
 *
 * Loads and activates the real driver specs, then invokes their actual `seed`
 * handlers through the production arg-building and supplement-attaching path
 * (BuildResourceArgs + PrefetchSupplements + AddSupplements + InvokeHandler),
 * so the tests run the shipped handlers rather than copied handler strings
 * that can drift.
 *
 * Covers the attribute-to-resource mapping, that a seed whose attribute is
 * unavailable (or null, for the nullable LockState) leaves its resource
 * unchanged instead of guessing, and that the door-lock fault seeds (no
 * backing attribute) preserve a live fault when they re-run on synchronize.
 */

#include "SbmdDriverTestBase.h"
#include "SbmdShippedSpecLoader.h"

#include "deviceDrivers/matter/sbmd/SbmdDriver.h"
#include "deviceDrivers/matter/sbmd/SbmdRegistration.h"
#include "deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdHandlerInvoker.h"
#include "deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.h"

#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>

using namespace barton;
using namespace barton::test;

namespace
{
    // Loads the real driver specs once per suite and invokes their seed handlers
    // through the production invoke path, mirroring SbmdCameraWebrtcTest.
    class SbmdSeedHandlerTest : public SbmdDriverTestBase
    {
    protected:
        static std::unique_ptr<SbmdDriver> doorLock;
        static std::unique_ptr<SbmdDriver> contact;
        static std::unique_ptr<SbmdDriver> waterLeak;

        static void SetUpTestSuite()
        {
            InitRuntime();
            doorLock = loadShippedSpec("door-lock.sbmd.js");
            contact = loadShippedSpec("contact-sensor.sbmd.js");
            waterLeak = loadShippedSpec("water-leak-detector.sbmd.js");
        }

        static void TearDownTestSuite()
        {
            unloadShippedSpec(doorLock);
            unloadShippedSpec(contact);
            unloadShippedSpec(waterLeak);
            ShutdownRuntime();
        }

        void SetUp() override
        {
            SbmdDriverTestBase::SetUp();
            ASSERT_NE(doorLock, nullptr) << "door-lock.sbmd.js failed to load";
            ASSERT_NE(contact, nullptr) << "contact-sensor.sbmd.js failed to load";
            ASSERT_NE(waterLeak, nullptr) << "water-leak-detector.sbmd.js failed to load";
        }

        // Invoke a resource's production seed handler through the real arg-building
        // and supplement-attaching path. Returns the value of its updateResource op, or
        // nullopt when the seed writes nothing; fails the test if the update targets
        // another endpoint or resource, or if there is more than one. attrValue == nullopt models an
        // attribute missing from the cache; resourceValue is the resource's existing
        // value for seeds that declare it as a supplement.
        std::optional<std::string> SeedUpdateValue(const SbmdDriver &driver,
                                                   const std::string &endpointId,
                                                   const std::string &resourceId,
                                                   const std::string &attrAlias,
                                                   const std::optional<std::string> &attrValue,
                                                   const std::string &resourceKey = "",
                                                   const std::optional<std::string> &resourceValue = std::nullopt)
        {
            std::lock_guard<std::mutex> lock(MQuickJsRuntime::Instance().GetMutex());
            auto *ctx = Ctx();

            const SbmdResource *resource = findShippedResource(driver, endpointId, resourceId);

            if (resource == nullptr || !resource->seed.has_value())
            {
                ADD_FAILURE() << "No seed handler for " << endpointId << "/" << resourceId;

                return std::nullopt;
            }

            // Root the handler: the arg-building/supplement calls below allocate, and
            // mquickjs's moving GC can relocate an unrooted function object.
            SafeJSValue handler(ctx, resource->seed->Fn());
            HandlerContext hctx = MakeContext("test-device-uuid", endpointId);
            SafeJSValue args = SbmdHandlerInvoker::BuildResourceArgs(ctx, hctx, resourceId, std::nullopt);

            const SbmdSupplements &supplements = resource->seed->supplements;
            FetchAndAddSupplements(
                ctx,
                args,
                supplements,
                [&](const std::string &alias) -> std::optional<std::string> {
                    return alias == attrAlias ? attrValue : std::nullopt;
                },
                [&](const std::string &key) -> std::optional<std::string> {
                    return key == resourceKey ? resourceValue : std::nullopt;
                },
                [](const std::string &) { return std::nullopt; },
                [](const std::string &) { return std::nullopt; });

            auto result = SbmdHandlerInvoker::InvokeHandler(ctx, handler.Get(), args);

            if (!result.has_value())
            {
                ADD_FAILURE() << "Seed handler returned no result for " << endpointId << "/" << resourceId;

                return std::nullopt;
            }

            std::optional<std::string> value;

            for (const auto &op : result->ops)
            {
                if (!std::holds_alternative<ResultOp::UpdateResource>(op.data))
                {
                    continue;
                }

                const auto &update = std::get<ResultOp::UpdateResource>(op.data);

                // The seed must update the resource it was invoked for, exactly once.
                EXPECT_EQ(update.endpoint, std::optional<std::string>(endpointId)) << "for " << resourceId;
                EXPECT_EQ(update.resource, resourceId);

                if (value.has_value())
                {
                    ADD_FAILURE() << "Seed wrote more than one update for " << endpointId << "/" << resourceId;
                }

                value = update.value;
            }

            return value;
        }
    };

    std::unique_ptr<SbmdDriver> SbmdSeedHandlerTest::doorLock;
    std::unique_ptr<SbmdDriver> SbmdSeedHandlerTest::contact;
    std::unique_ptr<SbmdDriver> SbmdSeedHandlerTest::waterLeak;

    // ------------------------------------------------------------------------
    // Door lock `locked` seed
    // ------------------------------------------------------------------------

    TEST_F(SbmdSeedHandlerTest, DoorLockLockStateUnavailableLeavesLockedUnchanged)
    {
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::nullopt), std::nullopt);
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockNullLockStateLeavesLockedUnchanged)
    {
        // LockState is nullable; null (TLV byte 0x14) means the lock does not know its state.
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::string("FA==")), std::nullopt);
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockLockedMapsToLocked)
    {
        // LockState Locked (1; TLV bytes 0x04 0x01) maps to "true".
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::string("BAE=")), "true");
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockUnlockedMapsToUnlocked)
    {
        // LockState Unlocked (2; TLV bytes 0x04 0x02) maps to "false".
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::string("BAI=")), "false");
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockNotFullyLockedMapsToUnlocked)
    {
        // LockState NotFullyLocked (0; TLV bytes 0x04 0x00) maps to "false".
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::string("BAA=")), "false");
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockUnlatchedMapsToUnlocked)
    {
        // LockState Unlatched (3; TLV bytes 0x04 0x03) maps to "false".
        EXPECT_EQ(SeedUpdateValue(*doorLock, "1", "locked", "lockState", std::string("BAM=")), "false");
    }

    // ------------------------------------------------------------------------
    // Door lock fault seeds (`seedFalse`: no backing attribute)
    // ------------------------------------------------------------------------

    TEST_F(SbmdSeedHandlerTest, DoorLockFaultPreservesExistingOnReseed)
    {
        // A live fault set by an alarm event must survive a re-seed. Each resource
        // declares its own supplement key, so check all three.
        for (const std::string resourceId : {"jammed", "tampered", "invalidCodeEntryLimit"})
        {
            SCOPED_TRACE(resourceId);
            EXPECT_EQ(SeedUpdateValue(*doorLock, "1", resourceId, "", std::nullopt, "1/" + resourceId, "true"), "true");
        }
    }

    TEST_F(SbmdSeedHandlerTest, DoorLockFaultDefaultsNotFaultedAtCommission)
    {
        for (const std::string resourceId : {"jammed", "tampered", "invalidCodeEntryLimit"})
        {
            SCOPED_TRACE(resourceId);
            EXPECT_EQ(SeedUpdateValue(*doorLock, "1", resourceId, "", std::nullopt, "1/" + resourceId, std::nullopt),
                      "false");
        }
    }

    // ------------------------------------------------------------------------
    // Contact sensor `faulted` seed
    // ------------------------------------------------------------------------

    TEST_F(SbmdSeedHandlerTest, ContactStateValueUnavailableLeavesFaultedUnchanged)
    {
        EXPECT_EQ(SeedUpdateValue(*contact, "1", "faulted", "stateValue", std::nullopt), std::nullopt);
    }

    TEST_F(SbmdSeedHandlerTest, ContactClosedMapsToNotFaulted)
    {
        // StateValue true (closed; TLV byte 0x09) maps to "false".
        EXPECT_EQ(SeedUpdateValue(*contact, "1", "faulted", "stateValue", std::string("CQ==")), "false");
    }

    TEST_F(SbmdSeedHandlerTest, ContactOpenMapsToFaulted)
    {
        // StateValue false (open; TLV byte 0x08) maps to "true".
        EXPECT_EQ(SeedUpdateValue(*contact, "1", "faulted", "stateValue", std::string("CA==")), "true");
    }

    // ------------------------------------------------------------------------
    // Water leak `faulted` seed
    // ------------------------------------------------------------------------

    TEST_F(SbmdSeedHandlerTest, WaterLeakStateValueUnavailableLeavesFaultedUnchanged)
    {
        EXPECT_EQ(SeedUpdateValue(*waterLeak, "1", "faulted", "stateValue", std::nullopt), std::nullopt);
    }

    TEST_F(SbmdSeedHandlerTest, WaterLeakWetMapsToFaulted)
    {
        // StateValue true (water detected; TLV byte 0x09) maps to "true".
        EXPECT_EQ(SeedUpdateValue(*waterLeak, "1", "faulted", "stateValue", std::string("CQ==")), "true");
    }

    TEST_F(SbmdSeedHandlerTest, WaterLeakDryMapsToNotFaulted)
    {
        // StateValue false (dry; TLV byte 0x08) maps to "false".
        EXPECT_EQ(SeedUpdateValue(*waterLeak, "1", "faulted", "stateValue", std::string("CA==")), "false");
    }
} // namespace
