#include "MacVirtIOGPUGAClient.h"

#include "MacVirtIOGPU.h"
#include "MacVirtIOGPUAccelerator.h"
#include "MacVirtIOGPUSurface.h"

#define super IOUserClient
OSDefineMetaClassAndStructors(MacVirtIOGPUGAClient, IOUserClient)

const IOExternalMethodDispatch MacVirtIOGPUGAClient::methods_[MACGL_GA_METHOD_COUNT] = {
    { (IOExternalMethodAction)&synchronize, 4, 0, 0, 0 },
    { (IOExternalMethodAction)&copyRegion, 4, kIOUCVariableStructureSize, 0, 0 },
};

bool MacVirtIOGPUGAClient::start(IOService *provider)
{
    framebuffer_ = OSDynamicCast(MacVirtIOGPU, provider);
    return framebuffer_ && super::start(provider);
}

void MacVirtIOGPUGAClient::stop(IOService *provider)
{
    if (synchronizing_)
        framebuffer_->stopAcceleratedUpdates();
    super::stop(provider);
}

IOReturn MacVirtIOGPUGAClient::clientClose()
{
    terminate();
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUGAClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (selector >= MACGL_GA_METHOD_COUNT)
        return kIOReturnBadArgument;
    return super::externalMethod(selector, args, const_cast<IOExternalMethodDispatch *>(&methods_[selector]), this,
                                 nullptr);
}

IOReturn MacVirtIOGPUGAClient::synchronize(MacVirtIOGPUGAClient *self, void *, IOExternalMethodArguments *args)
{
    const uint64_t *in = args->scalarInput;

    /* The timer stops at the first report, not when the client opens: the screen keeps updating if none comes. */
    if (OSCompareAndSwap(0, 1, &self->synchronizing_))
        self->framebuffer_->startAcceleratedUpdates();
    self->framebuffer_->synchronize({ (int32_t)in[0], (int32_t)in[1], (int32_t)in[2], (int32_t)in[3] });
    return kIOReturnSuccess;
}

IOReturn MacVirtIOGPUGAClient::copyRegion(MacVirtIOGPUGAClient *self, void *, IOExternalMethodArguments *args)
{
    const IOAccelDeviceRegion *region = static_cast<const IOAccelDeviceRegion *>(args->structureInput);
    MacVirtIOGPUAccelerator *accelerator = self->framebuffer_->accelerator();
    MacVirtIOGPUSurface *surface, *source = nullptr;
    IOReturn ret;

    if (!region || args->structureInputSize < sizeof(*region) ||
        args->structureInputSize < IOACCEL_SIZEOF_DEVICE_REGION(region))
        return kIOReturnBadArgument;
    surface = accelerator ? accelerator->findSurface((uint32_t)args->scalarInput[0]) : nullptr;
    if (surface && args->scalarInput[3])
        source = accelerator->findSurface((uint32_t)args->scalarInput[3]);
    if (!surface || (args->scalarInput[3] && !source) || surface->isPBuffer() || (source && source->isPBuffer()))
        ret = kIOReturnNotFound;
    else if (source)
        ret = surface->copySurface(source, region, (int32_t)args->scalarInput[1], (int32_t)args->scalarInput[2]);
    else
        ret = surface->copyScreen(region, (int32_t)args->scalarInput[1], (int32_t)args->scalarInput[2]);
    OSSafeReleaseNULL(source);
    OSSafeReleaseNULL(surface);
    return ret;
}
