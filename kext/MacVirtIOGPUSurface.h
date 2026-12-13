#ifndef MAC_VIRTIO_GPU_SURFACE_H
#define MAC_VIRTIO_GPU_SURFACE_H

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>

#include "macgl_abi.h"

class MacVirtIOGPU;
class MacVirtIOGPUAccelerator;
class MacVirtIOGPUResource;

bool validImage(size_t rowBytes, uint32_t width, uint32_t height);
IOMemoryDescriptor *prepareClientMemory(task_t task, mach_vm_address_t address, size_t length, IODirection direction);

class MacVirtIOGPUSurface : public IOUserClient {
    OSDeclareDefaultStructors(MacVirtIOGPUSurface)

public:
    bool initWithTask(task_t task, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

    uint32_t surfaceID() const { return id_; }
    bool isPBuffer() const { return pbuffer_; }
    void setSurfaceID(uint32_t id) { id_ = id; } // by MacVirtIOGPUAccelerator::claimSurfaceID only
    IOReturn size(IOAccelSize *size);
    void region(macgl_region *out);
    void setResource(MacVirtIOGPUResource *resource, bool compositor);
    MacVirtIOGPUResource *copyResource();
    MacVirtIOGPUResource *importResource(uint32_t id); // retained if published here, which counts as imported
    bool showsResource();
    IOReturn writeImage(task_t task, bool compositor, mach_vm_address_t pixels, size_t rowBytes, uint32_t width,
                        uint32_t height);
    IOReturn readImage(task_t task, bool compositor, mach_vm_address_t pixels, size_t rowBytes, uint32_t width,
                       uint32_t height);
    IOReturn copyScreen(const IOAccelDeviceRegion *region, int32_t deltaX, int32_t deltaY);
    IOReturn copySurface(MacVirtIOGPUSurface *source, const IOAccelDeviceRegion *region, int32_t deltaX,
                         int32_t deltaY);

    /* Claims the window for the first GL client that publishes on it, until that client goes away. */
    bool mayPublish(task_t task, bool compositor);
    bool mayRead(task_t task, bool compositor);
    bool mayQuery(task_t task, bool compositor);
    void forgetPublisher(task_t task);

private:
    enum { kLockRead = 1, kLockWrite = 2 };

    static IOReturn lockOptions(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn unlockOptions(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn getState(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn read(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn setShapeBacking(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn setIDMode(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn setScale(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn setShape(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn flush(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn queryLock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn lock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn unlock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn control(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static IOReturn setShapeBackingAndLength(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args);
    static const IOExternalMethodDispatch methods_[kIOAccelNumSurfaceMethods];

    IOReturn shape(IOOptionBits options, uint32_t framebuffer, mach_vm_address_t backing, size_t rowBytes,
                   size_t length, const IOAccelDeviceRegion *region, size_t regionSize);
    IOReturn lockSurface(unsigned kind, IOAccelSurfaceInformation *info, uint32_t *infoSize);
    IOReturn blitToFramebuffer();
    IOReturn copyScreenToBacking(const IOAccelDeviceRegion *region, int32_t deltaX, int32_t deltaY);
    IOReturn showInBacking();
    IOBufferMemoryDescriptor *copyPixels(const IOAccelBounds &bounds);
    IOReturn writePixels(const uint8_t *pixels, size_t rowBytes, const IOAccelDeviceRegion *region, int32_t deltaX,
                         int32_t deltaY);
    bool releaseReadback();
    void presentImage();
    bool prepareBacking();
    void releaseBacking();
    void releaseImage();

    task_t task_ = nullptr;
    task_t publisher_ = nullptr;
    bool pbuffer_ = false;
    IOLock *lock_ = nullptr;
    MacVirtIOGPUAccelerator *accelerator_ = nullptr;
    uint32_t id_ = 0;
    uint32_t pixelFormat_ = 0;
    uint32_t bytesPerPixel_ = 0;
    uint32_t locks_ = 0;
    uint32_t framebuffer_ = 0;
    OSData *region_ = nullptr;
    IOAccelSize size_ = {};
    uint32_t rowBytes_ = 0;

    mach_vm_address_t clientBacking_ = 0;
    size_t clientLength_ = 0;
    IOMemoryDescriptor *backing_ = nullptr;
    IOMemoryMap *kernelMap_ = nullptr;
    IOMemoryMap *taskMap_ = nullptr;
    bool backingWritten_ = false;
    uint32_t readback_ = 0;

    IOBufferMemoryDescriptor *image_ = nullptr;
    IOAccelSize imageSize_ = {};
    MacVirtIOGPUResource *resource_ = nullptr;
    bool imported_ = false;
    bool screenFrame_ = false;
};

#endif
