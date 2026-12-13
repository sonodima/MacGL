#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "macgl_abi.h"
#include "macgl_dispatch.h"

struct macgl_host macgl_host;

static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static bool ready;
static uint32_t accelerator_mask;

static pthread_once_t entries_once = PTHREAD_ONCE_INIT;
static unsigned entries;

/* CGL copies exactly this many dispatch entries, a number no CGL call reports: pkg/engine-scripts/preinstall asks
 * Apple's engine for it at install time and writes it beside ours. */
static void read_dispatch_entries(void)
{
    char path[PATH_MAX];
    Dl_info info;
    FILE *file;

    if (!dladdr((const void *)read_dispatch_entries, &info))
        return;
    snprintf(path, sizeof(path), "%.*s/dispatch-entries", (int)(strrchr(info.dli_fname, '/') - info.dli_fname),
             info.dli_fname);
    file = fopen(path, "r");
    if (!file)
        return;
    if (fscanf(file, "%u", &entries) != 1 || entries > macgl_dispatch_count)
        entries = 0;
    fclose(file);
}

unsigned macgl_dispatch_entries(void)
{
    pthread_once(&entries_once, read_dispatch_entries);
    return entries;
}

static void init(void)
{
    unsigned missing;

    if (!macgl_dispatch_entries()) {
        macgl_log("no usable dispatch table size: reinstall macgl");
        return;
    }
    if (!macgl_st_init())
        return;
    macgl_context_init();
    missing = macgl_dispatch_resolve(macgl_st_get_proc_address);
    macgl_drawable_install_entries();
    macgl_apple_install_entries();
    macgl_log("%u of %u dispatch entries unimplemented, %u used by the system", missing, macgl_dispatch_count,
              macgl_dispatch_entries());
    ready = true;
}

bool macgl_engine_init(void)
{
    pthread_once(&init_once, init);
    return ready;
}

uint32_t macgl_display_mask(void)
{
    return macgl_st_renderer()->accelerated ? accelerator_mask : 0xffffffff;
}

/* Core Image on 10.6-10.8 accelerates only renderer IDs it knows: 0x22600 is NVIDIA GeForce 8 and later. softpipe
 * keeps an ID of no known family, so nothing treats it as a GPU. */
uint32_t macgl_renderer_id(void)
{
    return macgl_st_renderer()->accelerated ? 0x00022600 : 0x00027f00;
}

static pthread_once_t name_once = PTHREAD_ONCE_INIT;
static char renderer_name[64];

static void read_renderer_name(void)
{
    CFTypeRef model = IORegistryEntrySearchCFProperty(macgl_host.accelerator, kIOServicePlane,
                                                      CFSTR("IOHardwareModel"), kCFAllocatorDefault,
                                                      kIORegistryIterateRecursively | kIORegistryIterateParents);
    char text[48];

    if (!model)
        return;
    if (CFGetTypeID(model) == CFStringGetTypeID() &&
        CFStringGetCString(model, text, sizeof(text), kCFStringEncodingUTF8))
        snprintf(renderer_name, sizeof(renderer_name), "%s OpenGL Engine", text);
    CFRelease(model);
}

const char *macgl_renderer_name(void)
{
    if (!macgl_st_renderer()->accelerated || !macgl_host.accelerator)
        return NULL;
    pthread_once(&name_once, read_renderer_name);
    return renderer_name[0] ? renderer_name : NULL;
}

uint32_t macgl_renderer_flags(void)
{
    uint32_t flags = GLI_FLAG_OFFSCREEN | GLI_FLAG_BACKING_STORE | GLI_FLAG_RECOVERY | GLI_FLAG_COMPLIANT |
                     GLI_FLAG_MULTISCREEN;

    if (macgl_window_supported())
        flags |= GLI_FLAG_WINDOW;
    if (macgl_window_supported() && macgl_st_renderer()->accelerated)
        flags |= GLI_FLAG_PBUFFER | GLI_FLAG_FULLSCREEN;
    if (macgl_st_renderer()->accelerated)
        flags |= GLI_FLAG_ACCELERATED | GLI_FLAG_QUARTZ_EXTREME | GLI_FLAG_GPU_VERTEX | GLI_FLAG_GPU_FRAGMENT;
    if (macgl_st_renderer()->core_version >= 32)
        flags |= GLI_FLAG_CORE_GL3;
    if (macgl_st_renderer()->core_version >= 41)
        flags |= GLI_FLAG_CORE_GL4;
    return flags;
}

void gliInitializeLibrary(const io_service_t *accelerators, const uint8_t *indices, uint32_t count,
                          GLIFlushFn flush, GLIBindSurfaceFn bind, GLIGetSWRSurfaceFn swr, uint32_t flags)
{
    macgl_host = (struct macgl_host){ .flush = flush, .bind_surface = bind };
    accelerator_mask = 0;
    for (uint32_t i = 0; i < count && i < 32; i++) {
        if (!IOObjectConformsTo(accelerators[i], MACGL_ACCELERATOR_CLASS))
            continue;
        accelerator_mask |= 1u << i;
        /* Held for the life of the process: WindowServer drops its own reference at each display mode change while
         * it keeps using the cached name. */
        IOObjectRetain(accelerators[i]);
        if (!macgl_host.accelerator)
            macgl_host.accelerator = accelerators[i];
    }
    macgl_log("gliInitializeLibrary: %u displays, accelerator mask 0x%x", count, accelerator_mask);
}

GLboolean gliGetVersion(GLint *major, GLint *minor, GLuint *engine)
{
    if (major)
        *major = GLI_VERSION_MAJOR;
    if (minor)
        *minor = GLI_VERSION_MINOR;
    if (engine)
        *engine = GLI_ENGINE_ID;
    return macgl_engine_init();
}

void gliTerminateLibrary(void)
{
}

CGLError gliQueryRendererInfo(GLIRendererInfo **out, GLuint mask)
{
    const struct macgl_renderer *renderer;
    struct macgl_visual depth = { .depth_bits = 1 }, buffers = { .depth_bits = 1, .stencil_bits = 1, .accum_bits = 1 };
    GLIRendererInfo *info;

    if (!out)
        return kCGLBadAddress;
    *out = NULL;
    macgl_log("gliQueryRendererInfo(0x%x)", mask);
    if (!macgl_engine_init() || !(mask & macgl_display_mask()))
        return kCGLBadCodeModule;

    info = calloc(1, sizeof(*info));
    if (!info)
        return kCGLBadAlloc;
    renderer = macgl_st_renderer();
    macgl_st_resolve_visual(&depth);
    macgl_st_resolve_visual(&buffers);
    info->rendererID = macgl_renderer_id();
    info->flags = macgl_renderer_flags();
    info->bufferModes = kCGLMonoscopicBit | kCGLSingleBufferBit | kCGLDoubleBufferBit;
    info->colorModes = macgl_color_modes();
    info->accumModes = macgl_accum_mode(buffers.accum_bits);
    info->depthModes = kCGL0Bit | macgl_size_mode(depth.depth_bits) | macgl_size_mode(buffers.depth_bits);
    info->stencilModes = kCGL0Bit | macgl_size_mode(buffers.stencil_bits);
    info->displayMask = macgl_display_mask();
    info->videoMemoryMB = renderer->video_memory_mb;
    info->textureMemoryMB = renderer->texture_memory_mb;
    *out = info;
    return kCGLNoError;
}

CGLError gliDestroyRendererInfo(GLIRendererInfo *list)
{
    free(list);
    return kCGLNoError;
}

GLint gliBindViewES(void)
{
    return 1;
}

GLint gliPresentViewES(void)
{
    return 1;
}

/* CGL 10.9 drops an engine without this symbol and never calls it. */
GLint gliGetMemoryAnnotationList(void)
{
    return 0;
}
