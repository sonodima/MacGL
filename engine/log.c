#include <stdarg.h>
#include <stdio.h>

#include "macgl.h"
#include "macgl_dispatch.h"

void macgl_log(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    fputs("MacGL: ", stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}

long macgl_unimplemented(void)
{
    return 0;
}
