#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>

#include "../MacVirtIOGPUSurfaceCache.h"

/* IOSurface.kext's functions for accelerators keep these C++ symbols from 10.6 to 10.13. They are virtual, but nothing
 * subclasses these classes, so calling them by symbol is the same. Release both with their own release(), which takes
 * IOSurface's locks. */
class IOSurfaceDeviceCache;
typedef void (*IOSurfaceDeviceCacheControl)(void *key, IOSurfaceDeviceCache *cache, unsigned int op,
                                            unsigned long long, unsigned long long);
class IOSurfaceDeviceCache {
public:
    void setControlFunc(void *refcon, IOSurfaceDeviceCacheControl control);
    void release();
};
class IOSurface {
public:
    IOSurfaceDeviceCache *deviceCacheForAccelerator(void *key, unsigned int index, unsigned int id);
    unsigned int setCurrentDeviceCache(IOSurfaceDeviceCache *cache);
    void release();
};
class IOSurfaceRoot {
public:
    IOSurface *lookupSurface(unsigned int id, task_t task);
};

/* One per IOSurface the host drew: our accelerator has a single device cache on it, so the newest drawing of any
 * client replaces the last. */
class MacVirtIOGPUIOSurfaceRecord : public OSObject {
    OSDeclareDefaultStructors(MacVirtIOGPUIOSurfaceRecord)

public:
    static MacVirtIOGPUIOSurfaceRecord *make()
    {
        MacVirtIOGPUIOSurfaceRecord *record = new MacVirtIOGPUIOSurfaceRecord;

        if (record && !record->init())
            OSSafeReleaseNULL(record);
        return record;
    }

    void free() override
    {
        if (surface) {
            cache->release();
            surface->release();
        }
        OSSafeReleaseNULL(resource);
        OSObject::free();
    }

    IOSurface *surface = nullptr;
    IOSurfaceDeviceCache *cache = nullptr;
    OSObject *resource = nullptr; // under the plugin's lock
    MacGLReadBack readBack = {};
    bool drawn = false; // the resource is newer than the IOSurface's memory; under the plugin's lock
};

OSDefineMetaClassAndStructors(MacVirtIOGPUIOSurfaceRecord, OSObject)

class MacVirtIOGPUIOSurface : public IOService {
    OSDeclareDefaultStructors(MacVirtIOGPUIOSurface)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    static IOReturn drawn(void *cache, task_t task, uint32_t surface, OSObject *resource,
                          const MacGLReadBack *readBack);
    static void resourceGone(void *cache, OSObject *resource);
    static void control(void *key, IOSurfaceDeviceCache *cache, unsigned int op, unsigned long long,
                        unsigned long long);
    MacVirtIOGPUIOSurfaceRecord *find(IOSurfaceDeviceCache *cache);
    IOReturn readBack(MacVirtIOGPUIOSurfaceRecord *record);

    IOService *root_ = nullptr;
    MacGLSurfaceCacheHost host_ = {};
    IOLock *lock_ = nullptr;
    OSArray *records_ = nullptr; // under lock_
};

OSDefineMetaClassAndStructors(MacVirtIOGPUIOSurface, IOService)

bool MacVirtIOGPUIOSurface::start(IOService *provider)
{
    MacGLSurfaceCache table = { this, drawn, resourceGone };
    OSDictionary *matching = serviceMatching("IOSurfaceRoot");

    if (!IOService::start(provider))
        return false;
    root_ = matching ? waitForMatchingService(matching, 10ULL * kSecondScale) : nullptr;
    OSSafeReleaseNULL(matching);
    lock_ = IOLockAlloc();
    records_ = OSArray::withCapacity(16);
    if (!root_ || !lock_ || !records_ ||
        provider->callPlatformFunction(MACGL_SURFACE_CACHE_FUNCTION, false, &table, this, &host_, nullptr) !=
            kIOReturnSuccess) {
        IOService::stop(provider);
        return false;
    }
    return true;
}

void MacVirtIOGPUIOSurface::stop(IOService *provider)
{
    provider->callPlatformFunction(MACGL_SURFACE_CACHE_FUNCTION, false, nullptr, this, nullptr, nullptr);
    IOLockLock(lock_);
    for (unsigned i = 0; i < records_->getCount(); i++)
        readBack(static_cast<MacVirtIOGPUIOSurfaceRecord *>(records_->getObject(i)));
    records_->flushCollection();
    IOLockUnlock(lock_);
    IOService::stop(provider);
}

void MacVirtIOGPUIOSurface::free()
{
    OSSafeReleaseNULL(records_);
    OSSafeReleaseNULL(root_);
    if (lock_)
        IOLockFree(lock_);
    IOService::free();
}

/* Under lock_. */
MacVirtIOGPUIOSurfaceRecord *MacVirtIOGPUIOSurface::find(IOSurfaceDeviceCache *cache)
{
    for (unsigned i = 0; i < records_->getCount(); i++) {
        MacVirtIOGPUIOSurfaceRecord *record = static_cast<MacVirtIOGPUIOSurfaceRecord *>(records_->getObject(i));
        if (record->cache == cache)
            return record;
    }
    return nullptr;
}

/* Under lock_, which keeps the resource. Only what IOSurface's memory does not hold yet: a CPU write after the last
 * page-off is newer. */
IOReturn MacVirtIOGPUIOSurface::readBack(MacVirtIOGPUIOSurfaceRecord *record)
{
    if (!record->drawn)
        return kIOReturnSuccess;
    record->drawn = false;
    return host_.readBack(host_.host, record->resource, &record->readBack);
}

/* Index 1, not 0: IOSurface pages off a cache whose index or id differs from the locker's, and a CPU lock is (0, 0). */
IOReturn MacVirtIOGPUIOSurface::drawn(void *self_, task_t task, uint32_t id, OSObject *resource,
                                      const MacGLReadBack *readBack)
{
    MacVirtIOGPUIOSurface *self = static_cast<MacVirtIOGPUIOSurface *>(self_);
    IOSurface *surface = reinterpret_cast<IOSurfaceRoot *>(self->root_)->lookupSurface(id, task);
    IOSurfaceDeviceCache *cache;
    MacVirtIOGPUIOSurfaceRecord *record;
    OSObject *previous = nullptr;

    if (!surface)
        return kIOReturnNotFound;
    cache = surface->deviceCacheForAccelerator(self, 1, 0);
    if (!cache) {
        surface->release();
        return kIOReturnNoMemory;
    }
    cache->setControlFunc(self, control);
    IOLockLock(self->lock_);
    record = self->find(cache);
    if (!record && (record = MacVirtIOGPUIOSurfaceRecord::make())) {
        record->surface = surface;
        record->cache = cache;
        surface = nullptr;
        cache = nullptr;
        self->records_->setObject(record);
        record->release();
    }
    if (record) {
        resource->retain();
        previous = record->resource;
        record->resource = resource;
        record->readBack = *readBack;
        record->drawn = true;
        record->retain();
    }
    IOLockUnlock(self->lock_);
    if (cache)
        cache->release();
    OSSafeReleaseNULL(previous);
    if (record) {
        /* The seed changes here, so consumers copy the surface again. */
        record->surface->setCurrentDeviceCache(record->cache);
        record->release();
    }
    if (surface)
        surface->release();
    return record ? kIOReturnSuccess : kIOReturnNoMemory;
}

void MacVirtIOGPUIOSurface::resourceGone(void *self_, OSObject *resource)
{
    MacVirtIOGPUIOSurface *self = static_cast<MacVirtIOGPUIOSurface *>(self_);

    IOLockLock(self->lock_);
    for (unsigned i = self->records_->getCount(); i-- > 0;) {
        MacVirtIOGPUIOSurfaceRecord *record = static_cast<MacVirtIOGPUIOSurfaceRecord *>(self->records_->getObject(i));
        if (record->resource != resource)
            continue;
        self->readBack(record);
        self->records_->removeObject(i);
    }
    IOLockUnlock(self->lock_);
}

/* 0 (page off) and 3 (accelRelease, which hands back the reference IOSurface took on the cache for us) come with
 * IOSurface's locks dropped. Others come with them held, 4 (the cache's free) even under lock_: only 0 may take lock_. */
void MacVirtIOGPUIOSurface::control(void *key, IOSurfaceDeviceCache *cache, unsigned int op, unsigned long long,
                                    unsigned long long)
{
    MacVirtIOGPUIOSurface *self = static_cast<MacVirtIOGPUIOSurface *>(key);
    MacVirtIOGPUIOSurfaceRecord *record;

    if (op == 3)
        cache->release();
    if (op != 0)
        return;
    IOLockLock(self->lock_);
    record = self->find(cache);
    if (record)
        self->readBack(record);
    IOLockUnlock(self->lock_);
}
