#include <stdlib.h>
#include <string.h>

#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach_init.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include "engine.h"
#include "macgl_abi.h"

enum { WINDOW_SURFACE_MODE = 0x24 };

static pthread_once_t connect_once = PTHREAD_ONCE_INIT;
static io_connect_t connection;

static void open_connection(void)
{
    io_service_t service =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(MACGL_ACCELERATOR_CLASS));

    if (!service)
        return;
    if (IOServiceOpen(service, mach_task_self(), MACGL_CLIENT_TYPE, &connection) != kIOReturnSuccess)
        connection = 0;
    IOObjectRelease(service);
}

uint32_t macgl_connection(void)
{
    pthread_once(&connect_once, open_connection);
    return connection;
}

bool macgl_window_supported(void)
{
    return macgl_host.accelerator != 0;
}

bool macgl_window_bind(GLIWindowData *window)
{
    if (!macgl_window_supported())
        return false;
    if ((window->cid || window->wid) && macgl_host.bind_surface &&
        macgl_host.bind_surface(window->cid, window->wid, &window->sid, WINDOW_SURFACE_MODE,
                                macgl_host.accelerator) != 0)
        return false;
    return window->sid != 0;
}

bool macgl_window_size(const GLIWindowData *window, int *width, int *height)
{
    uint64_t input = window->sid;
    uint64_t output[2];
    uint32_t count = 2;

    if (IOConnectCallScalarMethod(macgl_connection(), MACGL_METHOD_SURFACE_SIZE, &input, 1, output, &count) !=
            kIOReturnSuccess ||
        (int)output[0] <= 0 || (int)output[1] <= 0)
        return false;
    *width = (int)output[0];
    *height = (int)output[1];
    return true;
}

static bool copy_pixels(uint32_t method, uint32_t sid, const void *pixels, size_t rowbytes, int width, int height)
{
    uint64_t input[5] = { sid, (uintptr_t)pixels, rowbytes, (uint64_t)width, (uint64_t)height };

    return IOConnectCallScalarMethod(macgl_connection(), method, input, 5, NULL, NULL) == kIOReturnSuccess;
}

bool macgl_surface_write(uint32_t sid, const void *pixels, size_t rowbytes, int width, int height)
{
    return copy_pixels(MACGL_METHOD_SURFACE_WRITE, sid, pixels, rowbytes, width, height);
}

bool macgl_surface_read(uint32_t sid, void *pixels, size_t rowbytes, int width, int height)
{
    return copy_pixels(MACGL_METHOD_SURFACE_READ, sid, pixels, rowbytes, width, height);
}

static bool has_alpha(GLint internal_format)
{
    switch (internal_format) {
    case GL_RGBA:
    case GL_RGBA8:
    case GL_RGB5_A1:
    case GL_RGBA16:
    case GL_RGBA32F_ARB:
        return true;
    default:
        return false;
    }
}

static struct {
    void (*pixel_storei)(GLenum, GLint);
    void (*get_integerv)(GLenum, GLint *);
    void (*bind_buffer)(GLenum, GLuint);
    void (*bind_texture)(GLenum, GLuint);
    void (*active_texture)(GLenum);
    void (*tex_image2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (*get_tex_image)(GLenum, GLint, GLenum, GLenum, void *);
    void (*get_tex_level_parameteriv)(GLenum, GLint, GLenum, GLint *);
    void (*get_framebuffer_attachment_parameteriv)(GLenum, GLenum, GLenum, GLint *);
} gl;

static void load_gl(void)
{
    if (gl.tex_image2D)
        return;
    gl.pixel_storei = macgl_st_get_proc_address("glPixelStorei");
    gl.get_integerv = macgl_st_get_proc_address("glGetIntegerv");
    gl.bind_buffer = macgl_st_get_proc_address("glBindBufferARB");
    gl.bind_texture = macgl_st_get_proc_address("glBindTexture");
    gl.active_texture = macgl_st_get_proc_address("glActiveTextureARB");
    gl.get_tex_image = macgl_st_get_proc_address("glGetTexImage");
    gl.get_tex_level_parameteriv = macgl_st_get_proc_address("glGetTexLevelParameteriv");
    gl.get_framebuffer_attachment_parameteriv =
        macgl_st_get_proc_address("glGetFramebufferAttachmentParameterivEXT");
    gl.tex_image2D = macgl_st_get_proc_address("glTexImage2D");
}

enum { PIXEL_STORE_COUNT = 8 };

/* Saved and restored by hand because core contexts have no glPushClientAttrib. */
static void set_pixel_store(const GLenum *pnames, GLenum buffer_binding, GLenum buffer, GLint row_length,
                            GLint *saved)
{
    const GLint values[PIXEL_STORE_COUNT] = { row_length, 1, 0, 0, 0, 0, 0, 0 };

    for (size_t i = 0; i < PIXEL_STORE_COUNT; i++) {
        gl.get_integerv(pnames[i], &saved[i]);
        gl.pixel_storei(pnames[i], values[i]);
    }
    gl.get_integerv(buffer_binding, &saved[PIXEL_STORE_COUNT]);
    gl.bind_buffer(buffer, 0);
}

static void restore_pixel_store(const GLenum *pnames, GLenum buffer, const GLint *saved)
{
    gl.bind_buffer(buffer, (GLuint)saved[PIXEL_STORE_COUNT]);
    for (size_t i = 0; i < PIXEL_STORE_COUNT; i++)
        gl.pixel_storei(pnames[i], saved[i]);
}

static const GLenum unpack_pnames[PIXEL_STORE_COUNT] = {
    GL_UNPACK_ROW_LENGTH, GL_UNPACK_ALIGNMENT, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS,
    GL_UNPACK_SWAP_BYTES, GL_UNPACK_LSB_FIRST, GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES,
};
static const GLenum pack_pnames[PIXEL_STORE_COUNT] = {
    GL_PACK_ROW_LENGTH, GL_PACK_ALIGNMENT, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
    GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST, GL_PACK_IMAGE_HEIGHT, GL_PACK_SKIP_IMAGES,
};

static void upload(struct macgl_context *ctx, GLenum target, GLint internal_format, int width, int height,
                   GLenum format, GLenum type, GLint row_length, const void *pixels)
{
    GLint saved[PIXEL_STORE_COUNT + 1];

    load_gl();
    macgl_context_bind(ctx);
    set_pixel_store(unpack_pnames, GL_PIXEL_UNPACK_BUFFER_BINDING_ARB, GL_PIXEL_UNPACK_BUFFER_ARB, row_length, saved);
    gl.tex_image2D(target, 0, internal_format, width, height, 0, format, type, pixels);
    restore_pixel_store(unpack_pnames, GL_PIXEL_UNPACK_BUFFER_ARB, saved);
}

static unsigned surface_frame;

static void remember_surface_texture(struct macgl_context *ctx, const GLint *params, unsigned frame,
                                     uint32_t handle);

static bool copy_surface_pixels(struct macgl_context *ctx, const GLint *params, bool keep)
{
    uint32_t sid = (uint32_t)params[0];
    int width = params[3], height = params[4];
    size_t rowbytes = (size_t)width * 4;
    void *pixels = calloc((size_t)height, rowbytes);

    if (!pixels)
        return false;
    if (!macgl_surface_read(sid, pixels, rowbytes, width, height)) {
        macgl_log("surface 0x%x: read %dx%d failed", sid, width, height);
        if (keep) {
            free(pixels);
            return false;
        }
    }
    upload(ctx, (GLenum)params[1], params[2], width, height, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, width, pixels);
    free(pixels);
    return true;
}

CGLError macgl_surface_texture(struct macgl_context *ctx, GLenum pname, const GLint *params)
{
    uint32_t sid = (uint32_t)params[0];
    GLenum target = (GLenum)params[1];
    GLint internal_format = params[2];
    int width = params[3], height = params[4];
    uint32_t handle, format;
    int resource_width, resource_height;
    /* Read before the surface's pixels, so a present in between makes the next bind copy them again. */
    unsigned frame = __atomic_load_n(&surface_frame, __ATOMIC_RELAXED);

    if (width <= 0 || height <= 0)
        return kCGLBadValue;
    macgl_context_bind(ctx);
    macgl_iosurface_forget_bound(ctx, target);
    /* ~0 is WindowServer's name for the screen's capture surface. */
    if (sid == ~0u)
        return macgl_st_bind_screen_texture(ctx->st, target == GL_TEXTURE_RECTANGLE_ARB, !has_alpha(internal_format))
                   ? kCGLNoError
                   : kCGLBadValue;
    if (pname == GLI_PARAM_GL_SURFACE_TEXTURE || pname == GLI_PARAM_CGLS_SURFACE_TEXTURE) {
        struct macgl_pbuffer pbuffer = {
            .sid = sid, .target = target, .alpha = internal_format != GL_RGB, .width = width, .height = height,
            .max_level = params[7],
        };
        if (macgl_st_bind_pbuffer(ctx->st, &pbuffer))
            return kCGLNoError;
    }
    if (ctx->drawable_type == GLI_DRAWABLE_WINDOW && ctx->target.window.sid == sid &&
        macgl_st_drawable_texture(ctx->st, ctx->drawable,
                                  pname == GLI_PARAM_GL_SURFACE_TEXTURE &&
                                      (params[6] == GL_FRONT || params[6] == GL_FRONT_LEFT),
                                  target == GL_TEXTURE_RECTANGLE_ARB, !has_alpha(internal_format)))
        return kCGLNoError;
    if (macgl_surface_resource(sid, &handle, &resource_width, &resource_height, &format) &&
        macgl_st_bind_texture(ctx->st, target == GL_TEXTURE_RECTANGLE_ARB, handle, resource_width, resource_height,
                              format, !has_alpha(internal_format))) {
        remember_surface_texture(ctx, params, frame, handle);
        return kCGLNoError;
    }
    if (!copy_surface_pixels(ctx, params, false))
        return kCGLBadAlloc;
    remember_surface_texture(ctx, params, frame, 0);
    return kCGLNoError;
}

/* params are CGLTexImageIOSurface2D's: surface ID, target, internal format, width, height, format, type and plane. */
static CGLError upload_iosurface(struct macgl_context *ctx, IOSurfaceRef surface, const GLint *params, uint32_t *seed)
{
    GLenum target = (GLenum)params[1];
    GLint internal_format = params[2];
    int width = params[3], height = params[4];
    GLenum format = (GLenum)params[5], type = (GLenum)params[6];
    size_t plane = (size_t)params[7];
    GLint bpp = macgl_bytes_per_pixel(format, type);
    size_t planes = IOSurfaceGetPlaneCount(surface);
    size_t rowbytes = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
    size_t rows = planes ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);

    if (width <= 0 || height <= 0 || bpp <= 0 || plane >= (planes ? planes : 1) || rowbytes % (size_t)bpp ||
        (size_t)width * (size_t)bpp > rowbytes || (size_t)height > rows) {
        macgl_log("IOSurface 0x%x: %dx%d, format 0x%x type 0x%x, plane %zu not covered", params[0], width, height,
                  format, type, plane);
        return kCGLBadValue;
    }
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, seed);
    upload(ctx, target, internal_format, width, height, format, type, (GLint)(rowbytes / (size_t)bpp),
           planes ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : IOSurfaceGetBaseAddress(surface));
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    return kCGLNoError;
}

static pthread_mutex_t iosurface_lock = PTHREAD_MUTEX_INITIALIZER;

static struct macgl_iosurface_texture *iosurface_texture(struct macgl_shared *shared, GLuint name)
{
    for (unsigned i = 0; i < shared->iosurface_count; i++) {
        if (shared->iosurfaces[i].name == name)
            return &shared->iosurfaces[i];
    }
    return NULL;
}

static GLuint bound_texture(GLenum target)
{
    GLint name = 0;

    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_RECTANGLE_ARB)
        return 0;
    load_gl();
    gl.get_integerv(target == GL_TEXTURE_2D ? GL_TEXTURE_BINDING_2D : GL_TEXTURE_BINDING_RECTANGLE_ARB, &name);
    return (GLuint)name;
}

/* A display list being compiled would record the upload instead of running it: the copy waits for a draw outside it. */
static bool compiling_list(const struct macgl_context *ctx)
{
    GLint list = 0;

    if (!ctx->core)
        gl.get_integerv(GL_LIST_INDEX, &list);
    return list != 0;
}

static void track_binding(struct macgl_context *ctx, GLenum target, GLuint name, bool iosurface)
{
    struct macgl_iosurface_binding *grown;
    GLint unit = GL_TEXTURE0;

    gl.get_integerv(GL_ACTIVE_TEXTURE, &unit);
    for (unsigned i = 0; i < ctx->iosurface_binding_count; i++) {
        struct macgl_iosurface_binding *binding = &ctx->iosurface_bindings[i];

        if (binding->unit != (GLenum)unit || binding->target != target)
            continue;
        if (iosurface)
            binding->name = name;
        else
            *binding = ctx->iosurface_bindings[--ctx->iosurface_binding_count];
        return;
    }
    if (!iosurface)
        return;
    grown = realloc(ctx->iosurface_bindings, (ctx->iosurface_binding_count + 1) * sizeof(*grown));
    if (!grown)
        return;
    ctx->iosurface_bindings = grown;
    grown[ctx->iosurface_binding_count++] = (struct macgl_iosurface_binding){ (GLenum)unit, target, name };
}

CGLError macgl_iosurface_texture(struct macgl_context *ctx, const GLint *params)
{
    IOSurfaceRef surface = IOSurfaceLookup((IOSurfaceID)params[0]);
    struct macgl_iosurface_texture *grown;
    struct macgl_shared *shared = ctx->shared;
    GLuint name;
    uint32_t seed;
    CGLError error;

    if (!surface)
        return kCGLBadValue;
    macgl_context_bind(ctx);
    macgl_iosurface_forget_bound(ctx, (GLenum)params[1]);
    error = upload_iosurface(ctx, surface, params, &seed);
    name = error == kCGLNoError ? bound_texture((GLenum)params[1]) : 0;
    if (!name) {
        CFRelease(surface);
        return error;
    }
    pthread_mutex_lock(&iosurface_lock);
    grown = realloc(shared->iosurfaces, (shared->iosurface_count + 1) * sizeof(*grown));
    if (grown) {
        shared->iosurfaces = grown;
        grown[shared->iosurface_count] =
            (struct macgl_iosurface_texture){ .name = name, .surface = surface, .seed = seed };
        memcpy(grown[shared->iosurface_count++].params, params, sizeof(grown->params));
        track_binding(ctx, (GLenum)params[1], name, true);
    } else {
        CFRelease(surface);
    }
    pthread_mutex_unlock(&iosurface_lock);
    return kCGLNoError;
}

/* A texture that showed a resource keeps its last frame while none is published: the client stopped writing the
 * surface's memory once its resource was shown, so a copy would be stale. */
static void follow_surface(struct macgl_context *ctx, struct macgl_iosurface_texture *texture)
{
    const GLint *params = texture->params;
    uint32_t handle, format;
    int width, height;

    if (macgl_surface_resource((uint32_t)params[0], &handle, &width, &height, &format)) {
        if (handle == texture->handle ||
            macgl_st_bind_texture(ctx->st, (GLenum)params[1] == GL_TEXTURE_RECTANGLE_ARB, handle, width, height,
                                  format, !has_alpha(params[2]))) {
            texture->handle = handle;
            return;
        }
    } else if (texture->handle) {
        return;
    }
    texture->handle = 0;
    copy_surface_pixels(ctx, params, true);
}

/* Bindings changed behind the engine (glPopAttrib, a display list) are dropped, never written through. */
void macgl_iosurface_refresh_bound(GLIContext rend)
{
    struct macgl_context *ctx = (struct macgl_context *)rend;
    GLint active = 0;

    if (!ctx->iosurface_binding_count)
        return;
    pthread_mutex_lock(&iosurface_lock);
    for (unsigned i = 0; i < ctx->iosurface_binding_count;) {
        struct macgl_iosurface_binding *binding = &ctx->iosurface_bindings[i];
        struct macgl_iosurface_texture *texture = iosurface_texture(ctx->shared, binding->name);
        bool live = texture && texture->surface && (GLenum)texture->params[1] == binding->target;

        if (live && !texture->drawn_by && IOSurfaceGetSeed(texture->surface) != texture->seed) {
            if (!active && compiling_list(ctx))
                break;
            if (!active)
                gl.get_integerv(GL_ACTIVE_TEXTURE, &active);
            gl.active_texture(binding->unit);
            live = bound_texture(binding->target) == binding->name;
            if (live)
                upload_iosurface(ctx, texture->surface, texture->params, &texture->seed);
        }
        if (live)
            i++;
        else
            *binding = ctx->iosurface_bindings[--ctx->iosurface_binding_count];
    }
    if (active)
        gl.active_texture((GLenum)active);
    pthread_mutex_unlock(&iosurface_lock);
}

/* An IOSurface texture is a copy, taken again at bind and before each draw once the seed changes: WindowServer and
 * Core Animation bind a surface once while its owner keeps writing frames. */
void macgl_iosurface_refresh(struct macgl_context *ctx, GLenum target, GLuint name)
{
    struct macgl_iosurface_texture *texture;

    if (!ctx->shared->iosurface_count || compiling_list(ctx))
        return;
    pthread_mutex_lock(&iosurface_lock);
    texture = iosurface_texture(ctx->shared, name);
    track_binding(ctx, target, name, texture && texture->surface && (GLenum)texture->params[1] == target);
    if (texture && (GLenum)texture->params[1] == target) {
        unsigned frame = __atomic_load_n(&surface_frame, __ATOMIC_RELAXED);
        if (texture->surface && IOSurfaceGetSeed(texture->surface) != texture->seed) {
            upload_iosurface(ctx, texture->surface, texture->params, &texture->seed);
        } else if (!texture->surface && texture->frame != frame) {
            follow_surface(ctx, texture);
            texture->frame = frame;
        }
    }
    pthread_mutex_unlock(&iosurface_lock);
}

static void remember_surface_texture(struct macgl_context *ctx, const GLint *params, unsigned frame,
                                     uint32_t handle)
{
    struct macgl_shared *shared = ctx->shared;
    GLuint name = bound_texture((GLenum)params[1]);
    struct macgl_iosurface_texture *grown;

    if (!name)
        return;
    pthread_mutex_lock(&iosurface_lock);
    grown = realloc(shared->iosurfaces, (shared->iosurface_count + 1) * sizeof(*grown));
    if (grown) {
        shared->iosurfaces = grown;
        grown[shared->iosurface_count++] = (struct macgl_iosurface_texture){
            .name = name, .frame = frame, .handle = handle,
            .params = { params[0], params[1], params[2], params[3], params[4] },
        };
    }
    pthread_mutex_unlock(&iosurface_lock);
}

void macgl_surface_next_frame(void)
{
    __atomic_add_fetch(&surface_frame, 1, __ATOMIC_RELAXED);
}

/* Drawing in an IOSurface texture must reach the surface: macgl_iosurface_write_back runs wherever the context's work
 * becomes visible to other processes (flush, finish, fences and swap). */
static void mark_drawn(struct macgl_context *ctx, GLuint name)
{
    struct macgl_iosurface_texture *texture;

    pthread_mutex_lock(&iosurface_lock);
    texture = iosurface_texture(ctx->shared, name);
    if (texture && texture->surface)
        texture->drawn_by = ctx;
    pthread_mutex_unlock(&iosurface_lock);
}

void macgl_iosurface_mark_attached(struct macgl_context *ctx, GLuint name)
{
    if (ctx->shared->iosurface_count)
        mark_drawn(ctx, name);
}

/* The context must be bound. */
static void for_each_attached_texture(struct macgl_context *ctx, void (*apply)(struct macgl_context *, GLuint))
{
    GLint framebuffer = 0, attachments = 0;

    load_gl();
    gl.get_integerv(GL_FRAMEBUFFER_BINDING_EXT, &framebuffer);
    if (!framebuffer)
        return;
    gl.get_integerv(GL_MAX_COLOR_ATTACHMENTS_EXT, &attachments);
    for (GLint i = 0; i < attachments; i++) {
        GLint type = GL_NONE, name = 0;

        gl.get_framebuffer_attachment_parameteriv(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT + i,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_EXT, &type);
        if (type != GL_TEXTURE)
            continue;
        gl.get_framebuffer_attachment_parameteriv(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT + i,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_EXT, &name);
        apply(ctx, (GLuint)name);
    }
}

void macgl_iosurface_mark_framebuffer(struct macgl_context *ctx)
{
    if (ctx->shared->iosurface_count)
        for_each_attached_texture(ctx, mark_drawn);
}

static void refresh_attached(struct macgl_context *ctx, GLuint name)
{
    struct macgl_iosurface_texture *texture;

    pthread_mutex_lock(&iosurface_lock);
    texture = iosurface_texture(ctx->shared, name);
    /* Never over what this share group drew and has not written back yet. */
    if (texture && texture->surface && !texture->drawn_by && IOSurfaceGetSeed(texture->surface) != texture->seed) {
        GLenum target = (GLenum)texture->params[1];
        GLuint bound = bound_texture(target);

        gl.bind_texture(target, name);
        upload_iosurface(ctx, texture->surface, texture->params, &texture->seed);
        gl.bind_texture(target, bound);
    }
    pthread_mutex_unlock(&iosurface_lock);
}

void macgl_iosurface_refresh_framebuffer(struct macgl_context *ctx)
{
    if (ctx->shared->iosurface_count)
        for_each_attached_texture(ctx, refresh_attached);
}

/* Only BGRA surfaces of one plane, as Core Animation makes them. */
static bool write_back_by_host(struct macgl_context *ctx, struct macgl_iosurface_texture *texture)
{
    IOSurfaceRef surface = texture->surface;
    GLenum format = (GLenum)texture->params[5], type = (GLenum)texture->params[6];
    uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(surface), start = mach_vm_trunc_page(base);
    size_t rowbytes = IOSurfaceGetBytesPerRow(surface);
    size_t length = mach_vm_round_page(base + rowbytes * (size_t)texture->params[4]) - start;
    bool lazy;

    if (IOSurfaceGetPlaneCount(surface) || format != GL_BGRA ||
        (type != GL_UNSIGNED_INT_8_8_8_8_REV && type != GL_UNSIGNED_BYTE))
        return false;
    if (!macgl_st_read_back_texture(ctx->st, texture->name, texture->params[3], texture->params[4],
                                    (uint32_t)texture->params[0], &texture->readback, start, length, base - start,
                                    rowbytes, &lazy))
        return false;
    /* The kext changed the seed. Otherwise a write lock once the pixels are in changes it, so a consumer that copied
     * during the write copies again. */
    if (lazy) {
        texture->seed = IOSurfaceGetSeed(surface);
        return true;
    }
    IOSurfaceLock(surface, 0, NULL);
    IOSurfaceUnlock(surface, 0, &texture->seed);
    return true;
}

/* ctx is the context that drew, bound; NULL where no context may be flushed, so only the glGetTexImage copy runs. */
static void write_back(struct macgl_context *ctx, struct macgl_iosurface_texture *texture)
{
    IOSurfaceRef surface = texture->surface;
    GLenum target = (GLenum)texture->params[1], format = (GLenum)texture->params[5], type = (GLenum)texture->params[6];
    size_t plane = (size_t)texture->params[7];
    size_t rowbytes = IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetBytesPerRowOfPlane(surface, plane)
                                                      : IOSurfaceGetBytesPerRow(surface);
    GLint saved[PIXEL_STORE_COUNT + 1], width = 0, height = 0;
    GLuint bound;
    uint8_t *pixels;

    if (ctx && write_back_by_host(ctx, texture))
        return;
    bound = bound_texture(target);
    gl.bind_texture(target, texture->name);
    /* The texture may have been resized since, and the plane holds only the size it was bound with. */
    gl.get_tex_level_parameteriv(target, 0, GL_TEXTURE_WIDTH, &width);
    gl.get_tex_level_parameteriv(target, 0, GL_TEXTURE_HEIGHT, &height);
    /* The surface is locked only for the copy, not during the GPU read back, so its CPU writers wait less; a CPU write
     * in between is lost. */
    if (width == texture->params[3] && height == texture->params[4] && (pixels = calloc((size_t)height, rowbytes))) {
        size_t row = (size_t)width * (size_t)macgl_bytes_per_pixel(format, type);
        uint8_t *base;

        set_pixel_store(pack_pnames, GL_PIXEL_PACK_BUFFER_BINDING_ARB, GL_PIXEL_PACK_BUFFER_ARB,
                        (GLint)(rowbytes / (size_t)macgl_bytes_per_pixel(format, type)), saved);
        gl.get_tex_image(target, 0, format, type, pixels);
        restore_pixel_store(pack_pnames, GL_PIXEL_PACK_BUFFER_ARB, saved);
        IOSurfaceLock(surface, 0, NULL);
        base = IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetBaseAddressOfPlane(surface, plane)
                                               : IOSurfaceGetBaseAddress(surface);
        for (GLint y = 0; y < height; y++)
            memcpy(base + (size_t)y * rowbytes, pixels + (size_t)y * rowbytes, row);
        /* Taking the seed after this write stops the next bind from copying the surface again. */
        IOSurfaceUnlock(surface, 0, &texture->seed);
        free(pixels);
    }
    gl.bind_texture(target, bound);
}

/* A framebuffer left bound keeps drawing in its textures, so it is marked again at every write-back. */
void macgl_iosurface_write_back(struct macgl_context *ctx)
{
    struct macgl_shared *shared = ctx->shared;

    if (!shared->iosurface_count)
        return;
    load_gl();
    macgl_context_bind(ctx);
    macgl_iosurface_mark_framebuffer(ctx);
    pthread_mutex_lock(&iosurface_lock);
    for (unsigned i = 0; i < shared->iosurface_count; i++) {
        if (shared->iosurfaces[i].drawn_by == ctx) {
            write_back(ctx, &shared->iosurfaces[i]);
            shared->iosurfaces[i].drawn_by = NULL;
        }
    }
    pthread_mutex_unlock(&iosurface_lock);
}

void macgl_iosurface_forget(struct macgl_shared *shared, GLuint name)
{
    struct macgl_iosurface_texture *texture;

    pthread_mutex_lock(&iosurface_lock);
    texture = iosurface_texture(shared, name);
    if (texture) {
        /* The drawing outlives the texture: SkyLight deletes the texture it drew a window shadow in, then binds the
         * surface to another. */
        if (texture->drawn_by)
            write_back(NULL, texture);
        macgl_st_release_read_back(&texture->readback);
        if (texture->surface)
            CFRelease(texture->surface);
        *texture = shared->iosurfaces[--shared->iosurface_count];
    }
    pthread_mutex_unlock(&iosurface_lock);
}

void macgl_iosurface_forget_bound(struct macgl_context *ctx, GLenum target)
{
    if (ctx->shared->iosurface_count)
        macgl_iosurface_forget(ctx->shared, bound_texture(target));
}

void macgl_iosurface_forget_all(struct macgl_shared *shared)
{
    for (unsigned i = 0; i < shared->iosurface_count; i++) {
        macgl_st_release_read_back(&shared->iosurfaces[i].readback);
        if (shared->iosurfaces[i].surface)
            CFRelease(shared->iosurfaces[i].surface);
    }
    free(shared->iosurfaces);
}

bool macgl_surface_resource(uint32_t sid, uint32_t *handle, int *width, int *height, uint32_t *format)
{
    uint64_t input = sid;
    uint64_t output[4];
    uint32_t count = 4;

    if (IOConnectCallScalarMethod(macgl_connection(), MACGL_METHOD_SURFACE_RESOURCE, &input, 1, output, &count) !=
        kIOReturnSuccess)
        return false;
    *handle = (uint32_t)output[0];
    *width = (int)output[1];
    *height = (int)output[2];
    *format = (uint32_t)output[3];
    return *handle != 0;
}

bool macgl_surface_exists(uint32_t sid)
{
    uint64_t input = sid;
    uint64_t output[2];
    uint32_t count = 2;

    return IOConnectCallScalarMethod(macgl_connection(), MACGL_METHOD_SURFACE_SIZE, &input, 1, output, &count) !=
           kIOReturnNotFound;
}

bool macgl_surface_region(uint32_t sid, struct macgl_region *region)
{
    uint64_t input = sid;
    size_t size = sizeof(*region);

    return IOConnectCallMethod(macgl_connection(), MACGL_METHOD_SURFACE_REGION, &input, 1, NULL, 0, NULL, NULL, region,
                               &size) == kIOReturnSuccess;
}

void macgl_window_flush(const GLIWindowData *window, int height)
{
    if (macgl_host.flush && (window->cid || window->wid))
        macgl_host.flush(window->cid, window->wid, window->sid, NULL, height, 0, 0);
}
