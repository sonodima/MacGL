#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdlib.h>

#include "engine.h"
#include "macgl_abi.h"
#include "macgl_dispatch.h"

/* A window drawable nobody holds lives on while its surface shows the front buffer it published. */
struct macgl_window_drawable {
    struct macgl_window_drawable *next;
    uint32_t sid;
    bool unflipped;
    struct macgl_visual visual;
    unsigned holders;
    struct macgl_st_drawable *drawable;
};

static struct macgl_window_drawable *windows;
static pthread_mutex_t windows_lock = PTHREAD_MUTEX_INITIALIZER;

static CGLError attach(struct macgl_context *ctx, GLuint type, int width, int height, bool unflipped,
                       const struct macgl_visual *visual)
{
    if (!ctx->drawable) {
        ctx->drawable = macgl_st_drawable_create(visual, unflipped);
        if (!ctx->drawable)
            return kCGLBadAlloc;
        macgl_context_renew_serial(ctx);
    }
    macgl_st_drawable_resize(ctx->drawable, width, height);
    ctx->drawable_type = type;
    return kCGLNoError;
}

/* Mesa drops its framebuffer for a forgotten drawable at the next make current, so this context binds again before the
 * free. */
static void destroy_drawable(struct macgl_context *ctx, struct macgl_st_drawable *drawable)
{
    macgl_st_drawable_forget(drawable);
    macgl_context_renew_serial(ctx);
    macgl_context_bind(ctx);
    macgl_st_drawable_destroy(drawable);
}

static bool same_visual(const struct macgl_visual *a, const struct macgl_visual *b)
{
    return a->color_bits == b->color_bits && a->alpha_bits == b->alpha_bits && a->depth_bits == b->depth_bits &&
           a->stencil_bits == b->stencil_bits && a->accum_bits == b->accum_bits &&
           a->double_buffer == b->double_buffer && a->stereo == b->stereo;
}

static bool shows_published(const struct macgl_window_drawable *window)
{
    uint32_t handle, format;
    int width, height;

    return macgl_surface_resource(window->sid, &handle, &width, &height, &format) &&
           handle == macgl_st_drawable_published(window->drawable);
}

/* Under windows_lock. */
static struct macgl_window_drawable *unlink_unused_windows(void)
{
    struct macgl_window_drawable *unused = NULL;

    for (struct macgl_window_drawable **p = &windows; *p;) {
        struct macgl_window_drawable *window = *p;

        if (window->holders || shows_published(window)) {
            p = &window->next;
            continue;
        }
        *p = window->next;
        window->next = unused;
        unused = window;
    }
    return unused;
}

static void destroy_windows(struct macgl_context *ctx, struct macgl_window_drawable *list)
{
    while (list) {
        struct macgl_window_drawable *next = list->next;

        destroy_drawable(ctx, list->drawable);
        free(list);
        list = next;
    }
}

static struct macgl_window_drawable *hold_window(struct macgl_context *ctx, uint32_t sid, bool unflipped)
{
    struct macgl_window_drawable **grown, *window, *unused;

    for (unsigned i = 0; i < ctx->window_count; i++) {
        if (ctx->windows[i]->sid == sid && ctx->windows[i]->unflipped == unflipped)
            return ctx->windows[i];
    }
    grown = realloc(ctx->windows, (ctx->window_count + 1) * sizeof(*grown));
    if (!grown)
        return NULL;
    ctx->windows = grown;
    pthread_mutex_lock(&windows_lock);
    unused = unlink_unused_windows();
    for (window = windows; window; window = window->next) {
        if (window->sid == sid && window->unflipped == unflipped && same_visual(&window->visual, &ctx->visual))
            break;
    }
    if (!window && (window = calloc(1, sizeof(*window)))) {
        *window = (struct macgl_window_drawable){
            .next = windows, .sid = sid, .unflipped = unflipped, .visual = ctx->visual,
            .drawable = macgl_st_drawable_create(&ctx->visual, unflipped),
        };
        if (window->drawable) {
            windows = window;
        } else {
            free(window);
            window = NULL;
        }
    }
    if (window)
        window->holders++;
    pthread_mutex_unlock(&windows_lock);
    destroy_windows(ctx, unused);
    if (window)
        ctx->windows[ctx->window_count++] = window;
    return window;
}

/* The window drawable must not be the context's current one. */
static void release_window(struct macgl_context *ctx, unsigned index)
{
    struct macgl_window_drawable *window = ctx->windows[index], *unused;

    ctx->windows[index] = ctx->windows[--ctx->window_count];
    pthread_mutex_lock(&windows_lock);
    window->holders--;
    unused = unlink_unused_windows();
    pthread_mutex_unlock(&windows_lock);
    destroy_windows(ctx, unused);
}

static void detach(struct macgl_context *ctx)
{
    struct macgl_st_drawable *drawable = ctx->drawable;
    unsigned i = 0;

    if (drawable) {
        ctx->drawable = NULL;
        macgl_context_renew_serial(ctx);
        while (i < ctx->window_count && ctx->windows[i]->drawable != drawable)
            i++;
        if (i < ctx->window_count)
            release_window(ctx, i);
        else
            destroy_drawable(ctx, drawable);
    }
    free(ctx->pixels);
    ctx->pixels = NULL;
    ctx->pixels_size = 0;
    ctx->drawable_type = GLI_DRAWABLE_NONE;
    ctx->screen = false;
}

void macgl_drawable_destroy_all(struct macgl_context *ctx)
{
    detach(ctx);
    while (ctx->window_count > 0)
        release_window(ctx, ctx->window_count - 1);
    free(ctx->windows);
    ctx->windows = NULL;
}

static void leave(struct macgl_context *ctx)
{
    if (ctx->drawable_type != GLI_DRAWABLE_WINDOW) {
        detach(ctx);
        return;
    }
    ctx->drawable = NULL;
    ctx->drawable_type = GLI_DRAWABLE_NONE;
    ctx->screen = false;
    macgl_context_renew_serial(ctx);
    for (unsigned i = ctx->window_count; i-- > 0;) {
        if (!macgl_surface_exists(ctx->windows[i]->sid))
            release_window(ctx, i);
    }
}

/* WindowServer initializes the engine without CGL's callbacks. */
static bool in_window_server(void)
{
    return !macgl_host.flush && !macgl_host.bind_surface;
}

static bool publish_front(struct macgl_context *ctx)
{
    bool shown;

    return macgl_st_drawable_publish(ctx->st, ctx->drawable, ctx->target.window.sid, &shown) && shown;
}

static bool attach_screen(struct macgl_context *ctx)
{
    struct macgl_region region;

    ctx->screen = in_window_server() && macgl_surface_region(ctx->target.window.sid, &region) &&
                  (region.flags & MACGL_REGION_FRAMEBUFFER) && region.bounds.width > 0;
    if (ctx->screen)
        macgl_st_drawable_load_screen(ctx->drawable, &region);
    return ctx->screen;
}

static bool surface_has_texture(uint32_t sid)
{
    uint32_t handle, format;
    int width, height;

    return macgl_surface_resource(sid, &handle, &width, &height, &format);
}

static bool follow_window_size(struct macgl_context *ctx)
{
    int width, height;

    return macgl_window_size(&ctx->target.window, &width, &height) &&
           macgl_st_drawable_resize(ctx->drawable, width, height);
}

static bool present_published(struct macgl_context *ctx)
{
    int width, height;

    if (!publish_front(ctx))
        return false;
    macgl_st_drawable_size(ctx->drawable, &width, &height);
    macgl_window_flush(&ctx->target.window, height);
    if (follow_window_size(ctx))
        publish_front(ctx);
    return true;
}

static void *drawable_pixels(struct macgl_context *ctx, size_t *rowbytes, int *width, int *height)
{
    size_t size;

    macgl_st_drawable_size(ctx->drawable, width, height);
    *rowbytes = (size_t)*width * 4;
    size = *rowbytes * (size_t)*height;
    if (size > ctx->pixels_size) {
        void *pixels = realloc(ctx->pixels, size);
        if (!pixels)
            return NULL;
        ctx->pixels = pixels;
        ctx->pixels_size = size;
    }
    return ctx->pixels;
}

static bool load_backing(struct macgl_context *ctx)
{
    size_t rowbytes;
    int width, height;
    void *pixels = drawable_pixels(ctx, &rowbytes, &width, &height);

    if (!pixels || !macgl_surface_read(ctx->target.window.sid, pixels, rowbytes, width, height))
        return false;
    macgl_context_bind(ctx);
    macgl_st_drawable_load(ctx->st, ctx->drawable, pixels, rowbytes);
    return true;
}

static CGLError attach_window(struct macgl_context *ctx, GLIWindowData *window, bool unflipped)
{
    struct macgl_window_drawable *held;
    int width, height;
    bool sized;

    if (!macgl_window_bind(window)) {
        macgl_log("window %u/%u: bind failed", window->cid, window->wid);
        return kCGLBadDrawable;
    }
    if (ctx->drawable && (ctx->drawable_type != GLI_DRAWABLE_WINDOW || ctx->target.window.sid != window->sid ||
                          ctx->unflipped != unflipped))
        leave(ctx);
    if (!ctx->drawable) {
        held = hold_window(ctx, window->sid, unflipped);
        if (!held)
            return kCGLBadAlloc;
        ctx->drawable = held->drawable;
        ctx->unflipped = unflipped;
        macgl_context_renew_serial(ctx);
    }
    /* Until the surface has a shape nothing is published, or a placeholder would show on screen until the first
     * frame. */
    macgl_st_drawable_size(ctx->drawable, &width, &height);
    sized = macgl_window_size(window, &width, &height);
    macgl_log("window %u/%u: surface 0x%x, %dx%d", window->cid, window->wid, window->sid, width, height);
    ctx->target.window = *window;
    ctx->drawable_type = GLI_DRAWABLE_WINDOW;
    macgl_st_drawable_resize(ctx->drawable, width, height);
    if (attach_screen(ctx))
        return kCGLNoError;
    if (unflipped) {
        if (load_backing(ctx))
            return kCGLNoError;
        detach(ctx);
        return kCGLBadDrawable;
    }
    if (sized && !surface_has_texture(window->sid))
        publish_front(ctx);
    return kCGLNoError;
}

/* WindowServer's pbuffer objects do not carry the size. */
static CGLError attach_pbuffer(struct macgl_context *ctx, const GLIPBufferData *data, GLuint options)
{
    const GLIWindowData surface = { .sid = data->sid };
    struct macgl_pbuffer pbuffer = {
        .sid = data->sid, .target = data->target, .alpha = data->internal_format != GL_RGB,
        .color_bits = ctx->visual.color_bits, .max_level = data->max_level, .face = options >> 8,
        .level = options & 0xff,
    };
    struct macgl_visual visual = ctx->visual;
    CGLError ret;

    if (data->target != GL_TEXTURE_2D && data->target != GL_TEXTURE_RECTANGLE_ARB &&
        data->target != GL_TEXTURE_CUBE_MAP) {
        macgl_log("pbuffer 0x%x: target 0x%x not supported", data->sid, data->target);
        return kCGLBadValue;
    }
    if (!macgl_window_size(&surface, &pbuffer.width, &pbuffer.height))
        return kCGLBadDrawable;
    macgl_log("pbuffer 0x%x: target 0x%x, %dx%d, levels 0-%d, face %u, level %u", data->sid, data->target,
              pbuffer.width, pbuffer.height, data->max_level, pbuffer.face, pbuffer.level);
    visual.alpha_bits = pbuffer.alpha ? 8 : 0;
    leave(ctx);
    ret = attach(ctx, GLI_DRAWABLE_PBUFFER, pbuffer.width >> pbuffer.level, pbuffer.height >> pbuffer.level, true,
                 &visual);
    if (ret != kCGLNoError)
        return ret;
    if (!macgl_st_drawable_attach_pbuffer(ctx->drawable, &pbuffer)) {
        detach(ctx);
        return kCGLBadDrawable;
    }
    return kCGLNoError;
}

static CGLError attach_full_screen(struct macgl_context *ctx, GLIFullScreenData *full)
{
    CGLError ret;

    macgl_log("full screen: surface 0x%x, display %u, captured %u", full->window.sid, full->display, full->captured);
    if (full->window.sid)
        return attach_window(ctx, &full->window, false);
    leave(ctx);
    ret = attach(ctx, GLI_DRAWABLE_FULLSCREEN, 1, 1, false, &ctx->visual);
    if (ret != kCGLNoError)
        return ret;
    if (!macgl_st_drawable_attach_display(ctx->drawable)) {
        detach(ctx);
        return kCGLBadDrawable;
    }
    return kCGLNoError;
}

static CGLError attach_drawable(struct macgl_context *ctx, GLuint type, const void *data, GLint screen, GLuint options)
{
    if ((type == GLI_DRAWABLE_NONE) != (data == NULL))
        return kCGLBadDrawable;
    if (screen != 0)
        return kCGLBadValue;

    switch (type) {
    case GLI_DRAWABLE_NONE:
        leave(ctx);
        return kCGLNoError;
    case GLI_DRAWABLE_OFFSCREEN: {
        const GLIOffscreenData *offscreen = data;
        if (offscreen->width <= 0 || offscreen->height <= 0 || offscreen->rowbytes < offscreen->width * 4 ||
            !offscreen->base)
            return kCGLBadOffScreen;
        if (ctx->drawable_type != GLI_DRAWABLE_OFFSCREEN)
            leave(ctx);
        ctx->target.offscreen = *offscreen;
        return attach(ctx, type, offscreen->width, offscreen->height, false, &ctx->visual);
    }
    case GLI_DRAWABLE_WINDOW:
        return attach_window(ctx, (GLIWindowData *)data, false);
    case GLI_DRAWABLE_FULLSCREEN:
        return attach_full_screen(ctx, (GLIFullScreenData *)data);
    /* WindowServer attaches the screen and window backings as a pbuffer without a target, laid out as window data,
     * and flips its projection itself, so GL's row 0 is the surface's row 0. */
    case GLI_DRAWABLE_PBUFFER:
        if (in_window_server() && !((const GLIPBufferData *)data)->target)
            return attach_window(ctx, (GLIWindowData *)data, true);
        return attach_pbuffer(ctx, data, options);
    default:
        break;
    }
    macgl_log("drawable type 0x%x not supported", type);
    return kCGLBadDrawable;
}

CGLError gliAttachDrawableWithOptions(GLIContext rend, GLuint type, const void *data, GLint screen, GLuint options)
{
    struct macgl_context *ctx = macgl_context_from(rend);
    CGLError error;

    if (!ctx)
        return kCGLBadContext;
    macgl_context_enter(rend);
    error = attach_drawable(ctx, type, data, screen, options);
    macgl_context_leave(rend);
    return error;
}

CGLError gliAttachDrawable(GLIContext rend, GLuint type, const void *data, GLint screen)
{
    return gliAttachDrawableWithOptions(rend, type, data, screen, 0);
}

static bool present_screen(struct macgl_context *ctx)
{
    if (!ctx->screen)
        return false;
    macgl_surface_next_frame();
    return macgl_st_drawable_present(ctx->st, ctx->drawable);
}

static void present_window(struct macgl_context *ctx)
{
    const GLIWindowData *window = &ctx->target.window;
    size_t rowbytes;
    int width, height;
    void *pixels;

    /* WindowServer reads its backings from their memory, so they are written back, never published. */
    if (present_screen(ctx) || (!ctx->screen && !ctx->unflipped && present_published(ctx)))
        return;
    pixels = drawable_pixels(ctx, &rowbytes, &width, &height);
    if (!pixels)
        return;
    if (macgl_st_drawable_read(ctx->st, ctx->drawable, pixels, rowbytes, width, height) &&
        !macgl_surface_write(window->sid, pixels, rowbytes, width, height))
        macgl_log("window surface 0x%x: write %dx%d failed", window->sid, width, height);
    if (ctx->unflipped)
        macgl_surface_next_frame();
    macgl_window_flush(window, height);
    follow_window_size(ctx);
}

void macgl_drawable_present(struct macgl_context *ctx)
{
    switch (ctx->drawable_type) {
    case GLI_DRAWABLE_OFFSCREEN: {
        const GLIOffscreenData *offscreen = &ctx->target.offscreen;
        macgl_st_drawable_read(ctx->st, ctx->drawable, offscreen->base, offscreen->rowbytes, offscreen->width,
                               offscreen->height);
        break;
    }
    case GLI_DRAWABLE_WINDOW:
        present_window(ctx);
        ctx->notify_pending = ctx->flush_notify != NULL;
        break;
    case GLI_DRAWABLE_FULLSCREEN:
        if (!macgl_st_drawable_present_display(ctx->st, ctx->drawable) &&
            !macgl_st_drawable_attach_display(ctx->drawable))
            macgl_log("full screen: present failed");
        break;
    default:
        break;
    }
}

/* AppKit's callback takes the context's CGL lock, which CGL may hold while it waits for this entry, so the callback
 * must run outside the entry. */
void macgl_drawable_notify(struct macgl_context *ctx)
{
    const GLIWindowData window = ctx->target.window;
    void (*notify)(uint32_t, uint32_t, uint32_t, const void *, uint32_t) = ctx->flush_notify;

    if (!ctx->notify_pending)
        return;
    ctx->notify_pending = false;
    macgl_context_leave((GLIContext)ctx);
    notify(window.cid, window.wid, window.sid, NULL, 0);
    macgl_context_enter((GLIContext)ctx);
}

void macgl_drawable_refresh_texture(struct macgl_context *ctx)
{
    if (!ctx->drawable)
        return;
    macgl_context_bind(ctx);
    macgl_st_drawable_refresh_texture(ctx->st, ctx->drawable);
}

static struct macgl_context *bind(GLIContext rend)
{
    struct macgl_context *ctx = (struct macgl_context *)rend;

    macgl_context_bind(ctx);
    return ctx;
}

/* WindowServer shows a screen update with a surface flush afterwards, so the screen is only published here; an update
 * it must not show ends here. */
static void engine_flush_render(GLIContext rend)
{
    struct macgl_context *ctx = bind(rend);
    bool shown;

    macgl_iosurface_write_back(ctx);
    if (ctx->screen) {
        macgl_surface_next_frame();
        if (!macgl_st_drawable_publish(ctx->st, ctx->drawable, ctx->target.window.sid, &shown))
            macgl_log("screen surface 0x%x: publish failed", ctx->target.window.sid);
        macgl_st_drawable_flush_frame(ctx->st, ctx->drawable);
        return;
    }
    macgl_st_flush(ctx->st, false, ctx->drawable_type != GLI_DRAWABLE_WINDOW);
    if (ctx->drawable_type == GLI_DRAWABLE_WINDOW)
        macgl_drawable_present(ctx);
    macgl_drawable_notify(ctx);
}

static uint64_t framebuffer_property(CFStringRef key)
{
    CFTypeRef number = IORegistryEntrySearchCFProperty(macgl_host.accelerator, kIOServicePlane, key, NULL,
                                                       kIORegistryIterateRecursively | kIORegistryIterateParents);
    uint64_t value = 0;

    if (!number)
        return 0;
    CFNumberGetValue(number, kCFNumberSInt64Type, &value);
    CFRelease(number);
    return value;
}

/* virtio-gpu has no vertical blank; 60 Hz is the kext's default refresh rate. */
static void wait_for_vertical_blank(struct macgl_context *ctx)
{
    mach_timebase_info_data_t timebase;
    uint64_t clock, pixels, period, blank;

    if (ctx->swap_interval <= 0)
        return;
    mach_timebase_info(&timebase);
    clock = framebuffer_property(CFSTR("IOFBCurrentPixelClock"));
    pixels = framebuffer_property(CFSTR("IOFBCurrentPixelCount"));
    period = (clock && pixels ? pixels * 1000000000 / clock : 1000000000ull / 60) * timebase.denom / timebase.numer;
    blank = (mach_absolute_time() / period + 1) * period;
    if (blank < ctx->vertical_blank + (uint64_t)ctx->swap_interval * period)
        blank = ctx->vertical_blank + (uint64_t)ctx->swap_interval * period;
    mach_wait_until(blank);
    ctx->vertical_blank = blank;
}

static void engine_swap(GLIContext rend)
{
    struct macgl_context *ctx = bind(rend);

    if (!ctx->drawable)
        return;
    macgl_iosurface_write_back(ctx);
    macgl_st_drawable_swap(ctx->st, ctx->drawable, !ctx->screen);
    wait_for_vertical_blank(ctx);
    macgl_drawable_present(ctx);
    macgl_drawable_notify(ctx);
}

void gliSwapBuffers(GLIContext rend)
{
    if (!macgl_context_from(rend))
        return;
    macgl_context_enter(rend);
    engine_swap(rend);
    macgl_context_leave(rend);
}

void macgl_drawable_install_entries(void)
{
    macgl_thunks[MACGL_DISPATCH_SLOT(flush_render_APPLE)] = (void *)engine_flush_render;
    macgl_thunks[MACGL_DISPATCH_SLOT(swap_APPLE)] = (void *)engine_swap;
}
