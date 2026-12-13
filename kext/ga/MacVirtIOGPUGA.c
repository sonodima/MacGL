#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/graphics/IOGraphicsInterface.h>
#include <stdlib.h>

#include "macgl_abi.h"

#define FACTORY_ID                                                                                        \
    CFUUIDGetConstantUUIDWithBytes(NULL, 0x35, 0x09, 0x48, 0xE4, 0xCB, 0x7A, 0x46, 0x23, 0x9E, 0x5F, 0xFB, \
                                   0xEA, 0x2C, 0x3B, 0x79, 0x0A)

struct accelerator {
    IOGraphicsAcceleratorInterface *interface;
    CFUUIDRef factory;
    UInt32 refcount;
    io_connect_t connection;
    uint32_t destination;
};

static IOGraphicsAcceleratorInterface vtable;

static ULONG add_ref(void *self)
{
    return ++((struct accelerator *)self)->refcount;
}

static ULONG release(void *self)
{
    struct accelerator *a = self;
    CFUUIDRef factory = a->factory;

    if (--a->refcount)
        return a->refcount;
    free(a);
    CFPlugInRemoveInstanceForFactory(factory);
    CFRelease(factory);
    return 0;
}

static HRESULT query_interface(void *self, REFIID iid, LPVOID *out)
{
    CFUUIDRef id = CFUUIDCreateFromUUIDBytes(NULL, iid);
    bool known = CFEqual(id, IUnknownUUID) || CFEqual(id, kIOCFPlugInInterfaceID) ||
                 CFEqual(id, kIOGraphicsAcceleratorInterfaceID);

    CFRelease(id);
    if (!known) {
        *out = NULL;
        return E_NOINTERFACE;
    }
    add_ref(self);
    *out = self;
    return S_OK;
}

static IOReturn probe(void *self, CFDictionaryRef properties, io_service_t service, SInt32 *order)
{
    if (order)
        *order = 1000;
    return kIOReturnSuccess;
}

/* The kext refuses this connection to all but the compositor; the plugin starts anyway to offer the blitters. */
static IOReturn start(void *self, CFDictionaryRef properties, io_service_t service)
{
    IOServiceOpen(service, mach_task_self(), MACGL_GA_CLIENT_TYPE, &((struct accelerator *)self)->connection);
    return kIOReturnSuccess;
}

static IOReturn stop(void *self)
{
    struct accelerator *a = self;

    if (a->connection)
        IOServiceClose(a->connection);
    a->connection = 0;
    return kIOReturnSuccess;
}

static IOReturn succeed(void *self, IOOptionBits options)
{
    return kIOReturnSuccess;
}

static IOReturn copy_capabilities(void *self, FourCharCode select, CFTypeRef *capabilities)
{
    return kIOReturnUnsupported;
}

/* w and h are the right and bottom edges. */
static IOReturn synchronize(void *self, UInt32 options, UInt32 x, UInt32 y, UInt32 w, UInt32 h)
{
    struct accelerator *a = self;
    uint64_t rect[4] = { x, y, w - x, h - y };

    if (!(options & kIOBlitSynchronizeFlushHostWrites) || !a->connection || w <= x || h <= y)
        return kIOReturnSuccess;
    return IOConnectCallScalarMethod(a->connection, MACGL_GA_METHOD_SYNCHRONIZE, rect, 4, NULL, NULL);
}

static IOReturn get_beam_position(void *self, IOOptionBits options, SInt32 *position)
{
    return kIOReturnUnsupported;
}

static IOReturn allocate_surface(void *self, IOOptionBits options, IOBlitSurface *surface, void *cgsSurface)
{
    if (!(options & kIOBlitHasCGSSurface))
        return kIOReturnUnsupported;
    surface->interfaceRef = (IOBlitMemoryRef)cgsSurface;
    return kIOReturnSuccess;
}

static IOReturn free_surface(void *self, IOOptionBits options, IOBlitSurface *surface)
{
    surface->interfaceRef = NULL;
    return kIOReturnSuccess;
}

static IOReturn lock_surface(void *self, IOOptionBits options, IOBlitSurface *surface, vm_address_t *address)
{
    return kIOReturnUnsupported;
}

static IOReturn unlock_or_swap_surface(void *self, IOOptionBits options, IOBlitSurface *surface, IOOptionBits *swap)
{
    return kIOReturnUnsupported;
}

static IOReturn set_destination(void *self, IOOptionBits options, IOBlitSurface *surface)
{
    ((struct accelerator *)self)->destination =
        options & kIOBlitSurfaceDestination ? (uint32_t)(uintptr_t)surface->interfaceRef : 0;
    return kIOReturnSuccess;
}

static IOReturn unsupported_blit(void *self, IOOptionBits options, IOBlitType type, IOBlitSourceType source,
                                 IOBlitOperation *operation, void *data)
{
    return kIOReturnUnsupported;
}

/* For a copy between surfaces, source is kIOBlitSourceCGSSurface and data is the source's surface ID. */
static IOReturn copy_region(void *self, IOOptionBits options, IOBlitType type, IOBlitSourceType source,
                            IOBlitOperation *operation, void *data)
{
    struct accelerator *a = self;
    IOBlitCopyRegion *copy = (IOBlitCopyRegion *)operation;
    uint64_t in[4] = { a->destination, (uint64_t)copy->deltaX, (uint64_t)copy->deltaY,
                       (source & ~kIOBlitSourceIsSame) == kIOBlitSourceCGSSurface ? (uintptr_t)data : 0 };

    if (!a->destination || !a->connection)
        return kIOReturnUnsupported;
    return IOConnectCallMethod(a->connection, MACGL_GA_METHOD_COPY_REGION, in, 4, copy->region,
                               IOACCEL_SIZEOF_DEVICE_REGION(copy->region), NULL, NULL, NULL, NULL);
}

/* WindowServer composites with GL only when a copy and a fill blitter are offered; it does what they refuse on the
 * CPU. */
static IOReturn get_blitter(void *self, IOOptionBits options, IOBlitType type, IOBlitSourceType source,
                            IOBlitterPtr *blitter)
{
    if (type == kIOBlitTypeCopyRegion && source == kIOBlitSourceFramebuffer) {
        *blitter = copy_region;
        return kIOReturnSuccess;
    }
    if ((type != kIOBlitTypeCopyRects || source != kIOBlitSourceDefault) &&
        (type != kIOBlitTypeRects || source != kIOBlitSourceSolid))
        return kIOReturnUnsupported;
    *blitter = unsupported_blit;
    return kIOReturnSuccess;
}

__attribute__((visibility("default"))) void *MacVirtIOGPUGAFactory(CFAllocatorRef allocator, CFUUIDRef type)
{
    struct accelerator *a;

    if (!CFEqual(type, kIOGraphicsAcceleratorTypeID))
        return NULL;
    a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    vtable = (IOGraphicsAcceleratorInterface){
        .QueryInterface = query_interface,
        .AddRef = add_ref,
        .Release = release,
        .version = kCurrentGraphicsInterfaceVersion,
        .revision = kCurrentGraphicsInterfaceRevision,
        .Probe = probe,
        .Start = start,
        .Stop = stop,
        .Reset = succeed,
        .CopyCapabilities = copy_capabilities,
        .Flush = succeed,
        .Synchronize = synchronize,
        .GetBeamPosition = get_beam_position,
        .AllocateSurface = allocate_surface,
        .FreeSurface = free_surface,
        .LockSurface = lock_surface,
        .UnlockSurface = unlock_or_swap_surface,
        .SwapSurface = unlock_or_swap_surface,
        .SetDestination = set_destination,
        .GetBlitter = get_blitter,
        .WaitComplete = succeed,
    };
    a->interface = &vtable;
    a->factory = CFRetain(FACTORY_ID);
    a->refcount = 1;
    CFPlugInAddInstanceForFactory(a->factory);
    return a;
}
