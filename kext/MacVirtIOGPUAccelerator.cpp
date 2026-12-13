#include "MacVirtIOGPUAccelerator.h"

#include "Debug.h"
#include "MacVirtIOGPU.h"
#include "MacVirtIOGPUClient.h"
#include "MacVirtIOGPUSurface.h"
#include "macgl_abi.h"
#include "virgl_hw.h"
#include "virtio_gpu.h"

#include <sys/sysctl.h>

OSDefineMetaClassAndStructors(MacVirtIOGPUAccelerator, IOAccelerator)

MacVirtIOGPUAccelerator *MacVirtIOGPUAccelerator::withGPU(VirtIOGPU *gpu)
{
    MacVirtIOGPUAccelerator *accelerator = new MacVirtIOGPUAccelerator;

    if (!accelerator || !accelerator->init()) {
        OSSafeReleaseNULL(accelerator);
        return nullptr;
    }
    accelerator->surfaces_ = OSArray::withCapacity(16);
    accelerator->lock_ = IOLockAlloc();
    if (!accelerator->surfaces_ || !accelerator->lock_) {
        accelerator->release();
        return nullptr;
    }
    gpu->retain();
    accelerator->gpu_ = gpu;
    return accelerator;
}

bool MacVirtIOGPUAccelerator::start(IOService *provider)
{
    framebuffer_ = OSDynamicCast(MacVirtIOGPU, provider);
    if (!framebuffer_ || !IOAccelerator::start(provider))
        return false;
    /* The sandbox lets applications open a user client only under a service whose IOClass names an IOAccelerator
     * subclass. IOKit sets IOClass only on services it matched, and the framebuffer creates this one. */
    const OSSymbol *name = OSSymbol::withCString(getMetaClass()->getClassName());
    if (name) {
        setProperty(kIOClassKey, const_cast<OSSymbol *>(name));
        name->release();
    }
    /* A quarter of physical memory is the most that is safe to wire: with half, 10.6 panicked in TLB shootdowns. */
    uint64_t memory = 0;
    size_t length = sizeof(memory);
    sysctlbyname("hw.memsize", &memory, &length, nullptr, 0);
    wiredBudget_ = memory / 4;
    applicationBudget_ = wiredBudget_ - wiredBudget_ / 8;
    publishVideoMemory();
    /* AppleVA (DVD Player) crashes when an accelerator lacks this key. */
    setProperty("IODVDBundleName", "AppleVADriver");
    /* libGFXShared loads the GL driver this key names, and 10.10's crashes without it. An empty name loads none. */
    setProperty("IOGLBundleName", "");
    return true;
}

void MacVirtIOGPUAccelerator::publishVideoMemory()
{
    union virgl_caps *caps;
    size_t size = sizeof(*caps);
    uint64_t bytes = applicationBudget_;

    if (!gpu_->hasVirgl())
        return;
    caps = static_cast<union virgl_caps *>(IOMalloc(sizeof(*caps)));
    if (!caps)
        return;
    bzero(caps, sizeof(*caps));
    if (gpu_->capset(VIRTIO_GPU_CAPSET_VIRGL2, 0, caps, &size) == kIOReturnSuccess &&
        (caps->v2.capability_bits_v2 & VIRGL_CAP_V2_VIDEO_MEMORY))
        bytes = min(bytes, (uint64_t)caps->v2.max_video_memory << 20);
    IOFree(caps, sizeof(*caps));
    /* 10.6's system_profiler reads it as a signed 32-bit int. */
    framebuffer_->getProvider()->setProperty("VRAM,totalsize", min(bytes, 2047ULL << 20), 64);
    framebuffer_->getProvider()->setProperty(MACGL_VRAM_MB_KEY, bytes >> 20, 32);
    videoMemory_ = bytes;
    if (OSSerializer *statistics = OSSerializer::forTarget(this, serializeStatistics)) {
        setProperty("PerformanceStatistics", statistics);
        statistics->release();
    }
}

bool MacVirtIOGPUAccelerator::serializeStatistics(void *target, void *, OSSerialize *serializer)
{
    MacVirtIOGPUAccelerator *self = static_cast<MacVirtIOGPUAccelerator *>(target);
    OSDictionary *statistics = OSDictionary::withCapacity(2);
    OSNumber *used, *available;
    uint64_t bytes;
    bool ok;

    IOLockLock(self->lock_);
    bytes = min(self->wiredBytes_, self->videoMemory_);
    IOLockUnlock(self->lock_);
    used = OSNumber::withNumber(bytes, 64);
    available = OSNumber::withNumber(self->videoMemory_ - bytes, 64);
    ok = statistics && used && available && statistics->setObject("vramUsedBytes", used) &&
         statistics->setObject("vramFreeBytes", available) && statistics->serialize(serializer);
    OSSafeReleaseNULL(used);
    OSSafeReleaseNULL(available);
    OSSafeReleaseNULL(statistics);
    return ok;
}

void MacVirtIOGPUAccelerator::free()
{
    OSSafeReleaseNULL(surfaceCachePlugin_);
    OSSafeReleaseNULL(gpu_);
    OSSafeReleaseNULL(surfaces_);
    if (lock_)
        IOLockFree(lock_);
    IOAccelerator::free();
}

void MacVirtIOGPUAccelerator::addSurface(MacVirtIOGPUSurface *surface)
{
    IOLockLock(lock_);
    surfaces_->setObject(surface);
    IOLockUnlock(lock_);
}

void MacVirtIOGPUAccelerator::removeSurface(MacVirtIOGPUSurface *surface)
{
    IOLockLock(lock_);
    for (unsigned i = 0; i < surfaces_->getCount(); i++) {
        if (surfaces_->getObject(i) == surface) {
            surfaces_->removeObject(i);
            break;
        }
    }
    IOLockUnlock(lock_);
}

OSArray *MacVirtIOGPUAccelerator::snapshotSurfaces()
{
    OSArray *snapshot;

    IOLockLock(lock_);
    snapshot = OSArray::withArray(surfaces_);
    IOLockUnlock(lock_);
    return snapshot;
}

MacVirtIOGPUSurface *MacVirtIOGPUAccelerator::findSurface(uint32_t id)
{
    MacVirtIOGPUSurface *found = nullptr;

    if (!id)
        return nullptr;
    IOLockLock(lock_);
    for (unsigned i = 0; i < surfaces_->getCount() && !found; i++) {
        MacVirtIOGPUSurface *surface = static_cast<MacVirtIOGPUSurface *>(surfaces_->getObject(i));
        if (surface->surfaceID() == id)
            found = surface;
    }
    if (found)
        found->retain();
    IOLockUnlock(lock_);
    return found;
}

/* Check and publish under one lock, so no surface can shadow another with the same ID.
 * Reads the other surfaces' IDs without their locks: an ID changes only here. */
IOReturn MacVirtIOGPUAccelerator::claimSurfaceID(MacVirtIOGPUSurface *surface, uint32_t id)
{
    IOReturn ret = kIOReturnSuccess;

    if (!id)
        return kIOReturnBadArgument;
    IOLockLock(lock_);
    for (unsigned i = 0; i < surfaces_->getCount(); i++) {
        MacVirtIOGPUSurface *other = static_cast<MacVirtIOGPUSurface *>(surfaces_->getObject(i));
        if (other == surface || other->surfaceID() != id)
            continue;
        if (other->isPBuffer() && !surface->isPBuffer()) {
            other->setSurfaceID(0);
            continue;
        }
        ret = kIOReturnExclusiveAccess;
        break;
    }
    if (ret == kIOReturnSuccess)
        surface->setSurfaceID(id);
    IOLockUnlock(lock_);
    return ret;
}

void MacVirtIOGPUAccelerator::forgetResource(uint32_t resource)
{
    OSArray *surfaces = snapshotSurfaces();

    for (unsigned i = 0; surfaces && i < surfaces->getCount(); i++) {
        MacVirtIOGPUSurface *surface = static_cast<MacVirtIOGPUSurface *>(surfaces->getObject(i));
        MacVirtIOGPUResource *published = surface->copyResource();
        if (published && published->id == resource)
            surface->setResource(nullptr, false);
        OSSafeReleaseNULL(published);
    }
    OSSafeReleaseNULL(surfaces);
}

MacVirtIOGPUResource *MacVirtIOGPUAccelerator::importPublished(uint32_t resource)
{
    OSArray *surfaces = snapshotSurfaces();
    MacVirtIOGPUResource *found = nullptr;

    for (unsigned i = 0; resource && surfaces && i < surfaces->getCount() && !found; i++)
        found = static_cast<MacVirtIOGPUSurface *>(surfaces->getObject(i))->importResource(resource);
    OSSafeReleaseNULL(surfaces);
    return found;
}

void MacVirtIOGPUAccelerator::forgetPublisher(task_t task)
{
    OSArray *surfaces = snapshotSurfaces();

    for (unsigned i = 0; surfaces && i < surfaces->getCount(); i++)
        static_cast<MacVirtIOGPUSurface *>(surfaces->getObject(i))->forgetPublisher(task);
    OSSafeReleaseNULL(surfaces);
}

bool MacVirtIOGPUAccelerator::chargeWired(uint64_t bytes, bool compositor)
{
    bool ok;

    IOLockLock(lock_);
    ok = wiredBytes_ + bytes <= (compositor ? wiredBudget_ : applicationBudget_);
    if (ok)
        wiredBytes_ += bytes;
    IOLockUnlock(lock_);
    return ok;
}

void MacVirtIOGPUAccelerator::refundWired(uint64_t bytes)
{
    IOLockLock(lock_);
    wiredBytes_ -= bytes;
    IOLockUnlock(lock_);
}

/* The IOSurface plugin attaches its table (p1, the plugin in p2) and gets the host's in p3; a NULL table detaches it. */
IOReturn MacVirtIOGPUAccelerator::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3,
                                                       void *p4)
{
    const MacglSurfaceCache *cache = static_cast<const MacglSurfaceCache *>(p1);
    IOService *plugin = static_cast<IOService *>(p2), *old;

    if (!name->isEqualTo(MACGL_SURFACE_CACHE_FUNCTION))
        return IOAccelerator::callPlatformFunction(name, wait, p1, p2, p3, p4);
    if (cache) {
        MacglSurfaceCacheHost *host = static_cast<MacglSurfaceCacheHost *>(p3);
        host->host = this;
        host->readBack = readBack;
        plugin->retain();
    }
    IOLockLock(lock_);
    old = surfaceCachePlugin_;
    surfaceCachePlugin_ = cache ? plugin : nullptr;
    surfaceCache_ = cache ? *cache : MacglSurfaceCache();
    IOLockUnlock(lock_);
    OSSafeReleaseNULL(old);
    return kIOReturnSuccess;
}

IOService *MacVirtIOGPUAccelerator::copySurfaceCache(MacglSurfaceCache *cache)
{
    IOService *plugin;

    IOLockLock(lock_);
    plugin = surfaceCachePlugin_;
    if (plugin)
        plugin->retain();
    *cache = surfaceCache_;
    IOLockUnlock(lock_);
    return plugin;
}

IOReturn MacVirtIOGPUAccelerator::surfaceDrawn(task_t task, uint32_t surface, MacVirtIOGPUResource *resource,
                                               const MacglReadBack *readBack)
{
    MacglSurfaceCache cache;
    IOService *plugin = copySurfaceCache(&cache);
    IOReturn ret;

    if (!plugin)
        return kIOReturnUnsupported;
    ret = cache.drawn(cache.cache, task, surface, resource, readBack);
    plugin->release();
    return ret;
}

void MacVirtIOGPUAccelerator::surfaceResourceGone(MacVirtIOGPUResource *resource)
{
    MacglSurfaceCache cache;
    IOService *plugin = copySurfaceCache(&cache);

    if (!plugin)
        return;
    cache.resourceGone(cache.cache, resource);
    plugin->release();
}

/* Context 0: the transfer runs whichever process locks the IOSurface. It follows the drawing on the control queue. */
IOReturn MacVirtIOGPUAccelerator::readBack(void *host, OSObject *object, const MacglReadBack *readBack)
{
    MacVirtIOGPUAccelerator *self = static_cast<MacVirtIOGPUAccelerator *>(host);
    MacVirtIOGPUResource *resource = OSDynamicCast(MacVirtIOGPUResource, object);
    virtio_gpu_transfer_host_3d transfer = { { VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D } };
    uint64_t fence;
    IOReturn ret;

    if (!resource)
        return kIOReturnBadArgument;
    transfer.box = { 0, 0, 0, readBack->width, readBack->height, 1 };
    transfer.offset = readBack->offset;
    transfer.resource_id = resource->id;
    transfer.stride = readBack->stride;
    ret = self->gpu_->commandFenced(&transfer, sizeof(transfer), nullptr, &fence);
    return ret == kIOReturnSuccess ? self->gpu_->waitFence(fence) : ret;
}

IOReturn MacVirtIOGPUAccelerator::newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler)
{
    IOUserClient *client;

    MACGL_DEBUG("new user client type 0x%x", (unsigned)type);
    if (type == 0) {
        client = new MacVirtIOGPUSurface;
    } else if (type == MACGL_CLIENT_TYPE) {
        client = new MacVirtIOGPUClient;
    } else {
        return kIOReturnUnsupported;
    }
    return macglStartClient(client, this, task, securityID, type, handler);
}
