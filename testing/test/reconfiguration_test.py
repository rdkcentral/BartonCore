# ------------------------------ tabstop = 4 ----------------------------------
#
# If not stated otherwise in this file or this component's LICENSE file the
# following copyright and licenses apply:
#
# Copyright 2026 Comcast Cable Communications Management, LLC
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
# Verifies that a device being reconfigured stays readable through the public API, and that clients are told when its
# reconfiguration finishes.
#
# Reconfiguration has no public trigger, and the startup path can't be re-run in-process (the Matter
# SDK can't be re-initialized), so the tests call the library's exported deviceServiceReconfigureDevice()
# directly: with a long delay it marks the device pending while the deferred work never runs (it is
# cancelled at teardown or on device removal); with no delay it runs the reconfiguration.
#

import ctypes
import time
from queue import Empty, Queue

import pytest
from gi.repository import BCore
from testing.utils.barton_utils import commission_device

# Far beyond the test's lifetime, so the scheduled reconfiguration never actually runs.
DEFERRED_RECONFIGURATION_DELAY_SECS = 3600

# Generous bound for a real reconfiguration of a reachable Matter device.
RECONFIGURATION_TIMEOUT_SECS = 60

# Below the 60 s the removal path waits when it cannot cancel and must wait for the task instead, with
# room for the Matter driver's own removal work (up to two 15 s device operations) on a slow host.
REMOVAL_CANCEL_BOUND_SECS = 50

# Below the 120 s stop waits for a running reconfiguration, with room for stopping the Matter subsystem.
STOP_CANCEL_BOUND_SECS = 60

# How long to wait for the event of a report stored after a reconfiguration completed, before
# treating a mismatch between the reconfiguration's last event and the stored value as a failure.
LATE_EVENT_GRACE_SECS = 2

pytestmark = [
    pytest.mark.requires_matterjs,
]


def _barton_library():
    """Return a handle to the libBartonCore instance already loaded by the GI bindings."""
    with open("/proc/self/maps", encoding="utf-8") as maps:
        for line in maps:
            if "libBartonCore.so" in line:
                return ctypes.CDLL(line.split()[-1])

    raise RuntimeError("libBartonCore is not loaded")


def _request_reconfiguration(uuid, delay_secs):
    lib = _barton_library()
    # Hand-written binding: keep in sync with the declaration in api/c/public/private/deviceServicePrivate.h.
    # deviceServiceReconfigureDevice(deviceUuid, delaySeconds, completedCallback, allowAsap)
    lib.deviceServiceReconfigureDevice.argtypes = [
        ctypes.c_char_p,
        ctypes.c_uint32,
        ctypes.c_void_p,
        ctypes.c_bool,
    ]
    lib.deviceServiceReconfigureDevice.restype = None
    lib.deviceServiceReconfigureDevice(uuid.encode(), delay_secs, None, False)


def _begin_reconfiguration(uuid):
    """Mark a device as pending reconfiguration without letting the deferred work run."""
    _request_reconfiguration(uuid, DEFERRED_RECONFIGURATION_DELAY_SECS)


def _is_reconfiguration_pending(uuid):
    lib = _barton_library()
    # Hand-written binding: keep in sync with the declaration in api/c/public/private/deviceServicePrivate.h.
    lib.deviceServiceIsReconfigurationPending.argtypes = [ctypes.c_char_p]
    lib.deviceServiceIsReconfigurationPending.restype = ctypes.c_bool

    return lib.deviceServiceIsReconfigurationPending(uuid.encode())


def test_queries_during_reconfiguration_return_the_device(
    default_environment, matter_temperature_sensor
):
    """A device whose reconfiguration is pending is still served by single-device and list queries."""
    client = default_environment.get_client()

    device = commission_device(
        default_environment, matter_temperature_sensor, "environmentalSensor"
    )
    uuid = device.props.uuid

    _begin_reconfiguration(uuid)
    assert _is_reconfiguration_pending(uuid)

    assert client.get_device_by_id(uuid) is not None
    assert client.get_device_by_uri(f"/{uuid}") is not None

    all_uuids = [d.props.uuid for d in client.get_devices()]
    assert uuid in all_uuids

    class_uuids = [
        d.props.uuid for d in client.get_devices_by_device_class("environmentalSensor")
    ]
    assert uuid in class_uuids


def test_device_stays_readable_while_reconfiguring(
    default_environment, matter_temperature_sensor
):
    """A real reconfiguration reports device-configuration-completed, and the device stays readable throughout.

    The lookups made while it runs are a smoke check: the record is replaced in about a millisecond, so they would
    rarely land on it. The unit tests check that window deterministically.

    Every cached resource whose last resource-updated arrived before the completion event, with none after it, must
    have had the stored value in that event: the reconfiguration's change events end with the stored value. (An event
    arriving after completion would be a later report, which the client applies anyway.)

    This device's reconfiguration reports cached resources on its own (firmwareVersion, identifySeconds and
    temperature), so the test doesn't arrange a change. It fails if no resource is compared, rather than pass without
    checking anything.
    """
    client = default_environment.get_client()

    device = commission_device(
        default_environment, matter_temperature_sensor, "environmentalSensor"
    )
    uuid = device.props.uuid

    finished = Queue()
    updates = []  # (uri, value, caching policy) of each resource-updated for the device, in order
    updates_at_completion = []

    def _on_resource_updated(_client, event):
        resource = event.props.resource

        if resource.props.device_uuid == uuid:
            updates.append(
                (
                    resource.props.uri,
                    resource.props.value,
                    resource.props.caching_policy,
                )
            )

    def _on_finished(_client, event, succeeded):
        if event.props.uuid == uuid:
            updates_at_completion.append(len(updates))
            finished.put(succeeded)

    updated_handler = client.connect(
        BCore.CLIENT_SIGNAL_NAME_RESOURCE_UPDATED, _on_resource_updated
    )

    completed_handler = client.connect(
        BCore.CLIENT_SIGNAL_NAME_DEVICE_CONFIGURATION_COMPLETED,
        lambda c, e: _on_finished(c, e, True),
    )
    failed_handler = client.connect(
        BCore.CLIENT_SIGNAL_NAME_DEVICE_CONFIGURATION_FAILED,
        lambda c, e: _on_finished(c, e, False),
    )

    try:
        _request_reconfiguration(uuid, 0)

        deadline = time.monotonic() + RECONFIGURATION_TIMEOUT_SECS
        succeeded = None

        while succeeded is None:
            assert time.monotonic() < deadline, "reconfiguration did not finish"
            assert client.get_device_by_id(uuid) is not None
            assert uuid in [d.props.uuid for d in client.get_devices()]

            try:
                succeeded = finished.get_nowait()
            except Empty:
                pass

        assert succeeded
        assert not _is_reconfiguration_pending(uuid)
        assert client.get_device_by_id(uuid) is not None

        completion = updates_at_completion[0]
        before = {uri: (value, caching) for uri, value, caching in updates[:completion]}
        compared = 0

        for uri, (value, caching) in before.items():
            if caching != BCore.ResourceCachingPolicy.ALWAYS:
                continue

            stored = client.get_resource_by_uri(uri)
            assert stored is not None

            if stored.props.value != value:
                # A report stored after completion sends its own event; give it time to arrive.
                time.sleep(LATE_EVENT_GRACE_SECS)

            if uri in {later_uri for later_uri, _, _ in updates[completion:]}:
                continue

            compared += 1
            assert (
                stored.props.value == value
            ), f"{uri}: last event {value!r}, stored {stored.props.value!r}"

        assert (
            compared > 0
        ), "no cached resource was compared, so the test checked nothing; the reconfiguration normally reports several"
    finally:
        client.disconnect(updated_handler)
        client.disconnect(completed_handler)
        client.disconnect(failed_handler)


def test_remove_device_cancels_pending_reconfiguration(
    default_environment, matter_temperature_sensor
):
    """Removing a device whose reconfiguration has not started cancels it instead of waiting for it."""
    client = default_environment.get_client()

    device = commission_device(
        default_environment, matter_temperature_sensor, "environmentalSensor"
    )
    uuid = device.props.uuid

    _begin_reconfiguration(uuid)
    assert _is_reconfiguration_pending(uuid)

    start = time.monotonic()
    assert client.remove_device(uuid)
    assert time.monotonic() - start < REMOVAL_CANCEL_BOUND_SECS

    assert not _is_reconfiguration_pending(uuid)
    assert client.get_device_by_id(uuid) is None


def test_stop_cancels_pending_reconfiguration(
    default_environment, matter_temperature_sensor
):
    """Stopping the client while a reconfiguration is pending cancels it instead of waiting for it, and sends no
    configuration event for it."""
    client = default_environment.get_client()

    device = commission_device(
        default_environment, matter_temperature_sensor, "environmentalSensor"
    )
    uuid = device.props.uuid

    configuration_events = []

    def _on_configuration_event(_client, event):
        if event.props.uuid == uuid:
            configuration_events.append(event)

    client.connect(
        BCore.CLIENT_SIGNAL_NAME_DEVICE_CONFIGURATION_COMPLETED,
        _on_configuration_event,
    )
    client.connect(
        BCore.CLIENT_SIGNAL_NAME_DEVICE_CONFIGURATION_FAILED,
        _on_configuration_event,
    )

    _begin_reconfiguration(uuid)
    assert _is_reconfiguration_pending(uuid)

    start = time.monotonic()
    client.stop()
    assert time.monotonic() - start < STOP_CANCEL_BOUND_SECS

    assert not configuration_events
