#ifndef MACGL_ABI_H
#define MACGL_ABI_H

#include <stdint.h>

#define MACGL_ACCELERATOR_CLASS "MacVirtIOGPUAccelerator"
#define MACGL_CLIENT_TYPE 0x6d676c33
#define MACGL_VRAM_MB_KEY "VRAM,totalMB"
#define MACGL_FRAMEBUFFER_CLASS "MacVirtIOGPU"
/* A kIOMessageServicePropertyChange to the framebuffer's interest clients says these changed, once WindowServer lists
 * a mode of that size. */
#define MACGL_HOST_WIDTH_KEY "MacGLHostWidth"
#define MACGL_HOST_HEIGHT_KEY "MacGLHostHeight"

/* SCREEN_ATTACH imports the screen once per client: a second attach adds nothing, and RESOURCE_DETACH of its handle
 * ends the import. */
/* SURFACE_SET_RESOURCE returns shown: the screen shows the resource, so the client may stop writing its pixels. */
/* IOSURFACE_DRAWN returns kIOReturnUnsupported without the IOSurface plugin: the client then reads the resource back
 * itself. */
/* RESOURCE_BACK keeps the client's memory wired until the resource is gone. */
enum macgl_method {
    MACGL_METHOD_GET_CAPSET,
    MACGL_METHOD_RESOURCE_CREATE,
    MACGL_METHOD_RESOURCE_DESTROY,
    MACGL_METHOD_TRANSFER,
    MACGL_METHOD_SUBMIT,
    MACGL_METHOD_WAIT,
    MACGL_METHOD_SURFACE_SIZE,
    MACGL_METHOD_SURFACE_WRITE,
    MACGL_METHOD_SURFACE_READ,
    MACGL_METHOD_SURFACE_REGION,
    MACGL_METHOD_SCREEN_ATTACH,
    MACGL_METHOD_SCREEN_PRESENT,
    MACGL_METHOD_SURFACE_SET_RESOURCE,
    MACGL_METHOD_SURFACE_RESOURCE,
    MACGL_METHOD_RESOURCE_ATTACH,
    MACGL_METHOD_RESOURCE_DETACH,
    MACGL_METHOD_SCREEN_READ,
    MACGL_METHOD_RESOURCE_BACK,
    MACGL_METHOD_IOSURFACE_DRAWN,
    MACGL_METHOD_COUNT,
};

enum {
    MACGL_WAIT_NOWAIT = 1,
};

#define MACGL_GA_CLIENT_TYPE 0x6d676c32

enum macgl_ga_method {
    MACGL_GA_METHOD_SYNCHRONIZE,
    MACGL_GA_METHOD_COPY_REGION,
    MACGL_GA_METHOD_COUNT,
};

struct macgl_resource_create {
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t size;
};

struct macgl_resource {
    uint32_t handle;
    uint32_t size;
};

struct macgl_iosurface_drawn {
    uint32_t surface;
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t pad;
    uint64_t offset;
};

struct macgl_transfer {
    uint32_t handle;
    uint32_t to_host;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
    uint32_t x, y, z;
    uint32_t width, height, depth;
    uint32_t pad;
    uint64_t offset;
};

enum {
    MACGL_MAX_RECTS = 32,
};

enum {
    MACGL_REGION_FRAMEBUFFER = 1 << 0,
};

struct macgl_rect {
    int32_t x, y, width, height;
};

/* count 0 with a non-empty bounds: more rects than MACGL_MAX_RECTS, use the bounds. */
struct macgl_region {
    struct macgl_rect bounds;
    uint32_t count;
    uint32_t screen_generation;
    uint32_t flags;
    struct macgl_rect rects[MACGL_MAX_RECTS];
};

struct macgl_present {
    uint64_t fence;
    uint32_t screen_generation;
    uint32_t count;
    struct macgl_rect rects[MACGL_MAX_RECTS];
};

/* Mesa's VIRGL_MAX_CMDBUF_DWORDS in bytes: virgl flushes a command buffer only once it is that full. */
enum {
    MACGL_MAX_COMMAND_BYTES = (64 * 1024 + 1024) * 4,
};

/* Followed by uint32_t handles[handle_count] and the command stream. */
struct macgl_submit {
    uint32_t command_bytes;
    uint32_t handle_count;
};

#endif
