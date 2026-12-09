# Adding Zigbee Support to Barton

Barton interacts with a Zigbee stack through its ZHAL layer (see libs/zhal) which uses JSON payloads over IPC to another process that hosts the running Zigbee stack.

The reference implementation on top of Silab's Gecko SDK will be made available in the future. Until then, the ZHAL API can be implemented on top of any other Zigbee stack.

## ZHAL endpoint

Barton connects to the Zigbee stack over the endpoint given by the `ZHAL_ENDPOINT` system property or, when that is not set, the `ZHAL_ENDPOINT` environment variable: `unix:<absolute path>` or `tcp:<ipv4>:<port>`. When neither is set, the default compiled into the ZHAL client library is used, which is a Unix domain socket. The Zigbee stack (server) must be configured with the same endpoint.
