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
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>

#include <cjson/cJSON.h>
#include <cmocka.h>
#include <icUtil/stringUtils.h>

#include "zhalDataScrubber.h"

#define KEY "00112233445566778899aabbccddeeff"

static void assertScrubbed(const char *json, const char *secret)
{
    cJSON *parsed = cJSON_Parse(json);
    assert_non_null(parsed);

    char *filtered = zhalFilterJsonForLog(parsed);
    assert_non_null(filtered);
    assert_null(strstr(filtered, secret));
    assert_non_null(strstr(filtered, "<REDACTED>"));

    free(filtered);
    cJSON_Delete(parsed);
}

static void testNetKeyIsScrubbed(void **state)
{
    assertScrubbed("{\"request\":\"networkChange\",\"channel\":15,\"panId\":4660,\"netKey\":\"" KEY "\"}", KEY);
}

static void testNetworkKeyIsScrubbed(void **state)
{
    assertScrubbed("{\"networkKey\":\"" KEY "\",\"channel\":15}", KEY);
}

static void testNetworkConfigDataIsScrubbed(void **state)
{
    assertScrubbed("{\"eventType\":\"networkConfigChanged\",\"networkConfigData\":\"c2VjcmV0\"}", "c2VjcmV0");
}

static void testNonSensitiveDataUntouched(void **state)
{
    cJSON *parsed = cJSON_Parse("{\"request\":\"ping\",\"channel\":15}");
    char *filtered = zhalFilterJsonForLog(parsed);

    assert_string_equal(filtered, "{\"request\":\"ping\",\"channel\":15}");

    free(filtered);
    cJSON_Delete(parsed);
}

int main(int argc, char *argv[])
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(testNetKeyIsScrubbed),
        cmocka_unit_test(testNetworkKeyIsScrubbed),
        cmocka_unit_test(testNetworkConfigDataIsScrubbed),
        cmocka_unit_test(testNonSensitiveDataUntouched),
    };

    return cmocka_run_group_tests(tests, NULL, NULL);
}
