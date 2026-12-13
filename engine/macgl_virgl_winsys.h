#ifndef MACGL_VIRGL_WINSYS_H
#define MACGL_VIRGL_WINSYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macgl_abi.h"

struct pipe_fence_handle;
struct virgl_winsys;

struct macgl_screen {
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t generation;
    uint32_t format;
};

/* The engine owns connect and keeps it open for the whole process; the winsys never closes it. */
struct virgl_winsys *macgl_virgl_winsys_create(uint32_t connect);
bool macgl_virgl_winsys_attach_screen(struct virgl_winsys *vws, struct macgl_screen *screen);
bool macgl_virgl_winsys_present_screen(struct virgl_winsys *vws, const struct macgl_present *present);
uint64_t macgl_virgl_winsys_fence_id(struct pipe_fence_handle *fence);
bool macgl_virgl_winsys_publish(struct virgl_winsys *vws, uint32_t sid, uint32_t handle, bool *shown);
uint32_t macgl_virgl_winsys_video_memory_mb(struct virgl_winsys *vws);
bool macgl_virgl_winsys_back(struct virgl_winsys *vws, uint32_t handle, uintptr_t address, size_t length);
bool macgl_virgl_winsys_iosurface_drawn(struct virgl_winsys *vws, uint32_t surface, uint32_t handle, uint32_t width,
                                        uint32_t height, uint32_t stride, uint64_t offset);
bool macgl_virgl_winsys_read_back(struct virgl_winsys *vws, uint32_t handle, uint32_t width, uint32_t height,
                                  uint32_t stride, uint64_t offset);

#endif
