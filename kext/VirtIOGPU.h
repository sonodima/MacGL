#ifndef VIRTIO_GPU_DEVICE_H
#define VIRTIO_GPU_DEVICE_H

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSObject.h>

#include "VirtIOPCI.h"
#include "macgl_abi.h"

class VirtIOGPU : public OSObject {
    OSDeclareDefaultStructors(VirtIOGPU)

public:
    static VirtIOGPU *withDevice(IOPCIDevice *pci);
    void free() override;

    bool hasVirgl() const { return virgl_; }
    bool hasEDID() const { return edid_; }
    uint32_t allocateResourceId();
    uint32_t allocateContextId();

    IOReturn command(const void *request, size_t requestSize, void *response, size_t responseSize,
                     IOMemoryDescriptor *payload = nullptr);
    /* With notify false the command waits in the ring for a later notify(). */
    IOReturn post(const void *request, size_t requestSize, OSObject *keep = nullptr, bool notify = true);
    IOReturn commandFenced(const void *request, size_t requestSize, IOMemoryDescriptor *payload,
                           uint64_t *fence, bool notify = true);
    void notify();
    IOReturn cursor(const void *request, size_t requestSize);
    IOReturn attachBacking(uint32_t resource, IOMemoryDescriptor *backing);
    IOBufferMemoryDescriptor *commandBuffer(size_t length);
    IOReturn capset(uint32_t id, uint32_t version, void *data, size_t *size);

    bool fenceSignaled(uint64_t fence);
    IOReturn waitFence(uint64_t fence);
    uint64_t lastFence();
    uint32_t collectEvents() { return OSBitAndAtomic(0, &pendingEvents_); }
    void setDisplayEventSource(IOInterruptEventSource *source);

private:
    struct Request;
    /* kMaxSegments relies on commandBuffer's page alignment: one segment per page. */
    enum {
        kControlQueue = 0,
        kCursorQueue = 1,
        kMaxCapsets = 4,
        kMaxSegments = (MACGL_MAX_COMMAND_BYTES + PAGE_SIZE - 1) / PAGE_SIZE,
        kCommandBuffers = 16,
    };

    bool initWithDevice(IOPCIDevice *pci);
    void queryCapsets();
    Request *newRequest(const void *request, size_t requestSize, size_t responseSize);
    IOReturn mapPayload(Request *r, IOMemoryDescriptor *payload, VirtIOBuffer *data, unsigned *count);
    void releaseRequest(Request *r);
    IOReturn queue(unsigned queue, Request *r, const VirtIOBuffer *buffers, unsigned count, uint64_t *fence,
                   bool notify);
    IOReturn send(Request *r, size_t requestSize, size_t responseSize, const VirtIOBuffer *data, unsigned dataCount,
                  uint64_t *fence, bool notify);
    void drain();
    template <typename Condition> IOReturn wait(Condition condition, UInt32 interruptType, bool timeout);
    bool filter(IOFilterInterruptEventSource *source);
    void interrupt(IOInterruptEventSource *source, int count);

    VirtIOPCI virtio_;
    IOLock *lock_ = nullptr;
    IOLock *spareLock_ = nullptr;
    Request *spares_ = nullptr;
    unsigned spareCount_ = 0;
    IOBufferMemoryDescriptor *commandBuffers_[kCommandBuffers] = {}; // under spareLock_
    IOWorkLoop *workLoop_ = nullptr;
    IOFilterInterruptEventSource *interruptSource_ = nullptr;
    volatile UInt32 pendingISR_ = 0;
    volatile UInt32 pendingEvents_ = 0;
    /* Under lock_. The framebuffer clears it before releasing it. */
    IOInterruptEventSource *displayEventSource_ = nullptr;
    bool virgl_ = false;
    bool edid_ = false;
    uint64_t nextFence_ = 0;
    uint64_t completedFence_ = 0;
    uint32_t nextResource_ = 1;
    uint32_t nextContext_ = 1;
    struct {
        uint32_t id;
        uint32_t version;
        uint32_t size;
    } capsets_[kMaxCapsets] = {};
    unsigned capsetCount_ = 0;
};

#endif
