#ifndef MACGL_GLI_H
#define MACGL_GLI_H

#include <IOKit/IOKitLib.h>
#include <OpenGL/CGLContext.h>
#include <OpenGL/CGLRenderers.h>
#include <OpenGL/OpenGL.h>
#include <stdint.h>

#define GLI_VERSION_MAJOR 2
#define GLI_VERSION_MINOR 3
#define GLI_ENGINE_ID 0x20000

enum {
    GLI_DRAWABLE_NONE = 0,
    GLI_DRAWABLE_OFFSCREEN = 0x35,
    GLI_DRAWABLE_FULLSCREEN = 0x36,
    GLI_DRAWABLE_WINDOW = 0x50,
    GLI_DRAWABLE_PBUFFER = 0x5a,
    GLI_DRAWABLE_SOFTWARE_PBUFFER = 0x5d,
};

enum {
    GLI_FLAG_WINDOW = 1 << 0,
    GLI_FLAG_FULLSCREEN = 1 << 1,
    GLI_FLAG_OFFSCREEN = 1 << 2,
    GLI_FLAG_BACKING_STORE = 1 << 3,
    GLI_FLAG_ROBUST = 1 << 6,
    GLI_FLAG_RECOVERY = 1 << 7,
    GLI_FLAG_ACCELERATED = 1 << 8,
    GLI_FLAG_MULTISCREEN = 1 << 9,
    GLI_FLAG_COMPLIANT = 1 << 10,
    GLI_FLAG_QUARTZ_EXTREME = 1 << 12,
    GLI_FLAG_PBUFFER = 1 << 13,
    GLI_FLAG_GPU_VERTEX = 1 << 14,
    GLI_FLAG_GPU_FRAGMENT = 1 << 15,
    GLI_FLAG_CORE_GL3 = 1 << 17,
    GLI_FLAG_CORE_GL4 = 1 << 18,
};

/* 10.7 and 10.8 pass 0x10 for a core 3.2 context; 10.9 passes 0x08 for 3.2 and 0x10 for 4.1. */
enum {
    GLI_CONTEXT_CORE_PROFILE = 0x18,
};

enum {
    GLI_PARAM_DISPATCH_TABLE_SIZE = 224,
    GLI_PARAM_FLUSH_TEXTURE_CACHE = 300,
    GLI_PARAM_FLUSH_NOTIFY = 800,
    GLI_PARAM_IOSURFACE_TEXTURE = 910,
    GLI_PARAM_SHARE_GROUP = 930,
    GLI_PARAM_REFUSE_PIXEL_READS = 973,
    GLI_PARAM_ARE_SHARED = 983,
    GLI_PARAM_ENGINE_PBUFFER_SURFACES = 988,
    GLI_PARAM_GL_SURFACE_TEXTURE = 997,
    GLI_PARAM_CGLS_SURFACE_TEXTURE = 998,
    GLI_PARAM_WINDOW_SURFACE_TEXTURE = 999,
    GLI_PARAM_PROFILER_STORAGE = 1962,
};

typedef struct GLIPixelFormat {
    struct GLIPixelFormat *next;
    uint32_t rendererID;
    uint32_t flags;
    uint32_t bufferModes;
    uint32_t colorModes;
    uint32_t accumModes;
    uint32_t depthModes;
    uint32_t stencilModes;
    uint16_t reserved24;
    int16_t auxBuffers;
    int16_t sampleBuffers;
    int16_t samples;
    uint32_t sampleModes;
    uint8_t sampleAlpha;
    uint32_t displayMask;
} GLIPixelFormat;

typedef struct GLIRendererInfo {
    struct GLIRendererInfo *next;
    uint32_t rendererID;
    uint32_t flags;
    uint32_t bufferModes;
    uint32_t colorModes;
    uint32_t accumModes;
    uint32_t depthModes;
    uint32_t stencilModes;
    uint32_t displayMask;
    uint16_t maxAuxBuffers;
    uint16_t maxSampleBuffers;
    uint16_t maxSamples;
    uint8_t sampleAlpha;
    uint32_t sampleModes;
    uint32_t reserved34[6];
    uint32_t videoMemoryMB;
    uint32_t reserved50;
    uint32_t textureMemoryMB;
    uint32_t reserved58[12];
} GLIRendererInfo;

typedef struct GLIOffscreenData {
    int32_t width;
    int32_t height;
    int32_t rowbytes;
    void *base;
} GLIOffscreenData;

typedef struct GLIWindowData {
    uint32_t cid;
    uint32_t wid;
    uint32_t sid;
} GLIWindowData;

/* sid 0 is the display itself rather than a surface on its shielding window. */
typedef struct GLIFullScreenData {
    GLIWindowData window;
    uint32_t display;
    uint8_t captured;
} GLIFullScreenData;

/* The common head of the pbuffer objects attached as drawable type 0x5A, both CGL's and WindowServer's; they differ
 * after these fields. */
typedef struct GLIPBufferData {
    uint32_t reserved[2];
    uint32_t sid;
    GLenum target;
    GLenum internal_format;
    GLint max_level;
} GLIPBufferData;

/* CGL 10.13 passes index to SLSFlushSurfaceWithOptionsAndIndex; older CGLs ignore it. */
typedef int (*GLIFlushFn)(uint32_t cid, uint32_t wid, uint32_t sid, const int32_t *rect,
                          int32_t height, uint32_t options, uint32_t index);
typedef int (*GLIBindSurfaceFn)(uint32_t cid, uint32_t wid, uint32_t *sid, uint32_t modes,
                                io_service_t accelerator);
typedef void *(*GLIGetSWRSurfaceFn)(uint32_t sid);

#define GLI_EXPORT __attribute__((visibility("default")))

GLI_EXPORT void gliInitializeLibrary(const io_service_t *accelerators, const uint8_t *indices, uint32_t count,
                                     GLIFlushFn flush, GLIBindSurfaceFn bind, GLIGetSWRSurfaceFn swr,
                                     uint32_t flags);
GLI_EXPORT GLboolean gliGetVersion(GLint *major, GLint *minor, GLuint *engine);
GLI_EXPORT void gliTerminateLibrary(void);

GLI_EXPORT CGLError gliChoosePixelFormat(GLIPixelFormat **out, const GLint *attribs);
GLI_EXPORT CGLError gliDestroyPixelFormat(GLIPixelFormat *list);
GLI_EXPORT CGLError gliQueryRendererInfo(GLIRendererInfo **out, GLuint displayMask);
GLI_EXPORT CGLError gliDestroyRendererInfo(GLIRendererInfo *list);

GLI_EXPORT CGLError gliCreateContext(GLIContext *out, const GLIPixelFormat *formats, GLIContext share,
                                     GLIFunctionDispatch *disp, GLIFunctionDispatch *park, GLuint flags);
GLI_EXPORT CGLError gliCreateContextWithShared(GLIContext *out, const GLIPixelFormat *formats, GLIShared shared,
                                               GLIFunctionDispatch *disp, GLIFunctionDispatch *park, GLuint flags);
GLI_EXPORT CGLError gliDestroyContext(GLIContext ctx);

GLI_EXPORT CGLError gliAttachDrawable(GLIContext ctx, GLuint type, const void *data, GLint screen);
GLI_EXPORT CGLError gliAttachDrawableWithOptions(GLIContext ctx, GLuint type, const void *data, GLint screen,
                                                 GLuint options);
GLI_EXPORT void gliSwapBuffers(GLIContext ctx);

GLI_EXPORT CGLError gliSetInteger(GLIContext ctx, GLenum pname, const GLint *params);
GLI_EXPORT CGLError gliGetInteger(GLIContext ctx, GLenum pname, GLint *params);
GLI_EXPORT CGLError gliGetAttribute(GLIContext ctx, GLbitfield attrib, void *blob);
GLI_EXPORT CGLError gliSetAttribute(GLIContext ctx, GLbitfield attrib, const void *blob);
GLI_EXPORT CGLError gliCopyAttributes(GLIContext src, GLIContext dst, GLbitfield mask);

GLI_EXPORT GLint gliBindViewES(void);
GLI_EXPORT GLint gliPresentViewES(void);
GLI_EXPORT GLint gliGetMemoryAnnotationList(void);

#endif
