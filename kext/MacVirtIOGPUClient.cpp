#include "MacVirtIOGPUClient.h"

#include <IOKit/IOLib.h>
#include <sys/proc.h>

#include "Debug.h"
#include "MacVirtIOGPU.h"
#include "MacVirtIOGPUAccelerator.h"
#include "MacVirtIOGPUSurface.h"
#include "macgl_abi.h"
#include "virtio_gpu.h"

#define super IOUserClient
OSDefineMetaClassAndStructors(MacVirtIOGPUClient, IOUserClient)
OSDefineMetaClassAndStructors(MacVirtIOGPUResource, OSObject)
OSDefineMetaClassAndStructors(MacVirtIOGPUChunkedMemory, IOGeneralMemoryDescriptor)

static const size_t kMaxCapsetBytes = 16 * 1024;
static const uint32_t kMaxResourceBytes = 256 * 1024 * 1024;
/* QEMU takes at most this many entries in an ATTACH_BACKING. */
static const uint64_t kMaxBackingEntries = 16384;

const IOExternalMethodDispatch MacVirtIOGPUClient::methods_[MACGL_METHOD_COUNT] = {
    { (IOExternalMethodAction)&getCapset, 2, 0, 0, kIOUCVariableStructureSize },
    { (IOExternalMethodAction)&createResource, 0, sizeof(macgl_resource_create), 0, sizeof(macgl_resource) },
    { (IOExternalMethodAction)&destroyResource, 1, 0, 0, 0 },
    { (IOExternalMethodAction)&transfer, 0, sizeof(macgl_transfer), 0, 0 },
    { (IOExternalMethodAction)&submit, 0, kIOUCVariableStructureSize, 1, 0 },
    { (IOExternalMethodAction)&wait, 3, 0, 0, 0 },
    { (IOExternalMethodAction)&surfaceSize, 1, 0, 2, 0 },
    { (IOExternalMethodAction)&surfaceWrite, 5, 0, 0, 0 },
    { (IOExternalMethodAction)&surfaceRead, 5, 0, 0, 0 },
    { (IOExternalMethodAction)&surfaceRegion, 1, 0, 0, sizeof(macgl_region) },
    { (IOExternalMethodAction)&screenAttach, 0, 0, 5, 0 },
    { (IOExternalMethodAction)&screenPresent, 0, sizeof(macgl_present), 0, 0 },
    { (IOExternalMethodAction)&surfaceSetResource, 2, 0, 1, 0 },
    { (IOExternalMethodAction)&surfaceResource, 1, 0, 4, 0 },
    { (IOExternalMethodAction)&resourceAttach, 1, 0, 0, 0 },
    { (IOExternalMethodAction)&resourceDetach, 1, 0, 0, 0 },
    { (IOExternalMethodAction)&screenRead, 6, 0, 0, 0 },
    { (IOExternalMethodAction)&resourceBack, 3, 0, 0, 0 },
    { (IOExternalMethodAction)&iosurfaceDrawn, 0, sizeof(macgl_iosurface_drawn), 0, 0 },
};

MacVirtIOGPUResource *MacVirtIOGPUResource::withID(MacVirtIOGPUAccelerator *accelerator, uint32_t id, uint64_t size)
{
    MacVirtIOGPUResource *resource = new MacVirtIOGPUResource;

    if (!resource || !resource->init()) {
        OSSafeReleaseNULL(resource);
        return nullptr;
    }
    accelerator->retain();
    resource->accelerator_ = accelerator;
    resource->id = id;
    resource->size = size;
    return resource;
}

void MacVirtIOGPUResource::free()
{
    virtio_gpu_resource_unref unref = { { VIRTIO_GPU_CMD_RESOURCE_UNREF } };

    if (accelerator_) {
        unref.resource_id = id;
        if (accelerator_->gpu()->post(&unref, sizeof(unref), backing) != kIOReturnSuccess && backing) {
            /* The host keeps the pages attached and may still write them: leaking the backing is the safe way out. */
            IOLog("MacVirtIOGPU: resource %u leaked, its unref failed\n", id);
            backing = nullptr;
        }
        if (backing)
            accelerator_->refundWired(size);
        accelerator_->release();
    }
    OSSafeReleaseNULL(backing);
    OSObject::free();
}

static bool containsResource(OSArray *resources, uint32_t id, unsigned *index)
{
    for (*index = 0; *index < resources->getCount(); (*index)++) {
        if (static_cast<MacVirtIOGPUResource *>(resources->getObject(*index))->id == id)
            return true;
    }
    return false;
}

bool MacVirtIOGPUClient::initWithTask(task_t task, void *securityID, UInt32 type)
{
    if (!super::initWithTask(task, securityID, type))
        return false;
    task_ = task;
    return true;
}

bool MacVirtIOGPUClient::start(IOService *provider)
{
    virtio_gpu_ctx_create create = { { VIRTIO_GPU_CMD_CTX_CREATE } };
    virtio_gpu_ctrl_hdr response;

    accelerator_ = OSDynamicCast(MacVirtIOGPUAccelerator, provider);
    if (!accelerator_ || !super::start(provider))
        return false;
    lock_ = IOLockAlloc();
    surfaceLock_ = IOLockAlloc();
    resources_ = OSArray::withCapacity(64);
    imports_ = OSArray::withCapacity(4);
    gpu_ = accelerator_->gpu();
    gpu_->retain();
    if (!lock_ || !surfaceLock_ || !resources_ || !imports_)
        return false;
    if (!gpu_->hasVirgl())
        return true;

    create.hdr.ctx_id = gpu_->allocateContextId();
    proc_selfname(create.debug_name, sizeof(create.debug_name));
    create.nlen = (uint32_t)strlen(create.debug_name);
    if (gpu_->command(&create, sizeof(create), &response, sizeof(response)) != kIOReturnSuccess)
        return false;
    context_ = create.hdr.ctx_id;
    return true;
}

void MacVirtIOGPUClient::stop(IOService *provider)
{
    destroyAll();
    super::stop(provider);
}

void MacVirtIOGPUClient::free()
{
    OSSafeReleaseNULL(resources_);
    OSSafeReleaseNULL(imports_);
    OSSafeReleaseNULL(gpu_);
    if (lock_)
        IOLockFree(lock_);
    if (surfaceLock_)
        IOLockFree(surfaceLock_);
    super::free();
}

IOReturn MacVirtIOGPUClient::clientClose()
{
    destroyAll();
    terminate();
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (selector >= MACGL_METHOD_COUNT)
        return kIOReturnBadArgument;
    if (!context_ && (selector < MACGL_METHOD_SURFACE_SIZE || selector >= MACGL_METHOD_SCREEN_ATTACH))
        return kIOReturnUnsupported;
    return super::externalMethod(selector, args, const_cast<IOExternalMethodDispatch *>(&methods_[selector]),
                                 this, nullptr);
}

IOReturn MacVirtIOGPUClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    MacVirtIOGPUResource *resource = find(type);
    IOReturn ret = kIOReturnBadArgument;

    if (resource && attachBacking(resource) == kIOReturnSuccess) {
        resource->backing->retain();
        *memory = resource->backing;
        *options = 0;
        ret = kIOReturnSuccess;
    }
    OSSafeReleaseNULL(resource);
    return ret;
}

/* Retained: a method still using the resource keeps it alive across a concurrent destroyResource or destroyAll. */
MacVirtIOGPUResource *MacVirtIOGPUClient::find(uint32_t id)
{
    MacVirtIOGPUResource *found = nullptr;
    unsigned index;

    IOLockLock(lock_);
    if (!closed_ && containsResource(resources_, id, &index)) {
        found = static_cast<MacVirtIOGPUResource *>(resources_->getObject(index));
        found->retain();
    }
    IOLockUnlock(lock_);
    return found;
}

IOReturn MacVirtIOGPUClient::contextCommand(uint32_t type, uint32_t resource, bool notify)
{
    virtio_gpu_ctx_resource request = { { type } };

    request.hdr.ctx_id = context_;
    request.resource_id = resource;
    return gpu_->post(&request, sizeof(request), nullptr, notify);
}

/* The caller notifies the device after its last release. */
void MacVirtIOGPUClient::drop(MacVirtIOGPUResource *resource)
{
    IOMemoryDescriptor *backing;
    IOMemoryMap *map;

    accelerator_->forgetResource(resource->id);
    if (resource->clientBacking) {
        IOLockLock(surfaceLock_);
        accelerator_->surfaceResourceGone(resource);
        IOLockUnlock(surfaceLock_);
    }
    IOLockLock(lock_);
    backing = resource->backing;
    IOLockUnlock(lock_);
    while (backing && (map = removeMappingForDescriptor(backing)))
        map->release();
    contextCommand(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, resource->id, false);
}

/* xnu's contiguous allocator holds the page-queue lock while it builds a run, so runs stay at 2 MB. */
MacVirtIOGPUChunkedMemory *MacVirtIOGPUChunkedMemory::withSize(uint64_t size)
{
    uint64_t chunkBytes = 2 * 1024 * 1024, smallestBytes = PAGE_SIZE;
    MacVirtIOGPUChunkedMemory *memory = new MacVirtIOGPUChunkedMemory;
    IOAddressRange *ranges = nullptr;
    unsigned count = 0;
    bool ok = memory && (memory->chunks_ = OSArray::withCapacity((unsigned)(size / chunkBytes) + 1));

    while (smallestBytes * kMaxBackingEntries < size)
        smallestBytes *= 2;
    for (uint64_t offset = 0; ok && offset < size;) {
        const uint64_t length = min(chunkBytes, size - offset);
        IOBufferMemoryDescriptor *chunk = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, length, 0xFFFFFFFFFFFFF000ULL);

        if (!chunk && chunkBytes > smallestBytes) {
            chunkBytes /= 2;
            continue;
        }
        ok = chunk && memory->chunks_->setObject(chunk);
        if (ok)
            bzero(chunk->getBytesNoCopy(), length);
        OSSafeReleaseNULL(chunk);
        offset += length;
    }
    if (ok) {
        count = memory->chunks_->getCount();
        ranges = IONew(IOAddressRange, count);
    }
    for (unsigned i = 0; ranges && i < count; i++) {
        IOBufferMemoryDescriptor *chunk = static_cast<IOBufferMemoryDescriptor *>(memory->chunks_->getObject(i));

        ranges[i] = { (mach_vm_address_t)chunk->getBytesNoCopy(), chunk->getLength() };
    }
    ok = ranges &&
         memory->initWithOptions(ranges, count, 0, kernel_task, kIODirectionInOut | kIOMemoryTypeVirtual64, nullptr) &&
         memory->prepare() == kIOReturnSuccess;
    if (ranges)
        IODelete(ranges, IOAddressRange, count);
    if (!ok)
        OSSafeReleaseNULL(memory);
    return memory;
}

/* The chunks go last: the parent's free completes the descriptor's wiring of their pages. */
void MacVirtIOGPUChunkedMemory::free()
{
    OSArray *chunks = chunks_;

    IOGeneralMemoryDescriptor::free();
    OSSafeReleaseNULL(chunks);
}

static IOMemoryDescriptor *allocateBacking(uint64_t size)
{
    IOBufferMemoryDescriptor *backing;

    if (size > kMaxBackingEntries * PAGE_SIZE)
        return MacVirtIOGPUChunkedMemory::withSize(size);
    backing = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
                                                          size, PAGE_SIZE);
    if (backing)
        bzero(backing->getBytesNoCopy(), size);
    return backing;
}

IOReturn MacVirtIOGPUClient::attachBacking(MacVirtIOGPUResource *resource)
{
    IOMemoryDescriptor *backing;
    bool compositor = accelerator_->framebuffer()->isCompositor(task_);
    IOReturn ret = kIOReturnSuccess;

    if (resource->size > kMaxResourceBytes)
        return kIOReturnNoSpace;
    IOLockLock(lock_);
    if (!resource->backing) {
        if (!accelerator_->chargeWired(resource->size, compositor)) {
            IOLockUnlock(lock_);
            return kIOReturnNoMemory;
        }
        backing = allocateBacking(resource->size);
        if (!backing)
            IOLog("MacVirtIOGPU: no %llu bytes of backing for resource %u\n", (unsigned long long)resource->size,
                  resource->id);
        ret = backing ? gpu_->attachBacking(resource->id, backing) : kIOReturnNoMemory;
        /* An attach that timed out is still in the ring and reaches the host in order: the pages are the resource's
         * either way, and its unref frees them once the host is done. */
        if (ret == kIOReturnSuccess || ret == kIOReturnTimeout) {
            resource->backing = backing;
        } else {
            OSSafeReleaseNULL(backing);
            accelerator_->refundWired(resource->size);
        }
    }
    IOLockUnlock(lock_);
    return ret;
}

IOReturn MacVirtIOGPUClient::resourceBack(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    mach_vm_address_t address = args->scalarInput[1];
    uint64_t length = args->scalarInput[2];
    bool compositor = self->accelerator_->framebuffer()->isCompositor(self->task_);
    MacVirtIOGPUResource *resource;
    IOMemoryDescriptor *backing;
    IOReturn ret;

    if (!length || length > kMaxBackingEntries * PAGE_SIZE || (address | length) & PAGE_MASK)
        return kIOReturnBadArgument;
    resource = self->find((uint32_t)args->scalarInput[0]);
    if (!resource)
        return kIOReturnBadArgument;
    backing = prepareClientMemory(self->task_, address, length, kIODirectionInOut);
    if (!backing) {
        resource->release();
        return kIOReturnVMError;
    }
    IOLockLock(self->lock_);
    if (resource->backing) {
        ret = kIOReturnBusy;
    } else if (!self->accelerator_->chargeWired(length, compositor)) {
        ret = kIOReturnNoMemory;
    } else {
        ret = self->gpu_->attachBacking(resource->id, backing);
        if (ret == kIOReturnSuccess || ret == kIOReturnTimeout) {
            /* free refunds size: the charge is the memory wired, not the size the resource was made with. */
            resource->size = length;
            resource->backing = backing;
            resource->clientBacking = true;
            backing = nullptr;
        } else {
            self->accelerator_->refundWired(length);
        }
    }
    IOLockUnlock(self->lock_);
    OSSafeReleaseNULL(backing);
    resource->release();
    return ret;
}

/* Only a resource the client backed with its own memory: the pixels go nowhere else. surfaceLock_ orders it against
 * the resource's drop, which would otherwise leave the IOSurface plugin holding a resource nobody drops again. */
IOReturn MacVirtIOGPUClient::iosurfaceDrawn(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    const macgl_iosurface_drawn *in = static_cast<const macgl_iosurface_drawn *>(args->structureInput);
    const MacGLReadBack readBack = { in->width, in->height, in->stride, in->offset };
    MacVirtIOGPUResource *resource;
    IOReturn ret = kIOReturnBadArgument;
    bool backed;

    IOLockLock(self->surfaceLock_);
    resource = self->find(in->handle);
    if (resource) {
        IOLockLock(self->lock_);
        backed = resource->clientBacking;
        IOLockUnlock(self->lock_);
        if (backed)
            ret = self->accelerator_->surfaceDrawn(self->task_, in->surface, resource, &readBack);
        resource->release();
    }
    IOLockUnlock(self->surfaceLock_);
    return ret;
}

void MacVirtIOGPUClient::destroyAll()
{
    virtio_gpu_ctrl_hdr destroyContext = { VIRTIO_GPU_CMD_CTX_DESTROY };
    virtio_gpu_ctrl_hdr response;
    bool closed, screenAttached;

    IOLockLock(lock_);
    closed = closed_;
    closed_ = true;
    screenAttached = screenAttached_;
    screenAttached_ = false;
    IOLockUnlock(lock_);
    if (closed)
        return;
    if (screenAttached)
        accelerator_->framebuffer()->releaseScreen();
    accelerator_->forgetPublisher(task_);
    for (unsigned i = 0; i < resources_->getCount(); i++)
        drop(static_cast<MacVirtIOGPUResource *>(resources_->getObject(i)));
    resources_->flushCollection();
    imports_->flushCollection();
    if (!context_)
        return;
    destroyContext.ctx_id = context_;
    gpu_->command(&destroyContext, sizeof(destroyContext), &response, sizeof(response));
    context_ = 0;
}

/* Output larger than IOKit's inline buffer arrives as a descriptor, with structureOutput NULL. */
IOReturn MacVirtIOGPUClient::getCapset(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    IOMemoryDescriptor *out = args->structureOutputDescriptor;
    size_t capacity = out ? (size_t)out->getLength() : args->structureOutputSize;
    const size_t allocated = min(capacity, (size_t)kMaxCapsetBytes);
    size_t size = allocated;
    void *buffer;
    IOReturn ret;

    if (!size || (!out && !args->structureOutput))
        return kIOReturnBadArgument;
    buffer = IOMalloc(allocated);
    if (!buffer)
        return kIOReturnNoMemory;
    ret = self->gpu_->capset((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1], buffer, &size);
    if (ret == kIOReturnSuccess) {
        if (!out) {
            memcpy(args->structureOutput, buffer, size);
            args->structureOutputSize = (uint32_t)size;
        } else if ((ret = out->prepare()) == kIOReturnSuccess) {
            out->writeBytes(0, buffer, size);
            out->complete();
            args->structureOutputDescriptorSize = (uint32_t)size;
        }
    }
    IOFree(buffer, allocated);
    return ret;
}

IOReturn MacVirtIOGPUClient::createResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    const macgl_resource_create *in = static_cast<const macgl_resource_create *>(args->structureInput);
    macgl_resource *out = static_cast<macgl_resource *>(args->structureOutput);
    virtio_gpu_resource_create_3d create = { { VIRTIO_GPU_CMD_RESOURCE_CREATE_3D } };
    uint64_t size = round_page(in->size ? (uint64_t)in->size : 1);
    MacVirtIOGPUResource *resource;
    bool listed;

    resource = MacVirtIOGPUResource::withID(self->accelerator_, self->gpu_->allocateResourceId(), size);
    if (!resource)
        return kIOReturnNoMemory;
    resource->format = in->format;
    resource->width = in->width;
    resource->height = in->height;

    create.resource_id = resource->id;
    create.target = in->target;
    create.format = in->format;
    create.bind = in->bind;
    create.width = in->width;
    create.height = in->height;
    create.depth = in->depth;
    create.array_size = in->array_size;
    create.last_level = in->last_level;
    create.nr_samples = in->nr_samples;
    create.flags = in->flags;
    if (self->gpu_->post(&create, sizeof(create), nullptr, false) != kIOReturnSuccess ||
        self->contextCommand(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, resource->id) != kIOReturnSuccess) {
        resource->release();
        return kIOReturnError;
    }

    IOLockLock(self->lock_);
    listed = !self->closed_ && self->resources_->setObject(resource);
    IOLockUnlock(self->lock_);
    out->handle = resource->id;
    out->size = (uint32_t)size;
    resource->release();
    return listed ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn MacVirtIOGPUClient::destroyResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    uint32_t id = (uint32_t)args->scalarInput[0];
    MacVirtIOGPUResource *resource = nullptr;
    unsigned index;

    IOLockLock(self->lock_);
    if (!self->closed_ && containsResource(self->resources_, id, &index)) {
        resource = static_cast<MacVirtIOGPUResource *>(self->resources_->getObject(index));
        resource->retain();
        self->resources_->removeObject(index);
    }
    IOLockUnlock(self->lock_);
    if (!resource)
        return kIOReturnBadArgument;
    self->drop(resource);
    resource->release();
    self->gpu_->notify();
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUClient::transfer(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    const macgl_transfer *in = static_cast<const macgl_transfer *>(args->structureInput);
    virtio_gpu_transfer_host_3d request = { { in->to_host ? (uint32_t)VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D
                                                         : (uint32_t)VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D } };
    MacVirtIOGPUResource *resource = self->find(in->handle);
    uint64_t fence;
    IOReturn ret;

    if (!resource)
        return kIOReturnBadArgument;
    if ((ret = self->attachBacking(resource)) != kIOReturnSuccess) {
        resource->release();
        return ret;
    }
    request.hdr.ctx_id = self->context_;
    request.box = { in->x, in->y, in->z, in->width, in->height, in->depth };
    request.offset = in->offset;
    request.resource_id = in->handle;
    request.level = in->level;
    request.stride = in->stride;
    request.layer_stride = in->layer_stride;
    ret = self->gpu_->commandFenced(&request, sizeof(request), nullptr, &fence);
    if (ret == kIOReturnSuccess) {
        IOLockLock(self->lock_);
        resource->fence = max(resource->fence, fence);
        IOLockUnlock(self->lock_);
    }
    resource->release();
    return ret;
}

IOReturn MacVirtIOGPUClient::submit(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    IOMemoryDescriptor *input = args->structureInputDescriptor;
    IOReturn ret;

    if (input && input->prepare() != kIOReturnSuccess)
        return kIOReturnVMError;
    ret = self->submitCommands(args);
    if (input)
        input->complete();
    return ret;
}

IOReturn MacVirtIOGPUClient::submitCommands(IOExternalMethodArguments *args)
{
    IOMemoryDescriptor *input = args->structureInputDescriptor;
    uint32_t length = input ? (uint32_t)input->getLength() : args->structureInputSize;
    virtio_gpu_cmd_submit request = { { VIRTIO_GPU_CMD_SUBMIT_3D } };
    IOBufferMemoryDescriptor *commands;
    macgl_submit header;
    uint32_t *handles;
    size_t handlesSize, offset;
    uint64_t fence;
    IOReturn ret;

    auto read = [&](size_t at, void *dst, size_t size) {
        if (input)
            input->readBytes(at, dst, size);
        else
            memcpy(dst, static_cast<const uint8_t *>(args->structureInput) + at, size);
    };

    if (length < sizeof(header))
        return kIOReturnBadArgument;
    read(0, &header, sizeof(header));
    handlesSize = header.handle_count * sizeof(uint32_t);
    offset = sizeof(header) + handlesSize;
    /* The handles also list bindings virgl re-attaches after a flush, which take no command dword: their count is
     * bounded by a full buffer's dwords, not by command_bytes. */
    if (header.command_bytes > MACGL_MAX_COMMAND_BYTES || header.command_bytes % 4 ||
        header.handle_count > MACGL_MAX_COMMAND_BYTES / 4 || offset + header.command_bytes != length)
        return kIOReturnBadArgument;

    commands = gpu_->commandBuffer(header.command_bytes);
    handles = handlesSize ? static_cast<uint32_t *>(IOMalloc(handlesSize)) : nullptr;
    if (!commands || (handlesSize && !handles)) {
        OSSafeReleaseNULL(commands);
        if (handles)
            IOFree(handles, handlesSize);
        return kIOReturnNoMemory;
    }
    read(sizeof(header), handles, handlesSize);
    read(offset, commands->getBytesNoCopy(), header.command_bytes);

    request.hdr.ctx_id = context_;
    request.size = header.command_bytes;
    ret = gpu_->commandFenced(&request, sizeof(request), header.command_bytes ? commands : nullptr, &fence);
    commands->release();
    if (ret == kIOReturnSuccess) {
        IOLockLock(lock_);
        for (uint32_t i = 0; !closed_ && i < header.handle_count; i++) {
            unsigned index;
            if (containsResource(resources_, handles[i], &index)) {
                MacVirtIOGPUResource *resource = static_cast<MacVirtIOGPUResource *>(resources_->getObject(index));
                resource->fence = max(resource->fence, fence);
            }
        }
        IOLockUnlock(lock_);
        args->scalarOutput[0] = fence;
    }
    if (handles)
        IOFree(handles, handlesSize);
    return ret;
}

IOReturn MacVirtIOGPUClient::wait(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    uint32_t handle = (uint32_t)args->scalarInput[0];
    uint64_t fence = args->scalarInput[1];
    bool nowait = args->scalarInput[2] & MACGL_WAIT_NOWAIT;

    if (handle) {
        MacVirtIOGPUResource *resource = self->find(handle);
        if (!resource)
            return kIOReturnBadArgument;
        IOLockLock(self->lock_);
        fence = max(fence, resource->fence);
        IOLockUnlock(self->lock_);
        resource->release();
    }
    if (fence > self->gpu_->lastFence()) // never issued: nothing would ever signal it
        return kIOReturnBadArgument;
    if (nowait)
        return self->gpu_->fenceSignaled(fence) ? kIOReturnSuccess : kIOReturnBusy;
    return self->gpu_->waitFence(fence);
}

MacVirtIOGPUSurface *MacVirtIOGPUClient::surfaceFor(uint32_t id, SurfaceAccess access, IOReturn *ret)
{
    static const char *const what[] = { "publishing on a surface", "reading a surface", "querying a surface" };
    MacVirtIOGPUSurface *surface = accelerator_->findSurface(id);
    bool compositor = accelerator_->framebuffer()->isCompositor(task_);
    bool allowed;

    *ret = kIOReturnSuccess;
    if (!surface) {
        *ret = kIOReturnNotFound;
        return nullptr;
    }
    switch (access) {
    case kPublish:
        allowed = surface->mayPublish(task_, compositor);
        break;
    case kRead:
        allowed = surface->mayRead(task_, compositor);
        break;
    default:
        allowed = surface->mayQuery(task_, compositor);
        break;
    }
    if (!allowed) {
        surface->release();
        surface = nullptr;
        *ret = kIOReturnNotPrivileged;
        macglDenied(what[access]);
    }
    return surface;
}

IOReturn MacVirtIOGPUClient::surfaceSize(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    MacVirtIOGPUSurface *surface = self->accelerator_->findSurface((uint32_t)args->scalarInput[0]);
    IOAccelSize size;
    IOReturn ret;

    if (!surface)
        return kIOReturnNotFound;
    ret = surface->size(&size);
    surface->release();
    args->scalarOutput[0] = (uint64_t)size.w;
    args->scalarOutput[1] = (uint64_t)size.h;
    return ret;
}

IOReturn MacVirtIOGPUClient::copyPixels(IOExternalMethodArguments *args, bool toSurface)
{
    MacVirtIOGPUSurface *surface = accelerator_->findSurface((uint32_t)args->scalarInput[0]);
    bool compositor = accelerator_->framebuffer()->isCompositor(task_);
    IOReturn ret;

    if (!surface)
        return kIOReturnNotFound;
    if (toSurface)
        ret = surface->writeImage(task_, compositor, args->scalarInput[1], (size_t)args->scalarInput[2],
                                  (uint32_t)args->scalarInput[3], (uint32_t)args->scalarInput[4]);
    else
        ret = surface->readImage(task_, compositor, args->scalarInput[1], (size_t)args->scalarInput[2],
                                 (uint32_t)args->scalarInput[3], (uint32_t)args->scalarInput[4]);
    surface->release();
    return ret;
}

IOReturn MacVirtIOGPUClient::surfaceWrite(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    return self->copyPixels(args, true);
}

IOReturn MacVirtIOGPUClient::surfaceRead(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    return self->copyPixels(args, false);
}

IOReturn MacVirtIOGPUClient::surfaceRegion(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    IOReturn ret;
    MacVirtIOGPUSurface *surface = self->surfaceFor((uint32_t)args->scalarInput[0], kRead, &ret);
    macgl_region *region = static_cast<macgl_region *>(args->structureOutput);

    if (!surface)
        return ret;
    surface->region(region);
    surface->release();
    region->screen_generation = self->accelerator_->framebuffer()->screenGeneration();
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUClient::screenAttach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    MacVirtIOGPU *framebuffer = self->accelerator_->framebuffer();
    MacVirtIOGPUResource *screen;
    IOReturn ret;

    screen = framebuffer->copyScreenResource(&args->scalarOutput[1], &args->scalarOutput[2], &args->scalarOutput[3],
                                             &args->scalarOutput[4]);
    if (!screen)
        return kIOReturnNotReady;
    args->scalarOutput[0] = screen->id;
    ret = self->import(screen);
    screen->release();
    if (ret != kIOReturnSuccess || !framebuffer->isCompositor(self->task_))
        return ret;
    IOLockLock(self->lock_);
    if (!self->closed_ && !self->screenAttached_) {
        framebuffer->retainScreen();
        self->screenAttached_ = true;
    }
    IOLockUnlock(self->lock_);
    return ret;
}

IOReturn MacVirtIOGPUClient::screenRead(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    const uint64_t *in = args->scalarInput;
    uint32_t width = (uint32_t)in[2], height = (uint32_t)in[3];
    size_t rowBytes = (size_t)in[5];
    macgl_rect rect = { (int32_t)in[0], (int32_t)in[1], (int32_t)width, (int32_t)height };
    IOMemoryDescriptor *client;
    IOMemoryMap *map;

    if (!validImage(rowBytes, width, height))
        return kIOReturnBadArgument;
    client = prepareClientMemory(self->task_, in[4], rowBytes * (height - 1) + (size_t)width * 4, kIODirectionIn);
    if (!client)
        return kIOReturnVMError;
    map = client->map();
    if (map) {
        self->accelerator_->framebuffer()->readBackScreen(rect);
        self->accelerator_->framebuffer()->copyScreen(reinterpret_cast<uint8_t *>(map->getVirtualAddress()),
                                                     (uint32_t)rowBytes, rect);
        map->release();
    }
    client->complete();
    client->release();
    return map ? kIOReturnSuccess : kIOReturnVMError;
}

bool MacVirtIOGPUClient::holdsScreen()
{
    uint64_t width, height, generation, format;
    MacVirtIOGPUResource *screen = accelerator_->framebuffer()->copyScreenResource(&width, &height, &generation,
                                                                                    &format);
    unsigned index;
    bool holds;

    if (!screen)
        return false;
    IOLockLock(lock_);
    holds = !closed_ && containsResource(imports_, screen->id, &index);
    IOLockUnlock(lock_);
    screen->release();
    return holds;
}

IOReturn MacVirtIOGPUClient::screenPresent(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    if (!self->screenAttached_ && !self->holdsScreen()) {
        macglDenied("a screen present");
        return kIOReturnNotPrivileged;
    }
    return self->accelerator_->framebuffer()->presentScreen(static_cast<const macgl_present *>(args->structureInput));
}

IOReturn MacVirtIOGPUClient::surfaceSetResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    MacVirtIOGPUResource *resource = self->find((uint32_t)args->scalarInput[1]);
    MacVirtIOGPUSurface *surface;
    IOReturn ret;

    if (!resource)
        return kIOReturnBadArgument;
    surface = self->surfaceFor((uint32_t)args->scalarInput[0], kPublish, &ret);
    if (surface) {
        surface->setResource(resource, self->accelerator_->framebuffer()->isCompositor(self->task_));
        args->scalarOutput[0] = surface->showsResource();
        surface->release();
    }
    resource->release();
    return ret;
}

IOReturn MacVirtIOGPUClient::surfaceResource(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    IOReturn ret;
    MacVirtIOGPUSurface *surface = self->surfaceFor((uint32_t)args->scalarInput[0], kQuery, &ret);
    MacVirtIOGPUResource *resource;
    uint64_t *out = args->scalarOutput;

    if (!surface)
        return ret;
    resource = surface->copyResource();
    surface->release();
    bzero(out, 4 * sizeof(*out));
    if (resource) {
        out[0] = resource->id;
        out[1] = resource->width;
        out[2] = resource->height;
        out[3] = resource->format;
        resource->release();
    }
    return kIOReturnSuccess;
}

/* Attaches under lock_, so the host sees attach and detach in order. */
IOReturn MacVirtIOGPUClient::import(MacVirtIOGPUResource *resource)
{
    IOReturn ret = kIOReturnSuccess;
    unsigned index;

    IOLockLock(lock_);
    if (closed_) {
        ret = kIOReturnNotOpen;
    } else if (!containsResource(resources_, resource->id, &index) &&
               !containsResource(imports_, resource->id, &index)) {
        if (!imports_->setObject(resource))
            ret = kIOReturnNoMemory;
        else if ((ret = contextCommand(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, resource->id)) != kIOReturnSuccess)
            imports_->removeObject(imports_->getCount() - 1);
    }
    IOLockUnlock(lock_);
    return ret;
}

IOReturn MacVirtIOGPUClient::resourceAttach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    uint32_t id = (uint32_t)args->scalarInput[0];
    MacVirtIOGPUResource *resource = nullptr;
    IOReturn ret;

    if (self->accelerator_->framebuffer()->isCompositor(self->task_))
        resource = self->accelerator_->importPublished(id);
    if (!resource) {
        macglDenied("attaching another client's resource");
        return kIOReturnNotPrivileged;
    }
    ret = self->import(resource);
    resource->release();
    return ret;
}

IOReturn MacVirtIOGPUClient::resourceDetach(MacVirtIOGPUClient *self, void *, IOExternalMethodArguments *args)
{
    uint32_t id = (uint32_t)args->scalarInput[0];
    MacVirtIOGPUResource *resource = nullptr;
    unsigned index;

    IOLockLock(self->lock_);
    if (!self->closed_ && containsResource(self->imports_, id, &index)) {
        resource = static_cast<MacVirtIOGPUResource *>(self->imports_->getObject(index));
        resource->retain();
        self->imports_->removeObject(index);
        self->contextCommand(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, id);
    }
    IOLockUnlock(self->lock_);
    if (!resource)
        return kIOReturnBadArgument;
    resource->release();
    return kIOReturnSuccess;
}
