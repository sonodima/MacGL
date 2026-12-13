#ifndef MAC_VIRTIO_GPU_CLIENT_H
#define MAC_VIRTIO_GPU_CLIENT_H

#include <IOKit/IOUserClient.h>

#include "VirtIOGPU.h"

class MacVirtIOGPUAccelerator;
class MacVirtIOGPUSurface;

/* Physical ranges would give the client a device-pager mapping it can keep past the free, and IOMultiMemoryDescriptor
 * has no doMap up to 10.10. */
class MacVirtIOGPUChunkedMemory : public IOGeneralMemoryDescriptor {
    OSDeclareDefaultStructors(MacVirtIOGPUChunkedMemory)

public:
    static MacVirtIOGPUChunkedMemory *withSize(uint64_t size);
    void free() override;

private:
    OSArray *chunks_ = nullptr;
};

/* The host drops the resource with the last reference: its client's list, a surface publishing it or an import. The
 * client that made it guards fence and backing with its lock_. */
class MacVirtIOGPUResource : public OSObject {
    OSDeclareDefaultStructors(MacVirtIOGPUResource)

public:
    static MacVirtIOGPUResource *withID(MacVirtIOGPUAccelerator *accelerator, uint32_t id, uint64_t size);
    void free() override;

    uint32_t id = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t size = 0;
    uint64_t fence = 0;
    uint32_t blitContext = 0; // under the framebuffer's lock
    IOMemoryDescriptor *backing = nullptr;
    bool clientBacking = false;

private:
    MacVirtIOGPUAccelerator *accelerator_ = nullptr;
};

class MacVirtIOGPUClient : public IOUserClient {
    OSDeclareDefaultStructors(MacVirtIOGPUClient)

public:
    bool initWithTask(task_t task, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
    static IOReturn getCapset(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn createResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn destroyResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn transfer(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn submit(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn wait(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn surfaceSize(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn surfaceWrite(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn surfaceRead(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn surfaceRegion(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn screenAttach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn screenPresent(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    bool holdsScreen();
    static IOReturn surfaceSetResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn surfaceResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn resourceAttach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn resourceDetach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn screenRead(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn resourceBack(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn iosurfaceDrawn(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args);
    IOReturn copyPixels(IOExternalMethodArguments *args, bool toSurface);
    enum SurfaceAccess { kPublish, kRead, kQuery };
    MacVirtIOGPUSurface *surfaceFor(uint32_t id, SurfaceAccess access, IOReturn *ret);
    static const IOExternalMethodDispatch methods_[];

    IOReturn contextCommand(uint32_t type, uint32_t resource, bool notify = true);
    IOReturn submitCommands(IOExternalMethodArguments *args);
    MacVirtIOGPUResource *find(uint32_t id);
    IOReturn attachBacking(MacVirtIOGPUResource *resource);
    void drop(MacVirtIOGPUResource *resource);
    IOReturn import(MacVirtIOGPUResource *resource);
    void destroyAll();

    task_t task_ = nullptr;
    MacVirtIOGPUAccelerator *accelerator_ = nullptr;
    VirtIOGPU *gpu_ = nullptr;
    IOLock *lock_ = nullptr;
    IOLock *surfaceLock_ = nullptr; // taken before lock_
    uint32_t context_ = 0;
    /* Under lock_, and only while !closed_: destroyAll owns them once it has set closed_. */
    OSArray *resources_ = nullptr;
    OSArray *imports_ = nullptr;
    bool closed_ = false;
    bool screenAttached_ = false;
};

#endif
