#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "macgl_dispatch.h"

typedef void (*PixelStorei)(GLenum, GLint);
typedef void (*GetIntegerv)(GLenum, GLint *);
typedef void (*TexParameteri)(GLenum, GLenum, GLint);
typedef void (*TexParameterf)(GLenum, GLenum, GLfloat);
typedef void (*GetTexParameteriv)(GLenum, GLenum, GLint *);
typedef void (*GetTexParameterfv)(GLenum, GLenum, GLfloat *);
typedef void (*BindTexture)(GLenum, GLuint);
typedef void (*DeleteTextures)(GLsizei, const GLuint *);
typedef void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const GLvoid *);
typedef void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const GLvoid *);
typedef void (*DrawPixels)(GLsizei, GLsizei, GLenum, GLenum, const GLvoid *);
typedef void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *);
typedef void (*CopyTexImage2D)(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint);
typedef void (*CopyTexSubImage1D)(GLenum, GLint, GLint, GLint, GLint, GLsizei);
typedef void (*CopyTexSubImage2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
typedef void (*CopyTexSubImage3D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
typedef void (*Flush)(void);
typedef void (*BindFramebuffer)(GLenum, GLuint);
typedef void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);

#define MESA(member, type) ((type)macgl_procs[MACGL_DISPATCH_SLOT(member)])

static GLuint next_fence = 1;

static struct macgl_context *bind(GLIContext rend)
{
    macgl_bind_rend(rend);
    return (struct macgl_context *)rend;
}

static void texture_range(GLIContext rend, GLenum target, GLsizei length, const GLvoid *pointer)
{
}

static void get_tex_parameter_pointerv(GLIContext rend, GLenum target, GLenum pname, GLvoid **params)
{
    *params = NULL;
}

static void vertex_array_range(GLIContext rend, GLsizei length, const GLvoid *pointer)
{
}

static struct macgl_apple_fence *find_fence(struct macgl_context *ctx, GLuint name)
{
    for (GLsizei i = 0; i < ctx->fence_count; i++) {
        if (ctx->fences[i].name == name)
            return &ctx->fences[i];
    }
    return NULL;
}

static GLboolean fence_done(struct macgl_context *ctx, GLuint name, bool wait, const char *function)
{
    struct macgl_apple_fence *fence = find_fence(ctx, name);

    if (!fence) {
        macgl_st_error(GL_INVALID_OPERATION, function);
        return GL_TRUE;
    }
    return macgl_st_fence_finish(fence->fence, wait);
}

static void gen_fences(GLIContext rend, GLsizei n, GLuint *names)
{
    struct macgl_context *ctx = bind(rend);

    if (n < 0) {
        macgl_st_error(GL_INVALID_VALUE, "glGenFencesAPPLE");
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        do
            names[i] = __sync_fetch_and_add(&next_fence, 1);
        while (find_fence(ctx, names[i]));
    }
}

static void delete_fences(GLIContext rend, GLsizei n, const GLuint *names)
{
    struct macgl_context *ctx = bind(rend);

    if (n < 0) {
        macgl_st_error(GL_INVALID_VALUE, "glDeleteFencesAPPLE");
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        struct macgl_apple_fence *fence = find_fence(ctx, names[i]);

        if (!fence)
            continue;
        macgl_st_fence_destroy(fence->fence);
        *fence = ctx->fences[--ctx->fence_count];
    }
}

static void set_fence(GLIContext rend, GLuint name)
{
    struct macgl_context *ctx = bind(rend);
    struct macgl_apple_fence *fence = find_fence(ctx, name);

    macgl_iosurface_write_back(ctx);
    if (fence) {
        macgl_st_fence_destroy(fence->fence);
    } else {
        fence = realloc(ctx->fences, (ctx->fence_count + 1) * sizeof(*fence));
        if (!fence) {
            macgl_st_error(GL_OUT_OF_MEMORY, "glSetFenceAPPLE");
            return;
        }
        ctx->fences = fence;
        fence = &ctx->fences[ctx->fence_count++];
        fence->name = name;
    }
    fence->fence = macgl_st_fence(ctx->st);
}

static GLboolean is_fence(GLIContext rend, GLuint name)
{
    return find_fence(bind(rend), name) != NULL;
}

static GLboolean test_fence(GLIContext rend, GLuint name)
{
    return fence_done(bind(rend), name, false, "glTestFenceAPPLE");
}

static void finish_fence(GLIContext rend, GLuint name)
{
    fence_done(bind(rend), name, true, "glFinishFenceAPPLE");
}

static GLboolean test_object(GLIContext rend, GLenum object, GLuint name)
{
    struct macgl_context *ctx = bind(rend);
    struct pipe_fence_handle *pending;
    GLboolean done;

    switch (object) {
    case GL_FENCE_APPLE:
        return fence_done(ctx, name, false, "glTestObjectAPPLE");
    case GL_TEXTURE:
    case GL_VERTEX_ARRAY:
    case GL_BUFFER_OBJECT_APPLE:
    case GL_RENDERBUFFER_EXT:
        pending = macgl_st_fence(ctx->st);
        done = macgl_st_fence_finish(pending, false);
        macgl_st_fence_destroy(pending);
        return done;
    case GL_DRAW_PIXELS_APPLE:
        return GL_TRUE;
    default:
        macgl_st_error(GL_INVALID_ENUM, "glTestObjectAPPLE");
        return GL_FALSE;
    }
}

static void finish_object(GLIContext rend, GLenum object, GLuint name)
{
    struct macgl_context *ctx = bind(rend);

    switch (object) {
    case GL_FENCE_APPLE:
        fence_done(ctx, name, true, "glFinishObjectAPPLE");
        break;
    case GL_TEXTURE:
    case GL_VERTEX_ARRAY:
    case GL_BUFFER_OBJECT_APPLE:
    case GL_RENDERBUFFER_EXT:
    case GL_FRAMEBUFFER_EXT:
        macgl_iosurface_write_back(ctx);
        macgl_st_flush(ctx->st, true, false);
        break;
    case GL_DRAW_PIXELS_APPLE:
        break;
    default:
        macgl_st_error(GL_INVALID_ENUM, "glFinishObjectAPPLE");
        break;
    }
}

static void flush(GLIContext rend)
{
    struct macgl_context *ctx = bind(rend);

    macgl_iosurface_write_back(ctx);
    MESA(flush, Flush)();
    macgl_drawable_notify(ctx);
}

static void finish(GLIContext rend)
{
    struct macgl_context *ctx = bind(rend);

    macgl_iosurface_write_back(ctx);
    MESA(finish, Flush)();
    macgl_drawable_notify(ctx);
}

static void bind_framebuffer(GLIContext rend, GLenum target, GLuint framebuffer)
{
    struct macgl_context *ctx = bind(rend);
    GLint current;

    if (target == GL_READ_FRAMEBUFFER_EXT) {
        MESA(bind_framebuffer_EXT, BindFramebuffer)(target, framebuffer);
        return;
    }
    MESA(get_integerv, GetIntegerv)(GL_FRAMEBUFFER_BINDING_EXT, &current);
    /* Not written back here: applications flush mid-frame, and Core Animation unbinds the framebuffer before its last
     * flush. */
    macgl_iosurface_mark_framebuffer(ctx);
    MESA(bind_framebuffer_EXT, BindFramebuffer)(target, framebuffer);
    if (framebuffer && !current)
        macgl_drawable_refresh_texture(ctx);
    macgl_iosurface_refresh_framebuffer(ctx);
}

static void framebuffer_texture2D(GLIContext rend, GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
                                  GLint level)
{
    struct macgl_context *ctx = bind(rend);

    MESA(framebuffer_texture2D_EXT, FramebufferTexture2D)(target, attachment, textarget, texture, level);
    if (level == 0 && target != GL_READ_FRAMEBUFFER_EXT)
        macgl_iosurface_mark_attached(ctx, texture);
}

void macgl_apple_destroy_fences(struct macgl_context *ctx)
{
    for (GLsizei i = 0; i < ctx->fence_count; i++)
        macgl_st_fence_destroy(ctx->fences[i].fence);
    free(ctx->fences);
}

static void pixel_storei(GLIContext rend, GLenum pname, GLint param)
{
    struct macgl_context *ctx = bind(rend);

    switch (pname) {
    case GL_UNPACK_ROW_BYTES_APPLE:
    case GL_PACK_ROW_BYTES_APPLE:
        if (param < 0) {
            macgl_st_error(GL_INVALID_VALUE, "glPixelStorei");
            break;
        }
        *(pname == GL_UNPACK_ROW_BYTES_APPLE ? &ctx->unpack_row_bytes : &ctx->pack_row_bytes) = param;
        break;
    default:
        MESA(pixel_storei, PixelStorei)(pname, param);
        break;
    }
}

static void get_integerv(GLIContext rend, GLenum pname, GLint *params)
{
    struct macgl_context *ctx = bind(rend);

    switch (pname) {
    case GL_UNPACK_ROW_BYTES_APPLE:
        *params = ctx->unpack_row_bytes;
        break;
    case GL_PACK_ROW_BYTES_APPLE:
        *params = ctx->pack_row_bytes;
        break;
    case GL_TRANSFORM_HINT_APPLE:
        *params = (GLint)ctx->transform_hint;
        break;
    default:
        MESA(get_integerv, GetIntegerv)(pname, params);
        break;
    }
}

static void get_programiv(GLIContext rend, GLenum target, GLenum pname, GLint *params)
{
    typedef void (*GetProgramiv)(GLenum, GLenum, GLint *);

    if (target == GL_VERTEX_PROGRAM_ARB && pname >= GL_MAX_PROGRAM_ALU_INSTRUCTIONS_ARB &&
        pname <= GL_MAX_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB) {
        *params = 0;
        return;
    }
    bind(rend);
    MESA(get_programiv_ARB, GetProgramiv)(target, pname, params);
}

static char *declare_aliased_bindings(const char *source, GLsizei length)
{
    char *out = malloc((size_t)length * 2 + 1), *to = out;
    const char *from = source, *end = source + length;
    bool statement_start = true;

    if (!out)
        return NULL;
    while (from < end) {
        if (*from == '#') {
            while (from < end && *from != '\n')
                *to++ = *from++;
            continue;
        }
        if (statement_start && end - from > 6 && !strncmp(from, "ALIAS", 5) && (from[5] == ' ' || from[5] == '\t')) {
            const char *rhs = memchr(from, '=', (size_t)(end - from));
            if (rhs) {
                rhs++;
                while (rhs < end && (*rhs == ' ' || *rhs == '\t'))
                    rhs++;
                if (end - rhs >= 9 && !memcmp(rhs, "fragment.", 9)) {
                    to += sprintf(to, "ATTRIB");
                    from += 5;
                } else if (rhs < end && *rhs == '{') {
                    to += sprintf(to, "PARAM");
                    from += 5;
                }
            }
        }
        if (*from == ';' || *from == '\n')
            statement_start = true;
        else if (*from != ' ' && *from != '\t' && *from != '\r')
            statement_start = false;
        *to++ = *from++;
    }
    *to = 0;
    return out;
}

static void program_string(GLIContext rend, GLenum target, GLenum format, GLsizei length, const GLvoid *string)
{
    typedef void (*ProgramString)(GLenum, GLenum, GLsizei, const GLvoid *);
    char *declared = string && length > 0 ? declare_aliased_bindings(string, length) : NULL;

    bind(rend);
    if (declared)
        MESA(program_string_ARB, ProgramString)(target, format, (GLsizei)strlen(declared), declared);
    else
        MESA(program_string_ARB, ProgramString)(target, format, length, string);
    free(declared);
}

static GLenum object_purgeable(GLIContext rend, GLenum type, GLuint name, GLenum option)
{
    typedef GLenum (*ObjectPurgeable)(GLenum, GLuint, GLenum);

    if (!name)
        return GL_INVALID_OPERATION;
    bind(rend);
    return MESA(object_purgeable_APPLE, ObjectPurgeable)(type, name, option);
}

static GLenum object_unpurgeable(GLIContext rend, GLenum type, GLuint name, GLenum option)
{
    typedef GLenum (*ObjectUnpurgeable)(GLenum, GLuint, GLenum);

    if (!name)
        return GL_INVALID_OPERATION;
    bind(rend);
    return MESA(object_unpurgeable_APPLE, ObjectUnpurgeable)(type, name, option);
}

static void hint(GLIContext rend, GLenum target, GLenum mode)
{
    typedef void (*Hint)(GLenum, GLenum);
    struct macgl_context *ctx = bind(rend);

    if (target != GL_TRANSFORM_HINT_APPLE) {
        MESA(hint, Hint)(target, mode);
        return;
    }
    if (mode != GL_FASTEST && mode != GL_NICEST && mode != GL_DONT_CARE) {
        macgl_st_error(GL_INVALID_ENUM, "glHint");
        return;
    }
    ctx->transform_hint = mode;
}

GLint macgl_bytes_per_pixel(GLenum format, GLenum type)
{
    GLint components, size;

    switch (type) {
    case GL_UNSIGNED_BYTE_3_3_2:
    case GL_UNSIGNED_BYTE_2_3_3_REV:
        return 1;
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_5_6_5_REV:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_4_4_4_4_REV:
    case GL_UNSIGNED_SHORT_5_5_5_1:
    case GL_UNSIGNED_SHORT_1_5_5_5_REV:
    case GL_UNSIGNED_SHORT_8_8_APPLE:
    case GL_UNSIGNED_SHORT_8_8_REV_APPLE:
        return 2;
    case GL_UNSIGNED_INT_8_8_8_8:
    case GL_UNSIGNED_INT_8_8_8_8_REV:
    case GL_UNSIGNED_INT_10_10_10_2:
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_24_8_EXT:
        return 4;
    case GL_UNSIGNED_BYTE:
    case GL_BYTE:
        size = 1;
        break;
    case GL_UNSIGNED_SHORT:
    case GL_SHORT:
    case GL_HALF_FLOAT_ARB:
        size = 2;
        break;
    case GL_UNSIGNED_INT:
    case GL_INT:
    case GL_FLOAT:
        size = 4;
        break;
    default:
        return 0;
    }
    switch (format) {
    case GL_RED:
    case GL_GREEN:
    case GL_BLUE:
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_COLOR_INDEX:
    case GL_STENCIL_INDEX:
    case GL_DEPTH_COMPONENT:
    case GL_RED_INTEGER_EXT:
    case GL_GREEN_INTEGER_EXT:
    case GL_BLUE_INTEGER_EXT:
    case GL_ALPHA_INTEGER_EXT:
    case GL_LUMINANCE_INTEGER_EXT:
        components = 1;
        break;
    case GL_RG:
    case GL_RG_INTEGER:
    case GL_LUMINANCE_ALPHA:
    case GL_LUMINANCE_ALPHA_INTEGER_EXT:
    case GL_YCBCR_422_APPLE:
        components = 2;
        break;
    case GL_RGB:
    case GL_BGR:
    case GL_RGB_INTEGER_EXT:
    case GL_BGR_INTEGER_EXT:
        components = 3;
        break;
    case GL_RGBA:
    case GL_BGRA:
    case GL_ABGR_EXT:
    case GL_RGBA_INTEGER_EXT:
    case GL_BGRA_INTEGER_EXT:
        components = 4;
        break;
    default:
        return 0;
    }
    return components * size;
}

struct row_bytes {
    GLenum length_pname, alignment_pname;
    GLint length, alignment;
};

static struct row_bytes begin_row_bytes(GLint row_bytes, bool pack, GLenum format, GLenum type)
{
    struct row_bytes saved = {
        pack ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH, pack ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT, -1, 0
    };
    GLint bpp = macgl_bytes_per_pixel(format, type);

    if (row_bytes > 0 && bpp > 0 && row_bytes % bpp == 0) {
        MESA(get_integerv, GetIntegerv)(saved.length_pname, &saved.length);
        MESA(get_integerv, GetIntegerv)(saved.alignment_pname, &saved.alignment);
        MESA(pixel_storei, PixelStorei)(saved.length_pname, row_bytes / bpp);
        MESA(pixel_storei, PixelStorei)(saved.alignment_pname, 1);
    }
    return saved;
}

static void end_row_bytes(const struct row_bytes *saved)
{
    if (saved->length < 0)
        return;
    MESA(pixel_storei, PixelStorei)(saved->length_pname, saved->length);
    MESA(pixel_storei, PixelStorei)(saved->alignment_pname, saved->alignment);
}

static void bind_texture(GLIContext rend, GLenum target, GLuint texture)
{
    struct macgl_context *ctx = bind(rend);

    MESA(bind_texture, BindTexture)(target, texture);
    macgl_iosurface_refresh(ctx, target, texture);
}

static void delete_textures(GLIContext rend, GLsizei n, const GLuint *textures)
{
    struct macgl_context *ctx = bind(rend);

    for (GLsizei i = 0; i < n; i++)
        macgl_iosurface_forget(ctx->shared, textures[i]);
    MESA(delete_textures, DeleteTextures)(n, textures);
}

static void tex_image2D(GLIContext rend, GLenum target, GLint level, GLint internal_format, GLsizei width,
                        GLsizei height, GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
    struct macgl_context *ctx = bind(rend);
    struct row_bytes saved = begin_row_bytes(ctx->unpack_row_bytes, false, format, type);

    macgl_iosurface_forget_bound(ctx, target);
    MESA(tex_image2D, TexImage2D)(target, level, internal_format, width, height, border, format, type, pixels);
    end_row_bytes(&saved);
}

static void tex_sub_image2D(GLIContext rend, GLenum target, GLint level, GLint x, GLint y, GLsizei width,
                            GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{
    struct macgl_context *ctx = bind(rend);
    struct row_bytes saved = begin_row_bytes(ctx->unpack_row_bytes, false, format, type);

    MESA(tex_sub_image2D, TexSubImage2D)(target, level, x, y, width, height, format, type, pixels);
    end_row_bytes(&saved);
}

static void draw_pixels(GLIContext rend, GLsizei width, GLsizei height, GLenum format, GLenum type,
                        const GLvoid *pixels)
{
    struct macgl_context *ctx = bind(rend);
    struct row_bytes saved = begin_row_bytes(ctx->unpack_row_bytes, false, format, type);

    macgl_iosurface_refresh_bound(rend);
    MESA(draw_pixels, DrawPixels)(width, height, format, type, pixels);
    end_row_bytes(&saved);
}

static bool pixel_reads_refused(struct macgl_context *ctx, const char *function)
{
    if (!ctx->pixel_reads_refused)
        return false;
    macgl_st_error(GL_INVALID_OPERATION, function);
    return true;
}

static void read_pixels(GLIContext rend, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
                        GLenum type, GLvoid *pixels)
{
    struct macgl_context *ctx = bind(rend);
    struct row_bytes saved;

    if (pixel_reads_refused(ctx, "glReadPixels"))
        return;
    saved = begin_row_bytes(ctx->pack_row_bytes, true, format, type);
    MESA(read_pixels, ReadPixels)(x, y, width, height, format, type, pixels);
    end_row_bytes(&saved);
}

static void copy_tex_image2D(GLIContext rend, GLenum target, GLint level, GLenum internal_format, GLint x, GLint y,
                             GLsizei width, GLsizei height, GLint border)
{
    if (pixel_reads_refused(bind(rend), "glCopyTexImage2D"))
        return;
    MESA(copy_tex_image2D, CopyTexImage2D)(target, level, internal_format, x, y, width, height, border);
}

static void copy_tex_sub_image1D(GLIContext rend, GLenum target, GLint level, GLint xoffset, GLint x, GLint y,
                                 GLsizei width)
{
    if (pixel_reads_refused(bind(rend), "glCopyTexSubImage1D"))
        return;
    MESA(copy_tex_sub_image1D, CopyTexSubImage1D)(target, level, xoffset, x, y, width);
}

static void copy_tex_sub_image2D(GLIContext rend, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x,
                                 GLint y, GLsizei width, GLsizei height)
{
    if (pixel_reads_refused(bind(rend), "glCopyTexSubImage2D"))
        return;
    MESA(copy_tex_sub_image2D, CopyTexSubImage2D)(target, level, xoffset, yoffset, x, y, width, height);
}

static void copy_tex_sub_image3D(GLIContext rend, GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                 GLint zoffset, GLint x, GLint y, GLsizei width, GLsizei height)
{
    if (pixel_reads_refused(bind(rend), "glCopyTexSubImage3D"))
        return;
    MESA(copy_tex_sub_image3D, CopyTexSubImage3D)(target, level, xoffset, yoffset, zoffset, x, y, width, height);
}

static bool storage_hint(GLenum pname)
{
    return pname == GL_TEXTURE_STORAGE_HINT_APPLE || pname == GL_TEXTURE_MINIMIZE_STORAGE_APPLE;
}

static bool texture_range_parameter(GLenum pname, GLint *value)
{
    switch (pname) {
    case GL_TEXTURE_STORAGE_HINT_APPLE:
        *value = GL_STORAGE_PRIVATE_APPLE;
        return true;
    case GL_TEXTURE_RANGE_LENGTH_APPLE:
        *value = 0;
        return true;
    default:
        return false;
    }
}

/* Apple's private GL_GENERATE_MIPMAP. */
static GLenum texture_parameter(GLenum pname)
{
    return pname == 0x8A4B ? GL_GENERATE_MIPMAP : pname;
}

static void tex_parameteri(GLIContext rend, GLenum target, GLenum pname, GLint param)
{
    if (storage_hint(pname))
        return;
    bind(rend);
    MESA(tex_parameteri, TexParameteri)(target, texture_parameter(pname), param);
}

static void tex_parameterf(GLIContext rend, GLenum target, GLenum pname, GLfloat param)
{
    if (storage_hint(pname))
        return;
    bind(rend);
    MESA(tex_parameterf, TexParameterf)(target, texture_parameter(pname), param);
}

static void get_tex_parameteriv(GLIContext rend, GLenum target, GLenum pname, GLint *params)
{
    if (texture_range_parameter(pname, params))
        return;
    bind(rend);
    MESA(get_tex_parameteriv, GetTexParameteriv)(target, pname, params);
}

static void get_tex_parameterfv(GLIContext rend, GLenum target, GLenum pname, GLfloat *params)
{
    GLint value;

    if (texture_range_parameter(pname, &value)) {
        *params = value;
        return;
    }
    bind(rend);
    MESA(get_tex_parameterfv, GetTexParameterfv)(target, pname, params);
}

void macgl_apple_install_entries(void)
{
    macgl_thunks[MACGL_DISPATCH_SLOT(texture_range_APPLE)] = (void *)texture_range;
    macgl_thunks[MACGL_DISPATCH_SLOT(get_tex_parameter_pointerv_APPLE)] = (void *)get_tex_parameter_pointerv;
    macgl_thunks[MACGL_DISPATCH_SLOT(vertex_array_range_EXT)] = (void *)vertex_array_range;
    macgl_thunks[MACGL_DISPATCH_SLOT(flush_vertex_array_range_EXT)] = (void *)vertex_array_range;
    macgl_thunks[MACGL_DISPATCH_SLOT(gen_fences_APPLE)] = (void *)gen_fences;
    macgl_thunks[MACGL_DISPATCH_SLOT(delete_fences_APPLE)] = (void *)delete_fences;
    macgl_thunks[MACGL_DISPATCH_SLOT(set_fence_APPLE)] = (void *)set_fence;
    macgl_thunks[MACGL_DISPATCH_SLOT(is_fence_APPLE)] = (void *)is_fence;
    macgl_thunks[MACGL_DISPATCH_SLOT(test_fence_APPLE)] = (void *)test_fence;
    macgl_thunks[MACGL_DISPATCH_SLOT(finish_fence_APPLE)] = (void *)finish_fence;
    macgl_thunks[MACGL_DISPATCH_SLOT(test_object_APPLE)] = (void *)test_object;
    macgl_thunks[MACGL_DISPATCH_SLOT(finish_object_APPLE)] = (void *)finish_object;
    macgl_thunks[MACGL_DISPATCH_SLOT(pixel_storei)] = (void *)pixel_storei;
    macgl_thunks[MACGL_DISPATCH_SLOT(get_integerv)] = (void *)get_integerv;
    macgl_thunks[MACGL_DISPATCH_SLOT(get_programiv_ARB)] = (void *)get_programiv;
    macgl_thunks[MACGL_DISPATCH_SLOT(program_string_ARB)] = (void *)program_string;
    macgl_thunks[MACGL_DISPATCH_SLOT(object_purgeable_APPLE)] = (void *)object_purgeable;
    macgl_thunks[MACGL_DISPATCH_SLOT(object_unpurgeable_APPLE)] = (void *)object_unpurgeable;
    macgl_thunks[MACGL_DISPATCH_SLOT(hint)] = (void *)hint;
    macgl_thunks[MACGL_DISPATCH_SLOT(bind_texture)] = (void *)bind_texture;
    macgl_thunks[MACGL_DISPATCH_SLOT(delete_textures)] = (void *)delete_textures;
    macgl_thunks[MACGL_DISPATCH_SLOT(tex_image2D)] = (void *)tex_image2D;
    macgl_thunks[MACGL_DISPATCH_SLOT(tex_sub_image2D)] = (void *)tex_sub_image2D;
    macgl_thunks[MACGL_DISPATCH_SLOT(draw_pixels)] = (void *)draw_pixels;
    macgl_thunks[MACGL_DISPATCH_SLOT(read_pixels)] = (void *)read_pixels;
    macgl_thunks[MACGL_DISPATCH_SLOT(copy_tex_image2D)] = (void *)copy_tex_image2D;
    macgl_thunks[MACGL_DISPATCH_SLOT(copy_tex_sub_image1D)] = (void *)copy_tex_sub_image1D;
    macgl_thunks[MACGL_DISPATCH_SLOT(copy_tex_sub_image2D)] = (void *)copy_tex_sub_image2D;
    macgl_thunks[MACGL_DISPATCH_SLOT(copy_tex_sub_image3D)] = (void *)copy_tex_sub_image3D;
    macgl_thunks[MACGL_DISPATCH_SLOT(tex_parameteri)] = (void *)tex_parameteri;
    macgl_thunks[MACGL_DISPATCH_SLOT(tex_parameterf)] = (void *)tex_parameterf;
    macgl_thunks[MACGL_DISPATCH_SLOT(get_tex_parameteriv)] = (void *)get_tex_parameteriv;
    macgl_thunks[MACGL_DISPATCH_SLOT(get_tex_parameterfv)] = (void *)get_tex_parameterfv;
    macgl_thunks[MACGL_DISPATCH_SLOT(flush)] = (void *)flush;
    macgl_thunks[MACGL_DISPATCH_SLOT(finish)] = (void *)finish;
    macgl_thunks[MACGL_DISPATCH_SLOT(finish_render_APPLE)] = (void *)finish;
    macgl_thunks[MACGL_DISPATCH_SLOT(bind_framebuffer_EXT)] = (void *)bind_framebuffer;
    macgl_thunks[MACGL_DISPATCH_SLOT(framebuffer_texture2D_EXT)] = (void *)framebuffer_texture2D;
}
