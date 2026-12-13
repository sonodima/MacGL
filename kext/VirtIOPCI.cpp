#include "VirtIOPCI.h"

#include <IOKit/IOLib.h>

enum {
    kCapVendor = 0x09,
    kCapCommon = 1,
    kCapNotify = 2,
    kCapISR = 3,
    kCapDevice = 4,
};

enum {
    kCommonDeviceFeatureSelect = 0x00,
    kCommonDeviceFeature = 0x04,
    kCommonDriverFeatureSelect = 0x08,
    kCommonDriverFeature = 0x0c,
    kCommonStatus = 0x14,
    kCommonQueueSelect = 0x16,
    kCommonQueueSize = 0x18,
    kCommonQueueMsixVector = 0x1a,
    kCommonQueueEnable = 0x1c,
    kCommonQueueNotifyOff = 0x1e,
    kCommonQueueDesc = 0x20,
    kCommonQueueDriver = 0x28,
    kCommonQueueDevice = 0x30,
};

enum {
    kStatusAcknowledge = 1,
    kStatusDriver = 2,
    kStatusDriverOk = 4,
    kStatusFeaturesOk = 8,
    kStatusFailed = 128,
};

enum {
    kDescNext = 1,
    kDescWrite = 2,
    kUsedNoNotify = 1,
};

struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtqAvail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct VirtqUsed {
    uint16_t flags;
    uint16_t idx;
    struct {
        uint32_t id;
        uint32_t len;
    } ring[];
};

template <typename T> static inline T readReg(volatile uint8_t *base, unsigned offset)
{
    return *reinterpret_cast<volatile T *>(base + offset);
}

template <typename T> static inline void writeReg(volatile uint8_t *base, unsigned offset, T value)
{
    *reinterpret_cast<volatile T *>(base + offset) = value;
}

static inline void write64(volatile uint8_t *base, unsigned offset, uint64_t value)
{
    writeReg<uint32_t>(base, offset, (uint32_t)value);
    writeReg<uint32_t>(base, offset + 4, (uint32_t)(value >> 32));
}

static uint64_t physicalAddress(IOMemoryDescriptor *memory, IOByteCount offset)
{
    return memory->getPhysicalSegment(offset, nullptr, kIOMemoryMapperNone);
}

volatile uint8_t *VirtIOPCI::mapCapability(uint8_t offset, uint32_t *extra)
{
    uint8_t bar = pci_->configRead8(offset + 4);
    uint32_t start = pci_->configRead32(offset + 8);

    if (bar >= 6)
        return nullptr;
    if (!maps_[bar]) {
        maps_[bar] = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0 + bar * 4);
        if (!maps_[bar])
            return nullptr;
    }
    if (extra)
        *extra = pci_->configRead32(offset + 16);
    return reinterpret_cast<volatile uint8_t *>(maps_[bar]->getVirtualAddress()) + start;
}

void VirtIOPCI::setStatus(uint8_t status)
{
    writeReg<uint8_t>(common_, kCommonStatus, status);
}

bool VirtIOPCI::start(IOPCIDevice *pci)
{
    pci_ = pci;
    pci_->setMemoryEnable(true);
    pci_->setBusMasterEnable(true);

    for (uint8_t cap = pci_->configRead8(kIOPCIConfigCapabilitiesPtr) & ~3; cap; cap = pci_->configRead8(cap + 1) & ~3) {
        if (pci_->configRead8(cap) != kCapVendor)
            continue;
        switch (pci_->configRead8(cap + 3)) {
        case kCapCommon:
            common_ = common_ ? common_ : mapCapability(cap, nullptr);
            break;
        case kCapNotify:
            notify_ = notify_ ? notify_ : mapCapability(cap, &notifyMultiplier_);
            break;
        case kCapISR:
            isr_ = isr_ ? isr_ : mapCapability(cap, nullptr);
            break;
        case kCapDevice:
            device_ = device_ ? device_ : mapCapability(cap, nullptr);
            break;
        }
    }
    if (!common_ || !notify_ || !isr_ || !device_) {
        IOLog("MacVirtIOGPU: missing virtio 1.0 capabilities\n");
        stop();
        return false;
    }

    reset();
    setStatus(kStatusAcknowledge);
    setStatus(kStatusAcknowledge | kStatusDriver);
    return true;
}

void VirtIOPCI::reset()
{
    if (!common_)
        return;
    setStatus(0);
    while (readReg<uint8_t>(common_, kCommonStatus) != 0)
        IODelay(10);
}

void VirtIOPCI::stop()
{
    for (unsigned i = 0; i < kMaxQueues; i++) {
        if (queues_[i].memory)
            queues_[i].memory->release();
        if (queues_[i].cookies)
            IODelete(queues_[i].cookies, void *, queues_[i].size);
        queues_[i] = Queue();
    }
    for (unsigned i = 0; i < 6; i++) {
        if (maps_[i])
            maps_[i]->release();
        maps_[i] = nullptr;
    }
    common_ = notify_ = isr_ = device_ = nullptr;
}

uint64_t VirtIOPCI::deviceFeatures()
{
    uint64_t features;

    writeReg<uint32_t>(common_, kCommonDeviceFeatureSelect, 0);
    features = readReg<uint32_t>(common_, kCommonDeviceFeature);
    writeReg<uint32_t>(common_, kCommonDeviceFeatureSelect, 1);
    features |= (uint64_t)readReg<uint32_t>(common_, kCommonDeviceFeature) << 32;
    return features;
}

bool VirtIOPCI::negotiate(uint64_t features)
{
    writeReg<uint32_t>(common_, kCommonDriverFeatureSelect, 0);
    writeReg<uint32_t>(common_, kCommonDriverFeature, (uint32_t)features);
    writeReg<uint32_t>(common_, kCommonDriverFeatureSelect, 1);
    writeReg<uint32_t>(common_, kCommonDriverFeature, (uint32_t)(features >> 32));
    setStatus(kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk);
    if (readReg<uint8_t>(common_, kCommonStatus) & kStatusFeaturesOk)
        return true;
    setStatus(kStatusAcknowledge | kStatusDriver | kStatusFailed);
    return false;
}

bool VirtIOPCI::setupQueue(unsigned index)
{
    Queue &q = queues_[index];
    uint16_t size;
    size_t descBytes, availBytes, usedOffset, total;

    if (index >= kMaxQueues)
        return false;
    writeReg<uint16_t>(common_, kCommonQueueSelect, (uint16_t)index);
    size = readReg<uint16_t>(common_, kCommonQueueSize);
    if (size == 0)
        return false;

    descBytes = sizeof(VirtqDesc) * size;
    availBytes = sizeof(VirtqAvail) + sizeof(uint16_t) * (size + 1);
    usedOffset = (descBytes + availBytes + 3) & ~3UL;
    total = usedOffset + sizeof(VirtqUsed) + 8 * size + sizeof(uint16_t);

    q.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, total, 0xFFFFFFFFFFFFF000ULL);
    if (!q.memory)
        return false;
    q.cookies = IONew(void *, size);
    if (!q.cookies)
        return false;
    bzero(q.memory->getBytesNoCopy(), total);
    bzero(q.cookies, sizeof(void *) * size);
    q.size = size;
    q.freeCount = size;

    uint8_t *base = static_cast<uint8_t *>(q.memory->getBytesNoCopy());
    uint64_t phys = physicalAddress(q.memory, 0);
    q.desc = reinterpret_cast<VirtqDesc *>(base);
    q.avail = reinterpret_cast<VirtqAvail *>(base + descBytes);
    q.used = reinterpret_cast<VirtqUsed *>(base + usedOffset);
    for (uint16_t i = 0; i < size; i++)
        q.desc[i].next = (uint16_t)(i + 1);
    q.notify = reinterpret_cast<volatile uint16_t *>(
        notify_ + readReg<uint16_t>(common_, kCommonQueueNotifyOff) * notifyMultiplier_);

    writeReg<uint16_t>(common_, kCommonQueueSize, size);
    writeReg<uint16_t>(common_, kCommonQueueMsixVector, 0xffff);
    write64(common_, kCommonQueueDesc, phys);
    write64(common_, kCommonQueueDriver, phys + descBytes);
    write64(common_, kCommonQueueDevice, phys + usedOffset);
    writeReg<uint16_t>(common_, kCommonQueueEnable, 1);
    return true;
}

void VirtIOPCI::driverOk()
{
    setStatus(kStatusAcknowledge | kStatusDriver | kStatusFeaturesOk | kStatusDriverOk);
}

uint8_t VirtIOPCI::acknowledgeInterrupt()
{
    return *isr_;
}

void VirtIOPCI::submit(unsigned queue, const VirtIOBuffer *buffers, unsigned count, void *cookie)
{
    Queue &q = queues_[queue];
    uint16_t head = q.freeHead;
    uint16_t index = head;

    for (unsigned i = 0; i < count; i++) {
        volatile VirtqDesc &d = q.desc[index];
        d.addr = buffers[i].phys;
        d.len = buffers[i].length;
        d.flags = (uint16_t)((i + 1 < count ? kDescNext : 0) | (buffers[i].deviceWrites ? kDescWrite : 0));
        if (i + 1 < count)
            index = d.next;
    }
    q.freeHead = q.desc[index].next;
    q.freeCount = (uint16_t)(q.freeCount - count);
    q.cookies[head] = cookie;

    /* The release store publishes the descriptors and the caller's plain writes to its buffers. */
    q.avail->ring[q.avail->idx % q.size] = head;
    __atomic_store_n(&q.avail->idx, (uint16_t)(q.avail->idx + 1), __ATOMIC_RELEASE);
}

void VirtIOPCI::notify(unsigned queue)
{
    Queue &q = queues_[queue];

    if (q.notified == q.avail->idx)
        return;
    q.notified = q.avail->idx;
    /* A full fence: x86 may move the flags load before the index store. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!(q.used->flags & kUsedNoNotify))
        *q.notify = (uint16_t)queue;
}

void *VirtIOPCI::collect(unsigned queue)
{
    Queue &q = queues_[queue];
    uint32_t id;
    uint16_t head, index;
    uint16_t count = 1;
    void *cookie;

    /* The acquire load orders the reads of the ring and of the responses, the caller's too, after the index. */
    if (!q.memory || __atomic_load_n(&q.used->idx, __ATOMIC_ACQUIRE) == q.lastUsed)
        return nullptr;
    id = q.used->ring[q.lastUsed % q.size].id;
    if (id >= q.size || !q.cookies[id])
        return nullptr;
    head = (uint16_t)id;
    q.lastUsed++;

    for (index = head; q.desc[index].flags & kDescNext; index = q.desc[index].next)
        count++;
    q.desc[index].next = q.freeHead;
    q.freeHead = head;
    q.freeCount = (uint16_t)(q.freeCount + count);
    cookie = q.cookies[head];
    q.cookies[head] = nullptr;
    return cookie;
}

/* Only after reset(). */
void *VirtIOPCI::detach(unsigned queue)
{
    Queue &q = queues_[queue];

    for (uint16_t i = 0; i < q.size; i++) {
        if (void *cookie = q.cookies[i]) {
            q.cookies[i] = nullptr;
            return cookie;
        }
    }
    return nullptr;
}
