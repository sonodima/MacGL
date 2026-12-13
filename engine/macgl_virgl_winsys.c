#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "c11/threads.h"
#include "util/os_time.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/u_hash_table.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "virgl/virgl_public.h"
#include "virgl_resource_cache.h"
#include "frontend/winsys_handle.h"
#include "virgl/virgl_winsys.h"

#include "macgl_abi.h"
#include "macgl_virgl_winsys.h"
#include "virtio_gpu.h"

#define CACHE_TIMEOUT_USEC 1000000
#define HASH_SIZE 512

_Static_assert(MACGL_MAX_COMMAND_BYTES == VIRGL_MAX_CMDBUF_DWORDS * 4,
               "the kext must accept Mesa's largest command buffer");

struct macgl_winsys {
    struct virgl_winsys base;
    io_connect_t connect;
    uint32_t video_memory_mb;
    struct virgl_resource_cache cache;
    mtx_t mutex;
    struct hash_table *handles; /* weak references, under mutex */
};

struct virgl_hw_res {
    struct pipe_reference reference;
    struct virgl_resource_cache_entry cache_entry;
    uint32_t res_handle;
    uint32_t size;
    uint32_t bind;
    void *ptr;
    int num_cs_references;
    int maybe_busy;
    bool imported;
    bool shared;
    bool screen; /* ptr is a CPU copy of size bytes */
};

struct macgl_cmd_buf {
    struct virgl_cmd_buf base;
    struct virgl_winsys *ws;
    struct virgl_hw_res **res;
    uint32_t *handles;
    unsigned count;
    unsigned capacity;
    int hash[HASH_SIZE];
};

struct macgl_fence {
    struct pipe_reference reference;
    uint64_t id;
};

static struct macgl_winsys *macgl_winsys(struct virgl_winsys *ws)
{
    return (struct macgl_winsys *)ws;
}

static struct macgl_cmd_buf *macgl_cmd_buf(struct virgl_cmd_buf *cbuf)
{
    return (struct macgl_cmd_buf *)cbuf;
}

static struct virgl_hw_res *cache_entry_res(struct virgl_resource_cache_entry *entry)
{
    return (struct virgl_hw_res *)((char *)entry - offsetof(struct virgl_hw_res, cache_entry));
}

static bool can_cache(uint32_t bind)
{
    return bind == VIRGL_BIND_CONSTANT_BUFFER || bind == VIRGL_BIND_INDEX_BUFFER ||
           bind == VIRGL_BIND_VERTEX_BUFFER || bind == VIRGL_BIND_CUSTOM || bind == VIRGL_BIND_STAGING ||
           bind == VIRGL_BIND_DEPTH_STENCIL || bind == VIRGL_BIND_SAMPLER_VIEW ||
           bind == VIRGL_BIND_RENDER_TARGET || bind == 0;
}

static kern_return_t wait_call(struct macgl_winsys *ws, uint32_t handle, uint64_t fence, uint32_t flags)
{
    uint64_t input[3] = { handle, fence, flags };

    return IOConnectCallScalarMethod(ws->connect, MACGL_METHOD_WAIT, input, 3, NULL, NULL);
}

static void resource_destroy(struct macgl_winsys *ws, struct virgl_hw_res *res)
{
    uint64_t handle = res->res_handle;

    if (res->screen)
        FREE(res->ptr);
    else if (res->ptr)
        IOConnectUnmapMemory64(ws->connect, res->res_handle, mach_task_self(), (mach_vm_address_t)res->ptr);
    IOConnectCallScalarMethod(ws->connect, res->imported ? MACGL_METHOD_RESOURCE_DETACH : MACGL_METHOD_RESOURCE_DESTROY,
                              &handle, 1, NULL, NULL);
    FREE(res);
}

static boolean resource_is_busy(struct virgl_winsys *vws, struct virgl_hw_res *res)
{
    if (!p_atomic_read(&res->maybe_busy))
        return false;
    if (wait_call(macgl_winsys(vws), res->res_handle, 0, MACGL_WAIT_NOWAIT) == kIOReturnBusy)
        return true;
    p_atomic_set(&res->maybe_busy, false);
    return false;
}

static void resource_wait(struct virgl_winsys *vws, struct virgl_hw_res *res)
{
    if (!p_atomic_read(&res->maybe_busy))
        return;
    wait_call(macgl_winsys(vws), res->res_handle, 0, 0);
    p_atomic_set(&res->maybe_busy, false);
}

/* An import can revive a resource from the handle table after its count reached zero, so it is destroyed only if
 * still unreferenced under the lock. */
static void resource_release(struct macgl_winsys *ws, struct virgl_hw_res *res)
{
    mtx_lock(&ws->mutex);
    if (pipe_is_referenced(&res->reference)) {
        mtx_unlock(&ws->mutex);
        return;
    }
    _mesa_hash_table_remove_key(ws->handles, (void *)(uintptr_t)res->res_handle);
    /* The kext imports a resource once per client: the detach goes before another thread can import it again. */
    if (res->imported) {
        resource_destroy(ws, res);
        mtx_unlock(&ws->mutex);
        return;
    }
    mtx_unlock(&ws->mutex);
    resource_destroy(ws, res);
}

static void resource_reference(struct virgl_winsys *vws, struct virgl_hw_res **dst, struct virgl_hw_res *src)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    struct virgl_hw_res *old = *dst;

    if (pipe_reference(&(*dst)->reference, &src->reference)) {
        if (!old->imported && !old->shared && can_cache(old->bind)) {
            mtx_lock(&ws->mutex);
            virgl_resource_cache_add(&ws->cache, &old->cache_entry);
            mtx_unlock(&ws->mutex);
        } else {
            resource_release(ws, old);
        }
    }
    *dst = src;
}

static struct virgl_hw_res *resource_create(struct virgl_winsys *vws, enum pipe_texture_target target,
                                            uint32_t format, uint32_t bind, uint32_t width, uint32_t height,
                                            uint32_t depth, uint32_t array_size, uint32_t last_level,
                                            uint32_t nr_samples, uint32_t flags, uint32_t size)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    struct virgl_resource_params params = {
        .size = size, .bind = bind, .format = format, .flags = flags, .nr_samples = nr_samples,
        .width = width, .height = height, .depth = depth, .array_size = array_size,
        .last_level = last_level, .target = target,
    };
    struct macgl_resource_create create = {
        .target = target, .format = pipe_to_virgl_format(format), .bind = bind, .width = width,
        .height = height, .depth = depth, .array_size = array_size, .last_level = last_level,
        .nr_samples = nr_samples, .flags = flags, .size = size,
    };
    struct macgl_resource out;
    size_t out_size = sizeof(out);
    struct virgl_hw_res *res;

    if (can_cache(bind)) {
        struct virgl_resource_cache_entry *entry;

        mtx_lock(&ws->mutex);
        entry = virgl_resource_cache_remove_compatible(&ws->cache, params);
        mtx_unlock(&ws->mutex);
        if (entry) {
            res = cache_entry_res(entry);
            pipe_reference_init(&res->reference, 1);
            return res;
        }
    }

    res = CALLOC_STRUCT(virgl_hw_res);
    if (!res)
        return NULL;
    if (IOConnectCallStructMethod(ws->connect, MACGL_METHOD_RESOURCE_CREATE, &create, sizeof(create), &out,
                                  &out_size) != kIOReturnSuccess) {
        FREE(res);
        return NULL;
    }
    pipe_reference_init(&res->reference, 1);
    res->res_handle = out.handle;
    res->size = out.size;
    res->bind = bind;
    virgl_resource_cache_entry_init(&res->cache_entry, params);
    return res;
}

static kern_return_t map_call(struct macgl_winsys *ws, struct virgl_hw_res *res)
{
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    kern_return_t ret = IOConnectMapMemory64(ws->connect, res->res_handle, mach_task_self(), &address, &size,
                                             kIOMapAnywhere);

    if (ret == kIOReturnSuccess)
        res->ptr = (void *)(uintptr_t)address;
    return ret;
}

/* The kext allocates a backing at its first map or transfer, within a wired budget the cached resources count against:
 * when either fails, release them and try again. */
static void release_cached_resources(struct macgl_winsys *ws)
{
    mtx_lock(&ws->mutex);
    virgl_resource_cache_flush(&ws->cache);
    mtx_unlock(&ws->mutex);
}

static void *resource_map(struct virgl_winsys *vws, struct virgl_hw_res *res)
{
    struct macgl_winsys *ws = macgl_winsys(vws);

    if (res->screen)
        return res->ptr ? res->ptr : (res->ptr = CALLOC(1, res->size));

    if (res->ptr || map_call(ws, res) == kIOReturnSuccess)
        return res->ptr;
    release_cached_resources(ws);
    map_call(ws, res);
    return res->ptr;
}

static kern_return_t transfer_call(struct macgl_winsys *ws, const struct macgl_transfer *t)
{
    return IOConnectCallStructMethod(ws->connect, MACGL_METHOD_TRANSFER, t, sizeof(*t), NULL, NULL);
}

static int transfer(struct virgl_winsys *vws, struct virgl_hw_res *res, const struct pipe_box *box,
                    uint32_t stride, uint32_t layer_stride, uint32_t offset, uint32_t level, bool to_host)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    struct macgl_transfer t = {
        .handle = res->res_handle, .to_host = to_host, .level = level, .stride = stride,
        .layer_stride = layer_stride, .x = box->x, .y = box->y, .z = box->z, .width = box->width,
        .height = box->height, .depth = box->depth, .offset = offset,
    };

    p_atomic_set(&res->maybe_busy, true);
    if (transfer_call(ws, &t) == kIOReturnSuccess)
        return 0;
    release_cached_resources(ws);
    return transfer_call(ws, &t) == kIOReturnSuccess ? 0 : -1;
}

static int transfer_put(struct virgl_winsys *vws, struct virgl_hw_res *res, const struct pipe_box *box,
                        uint32_t stride, uint32_t layer_stride, uint32_t offset, uint32_t level)
{
    return transfer(vws, res, box, stride, layer_stride, offset, level, true);
}

static int screen_read(struct macgl_winsys *ws, struct virgl_hw_res *res, const struct pipe_box *box, uint32_t stride,
                       uint32_t offset)
{
    uint8_t *pixels = resource_map(&ws->base, res);
    uint64_t input[6] = { box->x, box->y, box->width, box->height, (uintptr_t)(pixels + offset), stride };

    if (!pixels || offset + (uint64_t)(box->height - 1) * stride + box->width * 4 > res->size)
        return -1;
    return IOConnectCallScalarMethod(ws->connect, MACGL_METHOD_SCREEN_READ, input, 6, NULL, NULL) == kIOReturnSuccess
               ? 0
               : -1;
}

static int transfer_get(struct virgl_winsys *vws, struct virgl_hw_res *res, const struct pipe_box *box,
                        uint32_t stride, uint32_t layer_stride, uint32_t offset, uint32_t level)
{
    if (res->screen)
        return screen_read(macgl_winsys(vws), res, box, stride, offset);
    return transfer(vws, res, box, stride, layer_stride, offset, level, false);
}

static struct virgl_cmd_buf *cmd_buf_create(struct virgl_winsys *vws, uint32_t size)
{
    struct macgl_cmd_buf *cbuf = CALLOC_STRUCT(macgl_cmd_buf);

    if (!cbuf)
        return NULL;
    cbuf->ws = vws;
    cbuf->capacity = 512;
    cbuf->res = CALLOC(cbuf->capacity, sizeof(*cbuf->res));
    cbuf->handles = MALLOC(cbuf->capacity * sizeof(*cbuf->handles));
    cbuf->base.buf = CALLOC(size, sizeof(uint32_t));
    if (!cbuf->res || !cbuf->handles || !cbuf->base.buf) {
        FREE(cbuf->res);
        FREE(cbuf->handles);
        FREE(cbuf->base.buf);
        FREE(cbuf);
        return NULL;
    }
    memset(cbuf->hash, -1, sizeof(cbuf->hash));
    return &cbuf->base;
}

static void clear_res_list(struct macgl_cmd_buf *cbuf, bool submitted)
{
    for (unsigned i = 0; i < cbuf->count; i++) {
        if (submitted)
            p_atomic_set(&cbuf->res[i]->maybe_busy, true);
        p_atomic_dec(&cbuf->res[i]->num_cs_references);
        resource_reference(cbuf->ws, &cbuf->res[i], NULL);
    }
    cbuf->count = 0;
    cbuf->base.referenced_bytes = 0;
    memset(cbuf->hash, -1, sizeof(cbuf->hash));
}

static void cmd_buf_destroy(struct virgl_cmd_buf *base)
{
    struct macgl_cmd_buf *cbuf = macgl_cmd_buf(base);

    clear_res_list(cbuf, false);
    FREE(cbuf->res);
    FREE(cbuf->handles);
    FREE(cbuf->base.buf);
    FREE(cbuf);
}

static bool res_in_list(struct macgl_cmd_buf *cbuf, struct virgl_hw_res *res)
{
    int index = cbuf->hash[res->res_handle % HASH_SIZE];

    if (index >= 0 && cbuf->res[index] == res)
        return true;
    for (unsigned i = 0; i < cbuf->count; i++) {
        if (cbuf->res[i] == res) {
            cbuf->hash[res->res_handle % HASH_SIZE] = (int)i;
            return true;
        }
    }
    return false;
}

static void add_res(struct macgl_cmd_buf *cbuf, struct virgl_hw_res *res)
{
    if (cbuf->count == cbuf->capacity) {
        unsigned capacity = cbuf->capacity * 2;
        struct virgl_hw_res **list = REALLOC(cbuf->res, cbuf->capacity * sizeof(*list), capacity * sizeof(*list));
        uint32_t *handles = list ? REALLOC(cbuf->handles, cbuf->capacity * sizeof(*handles),
                                           capacity * sizeof(*handles))
                                 : NULL;

        if (list)
            cbuf->res = list;
        if (!handles)
            return;
        cbuf->handles = handles;
        cbuf->capacity = capacity;
    }
    cbuf->res[cbuf->count] = NULL;
    resource_reference(cbuf->ws, &cbuf->res[cbuf->count], res);
    cbuf->handles[cbuf->count] = res->res_handle;
    cbuf->hash[res->res_handle % HASH_SIZE] = (int)cbuf->count;
    p_atomic_inc(&res->num_cs_references);
    cbuf->base.referenced_bytes += res->size;
    cbuf->count++;
}

static void emit_res(struct virgl_winsys *vws, struct virgl_cmd_buf *base, struct virgl_hw_res *res,
                     boolean write_buf)
{
    struct macgl_cmd_buf *cbuf = macgl_cmd_buf(base);

    if (write_buf)
        cbuf->base.buf[cbuf->base.cdw++] = res->res_handle;
    if (!res_in_list(cbuf, res))
        add_res(cbuf, res);
}

static boolean res_is_referenced(struct virgl_winsys *vws, struct virgl_cmd_buf *cbuf, struct virgl_hw_res *res)
{
    return p_atomic_read(&res->num_cs_references) != 0;
}

static struct pipe_fence_handle *fence_create(uint64_t id)
{
    struct macgl_fence *fence = CALLOC_STRUCT(macgl_fence);

    if (!fence)
        return NULL;
    pipe_reference_init(&fence->reference, 1);
    fence->id = id;
    return (struct pipe_fence_handle *)fence;
}

static int submit_cmd(struct virgl_winsys *vws, struct virgl_cmd_buf *base, struct pipe_fence_handle **fence)
{
    struct macgl_cmd_buf *cbuf = macgl_cmd_buf(base);
    struct macgl_submit header = { .command_bytes = base->cdw * 4, .handle_count = cbuf->count };
    size_t handles_size = cbuf->count * sizeof(uint32_t);
    size_t size = sizeof(header) + handles_size + header.command_bytes;
    uint64_t fence_id = 0;
    uint32_t outputs = 1;
    uint8_t *input;
    int ret = -1;

    if (base->cdw == 0)
        return 0;
    input = MALLOC(size);
    if (input) {
        memcpy(input, &header, sizeof(header));
        memcpy(input + sizeof(header), cbuf->handles, handles_size);
        memcpy(input + sizeof(header) + handles_size, base->buf, header.command_bytes);
        ret = IOConnectCallMethod(macgl_winsys(vws)->connect, MACGL_METHOD_SUBMIT, NULL, 0, input, size, &fence_id,
                                  &outputs, NULL, NULL) == kIOReturnSuccess ? 0 : -1;
        FREE(input);
    }

    base->cdw = 0;
    if (fence && ret == 0)
        *fence = fence_create(fence_id);
    clear_res_list(cbuf, true);
    return ret;
}

static int get_caps(struct virgl_winsys *vws, struct virgl_drm_caps *caps)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    uint64_t input[2] = { VIRTIO_GPU_CAPSET_VIRGL2, 0 };
    size_t size = sizeof(union virgl_caps);

    virgl_ws_fill_new_caps_defaults(caps);
    if (IOConnectCallMethod(ws->connect, MACGL_METHOD_GET_CAPSET, input, 2, NULL, 0, NULL, NULL, &caps->caps,
                            &size) == kIOReturnSuccess)
        return 0;
    input[0] = VIRTIO_GPU_CAPSET_VIRGL;
    size = sizeof(struct virgl_caps_v1);
    return IOConnectCallMethod(ws->connect, MACGL_METHOD_GET_CAPSET, input, 2, NULL, 0, NULL, NULL, &caps->caps,
                               &size) == kIOReturnSuccess ? 0 : -1;
}

static bool fence_wait(struct virgl_winsys *vws, struct pipe_fence_handle *handle, uint64_t timeout)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    struct macgl_fence *fence = (struct macgl_fence *)handle;
    int64_t start = os_time_get();

    if (timeout == PIPE_TIMEOUT_INFINITE)
        return wait_call(ws, 0, fence->id, 0) == kIOReturnSuccess;
    while (wait_call(ws, 0, fence->id, MACGL_WAIT_NOWAIT) == kIOReturnBusy) {
        if (os_time_get() - start >= (int64_t)(timeout / 1000))
            return false;
        os_time_sleep(10);
    }
    return true;
}

static void fence_reference(struct virgl_winsys *vws, struct pipe_fence_handle **dst,
                            struct pipe_fence_handle *src)
{
    struct macgl_fence *old = (struct macgl_fence *)*dst;

    if (pipe_reference(&old->reference, &((struct macgl_fence *)src)->reference))
        FREE(old);
    *dst = src;
}

static struct pipe_fence_handle *cs_create_fence(struct virgl_winsys *vws, int fd)
{
    return NULL;
}

static void fence_server_sync(struct virgl_winsys *vws, struct virgl_cmd_buf *cbuf,
                              struct pipe_fence_handle *fence)
{
}

static int fence_get_fd(struct virgl_winsys *vws, struct pipe_fence_handle *fence)
{
    return -1;
}

/* Called under ws->mutex. A thread dropping the last screen object may have detached the screen since the caller looked
 * it up, so it is attached again here, if it is still the screen. */
static bool import_call(struct macgl_winsys *ws, struct virgl_hw_res *res, unsigned type, uint64_t handle)
{
    uint64_t output[5];
    uint32_t count = 5;

    if (type == WINSYS_HANDLE_TYPE_SHARED)
        return IOConnectCallScalarMethod(ws->connect, MACGL_METHOD_RESOURCE_ATTACH, &handle, 1, NULL, NULL) ==
               kIOReturnSuccess;
    if (IOConnectCallScalarMethod(ws->connect, MACGL_METHOD_SCREEN_ATTACH, NULL, 0, output, &count) != kIOReturnSuccess ||
        output[0] != handle)
        return false;
    res->screen = true;
    res->size = (uint32_t)(output[1] * output[2] * 4);
    return true;
}

static struct virgl_hw_res *resource_create_from_handle(struct virgl_winsys *vws, struct winsys_handle *whandle,
                                                        uint32_t *plane, uint32_t *stride,
                                                        uint32_t *plane_offset, uint64_t *modifier,
                                                        uint32_t *blob_mem)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    uint64_t handle = whandle->handle;
    struct virgl_hw_res *res;

    /* One object per handle: importing a resource this process shared returns the same object, and another client's
     * resource is attached to this context once. */
    mtx_lock(&ws->mutex);
    res = util_hash_table_get(ws->handles, (void *)(uintptr_t)handle);
    if (res) {
        p_atomic_inc(&res->reference.count);
    } else if ((res = CALLOC_STRUCT(virgl_hw_res))) {
        if (!import_call(ws, res, whandle->type, handle)) {
            FREE(res);
            res = NULL;
        } else {
            pipe_reference_init(&res->reference, 1);
            res->res_handle = whandle->handle;
            res->imported = true;
            _mesa_hash_table_insert(ws->handles, (void *)(uintptr_t)handle, res);
        }
    }
    mtx_unlock(&ws->mutex);
    return res;
}

static void resource_set_type(struct virgl_winsys *vws, struct virgl_hw_res *res, uint32_t format, uint32_t bind,
                              uint32_t width, uint32_t height, uint32_t usage, uint64_t modifier,
                              uint32_t plane_count, const uint32_t *plane_strides,
                              const uint32_t *plane_offsets)
{
}

static boolean resource_get_handle(struct virgl_winsys *vws, struct virgl_hw_res *res, uint32_t stride,
                                   struct winsys_handle *whandle)
{
    struct macgl_winsys *ws = macgl_winsys(vws);

    mtx_lock(&ws->mutex);
    res->shared = true;
    _mesa_hash_table_insert(ws->handles, (void *)(uintptr_t)res->res_handle, res);
    mtx_unlock(&ws->mutex);
    whandle->handle = res->res_handle;
    whandle->stride = stride;
    return true;
}

static bool cache_entry_is_busy(struct virgl_resource_cache_entry *entry, void *user_data)
{
    return resource_is_busy(user_data, cache_entry_res(entry));
}

static void cache_entry_release(struct virgl_resource_cache_entry *entry, void *user_data)
{
    resource_destroy(user_data, cache_entry_res(entry));
}

static uint32_t video_memory_mb(io_service_t service)
{
    CFNumberRef number = IORegistryEntrySearchCFProperty(service, kIOServicePlane, CFSTR(MACGL_VRAM_MB_KEY),
                                                         kCFAllocatorDefault, kIORegistryIterateRecursively |
                                                                              kIORegistryIterateParents);
    uint32_t megabytes = 0;

    if (!number)
        return 0;
    CFNumberGetValue(number, kCFNumberSInt32Type, &megabytes);
    CFRelease(number);
    return megabytes;
}

static void winsys_destroy(struct virgl_winsys *vws)
{
    struct macgl_winsys *ws = macgl_winsys(vws);

    virgl_resource_cache_flush(&ws->cache);
    _mesa_hash_table_destroy(ws->handles, NULL);
    mtx_destroy(&ws->mutex);
    FREE(ws);
}

struct virgl_winsys *macgl_virgl_winsys_create(uint32_t connect)
{
    io_service_t service;
    uint32_t video_memory;
    struct macgl_winsys *ws;

    if (!connect)
        return NULL;
    /* Not IOConnectGetService: the kext's user client does not return its provider, and that call fails. */
    service = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(MACGL_ACCELERATOR_CLASS));
    video_memory = video_memory_mb(service);
    IOObjectRelease(service);
    ws = CALLOC_STRUCT(macgl_winsys);
    if (!ws)
        return NULL;
    ws->handles = util_hash_table_create_ptr_keys();
    if (!ws->handles) {
        FREE(ws);
        return NULL;
    }
    ws->connect = connect;
    ws->video_memory_mb = video_memory;
    mtx_init(&ws->mutex, mtx_plain);
    virgl_resource_cache_init(&ws->cache, CACHE_TIMEOUT_USEC, cache_entry_is_busy, cache_entry_release, ws);

    ws->base.destroy = winsys_destroy;
    ws->base.transfer_put = transfer_put;
    ws->base.transfer_get = transfer_get;
    ws->base.resource_create = resource_create;
    ws->base.resource_reference = resource_reference;
    ws->base.resource_map = resource_map;
    ws->base.resource_wait = resource_wait;
    ws->base.resource_is_busy = resource_is_busy;
    ws->base.resource_create_from_handle = resource_create_from_handle;
    ws->base.resource_set_type = resource_set_type;
    ws->base.resource_get_handle = resource_get_handle;
    ws->base.cmd_buf_create = cmd_buf_create;
    ws->base.cmd_buf_destroy = cmd_buf_destroy;
    ws->base.emit_res = emit_res;
    ws->base.submit_cmd = submit_cmd;
    ws->base.res_is_referenced = res_is_referenced;
    ws->base.get_caps = get_caps;
    ws->base.cs_create_fence = cs_create_fence;
    ws->base.fence_wait = fence_wait;
    ws->base.fence_reference = fence_reference;
    ws->base.fence_server_sync = fence_server_sync;
    ws->base.fence_get_fd = fence_get_fd;
    ws->base.supports_encoded_transfers = 1;
    /* A command buffer keeps the backings it names wired until it is submitted; half the video memory leaves the rest
     * of the wired budget to live resources and other processes. */
    ws->base.max_referenced_bytes = ((uint64_t)video_memory << 20) / 2;
    return &ws->base;
}

bool macgl_virgl_winsys_attach_screen(struct virgl_winsys *vws, struct macgl_screen *screen)
{
    uint64_t output[5];
    uint32_t count = 5;

    if (IOConnectCallScalarMethod(macgl_winsys(vws)->connect, MACGL_METHOD_SCREEN_ATTACH, NULL, 0, output, &count) !=
        kIOReturnSuccess)
        return false;
    screen->handle = (uint32_t)output[0];
    screen->width = (uint32_t)output[1];
    screen->height = (uint32_t)output[2];
    screen->generation = (uint32_t)output[3];
    screen->format = (uint32_t)output[4];
    return true;
}

bool macgl_virgl_winsys_present_screen(struct virgl_winsys *vws, const struct macgl_present *present)
{
    return IOConnectCallStructMethod(macgl_winsys(vws)->connect, MACGL_METHOD_SCREEN_PRESENT, present,
                                     sizeof(*present), NULL, NULL) == kIOReturnSuccess;
}

bool macgl_virgl_winsys_publish(struct virgl_winsys *vws, uint32_t sid, uint32_t handle, bool *shown)
{
    uint64_t input[2] = { sid, handle };
    uint64_t output;
    uint32_t count = 1;

    if (IOConnectCallScalarMethod(macgl_winsys(vws)->connect, MACGL_METHOD_SURFACE_SET_RESOURCE, input, 2, &output,
                                  &count) != kIOReturnSuccess)
        return false;
    *shown = output != 0;
    return true;
}

uint32_t macgl_virgl_winsys_video_memory_mb(struct virgl_winsys *vws)
{
    return macgl_winsys(vws)->video_memory_mb;
}

bool macgl_virgl_winsys_back(struct virgl_winsys *vws, uint32_t handle, uintptr_t address, size_t length)
{
    uint64_t input[3] = { handle, address, length };

    return IOConnectCallScalarMethod(macgl_winsys(vws)->connect, MACGL_METHOD_RESOURCE_BACK, input, 3, NULL, NULL) ==
           kIOReturnSuccess;
}

bool macgl_virgl_winsys_iosurface_drawn(struct virgl_winsys *vws, uint32_t surface, uint32_t handle, uint32_t width,
                                        uint32_t height, uint32_t stride, uint64_t offset)
{
    struct macgl_iosurface_drawn drawn = {
        .surface = surface, .handle = handle, .width = width, .height = height, .stride = stride, .offset = offset,
    };

    return IOConnectCallStructMethod(macgl_winsys(vws)->connect, MACGL_METHOD_IOSURFACE_DRAWN, &drawn, sizeof(drawn),
                                     NULL, NULL) == kIOReturnSuccess;
}

/* Waits for the transfer: the kext tracks it as the resource's fence. */
bool macgl_virgl_winsys_read_back(struct virgl_winsys *vws, uint32_t handle, uint32_t width, uint32_t height,
                                  uint32_t stride, uint64_t offset)
{
    struct macgl_winsys *ws = macgl_winsys(vws);
    struct macgl_transfer t = {
        .handle = handle, .stride = stride, .width = width, .height = height, .depth = 1, .offset = offset,
    };

    return transfer_call(ws, &t) == kIOReturnSuccess && wait_call(ws, handle, 0, 0) == kIOReturnSuccess;
}

uint64_t macgl_virgl_winsys_fence_id(struct pipe_fence_handle *fence)
{
    return fence ? ((struct macgl_fence *)fence)->id : 0;
}
