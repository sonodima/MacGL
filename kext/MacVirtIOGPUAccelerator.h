#ifndef MAC_VIRTIO_GPU_ACCELERATOR_H
#define MAC_VIRTIO_GPU_ACCELERATOR_H

#include <IOKit/graphics/IOAccelerator.h>

#include "MacVirtIOGPUSurfaceCache.h"
#include "VirtIOGPU.h"

class MacVirtIOGPU;
class MacVirtIOGPUResource;
class MacVirtIOGPUSurface;

/* Lock order: a GL client's or a surface's lock may be held when taking lock_, never the other way round. Code that
 * asks surfaces something takes a retained snapshot of surfaces_ and asks them without lock_. */
class MacVirtIOGPUAccelerator : public IOAccelerator {
    OSDeclareDefaultStructors(MacVirtIOGPUAccelerator)

public:
    static MacVirtIOGPUAccelerator *withGPU(VirtIOGPU *gpu);
    bool start(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler) override;

    VirtIOGPU *gpu() const { return gpu_; }
    MacVirtIOGPU *framebuffer() const { return framebuffer_; }
    void addSurface(MacVirtIOGPUSurface *surface);
    void removeSurface(MacVirtIOGPUSurface *surface);
    MacVirtIOGPUSurface *findSurface(uint32_t id);
    IOReturn claimSurfaceID(MacVirtIOGPUSurface *surface, uint32_t id);
    void forgetResource(uint32_t resource);
    MacVirtIOGPUResource *importPublished(uint32_t resource);
    void forgetPublisher(task_t task);
    bool chargeWired(uint64_t bytes, bool compositor);
    void refundWired(uint64_t bytes);
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOReturn surfaceDrawn(task_t task, uint32_t surface, MacVirtIOGPUResource *resource,
                          const MacGLReadBack *readBack);
    void surfaceResourceGone(MacVirtIOGPUResource *resource);

private:
    OSArray *snapshotSurfaces();
    void publishVideoMemory();
    static bool serializeStatistics(void *target, void *, OSSerialize *serializer);
    static IOReturn readBack(void *host, OSObject *resource, const MacGLReadBack *readBack);
    IOService *copySurfaceCache(MacGLSurfaceCache *cache);

    VirtIOGPU *gpu_ = nullptr;
    MacVirtIOGPU *framebuffer_ = nullptr;
    OSArray *surfaces_ = nullptr;
    IOLock *lock_ = nullptr;
    uint64_t wiredBudget_ = 0;
    uint64_t applicationBudget_ = 0;
    uint64_t wiredBytes_ = 0;
    uint64_t videoMemory_ = 0;
    IOService *surfaceCachePlugin_ = nullptr; // under lock_
    MacGLSurfaceCache surfaceCache_ = {};
};

#endif
