#include "MacVirtIOGPU.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

#include "Debug.h"
#include "MacVirtIOGPUAccelerator.h"
#include "MacVirtIOGPUClient.h"
#include "MacVirtIOGPUGAClient.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"
#include "virtio_gpu.h"

#define super IOFramebuffer
OSDefineMetaClassAndStructors(MacVirtIOGPU, IOFramebuffer)

bool gMacVirtIOGPUDebug;

void macglDenied(const char *what)
{
    char name[32];

    proc_selfname(name, sizeof(name));
    IOLog("MacVirtIOGPU: refused %s to pid %d (%s)\n", what, proc_selfpid(), name);
}

IOReturn macglStartClient(IOUserClient *client, IOService *provider, task_t task, void *securityID, UInt32 type,
                          IOUserClient **handler)
{
    if (!client || !client->initWithTask(task, securityID, type) || !client->attach(provider)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->start(provider)) {
        client->detach(provider);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

static constexpr uint32_t kStandardModes[][2] = {
    { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 800 }, { 1280, 1024 }, { 1440, 900 },
    { 1600, 900 }, { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 }, { 2560, 1440 }, { 2560, 1600 },
};
static constexpr unsigned kStandardModeCount = sizeof(kStandardModes) / sizeof(kStandardModes[0]);
static const IODisplayModeID kHostMode = kStandardModeCount + 1;
/* IOGraphicsLib never picks a smaller default mode. */
static const uint32_t kMinWidth = 800;
static const uint32_t kMinHeight = 600;
static constexpr uint32_t kMaxSide = 8192;
/* QuartzGL on 10.8 needs 64 MB of VRAM. */
static constexpr size_t kVRAMBytes = 64 * 1024 * 1024;
/* Above this, the kernel console's second mapping of the mode exhausts 10.6's pv entries (4000 pages) and panics. */
static constexpr size_t kMaxModePixels = 2560 * 1600;

static constexpr bool fitsVRAM(uint32_t width, uint32_t height)
{
    return width <= kMaxSide && height <= kMaxSide && (size_t)width * height <= kMaxModePixels &&
           (size_t)width * height * 4 <= kVRAMBytes;
}

static constexpr bool standardModesFit(unsigned i = 0)
{
    return i == kStandardModeCount ||
           (fitsVRAM(kStandardModes[i][0], kStandardModes[i][1]) && standardModesFit(i + 1));
}
static_assert(standardModesFit(), "every standard mode must fit in VRAM");
static const uint32_t kScreenFormat = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
static const uint32_t kRefreshMS = 33;

static IOBufferMemoryDescriptor *allocateDMA(size_t size)
{
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, size, 0x00000000FFFFF000ULL);

    if (memory)
        bzero(memory->getBytesNoCopy(), size);
    return memory;
}

bool MacVirtIOGPU::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);

    if (!pci)
        return false;
    PE_parse_boot_argn("macgl_debug", &gMacVirtIOGPUDebug, sizeof(gMacVirtIOGPUDebug));
    lock_ = IOLockAlloc();
    vram_ = allocateDMA(kVRAMBytes);
    cursor_ = allocateDMA(kCursorSize * kCursorSize * 4);
    gpu_ = VirtIOGPU::withDevice(pci);
    if (!lock_ || !vram_ || !cursor_ || !gpu_) {
        IOLog("MacVirtIOGPU: device setup failed\n");
        return false;
    }
    static_assert(kStandardModeCount + 2 <= kMaxModes, "modes_ holds the standard modes and two host modes");
    for (unsigned i = 0; i < kStandardModeCount; i++)
        modes_[i] = { kStandardModes[i][0], kStandardModes[i][1] };
    modeCount_ = kStandardModeCount + 2;
    queryEDID();
    queryDisplay();
    currentMode_ = defaultMode_;

    if (!super::start(provider))
        return false;
    if (OSString *model = OSDynamicCast(OSString, getProperty("IOHardwareModel"))) {
        OSData *data = OSData::withBytes(model->getCStringNoCopy(), model->getLength() + 1);
        if (data)
            pci->setProperty(gIODTModelKey, data);
        OSSafeReleaseNULL(data);
    }
    publishBlitterPlugin();
    accelerator_ = MacVirtIOGPUAccelerator::withGPU(gpu_);
    if (!accelerator_ || !accelerator_->attach(this) || !accelerator_->start(this))
        IOLog("MacVirtIOGPU: accelerator not available\n");
    else
        publishAcceleration();
    return true;
}

/* The timer is released in free: a client may still schedule it, which does nothing once it has left the work loop. */
void MacVirtIOGPU::stop(IOService *provider)
{
    if (displayEventSource_) {
        gpu_->setDisplayEventSource(nullptr);
        getWorkLoop()->removeEventSource(displayEventSource_);
        OSSafeReleaseNULL(displayEventSource_);
    }
    if (timer_) {
        timer_->cancelTimeout();
        getWorkLoop()->removeEventSource(timer_);
    }
    IOLockLock(lock_);
    OSSafeReleaseNULL(screen_);
    destroyBlitContext();
    IOLockUnlock(lock_);
    if (accelerator_) {
        accelerator_->terminate();
        OSSafeReleaseNULL(accelerator_);
    }
    super::stop(provider);
}

/* What start sets up before IOFramebuffer::start is released here, not in stop: a failed start must not call
 * IOFramebuffer::stop. */
void MacVirtIOGPU::free()
{
    OSSafeReleaseNULL(timer_);
    OSSafeReleaseNULL(gpu_);
    OSSafeReleaseNULL(cursor_);
    OSSafeReleaseNULL(vram_);
    if (lock_)
        IOLockFree(lock_);
    super::free();
}

IOReturn MacVirtIOGPU::newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler)
{
    IOReturn ret;

    if (type == MACGL_GA_CLIENT_TYPE) {
        if (!isCompositor(task)) {
            macglDenied("the screen updates");
            return kIOReturnNotPrivileged;
        }
        return macglStartClient(new MacVirtIOGPUGAClient, this, task, securityID, type, handler);
    }
    ret = super::newUserClient(task, securityID, type, handler);
    if (ret == kIOReturnSuccess && type == kIOFBServerConnectType)
        compositor_ = task;
    return ret;
}

/* compositor_ may outlive its task: it counts only while serverConnect is set. */
bool MacVirtIOGPU::isCompositor(task_t task) const
{
    return task && serverConnect && task == compositor_;
}

IOReturn MacVirtIOGPU::command(const void *request, size_t size)
{
    virtio_gpu_ctrl_hdr response;

    return gpu_->command(request, size, &response, sizeof(response));
}

/* A new size goes into the host mode that is not on screen: the mode on screen must never change size under its
 * clients. */
bool MacVirtIOGPU::queryDisplay()
{
    virtio_gpu_ctrl_hdr request = { VIRTIO_GPU_CMD_GET_DISPLAY_INFO };
    virtio_gpu_resp_display_info info;
    uint32_t width, height;
    IODisplayModeID id;

    if (gpu_->command(&request, sizeof(request), &info, sizeof(info)) != kIOReturnSuccess || !info.pmodes[0].enabled)
        return false;
    width = min(max(info.pmodes[0].r.width, kMinWidth), kMaxSide);
    height = min(max(info.pmodes[0].r.height, kMinHeight), kMaxSide);
    if (!fitsVRAM(width, height)) {
        uint32_t scaled = 0;

        while ((uint64_t)(scaled + 1) * (scaled + 1) * width <= (uint64_t)kMaxModePixels * height)
            scaled++;
        width = (uint32_t)((uint64_t)width * scaled / height);
        height = scaled;
    }
    IOLog("MacVirtIOGPU: host display %ux%u\n", width, height);
    setProperty(MACGL_HOST_WIDTH_KEY, width, 32);
    setProperty(MACGL_HOST_HEIGHT_KEY, height, 32);

    for (id = 1; (unsigned)id <= modeCount_; id++) {
        if (modes_[id - 1].width == width && modes_[id - 1].height == height)
            break;
    }
    if ((unsigned)id <= modeCount_) {
        bool listed = (unsigned)id <= kStandardModeCount || hostModeListed(id);

        defaultMode_ = id;
        return !listed;
    }
    id = currentMode_ == kHostMode ? kHostMode + 1 : kHostMode;
    modes_[id - 1] = { width, height };
    defaultMode_ = id;
    return true;
}

/* macOS keys saved resolutions on the whole EDID: no part of it may follow the host window's size. */
void MacVirtIOGPU::queryEDID()
{
    static const uint8_t timing[18] = {
        0xea, 0x29, 0x00, 0xc0, 0x51, 0x20, 0x1c, 0x30, 0x40, 0x26, 0x44, 0x40, 0x45, 0xcb, 0x10, 0x00, 0x00, 0x18,
    };
    virtio_gpu_cmd_get_edid request = { { VIRTIO_GPU_CMD_GET_EDID } };
    virtio_gpu_resp_edid response;
    uint32_t t[8];
    uint8_t sum = 0;

    if (!gpu_->hasEDID() || gpu_->command(&request, sizeof(request), &response, sizeof(response)) != kIOReturnSuccess ||
        response.size < 128)
        return;
    for (unsigned i = 0; i < 8; i++)
        t[i] = response.edid[54 + i];
    IOLockLock(lock_);
    if (t[0] || t[1]) {
        uint64_t pixels = (uint64_t)((t[2] | (t[4] >> 4) << 8) + (t[3] | (t[4] & 0xf) << 8)) *
                          ((t[5] | (t[7] >> 4) << 8) + (t[6] | (t[7] & 0xf) << 8));

        refreshRate_ = (IOFixed1616)((((t[0] | t[1] << 8) * 10000ULL << 16) + pixels / 2) / pixels);
    } else {
        refreshRate_ = 60 << 16;
        memmove(response.edid + 72, response.edid + 54, 54);
    }
    memcpy(response.edid + 54, timing, sizeof(timing));
    response.edid[21] = 32;
    response.edid[22] = 20;
    /* 256 bytes keep the CTA extension and drop the DisplayID one, which carries the host size. */
    response.size = min(response.size, 256u);
    response.edid[126] = (uint8_t)(response.size / 128 - 1);
    for (unsigned i = 0; i < 127; i++)
        sum = (uint8_t)(sum + response.edid[i]);
    response.edid[127] = (uint8_t)-sum;
    edid_ = response;
    IOLockUnlock(lock_);
}

bool MacVirtIOGPU::createResource(uint32_t id, uint32_t format, uint32_t width, uint32_t height,
                                  IOBufferMemoryDescriptor *backing)
{
    virtio_gpu_resource_create_2d create = { { VIRTIO_GPU_CMD_RESOURCE_CREATE_2D } };

    create.resource_id = id;
    create.format = format;
    create.width = width;
    create.height = height;
    return command(&create, sizeof(create)) == kIOReturnSuccess &&
           gpu_->attachBacking(id, backing) == kIOReturnSuccess;
}

/* With lock_ held. */
bool MacVirtIOGPU::createTexture(uint32_t id, uint32_t format, uint32_t width, uint32_t height)
{
    virtio_gpu_resource_create_3d create = { { VIRTIO_GPU_CMD_RESOURCE_CREATE_3D } };

    create.resource_id = id;
    create.target = 2; // PIPE_TEXTURE_2D
    create.format = format;
    create.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
    create.width = width;
    create.height = height;
    create.depth = 1;
    create.array_size = 1;
    return command(&create, sizeof(create)) == kIOReturnSuccess;
}

/* With lock_ held. Under virgl the screen is a 3D resource: virglrenderer mirrors only rows copied between 2D and 3D
 * resources. No scanout bind: UTM's virglrenderer would make it a Metal texture. */
bool MacVirtIOGPU::createScreen(const Mode *m)
{
    MacVirtIOGPUResource *screen =
        accelerator_ ? MacVirtIOGPUResource::withID(accelerator_, gpu_->allocateResourceId(), 0) : nullptr;
    bool created;

    if (!screen)
        return false;
    /* Clients' imports keep the old screen alive: WindowServer may still have commands queued on it, and the host puts
     * a context that uses a freed resource in error for good. */
    OSSafeReleaseNULL(screen_);
    screen_ = screen;
    if (gpu_->hasVirgl()) {
        created = createTexture(screen_->id, kScreenFormat, m->width, m->height) && gpu_->attachBacking(screen_->id, vram_) == kIOReturnSuccess;
    } else {
        created = createResource(screen_->id, kScreenFormat, m->width, m->height, vram_);
    }
    if (!created || (powerState_ == kUsablePowerState && !setScanout(screen_->id, m->width, m->height)))
        return false;
    /* A new 3D resource holds whatever the host's GPU memory held, possibly other processes' pixels. */
    if (gpu_->hasVirgl())
        updateHost({ 0, 0, m->width, m->height });
    return true;
}

IOReturn MacVirtIOGPU::unrefResource(uint32_t id)
{
    virtio_gpu_resource_unref unref = { { VIRTIO_GPU_CMD_RESOURCE_UNREF } };

    unref.resource_id = id;
    return command(&unref, sizeof(unref));
}

bool MacVirtIOGPU::setScanout(uint32_t resource, uint32_t width, uint32_t height)
{
    virtio_gpu_set_scanout scanout = { { VIRTIO_GPU_CMD_SET_SCANOUT } };

    scanout.r = { 0, 0, width, height };
    scanout.scanout_id = 0;
    scanout.resource_id = resource;
    return command(&scanout, sizeof(scanout)) == kIOReturnSuccess;
}

void MacVirtIOGPU::publishBlitterPlugin()
{
    OSDictionary *types = OSDictionary::withCapacity(1);
    OSString *plugin = OSString::withCString("MacVirtIOGPU.kext/Contents/PlugIns/MacVirtIOGPUGA.plugin");

    if (types && plugin && types->setObject("ACCF0000-0000-0000-0000-000A2789904E", plugin))
        setProperty(kIOCFPlugInTypesKey, types);
    OSSafeReleaseNULL(plugin);
    OSSafeReleaseNULL(types);
}

void MacVirtIOGPU::publishAcceleration()
{
    uint32_t level = 0;
    char path[256];
    int length = sizeof(path);

    accelerator_->setProperty(kIOAccelRevisionKey, kCurrentGraphicsInterfaceRevision, 32);
    accelerator_->registerService();
    if (!PE_parse_boot_argn("macgl_accel", &level, sizeof(level)) || level == 0)
        return;
    if (!accelerator_->getPath(path, &length, gIOServicePlane))
        return;
    accelerator_->setProperty("AccelCaps", level >= 2 && gpu_->hasVirgl() ? 1ULL : 0ULL, 64);
    setProperty(kIOAccelTypesKey, path);
    setProperty(kIOAccelIndexKey, 0ULL, 32);
    setProperty(kIOAccelRevisionKey, kCurrentGraphicsInterfaceRevision, 32);
    IOLog("MacVirtIOGPU: acceleration level %u published\n", level);
}

bool MacVirtIOGPU::clip(const Mode *m, int32_t x, int32_t y, int32_t width, int32_t height,
                        virtio_gpu_rect *out) const
{
    int32_t left = max(x, 0);
    int32_t top = max(y, 0);
    int32_t right = min(x + width, (int32_t)m->width);
    int32_t bottom = min(y + height, (int32_t)m->height);

    if (right <= left || bottom <= top)
        return false;
    *out = { (uint32_t)left, (uint32_t)top, (uint32_t)(right - left), (uint32_t)(bottom - top) };
    return true;
}

/* The read-back wait stays under lock_: a read-back issued between it and the copy would land over these pixels. */
void MacVirtIOGPU::blit(const uint8_t *pixels, uint32_t rowBytes, const IOAccelBounds &rect)
{
    uint8_t *screen = static_cast<uint8_t *>(vram_->getBytesNoCopy());
    const Mode *m;
    virtio_gpu_rect r;

    IOLockLock(lock_);
    m = mode(currentMode_);
    if (clip(m, rect.x, rect.y, rect.w, rect.h, &r)) {
        gpu_->waitFence(readBackFence_);
        pixels += (size_t)((int32_t)r.y - rect.y) * rowBytes + (size_t)((int32_t)r.x - rect.x) * 4;
        screen += ((size_t)r.y * m->width + r.x) * 4;
        for (uint32_t y = 0; y < r.height; y++) {
            memcpy(screen, pixels, (size_t)r.width * 4);
            screen += (size_t)m->width * 4;
            pixels += rowBytes;
        }
        updateHost(r);
    }
    IOLockUnlock(lock_);
}

/* Called before copyScreen: while GL owns the screen, VRAM lags the host. */
void MacVirtIOGPU::readBackScreen(const macgl_rect &rect)
{
    virtio_gpu_rect r;

    IOLockLock(lock_);
    if (screenClients_ && clip(mode(currentMode_), rect.x, rect.y, rect.width, rect.height, &r)) {
        readBack(r);
        gpu_->notify();
    }
    IOLockUnlock(lock_);
}

void MacVirtIOGPU::copyScreen(uint8_t *pixels, uint32_t rowBytes, const macgl_rect &rect)
{
    const uint8_t *screen = static_cast<const uint8_t *>(vram_->getBytesNoCopy());
    const Mode *m;
    virtio_gpu_rect r;

    IOLockLock(lock_);
    m = mode(currentMode_);
    if (clip(m, rect.x, rect.y, rect.width, rect.height, &r)) {
        gpu_->waitFence(readBackFence_);
        pixels += (size_t)((int32_t)r.y - rect.y) * rowBytes + (size_t)((int32_t)r.x - rect.x) * 4;
        screen += ((size_t)r.y * m->width + r.x) * 4;
        for (uint32_t y = 0; y < r.height; y++) {
            memcpy(pixels, screen, (size_t)r.width * 4);
            screen += (size_t)m->width * 4;
            pixels += rowBytes;
        }
    }
    IOLockUnlock(lock_);
}

void MacVirtIOGPU::synchronize(const macgl_rect &rect)
{
    virtio_gpu_rect r;

    IOLockLock(lock_);
    if (!screenClients_ && clip(mode(currentMode_), rect.x, rect.y, rect.width, rect.height, &r))
        updateHost(r);
    IOLockUnlock(lock_);
}

/* With lock_ held. */
void MacVirtIOGPU::updateHost(const virtio_gpu_rect &r)
{
    virtio_gpu_transfer_to_host_2d transfer = { { VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D } };
    virtio_gpu_resource_flush flush = { { VIRTIO_GPU_CMD_RESOURCE_FLUSH } };

    transfer.r = r;
    transfer.offset = ((uint64_t)r.y * mode(currentMode_)->width + r.x) * 4;
    transfer.resource_id = screen_->id;
    flush.r = r;
    flush.resource_id = screen_->id;
    if (gpu_->post(&transfer, sizeof(transfer), nullptr, false) == kIOReturnSuccess)
        gpu_->post(&flush, sizeof(flush), nullptr, false);
    gpu_->notify();
}

static void unite(virtio_gpu_rect *dst, const virtio_gpu_rect &r)
{
    uint32_t right, bottom;

    if (!dst->width) {
        *dst = r;
        return;
    }
    right = max(dst->x + dst->width, r.x + r.width);
    bottom = max(dst->y + dst->height, r.y + r.height);
    dst->x = min(dst->x, r.x);
    dst->y = min(dst->y, r.y);
    dst->width = right - dst->x;
    dst->height = bottom - dst->y;
}

/* With lock_ held. The caller notifies the device. */
void MacVirtIOGPU::readBack(const virtio_gpu_rect &r)
{
    virtio_gpu_transfer_host_3d transfer = { { VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D } };
    uint32_t width = mode(currentMode_)->width;

    transfer.box = { r.x, r.y, 0, r.width, r.height, 1 };
    transfer.offset = ((uint64_t)r.y * width + r.x) * 4;
    transfer.resource_id = screen_->id;
    transfer.stride = width * 4;
    gpu_->commandFenced(&transfer, sizeof(transfer), nullptr, &readBackFence_, false);
}

/* With lock_ held. The caller notifies the device. */
void MacVirtIOGPU::readBackStale()
{
    if (!stale_.width)
        return;
    readBack(stale_);
    stale_ = {};
}

/* Null before enableController and after stop. */
MacVirtIOGPUResource *MacVirtIOGPU::copyScreenResource(uint64_t *width, uint64_t *height, uint64_t *generation,
                                                       uint64_t *format)
{
    MacVirtIOGPUResource *screen;
    const Mode *m;

    IOLockLock(lock_);
    m = mode(currentMode_);
    screen = screen_;
    if (screen)
        screen->retain();
    *width = m->width;
    *height = m->height;
    *generation = generation_;
    *format = kScreenFormat;
    IOLockUnlock(lock_);
    return screen;
}

void MacVirtIOGPU::retainScreen()
{
    IOLockLock(lock_);
    screenClients_++;
    scheduleRefresh();
    IOLockUnlock(lock_);
}

void MacVirtIOGPU::releaseScreen()
{
    IOLockLock(lock_);
    screenClients_--;
    IOLockUnlock(lock_);
}

void MacVirtIOGPU::startAcceleratedUpdates()
{
    IOLockLock(lock_);
    updateClients_++;
    IOLockUnlock(lock_);
    MACGL_DEBUG("WindowServer reports its writes: uploads go by rectangle");
}

void MacVirtIOGPU::stopAcceleratedUpdates()
{
    IOLockLock(lock_);
    updateClients_--;
    scheduleRefresh();
    IOLockUnlock(lock_);
}

IOReturn MacVirtIOGPU::presentScreen(const macgl_present *present)
{
    virtio_gpu_resource_flush flush = { { VIRTIO_GPU_CMD_RESOURCE_FLUSH } };
    virtio_gpu_rect r;
    IOReturn ret = kIOReturnSuccess;
    uint64_t previous;

    if (present->count > MACGL_MAX_RECTS || present->fence > gpu_->lastFence())
        return kIOReturnBadArgument;
    IOLockLock(lock_);
    previous = presentFence_;
    if (present->fence > presentFence_)
        presentFence_ = present->fence;
    if (present->screen_generation != generation_) {
        ret = kIOReturnNotReady;
    } else {
        for (uint32_t i = 0; i < present->count; i++) {
            const macgl_rect &rect = present->rects[i];
            if (clip(mode(currentMode_), rect.x, rect.y, rect.width, rect.height, &r))
                unite(&flush.r, r);
        }
        if (flush.r.width) {
            flush.resource_id = screen_->id;
            gpu_->post(&flush, sizeof(flush));
            unite(&stale_, flush.r);
        }
    }
    IOLockUnlock(lock_);
    gpu_->waitFence(previous);
    return ret;
}

/* Writes VIRGL_CMD_BLIT_SIZE + 1 dwords, which the callers' buffers assume. */
static uint32_t appendBlit(uint32_t *out, uint32_t destination, uint32_t destinationFormat, const virtio_gpu_rect &to,
                           uint32_t source, uint32_t sourceFormat, uint32_t sourceX, uint32_t sourceY)
{
    const uint32_t blit[] = {
        VIRGL_CMD0(VIRGL_CCMD_BLIT, 0, VIRGL_CMD_BLIT_SIZE),
        VIRGL_CMD_BLIT_S0_MASK(0xf), 0, 0,
        destination, 0, destinationFormat, to.x, to.y, 0, to.width, to.height, 1,
        source, 0, sourceFormat, sourceX, sourceY, 0, to.width, to.height, 1,
    };

    memcpy(out, blit, sizeof(blit));
    return sizeof(blit) / 4;
}

IOReturn MacVirtIOGPU::presentResource(MacVirtIOGPUResource *resource, const IOAccelDeviceRegion *region)
{
    int32_t originX = region->bounds.x, originY = region->bounds.y;
    virtio_gpu_resource_flush flush = { { VIRTIO_GPU_CMD_RESOURCE_FLUSH } };
    uint32_t count = region->num_rects ? region->num_rects : 1;
    IOBufferMemoryDescriptor *commands = gpu_->commandBuffer(count * (VIRGL_CMD_BLIT_SIZE + 1) * 4);
    uint32_t *dwords, used = 0;
    virtio_gpu_rect dirty = {};
    IOReturn ret;

    if (!commands)
        return kIOReturnNoMemory;
    dwords = static_cast<uint32_t *>(commands->getBytesNoCopy());
    IOLockLock(lock_);
    ret = prepareBlitContext();
    for (uint32_t i = 0; ret == kIOReturnSuccess && i < count; i++) {
        const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
        int32_t left = max((int32_t)rect.x, originX), top = max((int32_t)rect.y, originY);
        int32_t right =
            min((int32_t)rect.x + rect.w, originX + (int32_t)min((uint32_t)region->bounds.w, resource->width));
        int32_t bottom =
            min((int32_t)rect.y + rect.h, originY + (int32_t)min((uint32_t)region->bounds.h, resource->height));
        virtio_gpu_rect r;
        if (!clip(mode(currentMode_), left, top, right - left, bottom - top, &r))
            continue;
        used += appendBlit(dwords + used, screen_->id, kScreenFormat, r, resource->id, resource->format,
                           (uint32_t)((int32_t)r.x - originX), (uint32_t)((int32_t)r.y - originY));
        unite(&dirty, r);
    }
    if (ret == kIOReturnSuccess && used) {
        if (resource->blitContext != blitContext_ && (ret = attachToBlitContext(resource->id)) == kIOReturnSuccess)
            resource->blitContext = blitContext_;
        if (ret == kIOReturnSuccess)
            ret = submitBlits(commands, used);
        if (ret == kIOReturnSuccess) {
            flush.r = dirty;
            flush.resource_id = screen_->id;
            ret = gpu_->post(&flush, sizeof(flush), nullptr, false);
            if (screenClients_)
                unite(&stale_, dirty);
            else
                /* Rectangle by rectangle (dwords 7, 8, 10 and 11 are appendBlit's destination box): the bounding box
                 * would overwrite windows WindowServer has not synchronized yet. */
                for (uint32_t at = 0; at < used; at += VIRGL_CMD_BLIT_SIZE + 1)
                    readBack({ dwords[at + 7], dwords[at + 8], dwords[at + 10], dwords[at + 11] });
        }
        gpu_->notify();
    }
    IOLockUnlock(lock_);
    commands->release();
    return ret;
}

/* Overlapping copies within one resource are undefined, so they go through a resource of ours. */
IOReturn MacVirtIOGPU::moveScreen(const IOAccelDeviceRegion *region, const IOAccelBounds &within, int32_t offsetX,
                                  int32_t offsetY)
{
    uint32_t count = region->num_rects ? region->num_rects : 1;
    IOBufferMemoryDescriptor *commands = gpu_->commandBuffer(count * 2 * (VIRGL_CMD_BLIT_SIZE + 1) * 4);
    uint32_t *dwords, used = 0;
    const Mode *m;
    IOReturn ret;

    if (!commands)
        return kIOReturnNoMemory;
    dwords = static_cast<uint32_t *>(commands->getBytesNoCopy());
    IOLockLock(lock_);
    if (!screenClients_) {
        IOLockUnlock(lock_);
        commands->release();
        return kIOReturnNotAttached;
    }
    m = mode(currentMode_);
    ret = prepareBlitContext();
    if (ret == kIOReturnSuccess && !moveResource_) {
        uint32_t id = gpu_->allocateResourceId();
        ret = createTexture(id, kScreenFormat, m->width, m->height) ? attachToBlitContext(id) : kIOReturnError;
        if (ret == kIOReturnSuccess)
            moveResource_ = id;
    }
    /* Every source goes to our resource before any destination is written: one rectangle's destination may be
     * another's source. */
    for (unsigned pass = 0; ret == kIOReturnSuccess && pass < 2; pass++) {
        for (uint32_t i = 0; i < count; i++) {
            const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
            int32_t left = max((int32_t)rect.x + offsetX, (int32_t)within.x);
            int32_t top = max((int32_t)rect.y + offsetY, (int32_t)within.y);
            int32_t right = min((int32_t)rect.x + rect.w + offsetX, (int32_t)within.x + within.w);
            int32_t bottom = min((int32_t)rect.y + rect.h + offsetY, (int32_t)within.y + within.h);
            virtio_gpu_rect from, to;
            if (!clip(m, left - offsetX, top - offsetY, right - left, bottom - top, &from) ||
                !clip(m, (int32_t)from.x + offsetX, (int32_t)from.y + offsetY, (int32_t)from.width,
                      (int32_t)from.height, &to))
                continue;
            from = { (uint32_t)((int32_t)to.x - offsetX), (uint32_t)((int32_t)to.y - offsetY), to.width, to.height };
            if (pass == 0)
                used += appendBlit(dwords + used, moveResource_, kScreenFormat, from, screen_->id, kScreenFormat, from.x,
                                   from.y);
            else
                used += appendBlit(dwords + used, screen_->id, kScreenFormat, to, moveResource_, kScreenFormat, from.x,
                                   from.y);
        }
    }
    if (ret == kIOReturnSuccess && used)
        ret = submitBlits(commands, used);
    gpu_->notify();
    IOLockUnlock(lock_);
    commands->release();
    return ret;
}

/* *readback is made on first use: the caller unreferences it before the memory goes or the size changes. */
IOReturn MacVirtIOGPU::readResource(MacVirtIOGPUResource *resource, IOMemoryDescriptor *memory, uint64_t offset,
                                    uint32_t rowBytes, uint32_t width, uint32_t height, uint32_t *readback)
{
    IOBufferMemoryDescriptor *commands = gpu_->commandBuffer((VIRGL_CMD_BLIT_SIZE + 1) * 4);
    virtio_gpu_transfer_host_3d transfer = { { VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D } };
    virtio_gpu_rect r = { 0, 0, min(width, resource->width), min(height, resource->height) };
    uint64_t fence = 0;
    IOReturn ret;

    if (!commands)
        return kIOReturnNoMemory;
    IOLockLock(lock_);
    ret = prepareBlitContext();
    if (ret == kIOReturnSuccess && !*readback) {
        uint32_t id = gpu_->allocateResourceId();
        if (!createTexture(id, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, width, height))
            ret = kIOReturnError;
        else if ((ret = gpu_->attachBacking(id, memory)) != kIOReturnSuccess ||
                 (ret = attachToBlitContext(id)) != kIOReturnSuccess)
            unrefResource(id);
        else
            *readback = id;
    }
    if (ret == kIOReturnSuccess && resource->blitContext != blitContext_ &&
        (ret = attachToBlitContext(resource->id)) == kIOReturnSuccess)
        resource->blitContext = blitContext_;
    if (ret == kIOReturnSuccess)
        ret = submitBlits(commands, appendBlit(static_cast<uint32_t *>(commands->getBytesNoCopy()), *readback,
                                               VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, r, resource->id, resource->format, 0,
                                               0));
    if (ret == kIOReturnSuccess) {
        transfer.box = { 0, 0, 0, r.width, r.height, 1 };
        transfer.offset = offset;
        transfer.resource_id = *readback;
        transfer.stride = rowBytes;
        ret = gpu_->commandFenced(&transfer, sizeof(transfer), nullptr, &fence, false);
    }
    gpu_->notify();
    IOLockUnlock(lock_);
    commands->release();
    return ret == kIOReturnSuccess ? gpu_->waitFence(fence) : ret;
}

/* With lock_ held: the caller notifies the device. */
IOReturn MacVirtIOGPU::prepareBlitContext()
{
    IOReturn ret = blitContext_ ? kIOReturnSuccess : createBlitContext();

    if (ret == kIOReturnSuccess && screen_->blitContext != blitContext_ &&
        (ret = attachToBlitContext(screen_->id)) == kIOReturnSuccess)
        screen_->blitContext = blitContext_;
    return ret;
}

/* With lock_ held: the caller notifies the device. Not waited for: QEMU drops the result of a submit. */
IOReturn MacVirtIOGPU::submitBlits(IOBufferMemoryDescriptor *commands, uint32_t dwords)
{
    virtio_gpu_cmd_submit submit = { { VIRTIO_GPU_CMD_SUBMIT_3D } };

    submit.hdr.ctx_id = blitContext_;
    submit.size = dwords * 4;
    commands->setLength(submit.size);
    return gpu_->commandFenced(&submit, sizeof(submit), commands, nullptr, false);
}

/* With lock_ held: the caller notifies the device. */
IOReturn MacVirtIOGPU::attachToBlitContext(uint32_t resource)
{
    virtio_gpu_ctx_resource attach = { { VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE } };

    attach.hdr.ctx_id = blitContext_;
    attach.resource_id = resource;
    return gpu_->post(&attach, sizeof(attach), nullptr, false);
}

/* With lock_ held. */
void MacVirtIOGPU::destroyBlitContext()
{
    virtio_gpu_ctrl_hdr destroy = { VIRTIO_GPU_CMD_CTX_DESTROY };

    if (!blitContext_)
        return;
    destroy.ctx_id = blitContext_;
    gpu_->post(&destroy, sizeof(destroy));
    blitContext_ = 0;
}

/* With lock_ held. */
IOReturn MacVirtIOGPU::createBlitContext()
{
    virtio_gpu_ctx_create create = { { VIRTIO_GPU_CMD_CTX_CREATE } };
    IOReturn ret;

    create.hdr.ctx_id = gpu_->allocateContextId();
    create.nlen = (uint32_t)strlcpy(create.debug_name, "MacVirtIOGPU", sizeof(create.debug_name));
    ret = command(&create, sizeof(create));
    if (ret == kIOReturnSuccess)
        blitContext_ = create.hdr.ctx_id;
    return ret;
}

/* Null for a host mode the host has not filled yet. */
const MacVirtIOGPU::Mode *MacVirtIOGPU::mode(IODisplayModeID id) const
{
    return id >= 1 && (unsigned)id <= modeCount_ && modes_[id - 1].width ? &modes_[id - 1] : nullptr;
}

/* Runs in the work loop gate. The agent hears of a new size only after the connect change: IOGraphicsLib's switch to
 * the default mode would undo one it asked for earlier. */
void MacVirtIOGPU::displayChanged(IOInterruptEventSource *source, int count)
{
    if (!(gpu_->collectEvents() & VIRTIO_GPU_EVENT_DISPLAY))
        return;
    queryEDID();
    if (queryDisplay()) {
        IOLockLock(lock_);
        if (connectInterrupt_.proc) {
            connectState_ = kConnectSignalled;
            connectInterrupt_.proc(connectInterrupt_.target, connectInterrupt_.ref);
        }
        IOLockUnlock(lock_);
    }
    if (connectState_ == kConnectDone)
        messageClients(kIOMessageServicePropertyChange);
}

void MacVirtIOGPU::refresh(IOTimerEventSource *timer)
{
    const Mode *m;

    IOLockLock(lock_);
    m = mode(currentMode_);
    readBackStale();
    if (!screenClients_ && (!updateClients_ || softwareCursor_))
        updateHost({ 0, 0, m->width, m->height });
    gpu_->notify();
    scheduleRefresh();
    IOLockUnlock(lock_);
}

/* With lock_ held. */
void MacVirtIOGPU::scheduleRefresh()
{
    if (powerState_ == kUsablePowerState && (screenClients_ || !updateClients_ || softwareCursor_))
        timer_->setTimeoutMS(kRefreshMS);
}

IOReturn MacVirtIOGPU::enableController()
{
    IOPMPowerState powerStates[kUsablePowerState + 1] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, 0, 0, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, IOPMDeviceUsable, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    const Mode *m = mode(currentMode_);
    bool ok;

    IOLockLock(lock_);
    cursorResource_ = gpu_->allocateResourceId();
    ok = createScreen(m) &&
         createResource(cursorResource_, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM, kCursorSize, kCursorSize, cursor_);
    IOLockUnlock(lock_);
    if (!ok)
        return kIOReturnError;

    timer_ = IOTimerEventSource::timerEventSource(
        this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &MacVirtIOGPU::refresh));
    displayEventSource_ = IOInterruptEventSource::interruptEventSource(
        this, OSMemberFunctionCast(IOInterruptEventSource::Action, this, &MacVirtIOGPU::displayChanged));
    if (!timer_ || !displayEventSource_ || getWorkLoop()->addEventSource(timer_) != kIOReturnSuccess ||
        getWorkLoop()->addEventSource(displayEventSource_) != kIOReturnSuccess)
        return kIOReturnNoResources;
    gpu_->setDisplayEventSource(displayEventSource_);
    timer_->setTimeoutMS(kRefreshMS);

    registerPowerDriver(this, powerStates, kUsablePowerState + 1);
    temporaryPowerClampOn();
    /* A floor, not the state: Usable would keep the display from ever sleeping. */
    changePowerStateTo(kDozePowerState);
    return kIOReturnSuccess;
}

bool MacVirtIOGPU::isConsoleDevice()
{
    return true;
}

/* Sub-ranges let IOFramebuffer's kernel mapping reuse vram_'s address: a second mapping of this RAM would take a pv
 * entry per page, which the kernel cannot refill in time. */
IODeviceMemory *MacVirtIOGPU::getApertureRange(IOPixelAperture aperture)
{
    const Mode *m = mode(currentMode_);

    if (aperture != kIOFBSystemAperture)
        return nullptr;
    return (IODeviceMemory *)IOSubMemoryDescriptor::withSubRange(vram_, 0, m->width * m->height * 4,
                                                                  kIODirectionInOut);
}

IODeviceMemory *MacVirtIOGPU::getVRAMRange()
{
    return (IODeviceMemory *)IOSubMemoryDescriptor::withSubRange(vram_, 0, vram_->getLength(), kIODirectionInOut);
}

const char *MacVirtIOGPU::getPixelFormats()
{
    return IO32BitDirectPixels "\0";
}

/* During a connect change the host mode on screen is left out, or WindowServer would switch back to it after
 * IOGraphicsLib's switch to the default. */
bool MacVirtIOGPU::hostModeListed(IODisplayModeID id) const
{
    return id == defaultMode_ || (id == currentMode_ && connectState_ == kConnectDone);
}

IOItemCount MacVirtIOGPU::getDisplayModeCount()
{
    return kStandardModeCount + hostModeListed(kHostMode) + hostModeListed(kHostMode + 1);
}

IOReturn MacVirtIOGPU::getDisplayModes(IODisplayModeID *modes)
{
    unsigned count = kStandardModeCount;

    for (unsigned i = 0; i < kStandardModeCount; i++)
        modes[i] = (IODisplayModeID)(i + 1);
    for (IODisplayModeID id = kHostMode; id <= kHostMode + 1; id++) {
        if (hostModeListed(id))
            modes[count++] = id;
    }
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::getInformationForDisplayMode(IODisplayModeID id, IODisplayModeInformation *info)
{
    const Mode *m = mode(id);

    if (!m || !info)
        return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->nominalWidth = m->width;
    info->nominalHeight = m->height;
    IOLockLock(lock_);
    info->refreshRate = refreshRate_;
    IOLockUnlock(lock_);
    info->maxDepthIndex = 0;
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag;
    return kIOReturnSuccess;
}

/* VESA CVT with reduced blanking, but the pixel clock gives the host's refresh: CVT's 250 kHz rounding repeated a host
 * frame every 25 s. Without a timing WindowServer updates the screen only every 125 ms. */
IOReturn MacVirtIOGPU::getTimingInfoForDisplayMode(IODisplayModeID id, IOTimingInformation *info)
{
    IODetailedTimingInformationV2 *timing = &info->detailedInfo.v2;
    const Mode *m = mode(id);
    uint64_t frameNanoseconds, linePicoseconds, blankLines;
    IOFixed1616 refreshRate;
    uint32_t syncLines;

    if (!m)
        return kIOReturnBadArgument;
    if (!(m->height % 3) && m->height * 4 / 3 == m->width)
        syncLines = 4;
    else if (!(m->height % 9) && m->height * 16 / 9 == m->width)
        syncLines = 5;
    else if (!(m->height % 10) && m->height * 16 / 10 == m->width)
        syncLines = 6;
    else if ((!(m->height % 4) && m->height * 5 / 4 == m->width) || (!(m->height % 9) && m->height * 15 / 9 == m->width))
        syncLines = 7;
    else
        syncLines = 10;
    IOLockLock(lock_);
    refreshRate = refreshRate_;
    IOLockUnlock(lock_);
    frameNanoseconds = (1000000000ULL << 16) / refreshRate;
    linePicoseconds = (frameNanoseconds - 460000) * 1000 / m->height;
    blankLines = max(460000000 / linePicoseconds + 1, 3ULL + syncLines + 6);
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags = kIODetailedTimingValid;
    timing->pixelClock = ((m->width + 160ULL) * (m->height + blankLines) * refreshRate + 0x8000) >> 16;
    timing->minPixelClock = timing->pixelClock;
    timing->maxPixelClock = timing->pixelClock;
    timing->horizontalActive = m->width;
    timing->horizontalBlanking = 160;
    timing->horizontalSyncOffset = 48;
    timing->horizontalSyncPulseWidth = 32;
    timing->horizontalSyncConfig = kIOSyncPositivePolarity;
    timing->verticalActive = m->height;
    timing->verticalBlanking = (UInt32)blankLines;
    timing->verticalSyncOffset = 3;
    timing->verticalSyncPulseWidth = syncLines;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::connectFlags(IOIndex connection, IODisplayModeID id, IOOptionBits *flags)
{
    *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (id == defaultMode_ ? kDisplayModeDefaultFlag : 0);
    return kIOReturnSuccess;
}

UInt64 MacVirtIOGPU::getPixelFormatsForDisplayMode(IODisplayModeID mode, IOIndex depth)
{
    return 0;
}

IOReturn MacVirtIOGPU::getPixelInformation(IODisplayModeID id, IOIndex depth, IOPixelAperture aperture,
                                           IOPixelInformation *info)
{
    const Mode *m = mode(id);

    if (!m || !info || depth != 0 || aperture != kIOFBSystemAperture)
        return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->bytesPerRow = m->width * 4;
    info->bitsPerPixel = 32;
    info->pixelType = kIORGBDirectPixels;
    info->componentCount = 3;
    info->bitsPerComponent = 8;
    info->componentMasks[0] = 0x00FF0000;
    info->componentMasks[1] = 0x0000FF00;
    info->componentMasks[2] = 0x000000FF;
    strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
    info->activeWidth = m->width;
    info->activeHeight = m->height;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::getCurrentDisplayMode(IODisplayModeID *id, IOIndex *depth)
{
    if (id)
        *id = currentMode_;
    if (depth)
        *depth = 0;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::setDisplayMode(IODisplayModeID id, IOIndex depth)
{
    const Mode *m = mode(id);
    bool ok;

    if (!m || depth != 0)
        return kIOReturnBadArgument;
    if (id == currentMode_)
        return kIOReturnSuccess;

    IOLockLock(lock_);
    setScanout(0, 0, 0);
    if (moveResource_) {
        unrefResource(moveResource_);
        moveResource_ = 0;
    }
    bzero(vram_->getBytesNoCopy(), m->width * m->height * 4);
    ok = createScreen(m);
    if (ok) {
        currentMode_ = id;
        generation_++;
        stale_ = {};
    }
    IOLockUnlock(lock_);
    return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn MacVirtIOGPU::getStartupDisplayMode(IODisplayModeID *id, IOIndex *depth)
{
    return getCurrentDisplayMode(id, depth);
}

IOReturn MacVirtIOGPU::setStartupDisplayMode(IODisplayModeID id, IOIndex depth)
{
    return mode(id) && depth == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOItemCount MacVirtIOGPU::getConnectionCount()
{
    return 1;
}

/* The power events follow IONDRVFramebuffer's order: only DidWake gives IOFramebuffer back the screen it took at
 * system sleep. */
IOReturn MacVirtIOGPU::setAttribute(IOSelect attribute, uintptr_t value)
{
    virtio_gpu_resource_flush flush = { { VIRTIO_GPU_CMD_RESOURCE_FLUSH } };
    unsigned long previous = powerState_;
    const Mode *m;

    if (attribute == kIOCapturedAttribute && !value && connectState_ == kConnectProbed) {
        /* WindowServer releases the capture at the end of the configuration that follows the connect change, once it
         * has the new mode list. */
        connectState_ = kConnectDone;
        messageClients(kIOMessageServicePropertyChange);
    }
    if (attribute != kIOPowerAttribute)
        return super::setAttribute(attribute, value);
    if (value == previous)
        return kIOReturnSuccess;
    if (previous == kUsablePowerState)
        handleEvent(kIOFBNotifyWillPowerOff);
    else if (value == kUsablePowerState)
        handleEvent(kIOFBNotifyWillPowerOn);
    if (value == kSleepPowerState)
        handleEvent(kIOFBNotifyWillSleep, (void *)true);

    IOLockLock(lock_);
    m = mode(currentMode_);
    powerState_ = value;
    if (value != kUsablePowerState) {
        timer_->cancelTimeout();
        setScanout(0, 0, 0);
    } else {
        setScanout(screen_->id, m->width, m->height);
        flush.r = { 0, 0, m->width, m->height };
        flush.resource_id = screen_->id;
        command(&flush, sizeof(flush));
        scheduleRefresh();
    }
    IOLockUnlock(lock_);

    if (previous == kSleepPowerState)
        handleEvent(kIOFBNotifyDidWake, (void *)true);
    if (previous == kUsablePowerState)
        handleEvent(kIOFBNotifyDidPowerOff);
    else if (value == kUsablePowerState)
        handleEvent(kIOFBNotifyDidPowerOn);
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::getAttribute(IOSelect attribute, uintptr_t *value)
{
    if (attribute == kIOHardwareCursorAttribute) {
        if (value)
            *value = 1;
        return kIOReturnSuccess;
    }
    return super::getAttribute(attribute, value);
}

IOReturn MacVirtIOGPU::getAttributeForConnection(IOIndex connection, IOSelect attribute, uintptr_t *value)
{
    switch (attribute) {
    case kConnectionEnable:
        if (value)
            *value = 1;
        return kIOReturnSuccess;
    case kConnectionFlags:
        if (value)
            *value = 0;
        return kIOReturnSuccess;
    case kConnectionChanged:
        if (connectState_ == kConnectSignalled)
            connectState_ = kConnectProbed;
        return kIOReturnSuccess;
    case kConnectionSupportsHLDDCSense:
        return hasDDCConnect(connection) ? kIOReturnSuccess : kIOReturnUnsupported;
    case kConnectionSupportsAppleSense:
    case kConnectionSupportsLLDDCSense:
    case kConnectionDisplayParameterCount:
    case kConnectionDisplayParameters:
    case kConnectionPower:
    case kConnectionPostWake:
        return kIOReturnUnsupported;
    default:
        return super::getAttributeForConnection(connection, attribute, value);
    }
}

IOReturn MacVirtIOGPU::setAttributeForConnection(IOIndex connection, IOSelect attribute, uintptr_t value)
{
    if (attribute == kConnectionFlags || attribute == kConnectionProbe)
        return kIOReturnSuccess;
    return super::setAttributeForConnection(connection, attribute, value);
}

bool MacVirtIOGPU::hasDDCConnect(IOIndex connection)
{
    return edid_.size != 0;
}

IOReturn MacVirtIOGPU::getDDCBlock(IOIndex connection, UInt32 blockNumber, IOSelect blockType, IOOptionBits options,
                                   UInt8 *data, IOByteCount *length)
{
    const uint32_t blockBytes = 128;
    IOReturn ret = kIOReturnUnsupported;

    IOLockLock(lock_);
    if (blockType == kIODDCBlockTypeEDID && blockNumber && *length >= blockBytes &&
        blockNumber <= edid_.size / blockBytes) {
        memcpy(data, edid_.edid + (blockNumber - 1) * blockBytes, blockBytes);
        *length = blockBytes;
        ret = kIOReturnSuccess;
    }
    IOLockUnlock(lock_);
    return ret;
}

IOReturn MacVirtIOGPU::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                                void **interruptRef)
{
    if (type != kIOFBConnectInterruptType)
        return super::registerForInterruptType(type, proc, target, ref, interruptRef);
    IOLockLock(lock_);
    connectInterrupt_ = { proc, target, ref };
    IOLockUnlock(lock_);
    *interruptRef = &connectInterrupt_;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::setCursorImage(void *image)
{
    IOHardwareCursorDescriptor descriptor;
    IOHardwareCursorInfo info;
    virtio_gpu_transfer_to_host_2d transfer = { { VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D } };
    bool hardware, wasSoftware;

    bzero(&descriptor, sizeof(descriptor));
    descriptor.majorVersion = kHardwareCursorDescriptorMajorVersion;
    descriptor.minorVersion = kHardwareCursorDescriptorMinorVersion;
    descriptor.width = kCursorSize;
    descriptor.height = kCursorSize;
    descriptor.bitDepth = 32;
    descriptor.supportedSpecialEncodings = kInvertingEncodedPixel;
    descriptor.specialEncodings[kInvertingEncoding] = 0xFF000000;
    bzero(&info, sizeof(info));
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = static_cast<UInt8 *>(cursor_->getBytesNoCopy());

    bzero(info.hardwareCursorData, kCursorSize * kCursorSize * 4);
    hardware = convertCursorImage(image, &descriptor, &info) && info.cursorWidth && info.cursorHeight;
    /* IOFramebuffer draws a refused cursor into VRAM, and no GA client reports those writes. */
    IOLockLock(lock_);
    wasSoftware = softwareCursor_;
    softwareCursor_ = !hardware;
    if (softwareCursor_ && !wasSoftware)
        scheduleRefresh();
    IOLockUnlock(lock_);
    if (softwareCursor_ != wasSoftware)
        MACGL_DEBUG("%s cursor", softwareCursor_ ? "software" : "hardware");
    if (!hardware) {
        /* Hide the host's cursor where it is, or it shows beside the software one: moving a relative pointer warps
         * the host's. */
        if (cursorVisible_)
            setCursorState(cursorX_, cursorY_, false);
        return kIOReturnUnsupported;
    }
    if (info.cursorWidth < kCursorSize) {
        uint32_t *pixels = reinterpret_cast<uint32_t *>(info.hardwareCursorData);
        for (uint32_t y = info.cursorHeight; y-- > 0;) {
            memmove(pixels + y * kCursorSize, pixels + y * info.cursorWidth, info.cursorWidth * 4);
            bzero(pixels + y * kCursorSize + info.cursorWidth, (kCursorSize - info.cursorWidth) * 4);
        }
    }
    hotX_ = info.cursorHotSpotX;
    hotY_ = info.cursorHotSpotY;

    transfer.r = { 0, 0, kCursorSize, kCursorSize };
    transfer.resource_id = cursorResource_;
    command(&transfer, sizeof(transfer));
    cursorDirty_ = true;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPU::setCursorState(SInt32 x, SInt32 y, bool visible)
{
    bool update = cursorDirty_ || visible != cursorVisible_;
    virtio_gpu_update_cursor cursor = { { update ? VIRTIO_GPU_CMD_UPDATE_CURSOR : VIRTIO_GPU_CMD_MOVE_CURSOR } };

    MACGL_DEBUG("cursor %d,%d visible %d update %d", (int)x, (int)y, visible, update);
    if (update || visible) {
        /* The image's corner and the hotspot go apart, since QEMU adds them. A negative corner wraps and QEMU reads
         * it back as an int: clamping would move the hotspot. */
        cursor.pos.x = (uint32_t)x;
        cursor.pos.y = (uint32_t)y;
        cursor.resource_id = visible ? cursorResource_ : 0;
        cursor.hot_x = hotX_;
        cursor.hot_y = hotY_;
        gpu_->cursor(&cursor, sizeof(cursor));
    }
    cursorX_ = x;
    cursorY_ = y;
    cursorVisible_ = visible;
    cursorDirty_ = false;
    return kIOReturnSuccess;
}
