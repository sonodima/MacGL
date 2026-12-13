#ifndef MAC_VIRTIO_GPU_DEBUG_H
#define MAC_VIRTIO_GPU_DEBUG_H

#include <IOKit/IOLib.h>

void macglDenied(const char *what);

class IOService;
class IOUserClient;

/* Takes ownership of client: starts it or releases it. */
IOReturn macglStartClient(IOUserClient *client, IOService *provider, task_t task, void *securityID, UInt32 type,
                          IOUserClient **handler);

#endif
