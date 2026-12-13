#ifndef MAC_VIRTIO_GPU_SURFACE_CACHE_H
#define MAC_VIRTIO_GPU_SURFACE_CACHE_H

#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

/* The accelerator and its IOSurface plugin (PlugIns/MacVirtIOGPUIOSurface.kext) do not link each other: the plugin
 * links IOSurface.kext, whose compatible version differs between releases, and they meet through callPlatformFunction
 * with these tables. */
#define MACGL_SURFACE_CACHE_FUNCTION "org.macgl.SurfaceCache"

struct MacglReadBack {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t offset;
};

struct MacglSurfaceCacheHost {
    void *host;
    IOReturn (*readBack)(void *host, OSObject *resource, const MacglReadBack *readBack);
};

struct MacglSurfaceCache {
    void *cache;
    IOReturn (*drawn)(void *cache, task_t task, uint32_t surface, OSObject *resource, const MacglReadBack *readBack);
    /* Called before the resource goes: what only it holds is written into the IOSurface first. */
    void (*resourceGone)(void *cache, OSObject *resource);
};

#endif
