#ifndef MACGL_ENGINE_H
#define MACGL_ENGINE_H

#include <IOSurface/IOSurface.h>
#include <pthread.h>

#include "gli.h"
#include "macgl_dispatch.h"
#include "macgl.h"

struct macgl_apple_fence {
    GLuint name;
    struct pipe_fence_handle *fence;
};

struct macgl_iosurface_texture {
    GLuint name;
    IOSurfaceRef surface; /* NULL for a window surface texture (parameters 997-999) */
    uint32_t seed;
    unsigned frame;
    uint32_t handle;
    GLint params[8];
    struct macgl_context *drawn_by;
    struct pipe_resource *readback;
};

struct macgl_iosurface_binding {
    GLenum unit;
    GLenum target;
    GLuint name;
};

struct macgl_shared {
    unsigned refcount;
    struct macgl_context *members;
    struct macgl_iosurface_texture *iosurfaces; /* changed under surface.c's iosurface_lock */
    unsigned iosurface_count;
};

struct macgl_window_drawable;

struct macgl_context {
    struct macgl_entry entry; /* first: entries find it from the GLIContext */
    uint32_t magic;
    struct macgl_shared *shared;
    struct macgl_context *next_shared;
    struct macgl_st_context *st;
    struct macgl_st_drawable *drawable;
    struct macgl_window_drawable **windows;
    unsigned window_count;
    uintptr_t serial;
    pthread_t binder; /* under context.c's shared_lock */
    struct macgl_visual visual;
    bool core;
    GLuint drawable_type;
    bool unflipped;
    bool screen;
    union {
        GLIOffscreenData offscreen;
        GLIWindowData window;
    } target;
    void *pixels;
    size_t pixels_size;
    GLint swap_interval;
    void (*flush_notify)(uint32_t cid, uint32_t wid, uint32_t sid, const void *rects, uint32_t swap_interval);
    bool notify_pending;
    uint64_t vertical_blank;
    GLint unpack_row_bytes;
    GLint pack_row_bytes;
    GLenum transform_hint;
    GLint rasterization;
    bool pixel_reads_refused;
    struct macgl_apple_fence *fences;
    GLsizei fence_count;
    void *profiler_storage;
    struct macgl_iosurface_binding *iosurface_bindings;
    unsigned iosurface_binding_count;
};

struct macgl_host {
    GLIFlushFn flush;
    GLIBindSurfaceFn bind_surface;
    io_service_t accelerator;
};

extern struct macgl_host macgl_host;

bool macgl_engine_init(void);
unsigned macgl_dispatch_entries(void);
void macgl_context_init(void);
uint32_t macgl_display_mask(void);
uint32_t macgl_renderer_id(void);
uint32_t macgl_renderer_flags(void);

struct macgl_context *macgl_context_from(GLIContext rend);
void macgl_context_renew_serial(struct macgl_context *ctx);
void macgl_context_bind(struct macgl_context *ctx);
void macgl_drawable_notify(struct macgl_context *ctx);

void macgl_visual_from_format(const GLIPixelFormat *format, struct macgl_visual *visual);
GLuint macgl_color_modes(void);
GLuint macgl_size_mode(int bits);
GLuint macgl_accum_mode(int bits);

bool macgl_window_supported(void);
bool macgl_window_bind(GLIWindowData *window);
bool macgl_window_size(const GLIWindowData *window, int *width, int *height);
bool macgl_surface_write(uint32_t sid, const void *pixels, size_t rowbytes, int width, int height);
bool macgl_surface_read(uint32_t sid, void *pixels, size_t rowbytes, int width, int height);
struct macgl_region;
bool macgl_surface_region(uint32_t sid, struct macgl_region *region);
bool macgl_surface_resource(uint32_t sid, uint32_t *handle, int *width, int *height, uint32_t *format);
CGLError macgl_surface_texture(struct macgl_context *ctx, GLenum pname, const GLint *params);
CGLError macgl_iosurface_texture(struct macgl_context *ctx, const GLint *params);
void macgl_iosurface_refresh(struct macgl_context *ctx, GLenum target, GLuint name);
void macgl_iosurface_forget(struct macgl_shared *shared, GLuint name);
void macgl_iosurface_forget_bound(struct macgl_context *ctx, GLenum target);
void macgl_iosurface_forget_all(struct macgl_shared *shared);
void macgl_iosurface_mark_attached(struct macgl_context *ctx, GLuint name);
void macgl_iosurface_mark_framebuffer(struct macgl_context *ctx);
void macgl_iosurface_refresh_framebuffer(struct macgl_context *ctx);
void macgl_iosurface_write_back(struct macgl_context *ctx);
void macgl_window_flush(const GLIWindowData *window, int height);

void macgl_drawable_install_entries(void);
void macgl_apple_install_entries(void);
GLint macgl_bytes_per_pixel(GLenum format, GLenum type);
void macgl_apple_destroy_fences(struct macgl_context *ctx);
void macgl_drawable_destroy_all(struct macgl_context *ctx);
void macgl_drawable_refresh_texture(struct macgl_context *ctx);

#endif
