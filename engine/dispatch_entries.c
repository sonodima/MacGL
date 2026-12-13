#include <dlfcn.h>
#include <stdio.h>

#include "gli.h"

/* The count is the system's only when argv[1] is Apple's engine. */
int main(int argc, char **argv)
{
    void *engine = argc == 2 ? dlopen(argv[1], RTLD_LAZY | RTLD_LOCAL) : NULL;
    __typeof__(gliGetInteger) *get_integer = engine ? dlsym(engine, "gliGetInteger") : NULL;
    GLint size = 0;

    if (!get_integer || get_integer(NULL, GLI_PARAM_DISPATCH_TABLE_SIZE, &size) != kCGLNoError || size <= 0) {
        fprintf(stderr, "%s: no dispatch table size in %s\n", argv[0], argc == 2 ? argv[1] : "(no engine given)");
        return 1;
    }
    printf("%u\n", (unsigned)(size / sizeof(void *)));
    return 0;
}
