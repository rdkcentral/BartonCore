# ------------------------------ tabstop = 4 ----------------------------------
#
# If not stated otherwise in this file or this component's LICENSE file the
# following copyright and licenses apply:
#
# Copyright 2025 Comcast Cable Communications Management, LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0
#
# ------------------------------ tabstop = 4 ----------------------------------

#
# Created by Christian Leithner on 5/23/2025.
#

bcore_add_cmocka_test(
    NAME testSubsystemManager
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/subsystems/subsystemManagerTest.c
    WRAPPED_FUNCTIONS deviceServiceGetSystemProperty deviceServiceSetSystemProperty
    LINK_LIBRARIES BartonCoreStatic
    INCLUDES ${BARTON_PRIVATE_INCLUDES} ${PRIVATE_API_INCLUDES}
)

bcore_add_cmocka_test(
    NAME testDeviceService
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceServiceTest.c
    WRAPPED_FUNCTIONS
        jsonDatabaseRestore
        subsystemManagerRestoreConfig
        deviceDriverManagerGetDeviceDriversByDeviceClass
        sendDiscoveryStartedEvent
        sendDiscoveryStoppedEvent
        sendRecoveryStoppedEvent
        deviceDescriptorsListIsReady
    LINK_LIBRARIES BartonCoreStatic
    INCLUDES ${PRIVATE_API_INCLUDES} ${CMAKE_CURRENT_SOURCE_DIR}/src
)

bcore_add_cmocka_test(
    NAME testDeviceServiceReconfiguration
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceServiceReconfigurationTest.c
    WRAPPED_FUNCTIONS
        subsystemManagerInitialize
        subsystemManagerAllDriversStarted
        subsystemManagerShutdown
        subsystemManagerGetRegisteredSubsystems
        deviceEventProducerStartup
        deviceEventProducerShutdown
        deviceEventHandlerStartup
        deviceEventHandlerShutdown
        deviceServiceCommFailInit
        deviceServiceCommFailShutdown
        deviceServiceCommFailSetTimeoutSecs
        deviceStorageMonitorStart
        deviceStorageMonitorStop
        deviceDescriptorsInit
        deviceServiceDeviceDescriptorsDestroy
        deviceDriverManagerInitialize
        deviceDriverManagerStartDeviceDrivers
        deviceDriverManagerShutdown
        deviceDriverManagerGetDeviceDriver
        deviceDriverManagerGetDeviceDrivers
        initEventTracker
        shutDownEventTracker
        scheduleDelayTask
        cancelDelayTask
        sendDeviceServiceStatusEvent
        sendDeviceReconfigurationCompletedEvent
        sendDeviceReconfigurationFailedEvent
        sendDeviceRemovedEvent
        sendEndpointRemovedEvent
        jsonDatabaseRemoveDeviceById
        jsonDatabaseReplaceDevice
        jsonDatabaseGetResourceByUri
        sendResourceUpdatedEvent
        jsonDatabaseIsDeviceKnown
        sendMetadataUpdatedEvent
        threadPoolAddTask
        observabilityGaugeCreate
        observabilityGaugeRecord
    LINK_LIBRARIES BartonCoreStatic
    INCLUDES ${BARTON_PRIVATE_INCLUDES} ${PRIVATE_API_INCLUDES}
)

# The pending-reconfiguration gauge test needs a backend that records gauges.
if (TARGET testDeviceServiceReconfiguration AND BCORE_OBSERVABILITY_BACKEND STREQUAL "memory")
    target_compile_definitions(testDeviceServiceReconfiguration PRIVATE OBSERVABILITY_BACKEND_RECORDS_GAUGES)
endif()

bcore_add_cmocka_test(
    NAME testJsonDatabase
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/database/jsonDatabaseTest.c
    WRAPPED_FUNCTIONS
        storageLoad
        storageLoadJSON
        storageParse
        storageParseBad
        storageSave
        storageGetKeys
        storageDelete
        storageRestoreNamespace
        simpleProtectConfigData
        simpleUnprotectConfigData
    LINK_LIBRARIES BartonCoreStatic BartonCommon::xhDeviceHelper
    INCLUDES ${BARTON_PRIVATE_INCLUDES} ${PRIVATE_API_INCLUDES}
)

bcore_add_cmocka_test(
    NAME testDeviceDescriptorsAvailability
    TYPE unit
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceDescriptorsAvailabilityTest.c
    WRAPPED_FUNCTIONS b_core_property_provider_has_property
                      b_core_property_provider_get_property_as_string
                      deviceServiceSetSystemProperty
                      deviceServiceGetSystemProperty urlHelperDownloadFile

    LINK_LIBRARIES BartonCoreStatic xhDeviceDescriptors
    INCLUDES ${PRIVATE_API_INCLUDES}
)

if(TARGET testJsonDatabase)
    set(JSONDB_FIXTURES "${CMAKE_CURRENT_LIST_DIR}/etc")
    target_compile_definitions(testJsonDatabase PRIVATE -DFIXTURES_DIR="${JSONDB_FIXTURES}")
endif()

if(TARGET testDeviceDescriptorsAvailability)
    target_compile_definitions(testDeviceDescriptorsAvailability PRIVATE -DTEST_DIR="${CMAKE_CURRENT_LIST_DIR}/")
endif()

if (BCORE_ZIGBEE)
    bcore_add_cmocka_test(
            NAME testZigbeeSubsystem
            TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/subsystems/zigbee/zigbeeSubsystemTest.c
            WRAPPED_FUNCTIONS deviceServiceGetDevicesBySubsystem deviceServiceGetDeviceDescriptorForDevice
                              deviceServiceConfigurationGetFirmwareFileDir subsystemManagerRegister
            LINK_LIBRARIES BartonCoreStatic
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${PRIVATE_API_INCLUDES} ${BARTON_PRIVATE_INCLUDES}
    )

    bcore_add_cmocka_test(
            NAME testZigbeeDriverCommon
            TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/deviceDrivers/zigbee/zigbeeDriverCommonTest.c
            WRAPPED_FUNCTIONS deviceServiceGetDevicesBySubsystem
            LINK_LIBRARIES BartonCoreStatic
            INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${PRIVATE_API_INCLUDES}
    )
endif()

if (BCORE_MATTER)
    add_subdirectory("src/subsystems/matter")
endif()

bcore_add_cmocka_test(
    NAME testCommFail
    TYPE unit
    INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}/../src
        ${PROJECT_SOURCE_DIR}/api/c/public
        ${PRIVATE_API_INCLUDES}
        $<TARGET_PROPERTY:xhDeviceDescriptors,INCLUDE_DIRECTORIES>
    TEST_SOURCES
        src/commFailTest.c
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/deviceServiceCommFail.c
    LINK_LIBRARIES
        BartonCommon::xhTypes
        #glib-2 applied by configure_glib
)

bcore_add_cmocka_test(
    NAME deviceServiceConfigurationTest
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceServiceConfigurationTest.c
    WRAPPED_FUNCTIONS
    LINK_LIBRARIES BartonCoreStatic
    INCLUDES ${BARTON_PRIVATE_INCLUDES}
)

bcore_add_cmocka_test(
    NAME deviceCommunicationWatchdogTest
    INCLUDES ${PRIVATE_API_INCLUDES}
    TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceCommunicationWatchdogTest.c
    WRAPPED_FUNCTIONS b_core_property_provider_get_property_as_bool
    LINK_LIBRARIES BartonCoreStatic
)

bcore_add_cmocka_test(
    NAME testDeviceServiceHash
    TYPE unit
    TEST_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/deviceServiceHashTest.c
        ${CMAKE_CURRENT_SOURCE_DIR}/../src/deviceServiceHash.c
    WRAPPED_FUNCTIONS fread ferror
    LINK_LIBRARIES BartonCommon::xhLog BartonCommon::xhUtil
)

if (BCORE_MATTER)
    include(BCoreAddCppTest)
    include(BCoreConfigureGLib)

    # Observability no-op stub required by any test that compiles MQuickJsRuntime.cpp
    # directly (those tests don't link BartonCoreStatic which embeds the real backend).
    set(SBMD_OBS_NOOP_SRC ${PROJECT_SOURCE_DIR}/core/src/observability/noop/observabilityNoop.c)

    # Metrics implementations required by any test that compiles MQuickJsRuntime.cpp,
    # SbmdBundleLoader.cpp, SbmdHandlerInvoker.cpp, or SbmdLoader.cpp directly.
    # MQuickJsRuntimeMetrics and SbmdHandlerInvokerMetrics are included;
    # SbmdFactoryMetrics and SpecBasedMatterDeviceDriverMetrics are omitted
    # because the tests do not compile those monitored classes directly.
    set(SBMD_METRICS_SRC
        ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/metrics/MQuickJsRuntimeMetrics.cpp
        ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/metrics/SbmdHandlerInvokerMetrics.cpp
    )


    bcore_add_cpp_test(
        NAME testMatterDeviceEndpointMap
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/MatterDeviceEndpointMapTest.cpp
        LIBS BartonCoreStatic ${BCORE_MATTER_LIB} ${OPENSSL_LINK_LIBRARIES} gmock
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/api/c/public
                 ${CMAKE_BINARY_DIR}/matter-install/include/matter
                 ${PROJECT_SOURCE_DIR}/core
    )

    bcore_add_cpp_test(
        NAME testSbmdLifecycle
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdLifecycleTest.cpp
        LIBS BartonCoreStatic ${BCORE_MATTER_LIB} ${OPENSSL_LINK_LIBRARIES} gmock
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/api/c/public
                 ${CMAKE_BINARY_DIR}/matter-install/include/matter
                 ${PROJECT_SOURCE_DIR}/core
    )

    bcore_add_cpp_test(
        NAME testSbmdPrerequisites
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/sbmdPrerequisitesTest.cpp
        LIBS BartonCoreStatic ${BCORE_MATTER_LIB} ${OPENSSL_LINK_LIBRARIES} gmock
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/api/c/public
                 ${CMAKE_BINARY_DIR}/matter-install/include/matter
                 ${PROJECT_SOURCE_DIR}/core
    )

    bcore_add_cpp_test(
        NAME testResultBuilder
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/ResultBuilderTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testResultBuilder)
        target_link_libraries(testResultBuilder bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdLoader
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdLoaderTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdLoader)
        target_link_libraries(testSbmdLoader bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdResultExecutor
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdResultExecutorTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdResultExecutor)
        target_link_libraries(testSbmdResultExecutor bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdTlv
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdTlvTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdTlv)
        target_link_libraries(testSbmdTlv bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdDriver
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdDriverTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDriver.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDispatch.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdDriver)
        target_link_libraries(testSbmdDriver bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdDispatch
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdDispatchTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDispatch.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDriver.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdHandlerInvoker.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog cjson
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdDispatch)
        target_link_libraries(testSbmdDispatch bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdHandlerInvoker
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdHandlerInvokerTest.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdDriverTestSupport.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdHandlerInvoker.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog cjson
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdHandlerInvoker)
        target_link_libraries(testSbmdHandlerInvoker bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdFactory
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdFactoryTest.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDriver.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDispatch.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdFactory)
        target_link_libraries(testSbmdFactory bCoreConfig)
    endif()

    bcore_add_cpp_test(
        NAME testSbmdCameraWebrtc
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdCameraWebrtcTest.cpp
                ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdDriverTestSupport.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDriver.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDispatch.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdHandlerInvoker.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                ${SBMD_METRICS_SRC}
                ${SBMD_OBS_NOOP_SRC}
        LIBS mquickjs gmock BartonCommon::xhLog BartonCommon::xhConcurrent cjson
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/core
    )

    if (TARGET testSbmdCameraWebrtc)
        target_link_libraries(testSbmdCameraWebrtc bCoreConfig)
        target_compile_definitions(testSbmdCameraWebrtc PRIVATE -DSBMD_SPEC_DIR="${CMAKE_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/specs/")
    endif()

    # SBMD observability tests — only meaningful with the in-memory backend.
    if (BCORE_OBSERVABILITY_BACKEND STREQUAL "memory")
        bcore_add_cpp_test(
            NAME testSbmdObservability
            SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/SbmdObservabilityTest.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDriver.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/SbmdDispatch.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdHandlerInvoker.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdLoader.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdResultExecutor.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdJsUtil.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsRuntime.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/SbmdBundleLoader.cpp
                    ${PROJECT_SOURCE_DIR}/core/deviceDrivers/matter/sbmd/mquickjs/MQuickJsStdlib.c
                    ${SBMD_METRICS_SRC}
                    ${PROJECT_SOURCE_DIR}/core/src/observability/memory/observabilityMemory.c
            LIBS mquickjs gmock BartonCommon::xhLog BartonCommon::xhConcurrent cjson
            INCLUDES ${BARTON_PRIVATE_INCLUDES}
                     ${PROJECT_SOURCE_DIR}/core
        )

        if (TARGET testSbmdObservability)
            target_link_libraries(testSbmdObservability bCoreConfig)
        endif()
    endif()

    if (BUILD_TESTING)
        bcore_configure_glib()
    endif()
endif()

# Observability metrics test — only meaningful with the in-memory backend.
if (BCORE_OBSERVABILITY_BACKEND STREQUAL "memory")
    bcore_add_cmocka_test(
        NAME testObservabilityMetrics
        TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/observabilityMetricsTest.c
        LINK_LIBRARIES BartonCoreStatic cjson
        INCLUDES ${BARTON_PRIVATE_INCLUDES}
    )
endif()

# ONVIF standalone unit tests (SOAP client + WS-Discovery). They compile the ONVIF units directly
# and only need glib/libcurl/libxml2 — no BartonCoreStatic — so they build without Matter.
if (BCORE_ONVIF AND BUILD_TESTING)
    include(BCoreAddCppTest)
    include(BCoreConfigureGLib)
    include(FindPkgConfig)

    pkg_check_modules(ONVIF_TEST_XML REQUIRED libxml-2.0)
    pkg_check_modules(ONVIF_TEST_CURL REQUIRED libcurl)

    set(ONVIF_DIR ${PROJECT_SOURCE_DIR}/core/deviceDrivers/onvif)

    bcore_add_cpp_test(
        NAME testOnvifSoapClient
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/OnvifSoapClientTest.cpp
                ${ONVIF_DIR}/OnvifSoapClient.cpp
                ${ONVIF_DIR}/OnvifXml.cpp
        LIBS ${ONVIF_TEST_CURL_LINK_LIBRARIES} ${ONVIF_TEST_XML_LINK_LIBRARIES} gmock BartonCommon::xhXmlHelper
        INCLUDES ${ONVIF_DIR} ${ONVIF_TEST_XML_INCLUDE_DIRS} ${ONVIF_TEST_CURL_INCLUDE_DIRS}
    )

    bcore_add_cpp_test(
        NAME testOnvifWsDiscovery
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/OnvifWsDiscoveryTest.cpp
                ${ONVIF_DIR}/OnvifWsDiscovery.cpp
                ${ONVIF_DIR}/OnvifXml.cpp
        LIBS ${ONVIF_TEST_XML_LINK_LIBRARIES} gmock BartonCommon::xhXmlHelper
        INCLUDES ${ONVIF_DIR} ${ONVIF_TEST_XML_INCLUDE_DIRS}
    )

    # Driver wiring test: compiles the driver with the device-service C API replaced by FFF fakes,
    # so registration, the springboard executes, and the destroy path are covered without Matter.
    bcore_add_cpp_test(
        NAME testOnvifDeviceDriver
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/OnvifDeviceDriverTest.cpp
                ${ONVIF_DIR}/OnvifDeviceDriver.cpp
                ${ONVIF_DIR}/OnvifSoapClient.cpp
                ${ONVIF_DIR}/OnvifWsDiscovery.cpp
                ${ONVIF_DIR}/OnvifXml.cpp
        LIBS ${ONVIF_TEST_CURL_LINK_LIBRARIES} ${ONVIF_TEST_XML_LINK_LIBRARIES} gmock
             xhDeviceDescriptors BartonCommon::xhTypes BartonCommon::xhLog BartonCommon::xhUtil
             BartonCommon::xhXmlHelper
        INCLUDES ${ONVIF_DIR} ${BARTON_PRIVATE_INCLUDES} ${PRIVATE_API_INCLUDES}
                 ${PROJECT_SOURCE_DIR}/api/c/public ${FFF_INCLUDE_DIR}
                 ${ONVIF_TEST_XML_INCLUDE_DIRS} ${ONVIF_TEST_CURL_INCLUDE_DIRS}
    )

    if (TARGET testOnvifDeviceDriver)
        target_compile_definitions(testOnvifDeviceDriver PRIVATE BARTON_CONFIG_ONVIF)
    endif()

    bcore_configure_glib()
endif()
