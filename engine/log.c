#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "macgl.h"
#include "macgl_dispatch.h"

bool macgl_debug;

__attribute__((constructor)) static void read_environment(void)
{
    macgl_debug = getenv("MACGL_DEBUG") != NULL;
}

void macgl_log(const char *fmt, ...)
{
    va_list args;

    if (!macgl_debug)
        return;
    va_start(args, fmt);
    fputs("macgl: ", stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}

static long unimplemented(void)
{
    return 0;
}

void *macgl_unimplemented_stub(unsigned index)
{
    macgl_log("unimplemented: %s", macgl_dispatch_gl_name(index));
    return (void *)unimplemented;
}
