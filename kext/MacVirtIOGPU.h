#ifndef MAC_VIRTIO_GPU_H
#define MAC_VIRTIO_GPU_H

#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/graphics/IOAccelSurfaceConnect.h>
#include <IOKit/graphics/IOAccelTypes.h>
#include <IOKit/graphics/IOFramebuffer.h>

#include "VirtIOGPU.h"
#include "macgl_abi.h"
#include "virtio_gpu.h"

class MacVirtIOGPUAccelerator;
class MacVirtIOGPUResource;

class MacVirtIOGPU : public IOFramebuffer {
    OSDeclareDefaultStructors(MacVirtIOGPU)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler) override;

    IOReturn enableController() override;
    bool isConsoleDevice() override;
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    IODeviceMemory *getVRAMRange() override;
    const char *getPixelFormats() override;
    IOItemCount getDisplayModeCount() override;
    IOReturn getDisplayModes(IODisplayModeID *modes) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *info) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override;
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override;
    IOReturn setStartupDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IOItemCount getConnectionCount() override;
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
    IOReturn getAttributeForConnection(IOIndex connection, IOSelect attribute, uintptr_t *value) override;
    IOReturn setAttributeForConnection(IOIndex connection, IOSelect attribute, uintptr_t value) override;
    IOReturn connectFlags(IOIndex connection, IODisplayModeID mode, IOOptionBits *flags) override;
    bool hasDDCConnect(IOIndex connection) override;
    IOReturn getDDCBlock(IOIndex connection, UInt32 blockNumber, IOSelect blockType, IOOptionBits options, UInt8 *data,
                         IOByteCount *length) override;
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                      void **interruptRef) override;
    IOReturn setCursorImage(void *image) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;

    MacVirtIOGPUAccelerator *accelerator() const { return accelerator_; }
    void blit(const uint8_t *pixels, uint32_t rowBytes, const IOAccelBounds &rect);
    void readBackScreen(const macgl_rect &rect);
    void copyScreen(uint8_t *pixels, uint32_t rowBytes, const macgl_rect &rect);
    MacVirtIOGPUResource *copyScreenResource(uint64_t *width, uint64_t *height, uint64_t *generation, uint64_t *format);
    void retainScreen();
    void releaseScreen();
    void startAcceleratedUpdates();
    void stopAcceleratedUpdates();
    void synchronize(const macgl_rect &rect);
    IOReturn presentScreen(const macgl_present *present);
    IOReturn presentResource(MacVirtIOGPUResource *resource, const IOAccelDeviceRegion *region);
    IOReturn moveScreen(const IOAccelDeviceRegion *region, const IOAccelBounds &within, int32_t offsetX,
                        int32_t offsetY);
    IOReturn readResource(MacVirtIOGPUResource *resource, IOMemoryDescriptor *memory, uint64_t offset, uint32_t rowBytes,
                          uint32_t width, uint32_t height, uint32_t *readback);
    uint32_t screenGeneration() const { return generation_; }
    IOReturn unrefResource(uint32_t id);
    bool isCompositor(task_t task) const;

private:
    struct Mode {
        uint32_t width;
        uint32_t height;
    };
    enum {
        kMaxModes = 16,
        kCursorSize = 64,
        kSleepPowerState = 0,
        kDozePowerState = 1,
        kUsablePowerState = 2,
    };

    IOReturn command(const void *request, size_t size);
    bool createResource(uint32_t id, uint32_t format, uint32_t width, uint32_t height,
                        IOBufferMemoryDescriptor *backing);
    bool createTexture(uint32_t id, uint32_t format, uint32_t width, uint32_t height);
    bool createScreen(const Mode *m);
    bool setScanout(uint32_t resource, uint32_t width, uint32_t height);
    void queryEDID();
    bool queryDisplay();
    const Mode *mode(IODisplayModeID id) const;
    bool hostModeListed(IODisplayModeID id) const;
    void publishAcceleration();
    void publishBlitterPlugin();
    void displayChanged(IOInterruptEventSource *source, int count);
    void refresh(IOTimerEventSource *timer);
    void scheduleRefresh();
    bool clip(const Mode *m, int32_t x, int32_t y, int32_t width, int32_t height, virtio_gpu_rect *out) const;
    void updateHost(const virtio_gpu_rect &r);
    void readBack(const virtio_gpu_rect &r);
    void readBackStale();
    IOReturn createBlitContext();
    IOReturn prepareBlitContext();
    IOReturn submitBlits(IOBufferMemoryDescriptor *commands, uint32_t dwords);
    void destroyBlitContext();
    IOReturn attachToBlitContext(uint32_t resource);

    VirtIOGPU *gpu_ = nullptr;
    MacVirtIOGPUAccelerator *accelerator_ = nullptr;
    IOLock *lock_ = nullptr;
    IOBufferMemoryDescriptor *vram_ = nullptr;
    IOBufferMemoryDescriptor *cursor_ = nullptr;
    IOTimerEventSource *timer_ = nullptr;
    IOInterruptEventSource *displayEventSource_ = nullptr;
    MacVirtIOGPUResource *screen_ = nullptr; // under lock_
    uint32_t cursorResource_ = 0;
    uint32_t blitContext_ = 0;
    uint32_t moveResource_ = 0;
    Mode modes_[kMaxModes];
    unsigned modeCount_ = 0;
    IODisplayModeID currentMode_ = 1;
    IODisplayModeID defaultMode_ = 1;
    struct {
        IOFBInterruptProc proc;
        OSObject *target;
        void *ref;
    } connectInterrupt_ = {}; // under lock_
    /* In the work loop gate. */
    enum { kConnectDone, kConnectSignalled, kConnectProbed } connectState_ = kConnectDone;
    uint32_t hotX_ = 0;
    uint32_t hotY_ = 0;
    SInt32 cursorX_ = 0;
    SInt32 cursorY_ = 0;
    bool cursorVisible_ = false;
    bool cursorDirty_ = true;
    unsigned screenClients_ = 0;
    unsigned updateClients_ = 0;
    unsigned long powerState_ = kUsablePowerState; // written under lock_, by setAttribute only
    bool softwareCursor_ = false;
    virtio_gpu_resp_edid edid_ = {}; // under lock_, as is refreshRate_
    IOFixed1616 refreshRate_ = 60 << 16;
    task_t compositor_ = nullptr;
    uint32_t generation_ = 1; // under lock_, as are the next
    virtio_gpu_rect stale_ = {};
    uint64_t readBackFence_ = 0;
    uint64_t presentFence_ = 0;
};

#endif
