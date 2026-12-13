#include <OpenGL/gl.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "macgl_dispatch.h"

#define CONTEXT_MAGIC 0x6d61636c

static pthread_key_t bound_key, bound_context_key;
static pthread_mutex_t shared_lock = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t serials;

void macgl_context_init(void)
{
    pthread_key_create(&bound_key, NULL);
    pthread_key_create(&bound_context_key, NULL);
}

struct macgl_context *macgl_context_from(GLIContext rend)
{
    struct macgl_context *ctx = (struct macgl_context *)rend;

    return ctx && ctx->magic == CONTEXT_MAGIC ? ctx : NULL;
}

/* A new serial when the drawable changes or another thread binds the context makes every thread using it bind again.
 * Serials are never reused, so a destroyed context's binding never matches a new one. */
void macgl_context_renew_serial(struct macgl_context *ctx)
{
    ctx->serial = __sync_add_and_fetch(&serials, 1);
}

void macgl_entry_wait(struct macgl_entry *entry)
{
    while (semaphore_wait(entry->semaphore) == KERN_ABORTED)
        continue;
}

void macgl_entry_wake(struct macgl_entry *entry)
{
    semaphore_signal(entry->semaphore);
}

/* A context in use, here further up the stack or on another thread, is left alone. */
static bool try_enter(struct macgl_context *ctx)
{
    int free_count = 0;

    if (!__atomic_compare_exchange_n(&ctx->entry.count, &free_count, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return false;
    __atomic_store_n(&ctx->entry.holder, pthread_self(), __ATOMIC_RELAXED);
    ctx->entry.depth = 1;
    return true;
}

/* Mesa never flushes the context a thread leaves (release behaviour NONE): flush it only while it is still in the
 * share group, since another thread may have destroyed it, and not in use. */
static uintptr_t claim(struct macgl_context *ctx, struct macgl_context *left)
{
    uintptr_t serial;

    pthread_mutex_lock(&shared_lock);
    for (struct macgl_context *member = ctx->shared->members; member; member = member->next_shared) {
        if (member != left || left == ctx)
            continue;
        if (try_enter(left)) {
            macgl_st_flush(left->st, false, false);
            macgl_context_leave((GLIContext)left);
        }
        break;
    }
    if (!pthread_equal(ctx->binder, pthread_self())) {
        ctx->binder = pthread_self();
        macgl_context_renew_serial(ctx);
    }
    serial = ctx->serial;
    pthread_mutex_unlock(&shared_lock);
    return serial;
}

void macgl_context_bind(struct macgl_context *ctx)
{
    uintptr_t serial = ctx ? ctx->serial : 0;

    if ((uintptr_t)pthread_getspecific(bound_key) == serial)
        return;
    if (ctx)
        serial = claim(ctx, pthread_getspecific(bound_context_key));
    macgl_st_make_current(ctx ? ctx->st : NULL, ctx ? ctx->drawable : NULL);
    pthread_setspecific(bound_key, (void *)serial);
    pthread_setspecific(bound_context_key, ctx);
}

void macgl_bind_rend(GLIContext rend)
{
    macgl_context_bind((struct macgl_context *)rend);
}

/* Called with shared_lock held. */
static bool shared_join(struct macgl_context *ctx, struct macgl_shared *shared)
{
    if (!shared) {
        shared = calloc(1, sizeof(*shared));
        if (!shared)
            return false;
    }
    shared->refcount++;
    ctx->next_shared = shared->members;
    shared->members = ctx;
    ctx->shared = shared;
    return true;
}

static void shared_leave(struct macgl_context *ctx)
{
    struct macgl_shared *shared = ctx->shared;
    bool last;

    pthread_mutex_lock(&shared_lock);
    for (struct macgl_context **p = &shared->members; *p; p = &(*p)->next_shared) {
        if (*p == ctx) {
            *p = ctx->next_shared;
            break;
        }
    }
    last = --shared->refcount == 0;
    pthread_mutex_unlock(&shared_lock);
    if (!last)
        return;
    macgl_iosurface_forget_all(shared);
    free(shared);
}

static CGLError create(GLIContext *out, const GLIPixelFormat *formats, struct macgl_shared *shared,
                       GLIFunctionDispatch *disp, GLIFunctionDispatch *park, GLuint flags)
{
    struct macgl_context *share, *ctx;
    CGLError error = kCGLNoError;
    bool core;

    if (!out || !disp)
        return kCGLBadAddress;
    *out = NULL;
    if (!macgl_engine_init())
        return kCGLBadCodeModule;
    core = macgl_st_renderer()->core_version > 0 && (flags & GLI_CONTEXT_CORE_PROFILE);
    if (!formats || formats->rendererID != macgl_renderer_id()) {
        macgl_log("gliCreateContext: unexpected pixel format %p, renderer 0x%x", (void *)formats,
                  formats ? formats->rendererID : 0);
        return kCGLBadPixelFormat;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return kCGLBadAlloc;
    if (semaphore_create(mach_task_self(), &ctx->entry.semaphore, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
        free(ctx);
        return kCGLBadAlloc;
    }
    macgl_visual_from_format(formats, &ctx->visual);
    ctx->core = core;
    ctx->rasterization = 1;
    ctx->transform_hint = GL_DONT_CARE;

    /* The lock keeps the member shared from alive until the new context has joined the group. */
    pthread_mutex_lock(&shared_lock);
    share = shared ? shared->members : NULL;
    if (shared && (!share || share->core != core))
        error = kCGLBadMatch;
    else if (!(ctx->st = macgl_st_context_create(&ctx->visual, share ? share->st : NULL,
                                                 core ? MACGL_PROFILE_CORE : MACGL_PROFILE_LEGACY, ctx)) ||
             !shared_join(ctx, shared))
        error = share ? kCGLBadMatch : kCGLBadAlloc;
    pthread_mutex_unlock(&shared_lock);
    if (error != kCGLNoError) {
        if (ctx->st) {
            macgl_context_bind(NULL);
            macgl_st_context_destroy(ctx->st);
        }
        semaphore_destroy(mach_task_self(), ctx->entry.semaphore);
        free(ctx);
        return error;
    }
    ctx->magic = CONTEXT_MAGIC;
    macgl_context_renew_serial(ctx);
    macgl_dispatch_install(disp, park, macgl_dispatch_entries());
    *out = (GLIContext)ctx;
    return kCGLNoError;
}

CGLError gliCreateContext(GLIContext *out, const GLIPixelFormat *formats, GLIContext share,
                          GLIFunctionDispatch *disp, GLIFunctionDispatch *park, GLuint flags)
{
    struct macgl_context *share_ctx = macgl_context_from(share);

    if (share && !share_ctx)
        return kCGLBadMatch;
    return create(out, formats, share_ctx ? share_ctx->shared : NULL, disp, park, flags);
}

CGLError gliCreateContextWithShared(GLIContext *out, const GLIPixelFormat *formats, GLIShared shared,
                                    GLIFunctionDispatch *disp, GLIFunctionDispatch *park, GLuint flags)
{
    return create(out, formats, (struct macgl_shared *)shared, disp, park, flags);
}

CGLError gliDestroyContext(GLIContext rend)
{
    struct macgl_context *ctx = macgl_context_from(rend);

    if (!ctx)
        return kCGLBadContext;
    /* Another thread's call into the context ends first; none may start once CGL destroys it. */
    macgl_context_enter(rend);
    macgl_iosurface_write_back(ctx);
    macgl_drawable_destroy_all(ctx);
    shared_leave(ctx);
    /* Mesa restores the context that was current around the destruction, and it may be one another thread
     * destroyed: leave none. */
    macgl_context_bind(NULL);
    macgl_st_context_destroy(ctx->st);
    macgl_apple_destroy_fences(ctx);
    free(ctx->iosurface_bindings);
    ctx->magic = 0;
    semaphore_destroy(mach_task_self(), ctx->entry.semaphore);
    free(ctx);
    return kCGLNoError;
}

static CGLError copy_attributes(GLIContext src, GLIContext dst, GLbitfield mask)
{
    struct macgl_context *from = macgl_context_from(src);
    struct macgl_context *to = macgl_context_from(dst);

    if (!from || !to)
        return kCGLBadContext;
    /* Enter both in address order, so two copies between the same contexts cannot deadlock. */
    macgl_context_enter((uintptr_t)from < (uintptr_t)to ? src : dst);
    macgl_context_enter((uintptr_t)from < (uintptr_t)to ? dst : src);
    macgl_st_context_copy(to->st, from->st, mask);
    macgl_context_leave(src);
    macgl_context_leave(dst);
    return kCGLNoError;
}

/* CGL calls this only to copy a context onto itself. */
CGLError gliCopyAttributes(GLIContext src, GLIContext dst, GLbitfield mask)
{
    return copy_attributes(src, dst, ~0u);
}

/* Between two contexts CGL copies one attribute bit at a time, handing a blob from the source's get to the
 * destination's set. The blob names the source; the set copies that bit from it. */
struct attribute_blob {
    uint32_t magic;
    GLIContext source;
};

CGLError gliGetAttribute(GLIContext rend, GLbitfield attrib, void *blob)
{
    struct attribute_blob source = { CONTEXT_MAGIC, rend };

    if (!macgl_context_from(rend))
        return kCGLBadContext;
    memcpy(blob, &source, sizeof(source));
    return kCGLNoError;
}

CGLError gliSetAttribute(GLIContext rend, GLbitfield attrib, const void *blob)
{
    struct attribute_blob source;

    memcpy(&source, blob, sizeof(source));
    if (source.magic != CONTEXT_MAGIC)
        return kCGLBadValue;
    return copy_attributes(source.source, rend, attrib);
}
