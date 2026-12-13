#include "MacVirtIOGPUSurface.h"

#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>

#include "Debug.h"
#include "MacVirtIOGPU.h"
#include "MacVirtIOGPUAccelerator.h"
#include "MacVirtIOGPUClient.h"

#define super IOUserClient
OSDefineMetaClassAndStructors(MacVirtIOGPUSurface, IOUserClient)

static const size_t kMaxRegionSize = 4096;
static const uint32_t kAllowedModeBits = kIOAccelSurfaceModeColorDepthBits | kIOAccelSurfaceModeWindowedBit |
                                         kIOAccelSurfaceModeBeamSync | 0x0c00;
/* CGLSetPBuffer adds the pbuffer's target (0x100000 1D or 2D, 0x200000 rectangle, 0x300000 cube map) and its maximum
 * mipmap level (0xf0000). */
static const uint32_t kPBufferModeBits = 0x3f0000;

const IOExternalMethodDispatch MacVirtIOGPUSurface::methods_[kIOAccelNumSurfaceMethods] = {
    { (IOExternalMethodAction)&lockOptions, 1, 0, 0, kIOUCVariableStructureSize },
    { (IOExternalMethodAction)&unlockOptions, 1, 0, 0, 0 },
    { (IOExternalMethodAction)&getState, 0, 0, 1, 0 },
    { (IOExternalMethodAction)&lockOptions, 1, 0, 0, kIOUCVariableStructureSize },
    { (IOExternalMethodAction)&unlockOptions, 1, 0, 0, 0 },
    { (IOExternalMethodAction)&read, 0, kIOUCVariableStructureSize, 0, 0 },
    { (IOExternalMethodAction)&setShapeBacking, 4, kIOUCVariableStructureSize, 0, 0 },
    { (IOExternalMethodAction)&setIDMode, 2, 0, 0, 0 },
    { (IOExternalMethodAction)&setScale, 1, kIOUCVariableStructureSize, 0, 0 },
    { (IOExternalMethodAction)&setShape, 2, kIOUCVariableStructureSize, 0, 0 },
    { (IOExternalMethodAction)&flush, 2, 0, 0, 0 },
    { (IOExternalMethodAction)&queryLock, 0, 0, 0, 0 },
    { (IOExternalMethodAction)&lock, 0, 0, 0, kIOUCVariableStructureSize },
    { (IOExternalMethodAction)&unlock, 0, 0, 0, 0 },
    { (IOExternalMethodAction)&lock, 0, 0, 0, kIOUCVariableStructureSize },
    { (IOExternalMethodAction)&unlock, 0, 0, 0, 0 },
    { (IOExternalMethodAction)&control, 2, 0, 1, 0 },
    { (IOExternalMethodAction)&setShapeBackingAndLength, 5, kIOUCVariableStructureSize, 0, 0 },
};

static unsigned lockKind(uint32_t selector)
{
    switch (selector) {
    case kIOAccelSurfaceReadLockOptions:
    case kIOAccelSurfaceReadUnlockOptions:
    case kIOAccelSurfaceReadLock:
    case kIOAccelSurfaceReadUnlock:
        return 1;
    default:
        return 2;
    }
}

bool MacVirtIOGPUSurface::initWithTask(task_t task, void *securityID, UInt32 type)
{
    if (!super::initWithTask(task, securityID, type))
        return false;
    task_ = task;
    lock_ = IOLockAlloc();
    return lock_ != nullptr;
}

bool MacVirtIOGPUSurface::start(IOService *provider)
{
    accelerator_ = OSDynamicCast(MacVirtIOGPUAccelerator, provider);
    if (!accelerator_ || !super::start(provider))
        return false;
    pbuffer_ = !accelerator_->framebuffer()->isCompositor(task_);
    accelerator_->addSurface(this);
    return true;
}

void MacVirtIOGPUSurface::free()
{
    releaseBacking();
    OSSafeReleaseNULL(region_);
    releaseImage();
    OSSafeReleaseNULL(resource_);
    if (lock_)
        IOLockFree(lock_);
    super::free();
}

IOReturn MacVirtIOGPUSurface::clientClose()
{
    if (accelerator_)
        accelerator_->removeSurface(this);
    setResource(nullptr, false);
    IOLockLock(lock_);
    releaseBacking();
    OSSafeReleaseNULL(region_);
    releaseImage();
    IOLockUnlock(lock_);
    terminate();
    return kIOReturnSuccess;
}

bool MacVirtIOGPUSurface::mayPublish(task_t task, bool compositor)
{
    bool ok;

    if (pbuffer_)
        return task == task_;
    IOLockLock(lock_);
    ok = compositor || !publisher_ || publisher_ == task;
    if (ok && !compositor)
        publisher_ = task;
    IOLockUnlock(lock_);
    return ok;
}

bool MacVirtIOGPUSurface::mayRead(task_t task, bool compositor)
{
    bool ok;

    if (pbuffer_)
        return task == task_;
    IOLockLock(lock_);
    ok = compositor || (publisher_ && publisher_ == task);
    IOLockUnlock(lock_);
    return ok;
}

/* An application queries its window's texture before publishing one, so anyone may query while nobody publishes. */
bool MacVirtIOGPUSurface::mayQuery(task_t task, bool compositor)
{
    bool ok;

    if (pbuffer_)
        return task == task_;
    IOLockLock(lock_);
    ok = compositor || !publisher_ || publisher_ == task;
    IOLockUnlock(lock_);
    return ok;
}

void MacVirtIOGPUSurface::forgetPublisher(task_t task)
{
    MacVirtIOGPUResource *resource = nullptr;

    IOLockLock(lock_);
    if (publisher_ == task) {
        publisher_ = nullptr;
        resource = resource_;
        resource_ = nullptr;
        releaseImage();
    }
    IOLockUnlock(lock_);
    OSSafeReleaseNULL(resource);
}

IOReturn MacVirtIOGPUSurface::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    IOReturn ret;

    if (selector >= kIOAccelNumSurfaceMethods)
        return kIOReturnBadArgument;
    IOLockLock(lock_);
    ret = super::externalMethod(selector, args, const_cast<IOExternalMethodDispatch *>(&methods_[selector]), this,
                                nullptr);
    IOLockUnlock(lock_);
    MACGL_DEBUG("surface %u selector %u scalar0 0x%llx: 0x%x", id_, selector,
                args->scalarInputCount ? args->scalarInput[0] : 0ULL, ret);
    return ret;
}

void MacVirtIOGPUSurface::setResource(MacVirtIOGPUResource *resource, bool compositor)
{
    MacVirtIOGPUResource *old;

    if (resource)
        resource->retain();
    IOLockLock(lock_);
    old = resource_;
    resource_ = resource;
    if (resource != old)
        imported_ = false;
    screenFrame_ = resource && compositor && !clientBacking_;
    IOLockUnlock(lock_);
    OSSafeReleaseNULL(old);
}

MacVirtIOGPUResource *MacVirtIOGPUSurface::copyResource()
{
    MacVirtIOGPUResource *resource;

    IOLockLock(lock_);
    resource = resource_;
    if (resource)
        resource->retain();
    IOLockUnlock(lock_);
    return resource;
}

MacVirtIOGPUResource *MacVirtIOGPUSurface::importResource(uint32_t id)
{
    MacVirtIOGPUResource *resource = nullptr;

    IOLockLock(lock_);
    if (resource_ && resource_->id == id) {
        resource = resource_;
        resource->retain();
        imported_ = true;
    }
    IOLockUnlock(lock_);
    return resource;
}

bool MacVirtIOGPUSurface::showsResource()
{
    bool shows;

    IOLockLock(lock_);
    shows = imported_ || !clientBacking_;
    IOLockUnlock(lock_);
    return shows;
}

void MacVirtIOGPUSurface::region(macgl_region *out)
{
    bzero(out, sizeof(*out));
    IOLockLock(lock_);
    if (region_) {
        const IOAccelDeviceRegion *region = static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy());
        out->bounds = { region->bounds.x, region->bounds.y, region->bounds.w, region->bounds.h };
        out->flags = clientBacking_ ? 0 : MACGL_REGION_FRAMEBUFFER;
        if (region->num_rects <= MACGL_MAX_RECTS) {
            out->count = region->num_rects;
            for (UInt32 i = 0; i < region->num_rects; i++)
                out->rects[i] = { region->rect[i].x, region->rect[i].y, region->rect[i].w, region->rect[i].h };
        }
    }
    IOLockUnlock(lock_);
}

IOReturn MacVirtIOGPUSurface::size(IOAccelSize *size)
{
    IOReturn ret = kIOReturnNotReady;

    IOLockLock(lock_);
    *size = {};
    if (region_) {
        *size = size_;
        ret = kIOReturnSuccess;
    }
    IOLockUnlock(lock_);
    return ret;
}

/* Sizes must fit the SInt16 fields they end up in, and the products in validImage must not overflow. */
static const uint32_t kMaxImageSide = 8192;
static const size_t kMaxImageBytes = 256 * 1024 * 1024;

bool validImage(size_t rowBytes, uint32_t width, uint32_t height)
{
    return width && height && width <= kMaxImageSide && height <= kMaxImageSide && rowBytes >= (size_t)width * 4 &&
           rowBytes <= kMaxImageBytes / height;
}

IOMemoryDescriptor *prepareClientMemory(task_t task, mach_vm_address_t address, size_t length, IODirection direction)
{
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, length, direction, task);

    if (memory && memory->prepare() != kIOReturnSuccess)
        OSSafeReleaseNULL(memory);
    return memory;
}

IOReturn MacVirtIOGPUSurface::writeImage(task_t task, bool compositor, mach_vm_address_t pixels, size_t rowBytes,
                                         uint32_t width, uint32_t height)
{
    size_t imageRowBytes = (size_t)width * 4;
    IOMemoryDescriptor *client;
    IOReturn ret = kIOReturnSuccess;

    if (!validImage(rowBytes, width, height))
        return kIOReturnBadArgument;
    if (!mayPublish(task, compositor)) {
        macglDenied("writing a surface");
        return kIOReturnNotPrivileged;
    }
    client = prepareClientMemory(task, pixels, rowBytes * height, kIODirectionOut);
    if (!client)
        return kIOReturnVMError;

    IOLockLock(lock_);
    if (clientBacking_) {
        if (region_ && prepareBacking()) {
            uint8_t *backing =
                reinterpret_cast<uint8_t *>(kernelMap_->getVirtualAddress()) + (clientBacking_ & PAGE_MASK);
            uint32_t rows = min(height, (uint32_t)size_.h);
            size_t bytes = (size_t)min(width, (uint32_t)size_.w) * bytesPerPixel_;
            for (uint32_t y = 0; y < rows; y++)
                client->readBytes(y * rowBytes, backing + y * rowBytes_, bytes);
        } else {
            ret = kIOReturnNotReady;
        }
    } else {
        if (!image_ || image_->getCapacity() < imageRowBytes * height) {
            releaseImage();
            if (accelerator_->chargeWired(imageRowBytes * height, compositor)) {
                image_ = IOBufferMemoryDescriptor::withCapacity(imageRowBytes * height, kIODirectionInOut);
                if (!image_)
                    accelerator_->refundWired(imageRowBytes * height);
            }
        }
        if (image_) {
            uint8_t *image = static_cast<uint8_t *>(image_->getBytesNoCopy());
            for (uint32_t y = 0; y < height; y++)
                client->readBytes(y * rowBytes, image + y * imageRowBytes, imageRowBytes);
            imageSize_.w = (SInt16)width;
            imageSize_.h = (SInt16)height;
        } else {
            ret = kIOReturnNoMemory;
        }
    }
    IOLockUnlock(lock_);

    client->complete();
    client->release();
    return ret;
}

IOReturn MacVirtIOGPUSurface::readImage(task_t task, bool compositor, mach_vm_address_t pixels, size_t rowBytes,
                                        uint32_t width, uint32_t height)
{
    IOMemoryDescriptor *client;
    const uint8_t *source = nullptr;
    size_t sourceRowBytes = 0;
    uint32_t rows = 0, bytes = 0;
    IOReturn ret = kIOReturnSuccess;

    if (!validImage(rowBytes, width, height))
        return kIOReturnBadArgument;
    if (!mayRead(task, compositor)) {
        macglDenied("reading a surface");
        return kIOReturnNotPrivileged;
    }
    client = prepareClientMemory(task, pixels, rowBytes * height, kIODirectionIn);
    if (!client)
        return kIOReturnVMError;

    IOLockLock(lock_);
    if (image_) {
        source = static_cast<const uint8_t *>(image_->getBytesNoCopy());
        sourceRowBytes = (size_t)imageSize_.w * 4;
        rows = min(height, (uint32_t)imageSize_.h);
        bytes = min(width, (uint32_t)imageSize_.w) * 4;
    } else if (region_ && prepareBacking()) {
        source = reinterpret_cast<const uint8_t *>(kernelMap_->getVirtualAddress()) + (clientBacking_ & PAGE_MASK);
        sourceRowBytes = rowBytes_;
        rows = min(height, (uint32_t)size_.h);
        bytes = min(width, (uint32_t)size_.w) * bytesPerPixel_;
    } else {
        ret = kIOReturnNotReady;
    }
    for (uint32_t y = 0; y < rows; y++)
        client->writeBytes(y * rowBytes, source + y * sourceRowBytes, bytes);
    IOLockUnlock(lock_);

    client->complete();
    client->release();
    return ret;
}

IOReturn MacVirtIOGPUSurface::copyScreen(const IOAccelDeviceRegion *region, int32_t deltaX, int32_t deltaY)
{
    IOReturn ret = kIOReturnNotAttached;

    IOLockLock(lock_);
    if (region_ && !clientBacking_) {
        const IOAccelBounds &bounds = static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy())->bounds;
        ret = accelerator_->framebuffer()->moveScreen(region, bounds, bounds.x + deltaX - region->bounds.x,
                                                      bounds.y + deltaY - region->bounds.y);
    }
    if (ret == kIOReturnNotAttached)
        ret = copyScreenToBacking(region, deltaX, deltaY);
    IOLockUnlock(lock_);
    return ret;
}

/* With lock_ held. */
IOReturn MacVirtIOGPUSurface::copyScreenToBacking(const IOAccelDeviceRegion *region, int32_t deltaX, int32_t deltaY)
{
    uint8_t *pixels;

    if (!region_ || !prepareBacking())
        return kIOReturnNotReady;
    pixels = reinterpret_cast<uint8_t *>(kernelMap_->getVirtualAddress()) + (clientBacking_ & PAGE_MASK);
    accelerator_->framebuffer()->readBackScreen(
        { region->bounds.x, region->bounds.y, region->bounds.w, region->bounds.h });
    for (UInt32 i = 0; i < (region->num_rects ? region->num_rects : 1); i++) {
        const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
        int64_t x = (int64_t)rect.x - region->bounds.x + deltaX, y = (int64_t)rect.y - region->bounds.y + deltaY;
        int64_t left = max(x, 0), top = max(y, 0);
        int64_t right = min(x + rect.w, size_.w), bottom = min(y + rect.h, size_.h);
        if (right <= left || bottom <= top)
            continue;
        accelerator_->framebuffer()->copyScreen(
            pixels + (size_t)top * rowBytes_ + (size_t)left * bytesPerPixel_, rowBytes_,
            { (int32_t)(rect.x + left - x), (int32_t)(rect.y + top - y), (int32_t)(right - left),
              (int32_t)(bottom - top) });
    }
    backingWritten_ = true;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::copySurface(MacVirtIOGPUSurface *source, const IOAccelDeviceRegion *region, int32_t deltaX,
                                          int32_t deltaY)
{
    MacVirtIOGPUResource *resource = source->copyResource();
    uint32_t count = region->num_rects ? region->num_rects : 1;
    /* A region without rectangles stands for its bounds, which take a rectangle here. */
    size_t size = sizeof(IOAccelDeviceRegion) + count * sizeof(IOAccelBounds);
    IOAccelDeviceRegion *onScreen = resource ? static_cast<IOAccelDeviceRegion *>(IOMalloc(size)) : nullptr;
    IOBufferMemoryDescriptor *pixels;
    IOReturn ret = kIOReturnUnsupported;

    IOLockLock(lock_);
    if (onScreen && region_ && !clientBacking_) {
        const IOAccelBounds &within = static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy())->bounds;
        int64_t x = (int64_t)within.x + deltaX - region->bounds.x, y = (int64_t)within.y + deltaY - region->bounds.y;
        onScreen->num_rects = 0;
        onScreen->bounds = { (SInt16)x, (SInt16)y, (SInt16)resource->width, (SInt16)resource->height };
        for (uint32_t i = 0; i < count; i++) {
            const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
            int64_t left = max(rect.x + x, (int64_t)within.x), top = max(rect.y + y, (int64_t)within.y);
            int64_t right = min(rect.x + rect.w + x, (int64_t)within.x + within.w);
            int64_t bottom = min(rect.y + rect.h + y, (int64_t)within.y + within.h);
            if (right > left && bottom > top)
                onScreen->rect[onScreen->num_rects++] = { (SInt16)left, (SInt16)top, (SInt16)(right - left),
                                                          (SInt16)(bottom - top) };
        }
        ret = onScreen->num_rects ? accelerator_->framebuffer()->presentResource(resource, onScreen) : kIOReturnSuccess;
    }
    IOLockUnlock(lock_);
    if (onScreen)
        IOFree(onScreen, size);
    OSSafeReleaseNULL(resource);
    if (ret != kIOReturnUnsupported)
        return ret;

    pixels = source->copyPixels(region->bounds);
    if (!pixels)
        return kIOReturnNoMemory;
    IOLockLock(lock_);
    ret = writePixels(static_cast<const uint8_t *>(pixels->getBytesNoCopy()), (size_t)region->bounds.w * 4, region,
                      deltaX, deltaY);
    IOLockUnlock(lock_);
    pixels->release();
    return ret;
}

IOBufferMemoryDescriptor *MacVirtIOGPUSurface::copyPixels(const IOAccelBounds &bounds)
{
    size_t rowBytes = (size_t)bounds.w * 4;
    IOBufferMemoryDescriptor *pixels;

    if (!validImage(rowBytes, (uint32_t)max(bounds.w, 0), (uint32_t)max(bounds.h, 0)))
        return nullptr;
    pixels = IOBufferMemoryDescriptor::withCapacity(rowBytes * (size_t)bounds.h, kIODirectionNone);
    if (!pixels)
        return nullptr;
    bzero(pixels->getBytesNoCopy(), pixels->getLength());
    IOLockLock(lock_);
    if (region_ && prepareBacking() && showInBacking() == kIOReturnSuccess) {
        const uint8_t *backing =
            reinterpret_cast<const uint8_t *>(kernelMap_->getVirtualAddress()) + (clientBacking_ & PAGE_MASK);
        int32_t left = max((int32_t)bounds.x, 0), top = max((int32_t)bounds.y, 0);
        int32_t right = min(bounds.x + bounds.w, (int32_t)size_.w), bottom = min(bounds.y + bounds.h, (int32_t)size_.h);
        uint8_t *out = static_cast<uint8_t *>(pixels->getBytesNoCopy());
        for (int32_t y = top; y < bottom && right > left; y++)
            memcpy(out + (size_t)(y - bounds.y) * rowBytes + (size_t)(left - bounds.x) * 4,
                   backing + (size_t)y * rowBytes_ + (size_t)left * bytesPerPixel_, (size_t)(right - left) * 4);
    }
    IOLockUnlock(lock_);
    return pixels;
}

/* With lock_ held. */
IOReturn MacVirtIOGPUSurface::writePixels(const uint8_t *pixels, size_t rowBytes, const IOAccelDeviceRegion *region,
                                          int32_t deltaX, int32_t deltaY)
{
    const IOAccelBounds *within;
    uint8_t *backing = nullptr;

    if (!region_)
        return kIOReturnNotReady;
    within = &static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy())->bounds;
    if (clientBacking_) {
        if (!prepareBacking())
            return kIOReturnNoMemory;
        backing = reinterpret_cast<uint8_t *>(kernelMap_->getVirtualAddress()) + (clientBacking_ & PAGE_MASK);
        backingWritten_ = true;
    }
    for (UInt32 i = 0; i < (region->num_rects ? region->num_rects : 1); i++) {
        const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
        int64_t x = (int64_t)rect.x - region->bounds.x + deltaX, y = (int64_t)rect.y - region->bounds.y + deltaY;
        int64_t left = max(x, 0), top = max(y, 0);
        int64_t right = min(x + rect.w, (int64_t)size_.w), bottom = min(y + rect.h, (int64_t)size_.h);
        const uint8_t *from;
        /* pixels holds the region's bounds only, rowBytes apart. */
        if (rect.x < region->bounds.x || rect.y < region->bounds.y ||
            rect.x + rect.w > region->bounds.x + region->bounds.w ||
            rect.y + rect.h > region->bounds.y + region->bounds.h || right <= left || bottom <= top)
            continue;
        from = pixels + (size_t)(rect.y - region->bounds.y + top - y) * rowBytes +
               (size_t)(rect.x - region->bounds.x + left - x) * 4;
        if (!backing) {
            accelerator_->framebuffer()->blit(from, (uint32_t)rowBytes,
                                              { (SInt16)(within->x + left), (SInt16)(within->y + top),
                                                (SInt16)(right - left), (SInt16)(bottom - top) });
            continue;
        }
        for (int64_t row = top; row < bottom; row++, from += rowBytes)
            memcpy(backing + (size_t)row * rowBytes_ + (size_t)left * bytesPerPixel_, from, (size_t)(right - left) * 4);
    }
    return kIOReturnSuccess;
}

/* With lock_ held. */
IOReturn MacVirtIOGPUSurface::showInBacking()
{
    if (!(resource_ && (imported_ || !clientBacking_)) && !image_)
        return kIOReturnSuccess;
    if (!prepareBacking())
        return kIOReturnNoMemory;
    if (resource_)
        return accelerator_->framebuffer()->readResource(resource_, backing_, clientBacking_ & PAGE_MASK, rowBytes_,
                                                         (uint32_t)size_.w, (uint32_t)size_.h, &readback_);
    for (int32_t y = 0; y < min(imageSize_.h, size_.h); y++)
        memcpy(reinterpret_cast<uint8_t *>(kernelMap_->getVirtualAddress()) + (size_t)y * rowBytes_,
               static_cast<const uint8_t *>(image_->getBytesNoCopy()) + (size_t)y * (size_t)imageSize_.w * 4,
               (size_t)min(imageSize_.w, size_.w) * 4);
    return kIOReturnSuccess;
}

void MacVirtIOGPUSurface::presentImage()
{
    const IOAccelDeviceRegion *region = static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy());
    int32_t originX = region->bounds.x;
    int32_t originY = region->bounds.y;
    const uint8_t *image = static_cast<const uint8_t *>(image_->getBytesNoCopy());
    size_t imageRowBytes = (size_t)imageSize_.w * 4;

    for (UInt32 i = 0; i < (region->num_rects ? region->num_rects : 1); i++) {
        const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
        int32_t left = max((int32_t)rect.x, originX);
        int32_t top = max((int32_t)rect.y, originY);
        int32_t right = min((int32_t)rect.x + rect.w, originX + imageSize_.w);
        int32_t bottom = min((int32_t)rect.y + rect.h, originY + imageSize_.h);
        IOAccelBounds visible = { (SInt16)left, (SInt16)top, (SInt16)(right - left), (SInt16)(bottom - top) };

        if (right <= left || bottom <= top)
            continue;
        accelerator_->framebuffer()->blit(image + (size_t)(top - originY) * imageRowBytes + (size_t)(left - originX) * 4,
                                          (uint32_t)imageRowBytes, visible);
    }
}

void MacVirtIOGPUSurface::releaseImage()
{
    if (!image_)
        return;
    accelerator_->refundWired(image_->getCapacity());
    OSSafeReleaseNULL(image_);
}

/* Before the backing goes: the host must no longer write into it. False while it may, after an unref that timed out. */
bool MacVirtIOGPUSurface::releaseReadback()
{
    if (readback_ && accelerator_->framebuffer()->unrefResource(readback_) == kIOReturnSuccess)
        readback_ = 0;
    return !readback_;
}

void MacVirtIOGPUSurface::releaseBacking()
{
    bool dropped = releaseReadback();

    OSSafeReleaseNULL(taskMap_);
    OSSafeReleaseNULL(kernelMap_);
    if (backing_ && !dropped) {
        /* The host keeps the pages attached and may still write them: leaking the backing is the safe way out. */
        IOLog("MacVirtIOGPU: surface %u backing leaked, its readback unref failed\n", id_);
        readback_ = 0;
    } else if (backing_) {
        if (clientBacking_)
            backing_->complete();
        backing_->release();
    }
    backing_ = nullptr;
}

bool MacVirtIOGPUSurface::prepareBacking()
{
    size_t needed = (size_t)rowBytes_ * (size_t)size_.h;

    /* A pbuffer's pixels are its GL texture: a backing would be wired memory outside the accelerator's budget. */
    if (pbuffer_)
        return false;
    if (clientBacking_) {
        if (backing_)
            return true;
        mach_vm_address_t start = trunc_page_64(clientBacking_);
        mach_vm_size_t length = round_page_64(clientBacking_ + clientLength_) - start;
        backing_ = IOMemoryDescriptor::withAddressRange(start, length, kIODirectionInOut, task_);
        if (!backing_ || backing_->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(backing_);
            return false;
        }
        kernelMap_ = backing_->map();
        if (!kernelMap_)
            releaseBacking();
        return kernelMap_ != nullptr;
    }

    if (backing_ && backing_->getLength() >= needed)
        return true;
    releaseBacking();
    backing_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
                                                           needed ? needed : PAGE_SIZE, PAGE_SIZE);
    if (!backing_)
        return false;
    kernelMap_ = backing_->map();
    taskMap_ = backing_->createMappingInTask(task_, 0, kIOMapAnywhere);
    if (!kernelMap_ || !taskMap_) {
        releaseBacking();
        return false;
    }
    bzero((void *)kernelMap_->getVirtualAddress(), backing_->getLength());
    return true;
}

IOReturn MacVirtIOGPUSurface::lockSurface(unsigned kind, IOAccelSurfaceInformation *info, uint32_t *infoSize)
{
    if (!info || *infoSize < sizeof(*info))
        return kIOReturnBadArgument;
    if (pbuffer_)
        return kIOReturnUnsupported;
    if (!id_ || !region_)
        return kIOReturnNotReady;
    if (locks_ & kind)
        return kIOReturnCannotLock;
    if (!prepareBacking())
        return kIOReturnNoMemory;
    if (kind == kLockRead) {
        IOReturn ret = showInBacking();
        if (ret != kIOReturnSuccess)
            return ret;
    }
    locks_ |= kind;
    if (kind == kLockWrite)
        backingWritten_ = true;

    bzero(info, sizeof(*info));
    info->address[0] = clientBacking_ ? clientBacking_ : taskMap_->getAddress();
    info->rowBytes = rowBytes_;
    info->width = (UInt32)size_.w;
    info->height = (UInt32)size_.h;
    info->pixelFormat = pixelFormat_;
    info->colorTemperature[0] = 0x1cccc;
    *infoSize = sizeof(*info);
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::shape(IOOptionBits options, uint32_t framebuffer, mach_vm_address_t backing,
                                    size_t rowBytes, size_t length, const IOAccelDeviceRegion *region,
                                    size_t regionSize)
{
    size_t minRowBytes;

    if (!region || regionSize < sizeof(*region) || regionSize > kMaxRegionSize ||
        regionSize < IOACCEL_SIZEOF_DEVICE_REGION(region))
        return kIOReturnBadArgument;
    if (!id_)
        return kIOReturnNotReady;
    if (pbuffer_ && backing)
        return kIOReturnUnsupported;
    /* The screen drawable is for the shape it was drawn for: WindowServer flushes before the next shape to show it, and
     * skips that flush for an update it must not show, such as a transition's window capture. */
    if (screenFrame_) {
        OSSafeReleaseNULL(resource_);
        screenFrame_ = false;
    }
    MACGL_DEBUG("surface %u shape %d,%d %dx%d rects %u options 0x%x backing 0x%llx", id_, region->bounds.x,
                region->bounds.y, region->bounds.w, region->bounds.h, (unsigned)region->num_rects, (unsigned)options,
                (unsigned long long)backing);
    if (region->bounds.w <= 0 || region->bounds.h <= 0) {
        OSSafeReleaseNULL(region_);
        return kIOReturnSuccess;
    }

    minRowBytes = (size_t)region->bounds.w * bytesPerPixel_;
    if (backing) {
        if ((ssize_t)rowBytes <= 0)
            rowBytes = minRowBytes;
        if (rowBytes < minRowBytes)
            return kIOReturnOverrun;
        if (!length)
            length = rowBytes * (size_t)region->bounds.h;
        if (length < rowBytes * (size_t)region->bounds.h)
            return kIOReturnOverrun;
    } else {
        rowBytes = minRowBytes;
        length = 0;
    }
    if (rowBytes > kMaxImageBytes / (size_t)region->bounds.h || length > kMaxImageBytes)
        return kIOReturnNoSpace;
    if (backing != clientBacking_ || length != clientLength_)
        releaseBacking();
    if (backing)
        releaseImage();

    OSSafeReleaseNULL(region_);
    region_ = OSData::withBytes(region, (unsigned)regionSize);
    if (!region_)
        return kIOReturnNoMemory;
    if (region->bounds.w != size_.w || region->bounds.h != size_.h)
        releaseReadback();
    clientBacking_ = backing;
    clientLength_ = length;
    rowBytes_ = (uint32_t)rowBytes;
    size_.w = region->bounds.w;
    size_.h = region->bounds.h;
    framebuffer_ = framebuffer;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::lockOptions(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return self->lockSurface(lockKind(args->selector), static_cast<IOAccelSurfaceInformation *>(args->structureOutput),
                             &args->structureOutputSize);
}

IOReturn MacVirtIOGPUSurface::lock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return lockOptions(self, nullptr, args);
}

IOReturn MacVirtIOGPUSurface::unlockOptions(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    self->locks_ &= ~lockKind(args->selector);
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::unlock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return unlockOptions(self, nullptr, args);
}

IOReturn MacVirtIOGPUSurface::getState(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    args->scalarOutput[0] = kIOAccelSurfaceStateNone;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::read(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return kIOReturnUnsupported;
}

IOReturn MacVirtIOGPUSurface::setShapeBacking(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return self->shape((IOOptionBits)args->scalarInput[0], (uint32_t)args->scalarInput[1], args->scalarInput[2],
                       (size_t)args->scalarInput[3], 0, static_cast<const IOAccelDeviceRegion *>(args->structureInput),
                       args->structureInputSize);
}

IOReturn MacVirtIOGPUSurface::setShapeBackingAndLength(MacVirtIOGPUSurface *self, void *,
                                                       IOExternalMethodArguments *args)
{
    return self->shape((IOOptionBits)args->scalarInput[0], (uint32_t)args->scalarInput[1], args->scalarInput[2],
                       (size_t)args->scalarInput[3], (size_t)args->scalarInput[4],
                       static_cast<const IOAccelDeviceRegion *>(args->structureInput), args->structureInputSize);
}

IOReturn MacVirtIOGPUSurface::setShape(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return self->shape((IOOptionBits)args->scalarInput[0], (uint32_t)args->scalarInput[1], 0, 0, 0,
                       static_cast<const IOAccelDeviceRegion *>(args->structureInput), args->structureInputSize);
}

IOReturn MacVirtIOGPUSurface::setIDMode(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    uint32_t id = (uint32_t)args->scalarInput[0];
    uint32_t mode = (uint32_t)args->scalarInput[1];
    uint32_t depth = mode & kIOAccelSurfaceModeColorDepthBits;

    if ((mode & ~(kAllowedModeBits | (self->pbuffer_ ? kPBufferModeBits : 0))) ||
        !(mode & kIOAccelSurfaceModeWindowedBit))
        return kIOReturnUnsupported;
    /* Float pbuffers come as RGBAFloat64 (0xc) or RGBAFloat128 (0xd), depths the SDK leaves out: their color is the
     * engine's texture, never this surface's memory. */
    if (depth != kIOAccelSurfaceModeColorDepth8888 && depth != kIOAccelSurfaceModeColorDepthBGRA32 &&
        !(self->pbuffer_ && (depth == 0xc || depth == 0xd)))
        return kIOReturnUnsupported;
    IOReturn ret = self->accelerator_->claimSurfaceID(self, id);
    if (ret != kIOReturnSuccess)
        return ret;
    self->bytesPerPixel_ = 4;
    self->pixelFormat_ = kIOAccelSurfaceModeColorDepth8888;
    self->setProperty("CGSSurfaceID", id, 32);
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::setScale(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    const IOAccelSurfaceScaling *scaling = static_cast<const IOAccelSurfaceScaling *>(args->structureInput);

    if (!scaling || args->structureInputSize < sizeof(*scaling))
        return kIOReturnBadArgument;
    if (scaling->buffer.w != scaling->source.w || scaling->buffer.h != scaling->source.h)
        return kIOReturnUnsupported;
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::flush(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    uint32_t framebufferMask = (uint32_t)args->scalarInput[0];

    if (!self->id_ || !self->region_)
        return kIOReturnNotReady;
    if (self->pbuffer_ || !(framebufferMask & (1u << self->framebuffer_)))
        return kIOReturnSuccess;
    return self->blitToFramebuffer();
}

/* A surface with its own backing is a window in window coordinates, which WindowServer composites itself. */
IOReturn MacVirtIOGPUSurface::blitToFramebuffer()
{
    const IOAccelDeviceRegion *region = static_cast<const IOAccelDeviceRegion *>(region_->getBytesNoCopy());
    const uint8_t *pixels;

    if (clientBacking_)
        return kIOReturnSuccess;
    if (resource_)
        return accelerator_->framebuffer()->presentResource(resource_, region);
    if (image_) {
        presentImage();
        return kIOReturnSuccess;
    }
    if (!backingWritten_)
        return kIOReturnSuccess;
    backingWritten_ = false;
    if (!prepareBacking())
        return kIOReturnNoMemory;
    pixels = reinterpret_cast<const uint8_t *>(kernelMap_->getVirtualAddress());
    for (UInt32 i = 0; i < (region->num_rects ? region->num_rects : 1); i++) {
        const IOAccelBounds &rect = region->num_rects ? region->rect[i] : region->bounds;
        if (rect.x < region->bounds.x || rect.y < region->bounds.y ||
            rect.x + rect.w > region->bounds.x + region->bounds.w ||
            rect.y + rect.h > region->bounds.y + region->bounds.h)
            continue;
        size_t offset = (size_t)(rect.y - region->bounds.y) * rowBytes_ +
                        (size_t)(rect.x - region->bounds.x) * bytesPerPixel_;
        accelerator_->framebuffer()->blit(pixels + offset, rowBytes_, rect);
    }
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::queryLock(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    return self->locks_ ? kIOReturnCannotLock : kIOReturnSuccess;
}

IOReturn MacVirtIOGPUSurface::control(MacVirtIOGPUSurface *self, void *, IOExternalMethodArguments *args)
{
    switch (args->scalarInput[0]) {
    case 1:
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    case 4:
    case 5:
    case 0x10:
    case 0x11:
        args->scalarOutput[0] = 1;
        return kIOReturnSuccess;
    case 0x12:
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    default:
        return kIOReturnBadArgument;
    }
}
