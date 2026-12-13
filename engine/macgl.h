#ifndef MACGL_H
#define MACGL_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define MACGL_LEGACY_GL_VERSION 21

enum macgl_profile {
    MACGL_PROFILE_LEGACY,
    MACGL_PROFILE_CORE,
};

struct macgl_visual {
    int color_bits;
    int alpha_bits;
    int depth_bits;
    int stencil_bits;
    int accum_bits;
    bool double_buffer;
    bool stereo;
};

struct macgl_pbuffer {
    uint32_t sid;
    uint32_t target;
    bool alpha;
    int color_bits; /* the attaching context's; 0 for CGLTexImagePBuffer, which takes the pbuffer as it was made */
    int width;
    int height;
    int max_level;
    unsigned face;
    unsigned level;
};

struct macgl_renderer {
    const char *name;
    bool accelerated;
    unsigned video_memory_mb;
    unsigned texture_memory_mb;
    int legacy_version;
    int core_version;
};

struct macgl_context;
struct macgl_st_context;
struct macgl_st_drawable;
struct pipe_fence_handle;
struct pipe_resource;

bool macgl_st_init(void);
const struct macgl_renderer *macgl_st_renderer(void);
void *macgl_st_get_proc_address(const char *name);
void macgl_st_resolve_visual(struct macgl_visual *visual);

struct macgl_st_context *macgl_st_context_create(const struct macgl_visual *visual,
                                                 struct macgl_st_context *share,
                                                 enum macgl_profile profile, struct macgl_context *owner);
void macgl_st_context_destroy(struct macgl_st_context *ctx);
void macgl_st_context_copy(struct macgl_st_context *dst, struct macgl_st_context *src, unsigned mask);
bool macgl_st_make_current(struct macgl_st_context *ctx, struct macgl_st_drawable *draw);
void macgl_st_flush(struct macgl_st_context *ctx, bool finish, bool front);
void macgl_st_error(unsigned error, const char *function);
struct pipe_fence_handle *macgl_st_fence(struct macgl_st_context *ctx);
bool macgl_st_fence_finish(struct pipe_fence_handle *fence, bool wait);
void macgl_st_fence_destroy(struct pipe_fence_handle *fence);

struct macgl_st_drawable *macgl_st_drawable_create(const struct macgl_visual *visual, bool unflipped);
void macgl_st_drawable_forget(struct macgl_st_drawable *draw);
void macgl_st_drawable_destroy(struct macgl_st_drawable *draw);
bool macgl_st_drawable_resize(struct macgl_st_drawable *draw, int width, int height);
void macgl_st_drawable_size(const struct macgl_st_drawable *draw, int *width, int *height);
void macgl_st_drawable_swap(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, bool keep_front);
void macgl_st_drawable_flush_frame(struct macgl_st_context *ctx, struct macgl_st_drawable *draw);
bool macgl_st_drawable_publish(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, uint32_t sid,
                               bool *shown);
uint32_t macgl_st_drawable_published(const struct macgl_st_drawable *draw);
bool macgl_st_bind_texture(struct macgl_st_context *ctx, bool rectangle, uint32_t handle, int width, int height,
                           uint32_t format, bool opaque);
bool macgl_st_bind_screen_texture(struct macgl_st_context *ctx, bool rectangle, bool opaque);
bool macgl_st_drawable_texture(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, bool front,
                               bool rectangle, bool opaque);
void macgl_st_drawable_refresh_texture(struct macgl_st_context *ctx, struct macgl_st_drawable *draw);
struct macgl_region;
void macgl_st_drawable_load_screen(struct macgl_st_drawable *draw, const struct macgl_region *region);
const char *macgl_renderer_name(void);
bool macgl_st_drawable_attach_display(struct macgl_st_drawable *draw);
bool macgl_st_drawable_present_display(struct macgl_st_context *ctx, struct macgl_st_drawable *draw);
void macgl_st_drawable_load(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, void *pixels, size_t stride);
bool macgl_st_drawable_present(struct macgl_st_context *ctx, struct macgl_st_drawable *draw);
bool macgl_st_drawable_read(struct macgl_st_context *ctx, struct macgl_st_drawable *draw,
                            void *pixels, size_t stride, int width, int height);

bool macgl_st_read_back_texture(struct macgl_st_context *ctx, unsigned name, int width, int height, uint32_t surface,
                                struct pipe_resource **readback, uintptr_t memory, size_t length, size_t offset,
                                size_t stride, bool *lazy);
void macgl_st_release_read_back(struct pipe_resource **readback);

bool macgl_st_drawable_attach_pbuffer(struct macgl_st_drawable *draw, const struct macgl_pbuffer *pbuffer);
bool macgl_st_bind_pbuffer(struct macgl_st_context *ctx, const struct macgl_pbuffer *pbuffer);

void macgl_drawable_present(struct macgl_context *ctx);
bool macgl_surface_exists(uint32_t sid);
void macgl_surface_next_frame(void);
uint32_t macgl_connection(void);

void macgl_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern bool macgl_debug;

#endif
