#include <string.h>

#include "engine.h"
#include "macgl_dispatch.h"

static CGLError set_integer(struct macgl_context *ctx, GLenum pname, const GLint *params)
{
    switch (pname) {
    case kCGLCPSwapInterval:
        ctx->swap_interval = params[0];
        break;
    case kCGLCERasterization:
        ctx->rasterization = params[0];
        break;
    case GLI_PARAM_GL_SURFACE_TEXTURE:
    case GLI_PARAM_CGLS_SURFACE_TEXTURE:
    case GLI_PARAM_WINDOW_SURFACE_TEXTURE:
        return macgl_surface_texture(ctx, pname, params);
    case GLI_PARAM_IOSURFACE_TEXTURE:
        return macgl_iosurface_texture(ctx, params);
    case GLI_PARAM_REFUSE_PIXEL_READS:
        ctx->pixel_reads_refused = params[0] != 0;
        break;
    /* AppKit refreshes a layer-backed NSOpenGLView when this callback runs, so it must run after each swap and each
     * glFlush of a window drawable. */
    case GLI_PARAM_FLUSH_NOTIFY:
        memcpy(&ctx->flush_notify, params, sizeof(ctx->flush_notify));
        break;
    case GLI_PARAM_FLUSH_TEXTURE_CACHE:
        macgl_drawable_refresh_texture(ctx);
        break;
    case kCGLCPSwapRectangle:
    case kCGLCESwapRectangle:
    case kCGLCESwapLimit:
    case kCGLCPSurfaceOpacity:
    case kCGLCPSurfaceSurfaceVolatile:
    case kCGLCEDisplayListOptimization:
    case kCGLCPReclaimResources:
    case kCGLCPMPSwapsInFlight:
        break;
    case kCGLCEMPEngine:
        break;
    /* CGL reads this back on every release. */
    case GLI_PARAM_PROFILER_STORAGE:
        memcpy(&ctx->profiler_storage, params, sizeof(ctx->profiler_storage));
        break;
    /* CGL sets 995 for applications built with the 10.8 SDK or earlier; Apple's engine never reads it. */
    case 995:
        break;
    /* kCGLCECrashOnRemovedFunctions: removed functions keep raising GL errors. */
    case 316:
        break;
    /* A private option Final Cut Pro sets on its views; Apple's engine refuses 3 or more. */
    case 608:
        return (GLuint)params[0] < 3 ? kCGLNoError : kCGLBadValue;
    /* WindowServer's choice of stereo and accelerator; there is one accelerator and no stereo. */
    case 8086:
        break;
    /* Private options of Apple's engine that CGL and WindowServer set on every new context. */
    case 666:
    case 667:
    case 701:
    case 702:
        break;
    default:
        macgl_log("gliSetInteger(%u, %d) not supported", pname, params[0]);
        return kCGLBadEnumeration;
    }
    return kCGLNoError;
}

CGLError gliSetInteger(GLIContext rend, GLenum pname, const GLint *params)
{
    struct macgl_context *ctx = macgl_context_from(rend);
    CGLError error;

    if (!ctx)
        return kCGLBadContext;
    if (!params)
        return kCGLBadAddress;
    macgl_context_enter(rend);
    error = set_integer(ctx, pname, params);
    macgl_context_leave(rend);
    return error;
}

CGLError gliGetInteger(GLIContext rend, GLenum pname, GLint *params)
{
    struct macgl_context *ctx = macgl_context_from(rend);

    if (!params)
        return kCGLBadAddress;
    if (pname == GLI_PARAM_DISPATCH_TABLE_SIZE) {
        params[0] = (GLint)(macgl_dispatch_entries() * sizeof(void *));
        return kCGLNoError;
    }
    if (!ctx)
        return kCGLBadContext;

    switch (pname) {
    case kCGLCPSwapInterval:
        params[0] = ctx->swap_interval;
        break;
    case kCGLCERasterization:
        params[0] = ctx->rasterization;
        break;
    case kCGLCPCurrentRendererID:
        params[0] = macgl_renderer_id();
        break;
    case kCGLCPGPUVertexProcessing:
    case kCGLCPGPUFragmentProcessing:
        params[0] = macgl_st_renderer()->accelerated;
        break;
    /* 0 makes CGL create the pbuffer surfaces itself. */
    case GLI_PARAM_ENGINE_PBUFFER_SURFACES:
        params[0] = 0;
        break;
    case GLI_PARAM_SHARE_GROUP:
        *(void **)params = ctx->shared;
        break;
    case GLI_PARAM_PROFILER_STORAGE:
        memcpy(params, &ctx->profiler_storage, sizeof(ctx->profiler_storage));
        break;
    case GLI_PARAM_ARE_SHARED: {
        struct macgl_context *other = macgl_context_from(*(GLIContext *)params);
        *(int64_t *)params = other && other->shared == ctx->shared;
        break;
    }
    default:
        macgl_log("gliGetInteger(%u) unknown", pname);
        params[0] = 0;
        break;
    }
    return kCGLNoError;
}
