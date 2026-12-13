#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "frontend/sw_winsys.h"
#include "glapi/glapi.h"
#include "main/context.h"
#include "main/errors.h"
#include "main/teximage.h"
#include "main/texobj.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "softpipe/sp_public.h"
#include "state_tracker/st_context.h"
#include "state_tracker/st_format.h"
#include "state_tracker/st_gl_api.h"
#include "state_tracker/st_sampler_view.h"
#include "state_tracker/st_texture.h"
#include "sw/null/null_sw_winsys.h"
#include "virgl/virgl_public.h"
#include "virgl/virgl_winsys.h"
#include "util/format/u_format.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_surface.h"

#include "macgl.h"
#include "macgl_extensions.h"
#include "macgl_virgl_winsys.h"

struct macgl_st_context {
    struct st_context_iface *st;
    struct macgl_context *owner;
    struct macgl_st_drawable *bufferless;
};

struct macgl_st_drawable {
    struct st_framebuffer_iface base;
    struct st_visual visual;
    struct pipe_resource *textures[ST_ATTACHMENT_COUNT];
    struct pipe_resource *published;
    uint32_t published_handle;
    struct pipe_resource *destination;
    enum st_attachment_type destination_buffer;
    struct pipe_fence_handle *swap_fence;
    int width;
    int height;
    bool unflipped;
    bool pbuffer;
    bool bufferless;
    bool load_screen;
    bool sampled_in_place;
    struct macgl_region screen;
};

static struct {
    pthread_once_t once;
    bool ready;
    struct pipe_screen *screen;
    struct st_api *api;
    struct st_manager manager;
    struct macgl_renderer renderer;
    struct virgl_winsys *virgl;
    struct macgl_screen scanout;
    struct pipe_resource *scanout_resource;
    bool hidden_legacy[MESA_EXTENSION_COUNT];
    bool hidden_core[MESA_EXTENSION_COUNT];
} device = { .once = PTHREAD_ONCE_INIT };

static uint32_t drawable_ids;

static int manager_get_param(struct st_manager *manager, enum st_manager_param param)
{
    return param == ST_MANAGER_BROKEN_INVALIDATE;
}

static unsigned glsl_version(int gl_version)
{
    switch (gl_version) {
    case 20: return 110;
    case 21: return 120;
    case 30: return 130;
    case 31: return 140;
    case 32: return 150;
    default: return gl_version * 10;
    }
}

/* Apple's renderers offer at most 8 samples. */
enum { MAX_SAMPLES = 8 };

static int query_version(int limit, bool core)
{
    struct st_config_options options = { .max_glsl_version = glsl_version(limit), .max_samples = MAX_SAMPLES };
    int core_version = 0, compat_version = 0, es1 = 0, es2 = 0;

    device.api->query_versions(device.api, &device.manager, &options,
                               &core_version, &compat_version, &es1, &es2);
    return core ? core_version : compat_version;
}

/* The newest core version the running CGL can ask for: its profile flags reach 3.2 from 10.7 (Darwin 11) and 4.1 from
 * 10.9 (Darwin 13). */
static int system_core_version(void)
{
    char release[32];
    size_t size = sizeof(release);
    int darwin;

    if (sysctlbyname("kern.osrelease", release, &size, NULL, 0) != 0)
        return 0;
    darwin = atoi(release);
    if (darwin >= 13)
        return 41;
    if (darwin >= 11)
        return 32;
    return 0;
}

static struct pipe_screen *create_virgl_screen(void)
{
    struct virgl_winsys *winsys;
    struct pipe_screen *screen;

    if (getenv("MACGL_FORCE_SOFTPIPE"))
        return NULL;
    winsys = macgl_virgl_winsys_create(macgl_connection());
    if (!winsys)
        return NULL;
    screen = virgl_create_screen(winsys, NULL);
    if (!screen)
        winsys->destroy(winsys);
    else
        device.virgl = winsys;
    return screen;
}

static struct pipe_screen *create_softpipe_screen(void)
{
    struct sw_winsys *winsys = null_sw_create();
    struct pipe_screen *screen;

    if (!winsys)
        return NULL;
    screen = softpipe_create_screen(winsys);
    if (!screen)
        winsys->destroy(winsys);
    return screen;
}

static unsigned video_memory_mb(void)
{
    if (device.virgl)
        return macgl_virgl_winsys_video_memory_mb(device.virgl);
    return device.screen->get_param(device.screen, PIPE_CAP_VIDEO_MEMORY);
}

/* Applications call through the running system's libGL: an extension it lacks a command of must stay hidden. */
static void hide_extensions(bool *hidden, const bool *unannounced, const char *const *commands, void *libgl)
{
    for (unsigned i = 0; i < MESA_EXTENSION_COUNT; i++) {
        hidden[i] = unannounced[i];
        for (const char *name = commands[i]; name && *name && !hidden[i]; name += strlen(name) + 1)
            hidden[i] = !dlsym(libgl, name);
    }
}

static void device_init(void)
{
    bool accelerated = true;
    int core_limit = system_core_version();
    unsigned memory;
    void *libgl;

    device.screen = create_virgl_screen();
    if (!device.screen) {
        accelerated = false;
        device.screen = create_softpipe_screen();
    }
    if (!device.screen)
        return;
    device.api = st_gl_api_create();
    device.manager.screen = device.screen;
    device.manager.get_param = manager_get_param;
    libgl = dlopen("/System/Library/Frameworks/OpenGL.framework/Libraries/libGL.dylib", RTLD_LAZY);
    hide_extensions(device.hidden_legacy, macgl_unannounced_legacy, macgl_commands_legacy, libgl);
    hide_extensions(device.hidden_core, macgl_unannounced_core, macgl_commands_core, libgl);
    dlclose(libgl);

    memory = video_memory_mb();
    device.renderer = (struct macgl_renderer){
        .name = device.screen->get_name(device.screen),
        .accelerated = accelerated,
        .video_memory_mb = memory,
        /* CGL turns this into bytes in a GLint without clamping it. */
        .texture_memory_mb = MIN2(memory, 2047),
        .legacy_version = query_version(MACGL_LEGACY_GL_VERSION, false),
        .core_version = core_limit ? query_version(core_limit, true) : 0,
    };
    device.ready = true;
    macgl_log("renderer %s, legacy GL %d, core GL %d", device.renderer.name,
              device.renderer.legacy_version, device.renderer.core_version);
}

bool macgl_st_init(void)
{
    pthread_once(&device.once, device_init);
    return device.ready;
}

const struct macgl_renderer *macgl_st_renderer(void)
{
    return macgl_st_init() ? &device.renderer : NULL;
}

void *macgl_st_get_proc_address(const char *name)
{
    return (void *)_glapi_get_proc_address(name);
}

static const enum pipe_format color_alpha_formats[] = {
    PIPE_FORMAT_BGRA8888_UNORM, PIPE_FORMAT_RGBA8888_UNORM, PIPE_FORMAT_NONE,
};
static const enum pipe_format color_formats[] = {
    PIPE_FORMAT_BGRX8888_UNORM, PIPE_FORMAT_RGBX8888_UNORM,
    PIPE_FORMAT_BGRA8888_UNORM, PIPE_FORMAT_RGBA8888_UNORM, PIPE_FORMAT_NONE,
};
static const enum pipe_format depth_stencil_formats[] = {
    PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_S8_UINT_Z24_UNORM, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT,
    PIPE_FORMAT_NONE,
};
static const enum pipe_format depth_formats[] = {
    PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_X8Z24_UNORM, PIPE_FORMAT_Z32_UNORM, PIPE_FORMAT_Z32_FLOAT,
    PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_NONE,
};
static const enum pipe_format accum_formats[] = {
    PIPE_FORMAT_R16G16B16A16_SNORM, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT,
    PIPE_FORMAT_NONE,
};

static const enum pipe_format half_float_formats[] = {
    PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_NONE,
};
static const enum pipe_format float_formats[] = {
    PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_FORMAT_NONE,
};

static enum pipe_format choose_format(const enum pipe_format *candidates, unsigned bind)
{
    for (; *candidates != PIPE_FORMAT_NONE; candidates++) {
        if (device.screen->is_format_supported(device.screen, *candidates, PIPE_TEXTURE_2D, 0, 0, bind))
            return *candidates;
    }
    return PIPE_FORMAT_NONE;
}

static const enum pipe_format *color_candidates(const struct macgl_visual *visual)
{
    switch (visual->color_bits) {
    case 64: return half_float_formats;
    case 128: return float_formats;
    default: return visual->alpha_bits > 0 ? color_alpha_formats : color_formats;
    }
}

static void visual_from_macgl(struct st_visual *out, const struct macgl_visual *in)
{
    memset(out, 0, sizeof(*out));
    out->color_format = choose_format(color_candidates(in), PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    out->buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK;
    if (in->double_buffer)
        out->buffer_mask |= ST_ATTACHMENT_BACK_LEFT_MASK;
    if (in->stencil_bits > 0)
        out->depth_stencil_format = choose_format(depth_stencil_formats, PIPE_BIND_DEPTH_STENCIL);
    else if (in->depth_bits > 0)
        out->depth_stencil_format = choose_format(depth_formats, PIPE_BIND_DEPTH_STENCIL);
    if (out->depth_stencil_format != PIPE_FORMAT_NONE)
        out->buffer_mask |= ST_ATTACHMENT_DEPTH_STENCIL_MASK;
    if (in->accum_bits > 0)
        out->accum_format = choose_format(accum_formats, PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
}

void macgl_st_resolve_visual(struct macgl_visual *visual)
{
    struct st_visual resolved;

    visual_from_macgl(&resolved, visual);
    visual->color_bits = util_format_get_blocksizebits(resolved.color_format);
    visual->depth_bits = visual->stencil_bits = visual->accum_bits = 0;
    if (resolved.depth_stencil_format != PIPE_FORMAT_NONE) {
        visual->depth_bits =
            util_format_get_component_bits(resolved.depth_stencil_format, UTIL_FORMAT_COLORSPACE_ZS, 0);
        visual->stencil_bits =
            util_format_get_component_bits(resolved.depth_stencil_format, UTIL_FORMAT_COLORSPACE_ZS, 1);
    }
    if (resolved.accum_format != PIPE_FORMAT_NONE)
        visual->accum_bits = util_format_get_blocksizebits(resolved.accum_format);
}

struct macgl_st_context *macgl_st_context_create(const struct macgl_visual *visual,
                                                 struct macgl_st_context *share,
                                                 enum macgl_profile profile, struct macgl_context *owner)
{
    bool core = profile == MACGL_PROFILE_CORE;
    struct st_context_attribs attribs;
    int version;
    enum st_context_error error;
    struct macgl_st_context *ctx;
    struct gl_extensions *extensions;

    if (!macgl_st_init())
        return NULL;

    version = core ? device.renderer.core_version : device.renderer.legacy_version;
    if (version == 0)
        return NULL;

    memset(&attribs, 0, sizeof(attribs));
    visual_from_macgl(&attribs.visual, visual);
    attribs.profile = core ? ST_PROFILE_OPENGL_CORE : ST_PROFILE_DEFAULT;
    attribs.major = version / 10;
    attribs.minor = version % 10;
    attribs.flags = ST_CONTEXT_FLAG_RELEASE_NONE | (core ? ST_CONTEXT_FLAG_FORWARD_COMPATIBLE : 0);
    attribs.options.max_glsl_version = glsl_version(version);
    attribs.options.max_samples = MAX_SAMPLES;
    attribs.options.force_gl_renderer = (char *)macgl_renderer_name();
    attribs.options.allow_glsl_extension_directive_midshader = true;
    attribs.options.hidden_extensions = core ? device.hidden_core : device.hidden_legacy;

    ctx = CALLOC_STRUCT(macgl_st_context);
    if (!ctx)
        return NULL;
    ctx->bufferless = macgl_st_drawable_create(visual, false);
    if (!ctx->bufferless) {
        FREE(ctx);
        return NULL;
    }
    ctx->bufferless->bufferless = true;
    ctx->st = device.api->create_context(device.api, &device.manager, &attribs, &error,
                                         share ? share->st : NULL);
    if (!ctx->st) {
        macgl_log("create_context failed: %d", error);
        macgl_st_drawable_destroy(ctx->bufferless);
        FREE(ctx);
        return NULL;
    }
    ctx->st->st_manager_private = ctx;
    ctx->owner = owner;

    extensions = &((struct st_context *)ctx->st)->ctx->Extensions;
    extensions->APPLE_client_storage = true;
    extensions->APPLE_fence = true;
    extensions->APPLE_float_pixels = extensions->ARB_texture_float;
    extensions->APPLE_flush_buffer_range = true;
    extensions->APPLE_flush_render = true;
    extensions->APPLE_object_purgeable = true;
    extensions->APPLE_texture_range = true;
    extensions->APPLE_transform_hint = true;
    extensions->APPLE_vertex_array_object = true;
    extensions->APPLE_ycbcr_422 = true;
    return ctx;
}

void macgl_st_context_destroy(struct macgl_st_context *ctx)
{
    ctx->st->destroy(ctx->st);
    macgl_st_drawable_forget(ctx->bufferless);
    macgl_st_drawable_destroy(ctx->bufferless);
    FREE(ctx);
}

void macgl_st_context_copy(struct macgl_st_context *dst, struct macgl_st_context *src, unsigned mask)
{
    /* Immediate-mode values (glColor) and buffered vertices reach gl_context only when they are flushed. */
    FLUSH_CURRENT(((struct st_context *)src->st)->ctx, 0);
    FLUSH_CURRENT(((struct st_context *)dst->st)->ctx, 0);
    dst->st->copy(dst->st, src->st, mask);
}

bool macgl_st_make_current(struct macgl_st_context *ctx, struct macgl_st_drawable *draw)
{
    struct st_framebuffer_iface *fb = NULL;

    if (draw)
        fb = &draw->base;
    else if (ctx)
        fb = &ctx->bufferless->base;

    /* The context bound before may have been destroyed by another thread: Mesa must not look at it. */
    _glapi_set_context(NULL);
    _glapi_set_dispatch(NULL);
    if (!device.api->make_current(device.api, ctx ? ctx->st : NULL, fb, fb))
        return false;
    /* Mesa makes the context's framebuffer here, flipped like a window's; set before the first state validation. */
    if (draw && draw->unflipped)
        ((struct st_context *)ctx->st)->ctx->WinSysDrawBuffer->FlipY = false;
    /* virglrenderer kills the context on a draw into an incomplete framebuffer, so without a drawable the framebuffer
     * has no attachments and a 1x1 default size. */
    if (!draw && ctx) {
        struct gl_framebuffer *framebuffer = ((struct st_context *)ctx->st)->ctx->WinSysDrawBuffer;
        framebuffer->_HasAttachments = false;
        framebuffer->DefaultGeometry.Width = 1;
        framebuffer->DefaultGeometry.Height = 1;
    }
    return true;
}

void macgl_st_flush(struct macgl_st_context *ctx, bool finish, bool front)
{
    struct pipe_fence_handle *fence = NULL;

    ctx->st->flush(ctx->st, (front ? ST_FLUSH_FRONT : 0) | (finish ? ST_FLUSH_WAIT : 0), finish ? &fence : NULL, NULL,
                   NULL);
}

void macgl_st_error(unsigned error, const char *function)
{
    GET_CURRENT_CONTEXT(ctx);

    _mesa_error(ctx, error, "%s", function);
}

struct pipe_fence_handle *macgl_st_fence(struct macgl_st_context *ctx)
{
    struct pipe_fence_handle *fence = NULL;

    ctx->st->flush(ctx->st, 0, &fence, NULL, NULL);
    return fence;
}

bool macgl_st_fence_finish(struct pipe_fence_handle *fence, bool wait)
{
    return !fence || device.screen->fence_finish(device.screen, NULL, fence, wait ? PIPE_TIMEOUT_INFINITE : 0);
}

void macgl_st_fence_destroy(struct pipe_fence_handle *fence)
{
    device.screen->fence_reference(device.screen, &fence, NULL);
}

static enum pipe_format attachment_format(const struct st_visual *visual, enum st_attachment_type att, unsigned *bind)
{
    switch (att) {
    case ST_ATTACHMENT_FRONT_LEFT:
    case ST_ATTACHMENT_BACK_LEFT:
    case ST_ATTACHMENT_FRONT_RIGHT:
    case ST_ATTACHMENT_BACK_RIGHT:
        *bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
        return visual->color_format;
    case ST_ATTACHMENT_DEPTH_STENCIL:
        *bind = PIPE_BIND_DEPTH_STENCIL;
        return visual->depth_stencil_format;
    case ST_ATTACHMENT_ACCUM:
        *bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
        return visual->accum_format;
    default:
        *bind = 0;
        return PIPE_FORMAT_NONE;
    }
}

static enum st_attachment_type draw_attachment(const struct macgl_st_drawable *draw)
{
    return draw->visual.buffer_mask & ST_ATTACHMENT_BACK_LEFT_MASK ? ST_ATTACHMENT_BACK_LEFT : ST_ATTACHMENT_FRONT_LEFT;
}

static void load_screen(struct macgl_st_drawable *draw, struct pipe_context *pipe, struct pipe_resource *tex);

/* The host allocates a front buffer in recycled GPU memory, and other processes may show it before the application
 * draws, so it must start transparent black rather than with someone else's pixels. */
static void clear_front(struct pipe_context *pipe, struct pipe_resource *tex)
{
    static const uint8_t zero[16];
    struct pipe_box box;

    u_box_2d(0, 0, tex->width0, tex->height0, &box);
    if (device.screen->get_param(device.screen, PIPE_CAP_CLEAR_TEXTURE))
        pipe->clear_texture(pipe, tex, 0, &box, zero);
    else
        util_clear_texture(pipe, tex, 0, &box, zero);
}

static bool drawable_validate(struct st_context_iface *stctx, struct st_framebuffer_iface *fb,
                              const enum st_attachment_type *atts, unsigned count,
                              struct pipe_resource **out)
{
    struct macgl_st_drawable *draw = fb->st_manager_private;
    struct pipe_resource templ;

    if (draw->bufferless) {
        memset(out, 0, count * sizeof(*out));
        return true;
    }
    memset(&templ, 0, sizeof(templ));
    templ.width0 = draw->width;
    templ.height0 = draw->height;
    templ.depth0 = 1;
    templ.array_size = 1;

    for (unsigned i = 0; i < count; i++) {
        enum st_attachment_type att = atts[i];
        struct pipe_resource *tex = draw->textures[att];

        templ.format = attachment_format(&draw->visual, att, &templ.bind);
        templ.target = draw->sampled_in_place && att <= ST_ATTACHMENT_BACK_RIGHT ? PIPE_TEXTURE_RECT : PIPE_TEXTURE_2D;
        /* A pbuffer's color buffers are its texture, never resized here. */
        if (!tex || (!draw->pbuffer && (tex->width0 != (unsigned)draw->width ||
                                        tex->height0 != (unsigned)draw->height || tex->target != templ.target))) {
            pipe_resource_reference(&draw->textures[att], NULL);
            if (templ.format != PIPE_FORMAT_NONE)
                draw->textures[att] = device.screen->resource_create(device.screen, &templ);
            if (draw->textures[att] && att == ST_ATTACHMENT_FRONT_LEFT && !draw->pbuffer && stctx)
                clear_front(stctx->pipe, draw->textures[att]);
        }
        pipe_resource_reference(&out[i], draw->textures[att]);
        if (draw->load_screen && stctx && att == draw_attachment(draw))
            load_screen(draw, stctx->pipe, draw->textures[att]);
    }
    return true;
}

static bool drawable_flush_front(struct st_context_iface *stctx, struct st_framebuffer_iface *fb,
                                 enum st_attachment_type att)
{
    struct macgl_st_context *ctx = stctx->st_manager_private;

    /* Mesa also flushes the back buffer of a double-buffered drawable that has no front renderbuffer. */
    if (att != ST_ATTACHMENT_FRONT_LEFT)
        return false;
    macgl_drawable_present(ctx->owner);
    return true;
}

struct macgl_st_drawable *macgl_st_drawable_create(const struct macgl_visual *visual, bool unflipped)
{
    struct macgl_st_drawable *draw = CALLOC_STRUCT(macgl_st_drawable);

    if (!draw || !macgl_st_init()) {
        FREE(draw);
        return NULL;
    }
    visual_from_macgl(&draw->visual, visual);
    draw->unflipped = unflipped;
    draw->width = 1;
    draw->height = 1;
    draw->base.visual = &draw->visual;
    draw->base.validate = drawable_validate;
    draw->base.flush_front = drawable_flush_front;
    draw->base.state_manager = &device.manager;
    draw->base.st_manager_private = draw;
    draw->base.ID = p_atomic_inc_return(&drawable_ids);
    p_atomic_set(&draw->base.stamp, 1);
    return draw;
}

void macgl_st_drawable_forget(struct macgl_st_drawable *draw)
{
    device.api->destroy_drawable(device.api, &draw->base);
}

void macgl_st_drawable_destroy(struct macgl_st_drawable *draw)
{
    for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++)
        pipe_resource_reference(&draw->textures[i], NULL);
    pipe_resource_reference(&draw->published, NULL);
    pipe_resource_reference(&draw->destination, NULL);
    device.screen->fence_reference(device.screen, &draw->swap_fence, NULL);
    FREE(draw);
}

bool macgl_st_drawable_resize(struct macgl_st_drawable *draw, int width, int height)
{
    if (width < 1)
        width = 1;
    if (height < 1)
        height = 1;
    if (draw->width == width && draw->height == height)
        return false;
    draw->width = width;
    draw->height = height;
    p_atomic_inc(&draw->base.stamp);
    return true;
}

void macgl_st_drawable_size(const struct macgl_st_drawable *draw, int *width, int *height)
{
    *width = draw->width;
    *height = draw->height;
}

struct swap_copy {
    struct pipe_context *pipe;
    struct pipe_resource *front;
    struct pipe_resource *back;
};

/* Runs inside the flush, after Mesa has emitted the frame, so the copy goes in the same submit. */
static void copy_back_to_front(void *data)
{
    struct swap_copy *copy = data;
    struct pipe_box box;

    u_box_2d(0, 0, MIN2(copy->front->width0, copy->back->width0), MIN2(copy->front->height0, copy->back->height0),
             &box);
    copy->pipe->resource_copy_region(copy->pipe, copy->front, 0, 0, 0, 0, copy->back, 0, &box);
}

static void wait_previous_frame(struct macgl_st_drawable *draw, struct pipe_fence_handle *fence)
{
    if (draw->swap_fence)
        device.screen->fence_finish(device.screen, NULL, draw->swap_fence, PIPE_TIMEOUT_INFINITE);
    device.screen->fence_reference(device.screen, &draw->swap_fence, NULL);
    draw->swap_fence = fence;
}

void macgl_st_drawable_swap(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, bool keep_front)
{
    static const enum st_attachment_type front_left = ST_ATTACHMENT_FRONT_LEFT;
    struct pipe_resource *back = draw->textures[ST_ATTACHMENT_BACK_LEFT];
    bool swaps = (draw->visual.buffer_mask & ST_ATTACHMENT_BACK_LEFT_MASK) && back &&
                 back != draw->textures[ST_ATTACHMENT_FRONT_LEFT];
    struct swap_copy copy = { .pipe = ctx->st->pipe, .back = back };
    struct pipe_fence_handle *fence = NULL;

    /* The front buffer must stay the same resource, because other processes sample it as the window. */
    if (swaps && keep_front && device.virgl)
        drawable_validate(ctx->st, &draw->base, &front_left, 1, &copy.front);
    ctx->st->flush(ctx->st, 0, &fence, copy.front ? copy_back_to_front : NULL, &copy);
    wait_previous_frame(draw, fence);
    if (copy.front) {
        pipe_resource_reference(&copy.front, NULL);
        return;
    }
    if (!swaps)
        return;
    draw->textures[ST_ATTACHMENT_BACK_LEFT] = draw->textures[ST_ATTACHMENT_FRONT_LEFT];
    draw->textures[ST_ATTACHMENT_FRONT_LEFT] = back;
    p_atomic_inc(&draw->base.stamp);
}

void macgl_st_drawable_flush_frame(struct macgl_st_context *ctx, struct macgl_st_drawable *draw)
{
    struct pipe_fence_handle *fence = NULL;

    ctx->st->flush(ctx->st, 0, &fence, NULL, NULL);
    wait_previous_frame(draw, fence);
}

static bool swaps_red_blue(enum pipe_format format)
{
    return format == PIPE_FORMAT_RGBA8888_UNORM || format == PIPE_FORMAT_RGBX8888_UNORM;
}

static uint32_t swapped_red_blue(uint32_t pixel)
{
    return (pixel & 0xff00ff00) | ((pixel >> 16) & 0xff) | ((pixel & 0xff) << 16);
}

/* Changes pixels in place: red and blue are swapped when the drawable's format needs it. */
void macgl_st_drawable_load(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, void *pixels, size_t stride)
{
    enum st_attachment_type att = draw_attachment(draw);
    struct pipe_resource *tex = NULL;
    struct pipe_box box;

    drawable_validate(ctx->st, &draw->base, &att, 1, &tex);
    if (!tex)
        return;
    for (unsigned y = 0; y < tex->height0 && swaps_red_blue(tex->format); y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)pixels + y * stride);
        for (unsigned x = 0; x < tex->width0; x++)
            row[x] = swapped_red_blue(row[x]);
    }
    u_box_2d(0, 0, tex->width0, tex->height0, &box);
    ctx->st->pipe->texture_subdata(ctx->st->pipe, tex, 0, PIPE_MAP_WRITE, &box, pixels, stride, 0);
    pipe_resource_reference(&tex, NULL);
}

bool macgl_st_drawable_read(struct macgl_st_context *ctx, struct macgl_st_drawable *draw,
                            void *pixels, size_t stride, int width, int height)
{
    struct pipe_resource *tex = draw->textures[ST_ATTACHMENT_FRONT_LEFT];
    struct pipe_context *pipe = ctx->st->pipe;
    struct pipe_transfer *transfer;
    struct pipe_box box;
    const uint8_t *src;

    if (!tex)
        return false;
    u_box_2d(0, 0, MIN2(tex->width0, (unsigned)width), MIN2(tex->height0, (unsigned)height), &box);
    src = pipe->texture_map(pipe, tex, 0, PIPE_MAP_READ, &box, &transfer);
    if (!src)
        return false;
    util_format_translate(PIPE_FORMAT_B8G8R8A8_UNORM, pixels, stride, 0, 0, tex->format, src, transfer->stride, 0, 0,
                          box.width, box.height);
    pipe->texture_unmap(pipe, transfer);
    return true;
}

static enum pipe_format pipe_format_from_virgl(uint32_t format)
{
    for (enum pipe_format candidate = PIPE_FORMAT_NONE; candidate < PIPE_FORMAT_COUNT; candidate++) {
        if (pipe_to_virgl_format(candidate) == format)
            return candidate;
    }
    return PIPE_FORMAT_NONE;
}

/* The import keeps the screen alive on the host until the resource is dropped, so commands still using the screen of
 * an earlier display mode stay valid. */
static struct pipe_resource *import_screen(struct macgl_screen *screen)
{
    struct pipe_resource templ;
    struct winsys_handle handle;

    if (!macgl_virgl_winsys_attach_screen(device.virgl, screen))
        return NULL;
    memset(&templ, 0, sizeof(templ));
    templ.target = PIPE_TEXTURE_2D;
    templ.format = pipe_format_from_virgl(screen->format);
    if (templ.format == PIPE_FORMAT_NONE)
        return NULL;
    templ.width0 = screen->width;
    templ.height0 = screen->height;
    templ.depth0 = 1;
    templ.array_size = 1;
    templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    memset(&handle, 0, sizeof(handle));
    handle.type = WINSYS_HANDLE_TYPE_KMS;
    handle.handle = screen->handle;
    return device.screen->resource_from_handle(device.screen, &templ, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
}

/* Guards device.scanout and device.scanout_resource. */
static pthread_mutex_t scanout_lock = PTHREAD_MUTEX_INITIALIZER;

/* Returns a reference for the caller, because another thread may import the screen of a new mode meanwhile. */
static struct pipe_resource *import_scanout(uint32_t generation, struct macgl_screen *screen)
{
    struct pipe_resource *scanout = NULL;

    pthread_mutex_lock(&scanout_lock);
    if (!device.scanout_resource || device.scanout.generation != generation) {
        pipe_resource_reference(&device.scanout_resource, NULL);
        device.scanout_resource = import_screen(&device.scanout);
    }
    if (device.scanout.generation == generation)
        pipe_resource_reference(&scanout, device.scanout_resource);
    *screen = device.scanout;
    pthread_mutex_unlock(&scanout_lock);
    return scanout;
}

/* Imported at each attach and held by the drawable alone, so an old mode's screen goes with it. */
bool macgl_st_drawable_attach_display(struct macgl_st_drawable *draw)
{
    struct macgl_screen screen;
    struct pipe_resource *tex = device.virgl ? import_screen(&screen) : NULL;

    if (!tex)
        return false;
    pipe_resource_reference(&draw->textures[ST_ATTACHMENT_FRONT_LEFT], NULL);
    draw->textures[ST_ATTACHMENT_FRONT_LEFT] = tex;
    macgl_st_drawable_resize(draw, screen.width, screen.height);
    draw->screen = (struct macgl_region){
        .bounds = { 0, 0, (int32_t)screen.width, (int32_t)screen.height }, .screen_generation = screen.generation,
    };
    return true;
}

bool macgl_st_drawable_present_display(struct macgl_st_context *ctx, struct macgl_st_drawable *draw)
{
    struct macgl_present present = { .screen_generation = draw->screen.screen_generation, .count = 1 };
    struct pipe_fence_handle *fence = NULL;

    present.rects[0] = draw->screen.bounds;
    ctx->st->pipe->flush(ctx->st->pipe, &fence, 0);
    present.fence = macgl_virgl_winsys_fence_id(fence);
    device.screen->fence_reference(device.screen, &fence, NULL);
    return macgl_virgl_winsys_present_screen(device.virgl, &present);
}

void macgl_st_drawable_load_screen(struct macgl_st_drawable *draw, const struct macgl_region *region)
{
    draw->screen = *region;
    draw->load_screen = true;
    /* A swap would move the bound texture to the other buffer. */
    draw->sampled_in_place = !(draw->visual.buffer_mask & ST_ATTACHMENT_BACK_LEFT_MASK) &&
                             device.screen->get_param(device.screen, PIPE_CAP_TEXTURE_BARRIER);
    p_atomic_inc(&draw->base.stamp);
}

static void load_screen(struct macgl_st_drawable *draw, struct pipe_context *pipe, struct pipe_resource *tex)
{
    const struct macgl_rect *bounds = &draw->screen.bounds;
    struct pipe_resource *scanout;
    struct macgl_screen screen;
    struct pipe_blit_info blit;
    int width, height;

    draw->load_screen = false;
    if (!device.virgl || !tex || bounds->x < 0 || bounds->y < 0)
        return;
    scanout = import_scanout(draw->screen.screen_generation, &screen);
    if (!scanout)
        return;
    width = MIN3(bounds->width, (int)tex->width0, (int)screen.width - bounds->x);
    height = MIN3(bounds->height, (int)tex->height0, (int)screen.height - bounds->y);
    if (width <= 0 || height <= 0) {
        pipe_resource_reference(&scanout, NULL);
        return;
    }
    memset(&blit, 0, sizeof(blit));
    blit.src.resource = scanout;
    blit.src.format = scanout->format;
    u_box_2d(bounds->x, bounds->y, width, height, &blit.src.box);
    blit.dst.resource = tex;
    blit.dst.format = tex->format;
    u_box_2d(0, 0, width, height, &blit.dst.box);
    blit.mask = PIPE_MASK_RGBA;
    blit.filter = PIPE_TEX_FILTER_NEAREST;
    pipe->blit(pipe, &blit);
    pipe_resource_reference(&scanout, NULL);
}

bool macgl_st_drawable_present(struct macgl_st_context *ctx, struct macgl_st_drawable *draw)
{
    const struct macgl_region *region = &draw->screen;
    struct pipe_resource *tex = draw->textures[ST_ATTACHMENT_FRONT_LEFT];
    struct pipe_context *pipe = ctx->st->pipe;
    const struct macgl_rect *rects = region->count ? region->rects : &region->bounds;
    unsigned count = region->count ? region->count : 1;
    struct macgl_present present = { .screen_generation = region->screen_generation };
    struct pipe_fence_handle *fence = NULL;
    struct pipe_resource *scanout;
    struct macgl_screen screen;
    bool ok;

    if (!device.virgl || !tex)
        return false;
    scanout = import_scanout(region->screen_generation, &screen);
    if (!scanout)
        return false;

    for (unsigned i = 0; i < count; i++) {
        int x = MAX2(rects[i].x, region->bounds.x), y = MAX2(rects[i].y, region->bounds.y);
        int right = MIN3(rects[i].x + rects[i].width, region->bounds.x + MIN2(region->bounds.width, (int)tex->width0),
                         (int)screen.width);
        int bottom = MIN3(rects[i].y + rects[i].height,
                          region->bounds.y + MIN2(region->bounds.height, (int)tex->height0), (int)screen.height);
        struct pipe_blit_info blit;

        if (right <= x || bottom <= y)
            continue;
        memset(&blit, 0, sizeof(blit));
        blit.src.resource = tex;
        blit.src.format = tex->format;
        u_box_2d(x - region->bounds.x, y - region->bounds.y, right - x, bottom - y, &blit.src.box);
        blit.dst.resource = scanout;
        blit.dst.format = scanout->format;
        u_box_2d(x, y, right - x, bottom - y, &blit.dst.box);
        blit.mask = PIPE_MASK_RGBA;
        blit.filter = PIPE_TEX_FILTER_NEAREST;
        pipe->blit(pipe, &blit);
        present.rects[present.count++] = (struct macgl_rect){ x, y, right - x, bottom - y };
    }
    pipe->flush(pipe, &fence, 0);
    present.fence = macgl_virgl_winsys_fence_id(fence);
    device.screen->fence_reference(device.screen, &fence, NULL);
    ok = macgl_virgl_winsys_present_screen(device.virgl, &present);
    if (!ok) {
        pthread_mutex_lock(&scanout_lock);
        if (device.scanout_resource == scanout)
            pipe_resource_reference(&device.scanout_resource, NULL);
        pthread_mutex_unlock(&scanout_lock);
    }
    pipe_resource_reference(&scanout, NULL);
    return ok;
}

bool macgl_st_drawable_publish(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, uint32_t sid,
                               bool *shown)
{
    static const enum st_attachment_type front_left = ST_ATTACHMENT_FRONT_LEFT;
    struct pipe_resource *previous = draw->textures[ST_ATTACHMENT_FRONT_LEFT];
    struct pipe_resource *tex = NULL;
    struct winsys_handle whandle;
    bool ok;

    if (!device.virgl)
        return false;
    drawable_validate(ctx->st, &draw->base, &front_left, 1, &tex);
    /* A new front buffer's clear must reach the host before the compositor can sample it. */
    if (tex != previous)
        ctx->st->pipe->flush(ctx->st->pipe, NULL, 0);
    memset(&whandle, 0, sizeof(whandle));
    whandle.type = WINSYS_HANDLE_TYPE_SHARED;
    ok = tex && device.screen->resource_get_handle(device.screen, NULL, tex, &whandle, 0) &&
         macgl_virgl_winsys_publish(device.virgl, sid, whandle.handle, shown);
    /* The kext unpublishes a resource when it is destroyed, so the published one is held until a new one replaces it,
     * even after a resize. */
    if (ok) {
        pipe_resource_reference(&draw->published, tex);
        draw->published_handle = whandle.handle;
    }
    pipe_resource_reference(&tex, NULL);
    return ok;
}

uint32_t macgl_st_drawable_published(const struct macgl_st_drawable *draw)
{
    return draw->published_handle;
}

/* CGL never says when a pbuffer is destroyed, so add_pbuffer prunes gone surfaces. */
static struct pbuffer {
    uint32_t sid;
    struct pipe_resource *color;
} *pbuffers;
static unsigned pbuffer_count;
static pthread_mutex_t pbuffer_lock = PTHREAD_MUTEX_INITIALIZER;

static struct pipe_resource pbuffer_template(const struct macgl_pbuffer *pbuffer)
{
    struct pipe_resource templ;

    memset(&templ, 0, sizeof(templ));
    switch (pbuffer->target) {
    case GL_TEXTURE_RECTANGLE_ARB:
        templ.target = PIPE_TEXTURE_RECT;
        templ.array_size = 1;
        break;
    case GL_TEXTURE_CUBE_MAP:
        templ.target = PIPE_TEXTURE_CUBE;
        templ.array_size = 6;
        break;
    default:
        templ.target = PIPE_TEXTURE_2D;
        templ.array_size = 1;
        break;
    }
    templ.format = choose_format(color_candidates(&(struct macgl_visual){ .color_bits = pbuffer->color_bits,
                                                                           .alpha_bits = pbuffer->alpha ? 8 : 0 }),
                                 PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    templ.width0 = pbuffer->width;
    templ.height0 = pbuffer->height;
    templ.depth0 = 1;
    templ.last_level = pbuffer->max_level;
    templ.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    return templ;
}

static struct pipe_resource *pbuffer_texture(const struct macgl_pbuffer *pbuffer)
{
    struct pipe_resource templ = pbuffer_template(pbuffer);

    return device.screen->resource_create(device.screen, &templ);
}

/* Under pbuffer_lock. The shape is checked because a surface ID is reused once its surface is gone. */
static struct pbuffer *find_pbuffer(const struct macgl_pbuffer *pbuffer)
{
    struct pipe_resource templ = pbuffer_template(pbuffer);

    for (unsigned i = 0; i < pbuffer_count; i++) {
        const struct pipe_resource *color = pbuffers[i].color;

        if (pbuffers[i].sid == pbuffer->sid && color->target == templ.target &&
            (!pbuffer->color_bits || color->format == templ.format) &&
            color->width0 == templ.width0 && color->height0 == templ.height0 &&
            color->last_level == templ.last_level)
            return &pbuffers[i];
    }
    return NULL;
}

/* Under pbuffer_lock. */
static struct pbuffer *add_pbuffer(const struct macgl_pbuffer *pbuffer)
{
    struct pbuffer *grown;

    for (unsigned i = 0; i < pbuffer_count;) {
        if (pbuffers[i].sid != pbuffer->sid && macgl_surface_exists(pbuffers[i].sid)) {
            i++;
            continue;
        }
        pipe_resource_reference(&pbuffers[i].color, NULL);
        pbuffers[i] = pbuffers[--pbuffer_count];
    }
    grown = REALLOC(pbuffers, pbuffer_count * sizeof(*pbuffers), (pbuffer_count + 1) * sizeof(*pbuffers));
    if (!grown)
        return NULL;
    pbuffers = grown;
    grown = &pbuffers[pbuffer_count];
    *grown = (struct pbuffer){ .sid = pbuffer->sid, .color = pbuffer_texture(pbuffer) };
    if (!grown->color)
        return NULL;
    pbuffer_count++;
    return grown;
}

bool macgl_st_drawable_attach_pbuffer(struct macgl_st_drawable *draw, const struct macgl_pbuffer *pbuffer)
{
    bool back = draw->visual.buffer_mask & ST_ATTACHMENT_BACK_LEFT_MASK;
    struct pbuffer *entry;
    bool ok;

    if (!device.virgl)
        return false;
    pthread_mutex_lock(&pbuffer_lock);
    entry = find_pbuffer(pbuffer);
    if (!entry)
        entry = add_pbuffer(pbuffer);
    ok = entry != NULL;
    if (ok) {
        pipe_resource_reference(&draw->textures[ST_ATTACHMENT_FRONT_LEFT], entry->color);
        pipe_resource_reference(&draw->textures[ST_ATTACHMENT_BACK_LEFT], back ? entry->color : NULL);
    }
    pthread_mutex_unlock(&pbuffer_lock);
    if (!ok)
        return false;
    draw->pbuffer = true;
    draw->base.level = pbuffer->level;
    draw->base.layer = pbuffer->face;
    p_atomic_inc(&draw->base.stamp);
    return true;
}

bool macgl_st_bind_pbuffer(struct macgl_st_context *ctx, const struct macgl_pbuffer *pbuffer)
{
    struct st_context *st = (struct st_context *)ctx->st;
    GLenum target = pbuffer->target;
    struct pipe_resource *tex = NULL;
    struct pbuffer *entry;
    struct gl_texture_object *object;
    struct st_texture_object *st_object;
    unsigned faces = target == GL_TEXTURE_CUBE_MAP ? 6 : 1;

    pthread_mutex_lock(&pbuffer_lock);
    entry = find_pbuffer(pbuffer);
    if (entry)
        pipe_resource_reference(&tex, entry->color);
    pthread_mutex_unlock(&pbuffer_lock);
    if (!tex)
        return false;

    object = _mesa_get_current_tex_object(st->ctx, target);
    st_object = st_texture_object(object);
    _mesa_lock_texture(st->ctx, object);
    _mesa_clear_texture_object(st->ctx, object, NULL);
    st_object->surface_based = GL_TRUE;
    for (unsigned face = 0; face < faces; face++) {
        for (unsigned level = 0; level <= tex->last_level; level++) {
            struct gl_texture_image *image = _mesa_get_tex_image(
                st->ctx, object, faces > 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : target, level);

            _mesa_init_teximage_fields(st->ctx, image, u_minify(tex->width0, level), u_minify(tex->height0, level), 1,
                                       0, util_format_has_alpha(tex->format) ? GL_RGBA : GL_RGB,
                                       st_pipe_format_to_mesa_format(tex->format));
            pipe_resource_reference(&st_texture_image(image)->pt, tex);
        }
    }
    pipe_resource_reference(&st_object->pt, tex);
    st_texture_release_all_sampler_views(st, st_object);
    st_object->surface_format = tex->format;
    st_object->needs_validation = true;
    _mesa_dirty_texobj(st->ctx, object);
    _mesa_unlock_texture(st->ctx, object);
    pipe_resource_reference(&tex, NULL);
    return true;
}

/* Returns a reference for the caller, because binds on other threads may replace the cache slot. */
static struct pipe_resource *import_texture(uint32_t handle, int width, int height, enum pipe_format format,
                                            bool rectangle)
{
    enum { CACHE_SIZE = 32 };
    static struct {
        uint32_t handle;
        struct pipe_resource *resource;
    } cache[CACHE_SIZE];
    static unsigned next;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct pipe_resource templ, *found = NULL;
    struct winsys_handle whandle;
    unsigned slot;

    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < CACHE_SIZE && !found; i++) {
        struct pipe_resource *res = cache[i].resource;
        if (cache[i].handle == handle && res && (int)res->width0 == width && (int)res->height0 == height &&
            res->format == format && (res->target == PIPE_TEXTURE_RECT) == rectangle)
            pipe_resource_reference(&found, res);
    }
    if (found) {
        pthread_mutex_unlock(&lock);
        return found;
    }
    memset(&templ, 0, sizeof(templ));
    templ.target = rectangle ? PIPE_TEXTURE_RECT : PIPE_TEXTURE_2D;
    templ.format = format;
    templ.width0 = width;
    templ.height0 = height;
    templ.depth0 = 1;
    templ.array_size = 1;
    templ.bind = PIPE_BIND_SAMPLER_VIEW;
    memset(&whandle, 0, sizeof(whandle));
    whandle.type = WINSYS_HANDLE_TYPE_SHARED;
    whandle.handle = handle;

    slot = next++ % CACHE_SIZE;
    pipe_resource_reference(&cache[slot].resource, NULL);
    cache[slot].resource = device.screen->resource_from_handle(device.screen, &templ, &whandle, 0);
    cache[slot].handle = cache[slot].resource ? handle : 0;
    pipe_resource_reference(&found, cache[slot].resource);
    pthread_mutex_unlock(&lock);
    return found;
}

/* Covers the 8-bit formats in color_alpha_formats. */
static enum pipe_format opaque_format(enum pipe_format format)
{
    switch (format) {
    case PIPE_FORMAT_BGRA8888_UNORM: return PIPE_FORMAT_BGRX8888_UNORM;
    case PIPE_FORMAT_RGBA8888_UNORM: return PIPE_FORMAT_RGBX8888_UNORM;
    default: return format;
    }
}

bool macgl_st_bind_texture(struct macgl_st_context *ctx, bool rectangle, uint32_t handle, int width, int height,
                           uint32_t format, bool opaque)
{
    enum pipe_format pipe_format = pipe_format_from_virgl(format);
    struct pipe_resource *res;
    bool ok;

    if (!device.virgl || pipe_format == PIPE_FORMAT_NONE ||
        !(res = import_texture(handle, width, height, pipe_format, rectangle)))
        return false;
    ok = ctx->st->teximage(ctx->st, rectangle ? ST_TEXTURE_RECT : ST_TEXTURE_2D, 0,
                           opaque ? opaque_format(res->format) : res->format, res, false);
    pipe_resource_reference(&res, NULL);
    return ok;
}

/* import_scanout already holds the screen in this process's handle table, so the import attaches nothing new. */
bool macgl_st_bind_screen_texture(struct macgl_st_context *ctx, bool rectangle, bool opaque)
{
    struct pipe_resource *scanout = NULL;
    struct macgl_screen screen;
    bool ok;

    pthread_mutex_lock(&scanout_lock);
    pipe_resource_reference(&scanout, device.scanout_resource);
    screen = device.scanout;
    pthread_mutex_unlock(&scanout_lock);
    ok = scanout &&
         macgl_st_bind_texture(ctx, rectangle, screen.handle, screen.width, screen.height, screen.format, opaque);
    pipe_resource_reference(&scanout, NULL);
    return ok;
}

static void copy_texture(struct pipe_context *pipe, struct pipe_resource *dst, struct pipe_resource *src)
{
    struct pipe_box box;

    u_box_2d(0, 0, MIN2(dst->width0, src->width0), MIN2(dst->height0, src->height0), &box);
    pipe->resource_copy_region(pipe, dst, 0, 0, 0, 0, src, 0, &box);
}

struct read_back {
    struct pipe_context *pipe;
    struct pipe_resource *source;
    struct pipe_resource *destination;
};

/* Runs inside the flush, after Mesa has emitted what was drawn into the texture. */
static void copy_read_back(void *data)
{
    struct read_back *read = data;

    copy_texture(read->pipe, read->destination, read->source);
}

/* *lazy: the IOSurface plugin writes the pixels when a CPU locks the surface. *readback is made at the first call and
 * reused; memory must be page-aligned. */
bool macgl_st_read_back_texture(struct macgl_st_context *ctx, unsigned name, int width, int height, uint32_t surface,
                                struct pipe_resource **readback, uintptr_t memory, size_t length, size_t offset,
                                size_t stride, bool *lazy)
{
    struct gl_texture_object *object = _mesa_lookup_texture(((struct st_context *)ctx->st)->ctx, name);
    struct read_back read = { .pipe = ctx->st->pipe, .source = object ? st_texture_object(object)->pt : NULL };
    struct winsys_handle whandle;

    if (!device.virgl || !read.source || read.source->width0 != (unsigned)width ||
        read.source->height0 != (unsigned)height || read.source->format != PIPE_FORMAT_B8G8R8A8_UNORM)
        return false;
    memset(&whandle, 0, sizeof(whandle));
    whandle.type = WINSYS_HANDLE_TYPE_SHARED;
    if (!*readback) {
        struct pipe_resource templ;

        memset(&templ, 0, sizeof(templ));
        templ.target = PIPE_TEXTURE_2D;
        templ.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        templ.width0 = width;
        templ.height0 = height;
        templ.depth0 = 1;
        templ.array_size = 1;
        templ.bind = PIPE_BIND_RENDER_TARGET;
        *readback = device.screen->resource_create(device.screen, &templ);
        if (!*readback || !device.screen->resource_get_handle(device.screen, NULL, *readback, &whandle, 0) ||
            !macgl_virgl_winsys_back(device.virgl, whandle.handle, memory, length)) {
            pipe_resource_reference(readback, NULL);
            return false;
        }
    } else if (!device.screen->resource_get_handle(device.screen, NULL, *readback, &whandle, 0)) {
        return false;
    }
    read.destination = *readback;
    ctx->st->flush(ctx->st, 0, NULL, copy_read_back, &read);
    *lazy = macgl_virgl_winsys_iosurface_drawn(device.virgl, surface, whandle.handle, width, height, stride, offset);
    return *lazy || macgl_virgl_winsys_read_back(device.virgl, whandle.handle, width, height, stride, offset);
}

void macgl_st_release_read_back(struct pipe_resource **readback)
{
    pipe_resource_reference(readback, NULL);
}

/* Core Animation in WindowServer samples the screen while drawing into it and asks for each new sample with parameter
 * 300: where the host has texture barriers the buffer itself is bound, otherwise a copy, to avoid a feedback loop. */
bool macgl_st_drawable_texture(struct macgl_st_context *ctx, struct macgl_st_drawable *draw, bool front,
                               bool rectangle, bool opaque)
{
    enum st_attachment_type att = front ? ST_ATTACHMENT_FRONT_LEFT : draw_attachment(draw);
    enum pipe_texture_target target = rectangle ? PIPE_TEXTURE_RECT : PIPE_TEXTURE_2D;
    struct pipe_resource *buffer = NULL, *copy = NULL, *last = draw->destination, templ;
    bool ok = false;

    drawable_validate(ctx->st, &draw->base, &att, 1, &buffer);
    if (buffer && buffer->target == target && draw->sampled_in_place) {
        ok = ctx->st->teximage(ctx->st, ST_TEXTURE_RECT, 0, opaque ? opaque_format(buffer->format) : buffer->format,
                               buffer, false);
        pipe_resource_reference(&buffer, NULL);
        return ok;
    }
    if (buffer && last && draw->destination_buffer == att && last->target == target &&
        last->width0 == buffer->width0 && last->height0 == buffer->height0) {
        pipe_resource_reference(&copy, last);
    } else if (buffer) {
        templ = *buffer;
        templ.target = target;
        templ.bind = PIPE_BIND_SAMPLER_VIEW;
        copy = device.screen->resource_create(device.screen, &templ);
    }
    if (copy) {
        copy_texture(ctx->st->pipe, copy, buffer);
        ok = ctx->st->teximage(ctx->st, rectangle ? ST_TEXTURE_RECT : ST_TEXTURE_2D, 0,
                               opaque ? opaque_format(copy->format) : copy->format, copy, false);
    }
    pipe_resource_reference(&draw->destination, ok ? copy : NULL);
    draw->destination_buffer = att;
    pipe_resource_reference(&copy, NULL);
    pipe_resource_reference(&buffer, NULL);
    return ok;
}

/* Core Animation deletes its destination texture after each region, so the copy goes once nothing else holds it. */
void macgl_st_drawable_refresh_texture(struct macgl_st_context *ctx, struct macgl_st_drawable *draw)
{
    struct pipe_resource *buffer = NULL;

    if (draw->sampled_in_place)
        ctx->st->pipe->texture_barrier(ctx->st->pipe, PIPE_TEXTURE_BARRIER_SAMPLER);
    if (draw->destination && p_atomic_read(&draw->destination->reference.count) == 1)
        pipe_resource_reference(&draw->destination, NULL);
    if (!draw->destination)
        return;
    drawable_validate(ctx->st, &draw->base, &draw->destination_buffer, 1, &buffer);
    if (buffer)
        copy_texture(ctx->st->pipe, draw->destination, buffer);
    pipe_resource_reference(&buffer, NULL);
}
