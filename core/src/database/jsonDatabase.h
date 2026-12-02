//------------------------------ tabstop = 4 ----------------------------------
//
// If not stated otherwise in this file or this component's LICENSE file the
// following copyright and licenses apply:
//
// Copyright 2024 Comcast Cable Communications Management, LLC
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
//
// Created by mkoch201 on 5/4/18.
//

#pragma once


#include <device/icDevice.h>
#include <device/icDeviceEndpoint.h>
#include <device/icDeviceMetadata.h>
#include <device/icDeviceResource.h>
#include <icTypes/icLinkedList.h>

#define JSON_DATABASE_CURRENT_SCHEMA_VERSION "2"
#define JSON_DATABASE_SCHEMA_VERSION_KEY     "schemaVersion"
#define JSON_DATABASE_METADATA_MARKER        "/m/"
#define JSON_DATABASE_ENDPOINT_MARKER        "/ep/"

/**
 * Open or create our jsonDatabase.
 *
 * @return true on success (either opening existing or creating new)
 */
bool jsonDatabaseInitialize();

/**
 * Close the jsonDatabase and release any related resources.
 *
 * @param persist Whether or not to persist everything while shutting down
 */
void jsonDatabaseCleanup(bool persist);

/**
 * Reload the database from storage without flushing the current contents.  Basically
 * the equivalent of calling jsonDatabaseCleanup(false), and then jsonDatabaseInitialize(),
 * but this method is atomic under a lock to prevent races
 *
 * @return true on success
 */
bool jsonDatabaseReload();

/**
 * Restore a database from a previous backup without flushing the current contents.
 * Basically the equivalent of calling jsonDatabaseCleanup(false), and then jsonDatabaseInitialize(),
 * but this method is atomic under a lock to prevent races.
 *
 * @param tempRestoreDir The configuration directory to restore from.
 * @return True on success.
 */
bool jsonDatabaseRestore(const char *tempRestoreDir);

/**
 * Retrieve a system property by name.
 *
 * @param key the name of the system property
 * @param value the property value or NULL
 *
 * @param caller frees value output
 *
 * @return true on success
 */
bool jsonDatabaseGetSystemProperty(const char *key, char **value);

/**
 * Retrieve a map of all system properties
 *
 * @param map the map to populate
 * @return true on success
 */
bool jsonDatabaseGetAllSystemProperties(icStringHashMap *map);

/**
 * Set a system property
 *
 * @param key the name of the system property
 * @param value the property value
 *
 * @return true on success
 */
bool jsonDatabaseSetSystemProperty(const char *key, const char *value);

/**
 * Add a new device to the jsonDatabase.
 *
 * @param device the fully populated icDevice structure to insert into the jsonDatabase. Caller
 * still owns this structure when this call completes and is responsible for destroying it
 *
 * @return true on success
 */
bool jsonDatabaseAddDevice(icDevice *device);

/**
 * Called by jsonDatabaseReplaceDevice() with the database lock held, to merge data from the record currently stored
 * (liveDevice) into its replacement (newDevice) before the replacement is saved. liveDevice is the cached record
 * itself, lent for the call: only read it, and don't keep pointers into it (copy what newDevice needs). The callback
 * must not call back into the database. Return false to abandon the replacement and keep the stored record.
 */
typedef bool (*jsonDatabaseReplaceMergeFunc)(const icDevice *liveDevice, icDevice *newDevice, void *context);

/**
 * Atomically replace a device's stored record with a new one. Readers see either the old record or the new one,
 * never neither. The replacement is cached, then saved over the old record; if either step fails, the old record is
 * kept, in the cache and on disk.
 *
 * @param device the fully populated replacement, with URIs set. Caller still owns it. If merge is not NULL it is
 * modified by the merge: on success it then matches what was stored; on failure it may be partly merged.
 * @param merge optional callback that merges live data into the replacement (see jsonDatabaseReplaceMergeFunc)
 * @param mergeContext passed to merge
 * @param previous optional; on success, receives the record that was replaced, no longer cached (caller destroys it)
 *
 * @return true on success; false if the device is not stored, the merge declined, or the replacement could not be
 * cached or saved. On false the stored record is unchanged. (Should putting it back in the cache fail, which only an
 * allocation failure can cause, it is missing from the cache until the database is next loaded; the file on disk is
 * still unchanged.) Running out of memory while copying the replacement into the cache aborts the process rather than
 * caching a partial copy.
 */
bool jsonDatabaseReplaceDevice(icDevice *device,
                               jsonDatabaseReplaceMergeFunc merge,
                               void *mergeContext,
                               icDevice **previous);

/**
 * Add a new endpoint to the jsonDatabase.
 *
 * @param endpoint the fully populated icDeviceEndpoint structure to insert into the jsonDatabase. Caller
 * still owns this structure when this call completes and is responsible for destroying it
 *
 * @return true on success
 */
bool jsonDatabaseAddEndpoint(icDeviceEndpoint *endpoint);

/**
 * Retrieve all devices in the jsonDatabase.
 *
 * @return linked list of all devices, caller is responsible for destroying
 *
 * @see linkedListDestroy
 * @see deviceDestroy
 *
 */
icLinkedList *jsonDatabaseGetDevices();

/**
 * Retrieve all devices that have an endpoint with the given profile
 *
 * @param profileId the profile
 * @return linked list of devices, caller is responsible for destroying
 *
 * @see linkedListDestroy
 * @see deviceDestroy
 */
icLinkedList *jsonDatabaseGetDevicesByEndpointProfile(const char *profileId);

/**
 * Retrieve all devices that have an endpoint with the given device class
 *
 * @param deviceClass the device class
 * @return linked list of devices, caller is responsible for destroying
 *
 * @see linkedListDestroy
 * @see deviceDestroy
 */
icLinkedList *jsonDatabaseGetDevicesByDeviceClass(const char *deviceClass);

/**
 * Retrieve all devices that have an endpoint with the given device driver
 *
 * @param driverName the device driver name
 * @return linked list of devices, caller is responsible for destroying
 *
 * @see linkedListDestroy
 * @see deviceDestroy
 */
icLinkedList *jsonDatabaseGetDevicesByDeviceDriver(const char *deviceDriverName);

/**
 * Retrieve a device by its UUID
 *
 * @param uuid the uuid of the device
 * @return the device or NULL if not found.  Caller is responsible for destroying
 *
 * @see deviceDestroy
 */
icDevice *jsonDatabaseGetDeviceById(const char *uuid);


/**
 * Checks if URI (resource, endpoint or metadata) is accessible i.e. resolves to an
 * endpoint that has not been disabled.
 *
 * @param uri the uri of the resource, endpoint or metadata
 * @return true if accessible
 */
bool jsonDatabaseIsUriAccessible(const char *uri);

/**
 * Retrieve a device by its URI
 *
 * @param uri the uri of the device
 * @return the device or NULL if not found.  Caller is responsible for destroying
 *
 * @see deviceDestroy
 */
icDevice *jsonDatabaseGetDeviceByUri(const char *uri);

/**
 * Check if the provided device uuid is known to our database.
 *
 * @param uuid the uuid of the device
 * @return true if the device is known (in the database)
 */
bool jsonDatabaseIsDeviceKnown(const char *uuid);

/**
 * Remove a device
 *
 * @param uuid the uuid of the device
 * @return true if successful, false otherwise
 */
bool jsonDatabaseRemoveDeviceById(const char *uuid);

// Endpoints

/**
 * Retrieve all endpoints  with the given device profile
 *
 * @param profileId the endpoint profile
 * @return linked list of endpoints, caller is responsible for destroying
 *
 * @see linkedListDestroy
 * @see endpointDestroy
 */
icLinkedList *jsonDatabaseGetEndpointsByProfile(const char *profileId);

/**
 * Retrieve an endpoint by its id
 *
 * @param deviceUuid the device the endpoint belongs to
 * @param endpointId the id of the endpoint
 * @return the endpoint, or NULL if its not found.  Caller is responsible for destroying
 *
 * @see endpointDestroy
 */
icDeviceEndpoint *jsonDatabaseGetEndpointById(const char *deviceUuid, const char *endpointId);

/**
 * Retrieve an endpoint by its uri
 *
 * @param uri the uri of the endpoint
 * @return the endpoint, or NULL if its not found.  Caller is responsible for destroying
 *
 * @see endpointDestroy
 */
icDeviceEndpoint *jsonDatabaseGetEndpointByUri(const char *uri);

/**
 * Update an endpoint in the database.  Currently only its enabled flag is updated
 *
 * @param endpoint the endpoint to update
 * @return true if success, false otherwise
 */
bool jsonDatabaseSaveEndpoint(icDeviceEndpoint *endpoint);

// Resources
/**
 * Retrieve a resource by its uri
 *
 * @param uri the uri of the resource
 * @return the resource, or NULL if its not found.  Caller is responsible for destroying
 *
 * @see resourceDestroy
 */
icDeviceResource *jsonDatabaseGetResourceByUri(const char *uri);

/**
 * Update a resource in the database.  The following properties can be updated:
 * value
 * cachingPolicy
 * mode
 * dateOfLastSyncMillis
 *
 * @param resource the resource to update
 * @return true if success, false otherwise
 */
bool jsonDatabaseSaveResource(icDeviceResource *resource);

/**
 * Update only the value and dateOfLastSyncMillis of a stored resource, from resource, and then refresh resource's
 * mode and cachingPolicy from the stored one. Unlike jsonDatabaseSaveResource(), a copy read before the device's record
 * was replaced (for example by a reconfiguration) can't write the old model's mode or caching policy back. Saved to
 * storage at once unless the stored resource's mode has RESOURCE_MODE_LAZY_SAVE_NEXT. Aborts the process if memory runs
 * out copying the value (changes not yet saved to storage are then lost).
 *
 * @param resource the resource to take the value from, with its URI set
 * @return true if the stored resource was updated; false if it is not stored. A failure to write storage is logged, and
 * the change is then written with the device's next save or at cleanup.
 */
bool jsonDatabaseSaveResourceValue(icDeviceResource *resource);

/**
 * Update only the mode of a stored resource, from resource, and then refresh resource's value, cachingPolicy and
 * dateOfLastSyncMillis from the stored one. RESOURCE_MODE_SENSITIVE is kept if the stored resource has it. Unlike
 * jsonDatabaseSaveResource(), a copy read before the device's record was replaced can't write its old value back.
 * Saved to storage at once unless the new mode has RESOURCE_MODE_LAZY_SAVE_NEXT. Aborts the process if memory runs out
 * copying the stored value (changes not yet saved to storage are then lost).
 *
 * @param resource the resource to take the mode from, with its URI set
 * @return true if the stored resource was updated; false if it is not stored. A failure to write storage is logged, and
 * the change is then written with the device's next save or at cleanup.
 */
bool jsonDatabaseSaveResourceMode(icDeviceResource *resource);

/**
 * Update the dateOfLastSyncMillis of a resource.  Note that this is a lazy save and does not write to storage
 * immediately.
 *
 * @param resource the resource to update
 * @return true if success, false otherwise
 */
bool jsonDatabaseUpdateDateOfLastSyncMillis(icDeviceResource *resource);

// Metadata
/**
 * Retrieve a metadata by its uri
 *
 * @param uri the uri of the metadata
 * @return the metadata, or NULL if its not found.  Caller is responsible for destroying
 *
 * @see metadataDestroy
 */
icDeviceMetadata *jsonDatabaseGetMetadataByUri(const char *uri);

/**
 * Create or update a metadata in the database.  The value is the only property that can be updated.
 *
 * @param endpoint the metadata to update
 * @return true if success, false otherwise
 */
bool jsonDatabaseSaveMetadata(icDeviceMetadata *metadata);

/**
 * Get a list of resources matching the given regex
 *
 * @param uriRegex the regex to match
 * @return the resources that match the regex
 */
icLinkedList *jsonDatabaseGetResourcesByUriRegex(const char *uriRegex);

/**
 * Get a list of metadata matching the given regex
 *
 * @param uriRegex the regex to match
 * @return the metadata that match the regex
 */
icLinkedList *jsonDatabaseGetMetadataByUriRegex(const char *uriRegex);

/**
 * Add a new resource to an existing device/endpoint
 * @param ownerUri
 * @param resource the resource to add
 * @return true if successful
 */
bool jsonDatabaseAddResource(const char *ownerUri, icDeviceResource *resource);

/**
 * parse uri of metadata and stores endpoint id, device id and id to the provided
 * allocated locations.
 *
 * @param uri the uri of metadata
 * @param endpointId extracted endpoint id from uri of metadata on endpoint is stored
 * @param deviceId extracted device id from uri of metadata is stored
 * @param name extracted id from uri of metadata is stored
 *
 * @return true if uri is parsable
 */
bool parseMetadataUri(const char *uri, char *endpointId, char *deviceId, char *name);

/**
 * removes the specified metadata form the database
 *
 * @param uri the uri of metadata
 *
 * @return true if metadata is removed
 */
bool jsonDatabaseRemoveMetadataByUri(const char *uri);
