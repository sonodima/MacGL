#ifndef MACGL_DISPATCH_H
#define MACGL_DISPATCH_H

#include <OpenGL/CGLContext.h>
#include <mach/mach_types.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

#define MACGL_DISPATCH_SLOT(member) (offsetof(GLIFunctionDispatch, member) / sizeof(void *))

extern const unsigned macgl_dispatch_count;
extern void *macgl_procs[];
extern void *macgl_thunks[];

unsigned macgl_dispatch_resolve(void *(*getproc)(const char *));
const char *macgl_dispatch_gl_name(unsigned index);
void macgl_dispatch_install(GLIFunctionDispatch *disp, GLIFunctionDispatch *park, unsigned count);

void macgl_bind_rend(GLIContext rend);
void macgl_iosurface_refresh_bound(GLIContext rend);
void *macgl_unimplemented_stub(unsigned index);

/* Every engine entry point holds its context: CGL calls in from any thread, but Mesa and the virgl context serve one
 * thread at a time. Recursive, because a context can be copied onto itself. */
struct macgl_entry {
    int count; /* the holder and the waiters */
    unsigned depth;
    pthread_t holder;
    semaphore_t semaphore;
};

void macgl_entry_wait(struct macgl_entry *entry);
void macgl_entry_wake(struct macgl_entry *entry);

static inline void macgl_context_enter(GLIContext rend)
{
    struct macgl_entry *entry = (struct macgl_entry *)rend;
    pthread_t self = pthread_self();

    if (pthread_equal(__atomic_load_n(&entry->holder, __ATOMIC_RELAXED), self)) {
        entry->depth++;
        return;
    }
    if (__atomic_add_fetch(&entry->count, 1, __ATOMIC_ACQ_REL) > 1)
        macgl_entry_wait(entry);
    __atomic_store_n(&entry->holder, self, __ATOMIC_RELAXED);
    entry->depth = 1;
}

static inline void macgl_context_leave(GLIContext rend)
{
    struct macgl_entry *entry = (struct macgl_entry *)rend;

    if (--entry->depth > 0)
        return;
    __atomic_store_n(&entry->holder, NULL, __ATOMIC_RELAXED);
    if (__atomic_sub_fetch(&entry->count, 1, __ATOMIC_ACQ_REL) > 0)
        macgl_entry_wake(entry);
}

#endif
