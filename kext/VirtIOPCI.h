#ifndef VIRTIO_PCI_H
#define VIRTIO_PCI_H

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

struct VirtIOBuffer {
    uint64_t phys;
    uint32_t length;
    bool deviceWrites;
};

class VirtIOPCI {
public:
    bool start(IOPCIDevice *pci);
    void reset();
    void stop();

    uint64_t deviceFeatures();
    bool negotiate(uint64_t features);
    bool setupQueue(unsigned index);
    void driverOk();
    uint8_t acknowledgeInterrupt();
    volatile void *deviceConfig() const { return device_; }

    unsigned queueSize(unsigned queue) const { return queues_[queue].size; }
    unsigned freeDescriptors(unsigned queue) const { return queues_[queue].freeCount; }
    /* The caller ensures freeDescriptors(queue) >= count. The device learns of it at the next notify(). */
    void submit(unsigned queue, const VirtIOBuffer *buffers, unsigned count, void *cookie);
    void notify(unsigned queue);
    void *collect(unsigned queue);
    void *detach(unsigned queue);

private:
    struct Queue {
        uint16_t size;
        uint16_t freeHead;
        uint16_t freeCount;
        uint16_t lastUsed;
        uint16_t notified;
        volatile uint16_t *notify;
        IOBufferMemoryDescriptor *memory;
        volatile struct VirtqDesc *desc;
        volatile struct VirtqAvail *avail;
        volatile struct VirtqUsed *used;
        void **cookies;
    };
    enum { kMaxQueues = 2 };

    volatile uint8_t *mapCapability(uint8_t offset, uint32_t *extra);
    void setStatus(uint8_t status);

    IOPCIDevice *pci_ = nullptr;
    IOMemoryMap *maps_[6] = {};
    volatile uint8_t *common_ = nullptr;
    volatile uint8_t *notify_ = nullptr;
    volatile uint8_t *isr_ = nullptr;
    volatile uint8_t *device_ = nullptr;
    uint32_t notifyMultiplier_ = 0;
    Queue queues_[kMaxQueues] = {};
};

#endif
