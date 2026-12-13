#include <stdio.h>
#include <stdlib.h>

#include "engine.h"

struct request {
    bool double_buffer;
    bool minimum_policy;
    bool color_float;
    bool offscreen;
    bool unsupported;
    int color_bits;
    int alpha_bits;
    int depth_bits;
    int stencil_bits;
    int accum_bits;
};

static bool attribute_has_value(GLint attr)
{
    switch (attr) {
    case kCGLPFAAuxBuffers:
    case kCGLPFAColorSize:
    case kCGLPFAAlphaSize:
    case kCGLPFADepthSize:
    case kCGLPFAStencilSize:
    case kCGLPFAAccumSize:
    case kCGLPFASampleBuffers:
    case kCGLPFASamples:
    case kCGLPFADisplayMask:
        return true;
    default:
        return false;
    }
}

static struct request parse(const GLint *attribs)
{
    struct request r = { 0 };

    for (const GLint *a = attribs; *a; a++) {
        GLint value = attribute_has_value(*a) ? a[1] : 1;

        switch (*a) {
        case kCGLPFADoubleBuffer: r.double_buffer = true; break;
        case kCGLPFAMinimumPolicy: r.minimum_policy = true; break;
        case kCGLPFAColorSize: r.color_bits = value; break;
        case kCGLPFAAlphaSize: r.alpha_bits = value; break;
        case kCGLPFADepthSize: r.depth_bits = value; break;
        case kCGLPFAStencilSize: r.stencil_bits = value; break;
        case kCGLPFAAccumSize: r.accum_bits = value; break;
        case kCGLPFAWindow:
            r.unsupported |= !macgl_window_supported();
            break;
        case kCGLPFAFullScreen:
            r.unsupported |= !(macgl_renderer_flags() & GLI_FLAG_FULLSCREEN);
            break;
        case kCGLPFAColorFloat: r.color_float = true; break;
        case kCGLPFAOffScreen: r.offscreen = true; break;
        case kCGLPFAStereo:
            r.unsupported = true;
            break;
        case kCGLPFAAuxBuffers:
        case kCGLPFASampleBuffers:
        case kCGLPFASamples:
            r.unsupported |= value > 0;
            break;
        default:
            break;
        }
        if (attribute_has_value(*a))
            a++;
    }
    r.unsupported |= r.color_float && r.offscreen;
    return r;
}

/* No 32-bit mode without alpha: WindowServer and applications rely on alpha they never asked for, such as surfaces with
 * an opacity of 0. */
static const struct {
    GLuint mode;
    int bits;
} color_modes[] = {
    { kCGLARGB8888Bit, 32 },
    { kCGLRGBAFloat64Bit, 64 },
    { kCGLRGBAFloat128Bit, 128 },
};

static bool exceeds(const struct request *r, const struct macgl_visual *sizes)
{
    return r->color_bits > sizes->color_bits || r->alpha_bits > sizes->color_bits / 4 ||
           r->depth_bits > sizes->depth_bits || r->stencil_bits > sizes->stencil_bits ||
           r->accum_bits > sizes->accum_bits;
}

static int requested_color_bits(const struct request *r)
{
    if (!r->color_float)
        return 32;
    return r->color_bits > 64 ? 128 : 64;
}

static GLuint color_mode(int bits)
{
    for (unsigned i = 0; i < sizeof(color_modes) / sizeof(color_modes[0]); i++) {
        if (color_modes[i].bits == bits)
            return color_modes[i].mode;
    }
    return 0;
}

GLuint macgl_color_modes(void)
{
    GLuint modes = 0;

    for (unsigned i = 0; i < sizeof(color_modes) / sizeof(color_modes[0]); i++) {
        struct macgl_visual sizes = { .color_bits = color_modes[i].bits };

        macgl_st_resolve_visual(&sizes);
        if (sizes.color_bits == color_modes[i].bits)
            modes |= color_modes[i].mode;
    }
    return modes;
}

GLuint macgl_size_mode(int bits)
{
    switch (bits) {
    case 0: return kCGL0Bit;
    case 8: return kCGL8Bit;
    case 16: return kCGL16Bit;
    case 24: return kCGL24Bit;
    default: return kCGL32Bit;
    }
}

GLuint macgl_accum_mode(int bits)
{
    switch (bits) {
    case 0: return kCGL0Bit;
    case 64: return kCGLRGBA16161616Bit;
    default: return kCGLRGBAFloat128Bit;
    }
}

CGLError gliChoosePixelFormat(GLIPixelFormat **out, const GLint *attribs)
{
    struct request r;
    struct macgl_visual sizes;
    GLIPixelFormat *format;
    bool match;

    if (!out || !attribs)
        return kCGLBadAddress;
    *out = NULL;
    if (!macgl_engine_init())
        return kCGLBadCodeModule;

    r = parse(attribs);
    sizes = (struct macgl_visual){
        .color_bits = requested_color_bits(&r), .depth_bits = r.depth_bits, .stencil_bits = r.stencil_bits,
        .accum_bits = r.accum_bits,
    };
    macgl_st_resolve_visual(&sizes);
    match = !r.unsupported && sizes.color_bits == requested_color_bits(&r) &&
            !(r.minimum_policy && exceeds(&r, &sizes));
    if (macgl_debug) {
        char text[256];
        size_t used = 0;
        for (const GLint *a = attribs; *a && used < sizeof(text) - 12; a++)
            used += (size_t)snprintf(text + used, sizeof(text) - used, " %d", *a);
        macgl_log("gliChoosePixelFormat:%s -> %s", text, match ? "match" : "no match");
    }
    if (!match)
        return kCGLNoError;

    format = calloc(1, sizeof(*format));
    if (!format)
        return kCGLBadAlloc;
    format->rendererID = macgl_renderer_id();
    format->flags = macgl_renderer_flags();
    format->bufferModes = r.double_buffer ? kCGLDoubleBufferBit : 0;
    format->colorModes = color_mode(sizes.color_bits);
    format->accumModes = macgl_accum_mode(sizes.accum_bits);
    format->depthModes = macgl_size_mode(sizes.depth_bits);
    format->stencilModes = macgl_size_mode(sizes.stencil_bits);
    format->displayMask = macgl_display_mask();
    *out = format;
    return kCGLNoError;
}

CGLError gliDestroyPixelFormat(GLIPixelFormat *list)
{
    while (list) {
        GLIPixelFormat *next = list->next;
        free(list);
        list = next;
    }
    return kCGLNoError;
}

/* st.c only asks whether each buffer exists and chooses its format again. */
void macgl_visual_from_format(const GLIPixelFormat *format, struct macgl_visual *visual)
{
    int color_bits = 32;

    for (unsigned i = 0; i < sizeof(color_modes) / sizeof(color_modes[0]); i++) {
        if (format->colorModes == color_modes[i].mode)
            color_bits = color_modes[i].bits;
    }
    *visual = (struct macgl_visual){
        .color_bits = color_bits,
        .alpha_bits = 8,
        .depth_bits = format->depthModes != kCGL0Bit,
        .stencil_bits = format->stencilModes != kCGL0Bit,
        .accum_bits = format->accumModes != kCGL0Bit,
        .double_buffer = format->bufferModes & kCGLDoubleBufferBit,
    };
}
