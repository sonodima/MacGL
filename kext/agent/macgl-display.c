#include <Carbon/Carbon.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>

#include "macgl_abi.h"

static io_service_t framebuffer;
static size_t followed_width, followed_height;

static size_t host_size(CFStringRef key)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(framebuffer, key, NULL, 0);
    long long size = 0;

    if (value) {
        CFNumberGetValue(value, kCFNumberLongLongType, &size);
        CFRelease(value);
    }
    return (size_t)size;
}

static void follow_host(void)
{
    size_t width = host_size(CFSTR(MACGL_HOST_WIDTH_KEY)), height = host_size(CFSTR(MACGL_HOST_HEIGHT_KEY));
    CGDirectDisplayID display = CGMainDisplayID();
    CFArrayRef modes;

    if (!width || (width == followed_width && height == followed_height))
        return;
    modes = CGDisplayCopyAllDisplayModes(display, NULL);
    if (!modes)
        return;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;

        if (CGDisplayModeGetWidth(mode) != width || CGDisplayModeGetHeight(mode) != height)
            continue;
        if (CGBeginDisplayConfiguration(&config) == kCGErrorSuccess) {
            CGConfigureDisplayWithDisplayMode(config, display, mode, NULL);
            /* App-only on purpose: a permanent switch fights WindowServer's own restores at login and after a session
             * switch. */
            if (CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly) == kCGErrorSuccess) {
                followed_width = width;
                followed_height = height;
            }
        }
        break;
    }
    CFRelease(modes);
}

static void framebuffer_message(void *context, io_service_t service, natural_t type, void *argument)
{
    if (type == kIOMessageServicePropertyChange)
        follow_host();
}

int main(void)
{
    IONotificationPortRef port = IONotificationPortCreate(kIOMasterPortDefault);
    io_object_t notification;
    EventRef event;

    framebuffer = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(MACGL_FRAMEBUFFER_CLASS));
    if (!framebuffer)
        return 0;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    IOServiceAddInterestNotification(port, framebuffer, kIOGeneralInterest, framebuffer_message, NULL, &notification);
    follow_host();
    /* WindowServer waits for each client to take its reconfiguration events, which a bare CFRunLoop does not do. */
    while (ReceiveNextEvent(0, NULL, kEventDurationForever, true, &event) == noErr) {
        SendEventToEventTarget(event, GetEventDispatcherTarget());
        ReleaseEvent(event);
    }
    return 0;
}
