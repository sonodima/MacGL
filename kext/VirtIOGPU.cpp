#include "VirtIOGPU.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>

#include "virtio_gpu.h"

OSDefineMetaClassAndStructors(VirtIOGPU, OSObject)

static const size_t kRequestBytes = 1024;
static const size_t kResponseBytes = 7168;
static const unsigned kSpareRequests = 32;
static const uint32_t kTimeoutMS = 10000;
static const UInt32 kISRConfig = 2;

struct VirtIOGPU::Request {
    Request *next;
    IOBufferMemoryDescriptor *memory;
    IOMemoryDescriptor *payload;
    OSObject *keep;
    uint64_t fence;
    bool done;
    bool async;
};

static uint64_t physicalAddress(IOMemoryDescriptor *memory, IOByteCount offset, IOByteCount *length)
{
    return memory->getPhysicalSegment(offset, length, kIOMemoryMapperNone);
}

static IOBufferMemoryDescriptor *allocateContiguous(size_t size)
{
    return IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, size, 0xFFFFFFFFFFFFF000ULL);
}

VirtIOGPU *VirtIOGPU::withDevice(IOPCIDevice *pci)
{
    VirtIOGPU *gpu = new VirtIOGPU;

    if (gpu && !gpu->initWithDevice(pci)) {
        gpu->release();
        gpu = nullptr;
    }
    return gpu;
}

bool VirtIOGPU::initWithDevice(IOPCIDevice *pci)
{
    uint64_t features, wanted;

    if (!OSObject::init())
        return false;
    lock_ = IOLockAlloc();
    spareLock_ = IOLockAlloc();
    if (!lock_ || !spareLock_ || !virtio_.start(pci))
        return false;

    features = virtio_.deviceFeatures();
    wanted = (1ULL << VIRTIO_F_VERSION_1) | (features & ((1ULL << VIRTIO_GPU_F_VIRGL) | (1ULL << VIRTIO_GPU_F_EDID)));
    if (!(features & (1ULL << VIRTIO_F_VERSION_1)) || !virtio_.negotiate(wanted) ||
        !virtio_.setupQueue(kControlQueue) || !virtio_.setupQueue(kCursorQueue))
        return false;
    virgl_ = wanted & (1ULL << VIRTIO_GPU_F_VIRGL);
    edid_ = wanted & (1ULL << VIRTIO_GPU_F_EDID);

    /* INTx is shared on q35: the filter tells our interrupts from other devices'. */
    workLoop_ = IOWorkLoop::workLoop();
    interruptSource_ = IOFilterInterruptEventSource::filterInterruptEventSource(
        this, OSMemberFunctionCast(IOInterruptEventSource::Action, this, &VirtIOGPU::interrupt),
        OSMemberFunctionCast(IOFilterInterruptEventSource::Filter, this, &VirtIOGPU::filter), pci, 0);
    if (!workLoop_ || !interruptSource_ || workLoop_->addEventSource(interruptSource_) != kIOReturnSuccess)
        return false;
    interruptSource_->enable();
    virtio_.driverOk();

    if (virgl_)
        queryCapsets();
    IOLog("MacVirtIOGPU: virgl %s, EDID %s, %u capsets\n", virgl_ ? "on" : "off", edid_ ? "on" : "off", capsetCount_);
    return true;
}

void VirtIOGPU::free()
{
    if (interruptSource_) {
        interruptSource_->disable();
        if (workLoop_)
            workLoop_->removeEventSource(interruptSource_);
        interruptSource_->release();
    }
    if (workLoop_)
        workLoop_->release();
    /* The device must let go of the requests it still holds before they are freed. */
    virtio_.reset();
    for (unsigned q = kControlQueue; q <= kCursorQueue; q++) {
        while (Request *r = static_cast<Request *>(virtio_.detach(q)))
            releaseRequest(r);
    }
    virtio_.stop();
    while (Request *r = spares_) {
        spares_ = r->next;
        r->memory->release();
        IODelete(r, Request, 1);
    }
    for (IOBufferMemoryDescriptor *buffer : commandBuffers_)
        OSSafeReleaseNULL(buffer);
    if (spareLock_)
        IOLockFree(spareLock_);
    if (lock_)
        IOLockFree(lock_);
    OSObject::free();
}

uint32_t VirtIOGPU::allocateResourceId()
{
    return (uint32_t)OSIncrementAtomic((volatile SInt32 *)&nextResource_);
}

uint32_t VirtIOGPU::allocateContextId()
{
    return (uint32_t)OSIncrementAtomic((volatile SInt32 *)&nextContext_);
}

VirtIOGPU::Request *VirtIOGPU::newRequest(const void *request, size_t requestSize, size_t responseSize)
{
    IOBufferMemoryDescriptor *memory = nullptr;
    Request *r;

    if (requestSize > kRequestBytes || responseSize > kResponseBytes)
        return nullptr;
    IOLockLock(spareLock_);
    r = spares_;
    if (r) {
        spares_ = r->next;
        spareCount_--;
        memory = r->memory;
    }
    IOLockUnlock(spareLock_);
    if (!r && !(r = IONew(Request, 1)))
        return nullptr;
    if (!memory && !(memory = allocateContiguous(kRequestBytes + kResponseBytes))) {
        IODelete(r, Request, 1);
        return nullptr;
    }
    bzero(r, sizeof(*r));
    r->memory = memory;
    bzero(r->memory->getBytesNoCopy(), kRequestBytes + kResponseBytes);
    memcpy(r->memory->getBytesNoCopy(), request, requestSize);
    return r;
}

void VirtIOGPU::releaseRequest(Request *r)
{
    if (r->payload) {
        r->payload->complete();
        r->payload->release();
    }
    OSSafeReleaseNULL(r->keep);
    IOLockLock(spareLock_);
    if (spareCount_ < kSpareRequests) {
        r->next = spares_;
        spares_ = r;
        spareCount_++;
        r = nullptr;
    }
    IOLockUnlock(spareLock_);
    if (r) {
        r->memory->release();
        IODelete(r, Request, 1);
    }
}

IOBufferMemoryDescriptor *VirtIOGPU::commandBuffer(size_t length)
{
    IOBufferMemoryDescriptor *buffer = nullptr;

    if (length > MACGL_MAX_COMMAND_BYTES)
        return allocateContiguous(length);
    IOLockLock(spareLock_);
    for (IOBufferMemoryDescriptor *&pooled : commandBuffers_) {
        if (!pooled)
            pooled = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionOut, MACGL_MAX_COMMAND_BYTES,
                                                                 PAGE_SIZE);
        if (pooled && pooled->getRetainCount() == 1) {
            buffer = pooled;
            buffer->retain();
            break;
        }
    }
    IOLockUnlock(spareLock_);
    if (!buffer)
        buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionOut, max(length, (size_t)4),
                                                             PAGE_SIZE);
    if (buffer)
        buffer->setLength(length);
    return buffer;
}

static uint32_t responseType(IOBufferMemoryDescriptor *memory)
{
    const uint8_t *bytes = static_cast<const uint8_t *>(memory->getBytesNoCopy());

    return reinterpret_cast<const virtio_gpu_ctrl_hdr *>(bytes + kRequestBytes)->type;
}

static void logFailure(IOBufferMemoryDescriptor *memory)
{
    IOLog("MacVirtIOGPU: command 0x%x failed: 0x%x\n",
          static_cast<const virtio_gpu_ctrl_hdr *>(memory->getBytesNoCopy())->type, responseType(memory));
}

void VirtIOGPU::drain()
{
    for (unsigned q = kControlQueue; q <= kCursorQueue; q++) {
        while (Request *r = static_cast<Request *>(virtio_.collect(q))) {
            r->done = true;
            if (r->fence > completedFence_)
                completedFence_ = r->fence;
            if (r->async) {
                if (responseType(r->memory) >= VIRTIO_GPU_RESP_ERR_UNSPEC)
                    logFailure(r->memory);
                releaseRequest(r);
            }
        }
    }
    IOLockWakeup(lock_, this, false);
}

/* Primary interrupt context: reading the ISR acknowledges it; zero means the interrupt is another device's. */
bool VirtIOGPU::filter(IOFilterInterruptEventSource *source)
{
    uint8_t isr = virtio_.acknowledgeInterrupt();

    if (!isr)
        return false;
    OSBitOrAtomic(isr, &pendingISR_);
    return true;
}

void VirtIOGPU::interrupt(IOInterruptEventSource *source, int count)
{
    UInt32 isr = OSBitAndAtomic(0, &pendingISR_);
    volatile virtio_gpu_config *config = static_cast<volatile virtio_gpu_config *>(virtio_.deviceConfig());

    IOLockLock(lock_);
    drain();
    if (isr & kISRConfig) {
        uint32_t events = config->events_read;

        config->events_clear = events;
        OSBitOrAtomic(events, &pendingEvents_);
        IOLog("MacVirtIOGPU: device events 0x%x\n", events);
        if (displayEventSource_)
            displayEventSource_->interruptOccurred(nullptr, nullptr, 0);
    }
    IOLockUnlock(lock_);
}

void VirtIOGPU::setDisplayEventSource(IOInterruptEventSource *source)
{
    IOLockLock(lock_);
    displayEventSource_ = source;
    if (source && pendingEvents_)
        source->interruptOccurred(nullptr, nullptr, 0);
    IOLockUnlock(lock_);
}

/* With lock_ held. An error means the condition was false. */
template <typename Condition> IOReturn VirtIOGPU::wait(Condition condition, UInt32 interruptType, bool timeout)
{
    uint64_t giveUp, deadline, now;
    int result = THREAD_AWAKENED;

    clock_interval_to_deadline(kTimeoutMS, kMillisecondScale, &giveUp);
    while (!condition()) {
        drain();
        if (condition())
            break;
        if (result == THREAD_INTERRUPTED)
            return kIOReturnAborted;
        clock_get_uptime(&now);
        if (timeout && now >= giveUp) {
            IOLog("MacVirtIOGPU: no answer from the device in %u ms\n", kTimeoutMS);
            return kIOReturnTimeout;
        }
        virtio_.notify(kControlQueue); // what the device was not told of never completes
        clock_interval_to_deadline(1, kMillisecondScale, &deadline);
        result = IOLockSleepDeadline(lock_, this, *(AbsoluteTime *)&deadline, interruptType);
    }
    return kIOReturnSuccess;
}

/* The fence is numbered after the wait for room, which drops lock_: fences must reach the device in order, as
 * completedFence_ assumes. Room is waited for without limit: giving up would lose the command. */
IOReturn VirtIOGPU::queue(unsigned queue, Request *r, const VirtIOBuffer *buffers, unsigned count, uint64_t *fence,
                          bool notify)
{
    if (count > virtio_.queueSize(queue))
        return kIOReturnNoResources;
    wait([&] { return virtio_.freeDescriptors(queue) >= count; }, THREAD_UNINT, false);
    if (fence) {
        virtio_gpu_ctrl_hdr *hdr = static_cast<virtio_gpu_ctrl_hdr *>(r->memory->getBytesNoCopy());

        r->fence = *fence = ++nextFence_;
        hdr->flags |= VIRTIO_GPU_FLAG_FENCE;
        hdr->fence_id = r->fence;
    }
    virtio_.submit(queue, buffers, count, r);
    if (notify)
        virtio_.notify(queue);
    return kIOReturnSuccess;
}

/* Takes the request: only a synchronous one that succeeded is left to the caller. The reply is waited for without
 * signals, so a signal cannot fail a command whose result the caller depends on. */
IOReturn VirtIOGPU::send(Request *r, size_t requestSize, size_t responseSize, const VirtIOBuffer *data,
                         unsigned dataCount, uint64_t *fence, bool notify)
{
    VirtIOBuffer buffers[2 + kMaxSegments];
    uint64_t phys = physicalAddress(r->memory, 0, nullptr);
    unsigned count = 0;
    IOReturn ret;

    if (dataCount > kMaxSegments) {
        releaseRequest(r);
        return kIOReturnBadArgument;
    }
    buffers[count++] = { phys, (uint32_t)requestSize, false };
    for (unsigned i = 0; i < dataCount; i++)
        buffers[count++] = data[i];
    buffers[count++] = { phys + kRequestBytes, (uint32_t)responseSize, true };

    IOLockLock(lock_);
    ret = queue(kControlQueue, r, buffers, count, fence, notify);
    if (ret != kIOReturnSuccess) {
        IOLockUnlock(lock_);
        releaseRequest(r);
        return ret;
    }
    if (!r->async && (ret = wait([&] { return r->done; }, THREAD_UNINT, true)) != kIOReturnSuccess)
        r->async = true;
    IOLockUnlock(lock_);
    return ret;
}

IOReturn VirtIOGPU::command(const void *request, size_t requestSize, void *response, size_t responseSize,
                            IOMemoryDescriptor *payload)
{
    VirtIOBuffer data[kMaxSegments];
    Request *r = newRequest(request, requestSize, responseSize);
    unsigned count = 0;
    IOReturn ret;

    if (!r)
        return kIOReturnNoMemory;
    ret = mapPayload(r, payload, data, &count);
    if (ret != kIOReturnSuccess) {
        releaseRequest(r);
        return ret;
    }
    ret = send(r, requestSize, responseSize, data, count, nullptr, true);
    if (ret != kIOReturnSuccess)
        return ret;
    if (responseType(r->memory) >= VIRTIO_GPU_RESP_ERR_UNSPEC) {
        logFailure(r->memory);
        ret = kIOReturnError;
    } else if (response) {
        memcpy(response, static_cast<uint8_t *>(r->memory->getBytesNoCopy()) + kRequestBytes, responseSize);
    }
    releaseRequest(r);
    return ret;
}

IOReturn VirtIOGPU::post(const void *request, size_t requestSize, OSObject *keep, bool notify)
{
    Request *r = newRequest(request, requestSize, sizeof(virtio_gpu_ctrl_hdr));

    if (!r)
        return kIOReturnNoMemory;
    r->async = true;
    r->keep = keep;
    if (keep)
        keep->retain();
    return send(r, requestSize, sizeof(virtio_gpu_ctrl_hdr), nullptr, 0, nullptr, notify);
}

IOReturn VirtIOGPU::commandFenced(const void *request, size_t requestSize, IOMemoryDescriptor *payload,
                                  uint64_t *fence, bool notify)
{
    VirtIOBuffer data[kMaxSegments];
    Request *r = newRequest(request, requestSize, sizeof(virtio_gpu_ctrl_hdr));
    unsigned count = 0;
    IOReturn ret;

    if (!r)
        return kIOReturnNoMemory;
    r->async = true;
    ret = mapPayload(r, payload, data, &count);
    if (ret != kIOReturnSuccess) {
        releaseRequest(r);
        return ret;
    }
    return send(r, requestSize, sizeof(virtio_gpu_ctrl_hdr), data, count, fence, notify);
}

void VirtIOGPU::notify()
{
    IOLockLock(lock_);
    virtio_.notify(kControlQueue);
    IOLockUnlock(lock_);
}

/* The request keeps the payload prepared until it completes (releaseRequest). */
IOReturn VirtIOGPU::mapPayload(Request *r, IOMemoryDescriptor *payload, VirtIOBuffer *data, unsigned *count)
{
    if (!payload)
        return kIOReturnSuccess;
    if (payload->prepare() != kIOReturnSuccess)
        return kIOReturnNoMemory;
    payload->retain();
    r->payload = payload;
    for (IOByteCount offset = 0, length; offset < payload->getLength(); offset += length) {
        if (*count == kMaxSegments)
            return kIOReturnNoResources;
        uint64_t segment = physicalAddress(payload, offset, &length);
        if (length > payload->getLength() - offset)
            length = payload->getLength() - offset;
        data[(*count)++] = { segment, (uint32_t)length, false };
    }
    return kIOReturnSuccess;
}

/* Cursor updates are not waited for: they come from the input path. */
IOReturn VirtIOGPU::cursor(const void *request, size_t requestSize)
{
    Request *r = newRequest(request, requestSize, 0);
    VirtIOBuffer buffer;
    IOReturn ret;

    if (!r)
        return kIOReturnNoMemory;
    r->async = true;
    buffer = { physicalAddress(r->memory, 0, nullptr), (uint32_t)requestSize, false };
    IOLockLock(lock_);
    ret = queue(kCursorQueue, r, &buffer, 1, nullptr, true);
    IOLockUnlock(lock_);
    if (ret != kIOReturnSuccess)
        releaseRequest(r);
    return ret;
}

IOReturn VirtIOGPU::attachBacking(uint32_t resource, IOMemoryDescriptor *backing)
{
    virtio_gpu_resource_attach_backing attach = { { VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING } };
    virtio_gpu_ctrl_hdr response;
    IOBufferMemoryDescriptor *entries;
    virtio_gpu_mem_entry *entry;
    unsigned count = 0;
    IOReturn ret;

    for (IOByteCount offset = 0, length; offset < backing->getLength(); offset += length, count++)
        physicalAddress(backing, offset, &length);
    entries = commandBuffer(count * sizeof(virtio_gpu_mem_entry));
    if (!entries)
        return kIOReturnNoMemory;
    entry = static_cast<virtio_gpu_mem_entry *>(entries->getBytesNoCopy());
    for (IOByteCount offset = 0, length; offset < backing->getLength(); offset += length, entry++) {
        entry->addr = physicalAddress(backing, offset, &length);
        if (length > backing->getLength() - offset)
            length = backing->getLength() - offset;
        entry->length = (uint32_t)length;
        entry->padding = 0;
    }

    attach.resource_id = resource;
    attach.nr_entries = count;
    ret = command(&attach, sizeof(attach), &response, sizeof(response), entries);
    entries->release();
    return ret;
}

void VirtIOGPU::queryCapsets()
{
    uint32_t available = static_cast<volatile virtio_gpu_config *>(virtio_.deviceConfig())->num_capsets;

    for (uint32_t i = 0; i < available && capsetCount_ < kMaxCapsets; i++) {
        virtio_gpu_get_capset_info request = { { VIRTIO_GPU_CMD_GET_CAPSET_INFO } };
        virtio_gpu_resp_capset_info info;

        request.capset_index = i;
        if (command(&request, sizeof(request), &info, sizeof(info)) != kIOReturnSuccess)
            continue;
        capsets_[capsetCount_++] = { info.capset_id, info.capset_max_version, info.capset_max_size };
    }
}

IOReturn VirtIOGPU::capset(uint32_t id, uint32_t version, void *data, size_t *size)
{
    virtio_gpu_get_capset request = { { VIRTIO_GPU_CMD_GET_CAPSET } };

    for (unsigned i = 0; i < capsetCount_; i++) {
        size_t replySize = sizeof(virtio_gpu_ctrl_hdr) + capsets_[i].size;
        uint8_t *reply;
        IOReturn ret;

        if (capsets_[i].id != id || version > capsets_[i].version)
            continue;
        if (replySize > kResponseBytes)
            return kIOReturnNoSpace;
        reply = static_cast<uint8_t *>(IOMalloc(replySize));
        if (!reply)
            return kIOReturnNoMemory;
        request.capset_id = id;
        request.capset_version = version;
        ret = command(&request, sizeof(request), reply, replySize);
        if (ret == kIOReturnSuccess) {
            *size = min(*size, (size_t)capsets_[i].size);
            memcpy(data, reply + sizeof(virtio_gpu_ctrl_hdr), *size);
        }
        IOFree(reply, replySize);
        return ret;
    }
    return kIOReturnNotFound;
}

bool VirtIOGPU::fenceSignaled(uint64_t fence)
{
    bool signaled;

    IOLockLock(lock_);
    drain();
    signaled = completedFence_ >= fence;
    IOLockUnlock(lock_);
    return signaled;
}

/* Fence waits run on client threads: a dying process must get out of them, and a host that stops answering must
 * not hold a client forever. */
IOReturn VirtIOGPU::waitFence(uint64_t fence)
{
    IOReturn ret;

    IOLockLock(lock_);
    ret = wait([&] { return completedFence_ >= fence; }, THREAD_ABORTSAFE, true);
    IOLockUnlock(lock_);
    return ret;
}

uint64_t VirtIOGPU::lastFence()
{
    uint64_t fence;

    IOLockLock(lock_);
    fence = nextFence_;
    IOLockUnlock(lock_);
    return fence;
}
