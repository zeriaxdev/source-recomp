// Source's Coroutine_* API (libvstdlib): setjmp/longjmp stack-switching
// coroutines. A longjmp back into a suspended coroutine stack has no active
// recompiled C frame to resume, so the exported Coroutine_* entry points are
// interposed by the lifter (rt_guest_interpose) and backed here by one host
// thread per coroutine: the host thread keeps the coroutine's C frames parked
// while it is yielded, with its own guest stack (rt_foreign_thread_attach).
// Guest code keeps its own guest stack frames; the guest gate passes from the
// continuing thread to the coroutine thread on each switch.
#include "rt.h"
#include "modules.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CO_PARKED = 0, CO_RUNNING = 1, CO_FINISHED = 2 };
typedef struct Coroutine {
    int32_t handle;
    uint32_t func, param;
    int state, canceled, thread_started;
    pthread_t native;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct Coroutine *next;
} Coroutine;

static Coroutine *coroutines;
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t next_handle = 1;
static _Thread_local Coroutine *current;

static Coroutine *co_find(int32_t handle) {
    Coroutine *found = NULL;
    pthread_mutex_lock(&table_lock);
    for (Coroutine *co = coroutines; co; co = co->next) if (co->handle == handle) { found = co; break; }
    pthread_mutex_unlock(&table_lock);
    return found;
}

static void *co_thread(void *opaque) {
    Coroutine *co = opaque;
    pthread_mutex_lock(&co->lock);
    while (co->state != CO_RUNNING && !co->canceled) pthread_cond_wait(&co->cond, &co->lock);
    int canceled = co->canceled;
    pthread_mutex_unlock(&co->lock);
    if (canceled) {
        pthread_mutex_lock(&co->lock);
        co->state = CO_FINISHED;
        pthread_cond_broadcast(&co->cond);
        pthread_mutex_unlock(&co->lock);
        return NULL;
    }
    current = co;
    CPU *c = rt_foreign_thread_attach();
    rt_guest_enter();
    uint32_t argument = co->param;
    rt_invoke(c, co->func, &argument, 1);
    rt_guest_leave();
    current = NULL;
    pthread_mutex_lock(&co->lock);
    co->state = CO_FINISHED;
    pthread_cond_broadcast(&co->cond);
    pthread_mutex_unlock(&co->lock);
    rt_foreign_thread_detach();
    return NULL;
}

static int32_t co_create(uint32_t func, uint32_t param) {
    if (!func) return -1;
    Coroutine *co = calloc(1, sizeof(*co));
    if (!co) return -1;
    pthread_mutex_init(&co->lock, NULL);
    pthread_cond_init(&co->cond, NULL);
    co->func = func; co->param = param; co->state = CO_PARKED;
    pthread_mutex_lock(&table_lock);
    co->handle = next_handle++;
    co->next = coroutines; coroutines = co;
    pthread_mutex_unlock(&table_lock);
    if (pthread_create(&co->native, NULL, co_thread, co)) { co->state = CO_FINISHED; return -1; }
    co->thread_started = 1;
    return co->handle;
}

// Main-side resume: returns true while the coroutine is still parked (yielded),
// false when it finished or was canceled.
static int co_continue(Coroutine *co) {
    pthread_mutex_lock(&co->lock);
    if (co->state == CO_FINISHED || co->canceled) { pthread_mutex_unlock(&co->lock); return 0; }
    co->state = CO_RUNNING;
    pthread_cond_broadcast(&co->cond);
    pthread_mutex_unlock(&co->lock);
    unsigned saved = rt_guest_suspend();   // let the coroutine thread take the gate
    pthread_mutex_lock(&co->lock);
    while (co->state == CO_RUNNING) pthread_cond_wait(&co->cond, &co->lock);
    int running = co->state != CO_FINISHED;
    pthread_mutex_unlock(&co->lock);
    rt_guest_resume(saved);
    return running;
}

static void co_cancel(CPU *c, Coroutine *co) {
    pthread_mutex_lock(&co->lock);
    co->canceled = 1;
    co->state = CO_RUNNING;   // wake a parked coroutine so its thread can exit
    pthread_cond_broadcast(&co->cond);
    pthread_mutex_unlock(&co->lock);
    if (co == current) {
        // Cancelling the running coroutine: drop the gate and end this thread.
        current = NULL;
        rt_guest_suspend();
        rt_foreign_thread_detach();
        pthread_exit(NULL);
    }
    (void)c;
}

// Called on the coroutine thread (inside the interposed Coroutine_YieldToMain).
static void co_yield_to_main(void) {
    Coroutine *co = current;
    if (!co) return;
    unsigned saved = rt_guest_suspend();   // hand the gate to the continuing thread
    pthread_mutex_lock(&co->lock);
    co->state = CO_PARKED;
    pthread_cond_broadcast(&co->cond);
    while (co->state != CO_RUNNING && !co->canceled) pthread_cond_wait(&co->cond, &co->lock);
    int canceled = co->canceled;
    pthread_mutex_unlock(&co->lock);
    if (canceled) {
        current = NULL;
        rt_foreign_thread_detach();
        pthread_exit(NULL);
    }
    rt_guest_resume(saved);   // retake the gate once the continuing thread yielded it
}

// Entry point called by the generated stubs emitted instead of the guest
// libvstdlib Coroutine_* bodies (tools/lift.py).
void rt_guest_interpose(CPU *c, const char *name) {
    if (!strcmp(name, "Coroutine_Create")) {
        c->eax = (uint32_t)co_create(rt_arg32(c, 0), rt_arg32(c, 1));
    } else if (!strcmp(name, "Coroutine_Continue")) {
        Coroutine *co = co_find((int32_t)rt_arg32(c, 0));
        c->eax = co ? (co_continue(co) ? 1u : 0u) : 0u;
    } else if (!strcmp(name, "Coroutine_Cancel")) {
        Coroutine *co = co_find((int32_t)rt_arg32(c, 0));
        if (co) co_cancel(c, co);
    } else if (!strcmp(name, "Coroutine_YieldToMain")) {
        co_yield_to_main();
    } else if (!strcmp(name, "Coroutine_IsActive") || !strcmp(name, "Coroutine_GetCurrentlyActive")) {
        c->eax = current ? (uint32_t)current->handle : (strcmp(name, "Coroutine_IsActive") ? 0xffffffffu : 0u);
    } else if (!strcmp(name, "Coroutine_GetStackDepth")) {
        c->eax = current ? 0x400u : 0u;
    } else if (!strcmp(name, "Coroutine_Test")) {
        c->eax = 0;   // no guest self-test without the guest stacks
    } else {
        // Coroutine_ReleaseThreadMemory, DebugBreak, DebugAssert, ValidateGlobals: nothing to do
    }
    rt_return(c);
}
