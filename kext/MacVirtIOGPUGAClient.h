#ifndef MAC_VIRTIO_GPU_GA_CLIENT_H
#define MAC_VIRTIO_GPU_GA_CLIENT_H

#include <IOKit/IOUserClient.h>

#include "macgl_abi.h"

class MacVirtIOGPU;

class MacVirtIOGPUGAClient : public IOUserClient {
    OSDeclareDefaultStructors(MacVirtIOGPUGAClient)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

private:
    static IOReturn synchronize(MacVirtIOGPUGAClient *self, void *, IOExternalMethodArguments *args);
    static IOReturn copyRegion(MacVirtIOGPUGAClient *self, void *, IOExternalMethodArguments *args);
    static const IOExternalMethodDispatch methods_[MACGL_GA_METHOD_COUNT];

    MacVirtIOGPU *framebuffer_ = nullptr;
    volatile UInt32 synchronizing_ = 0;
};

#endif
