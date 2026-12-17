/* Unit tests verifying SS4S_FeedGuard's waiter-gated condvar broadcast.
 *
 * Compiled directly with ../src/feed_guard.c and a counting mutex/cond
 * shim so we can assert zero SS4S_CondBroadcast calls during steady-state
 * Acquire/Release cycles and reliable wakeups when Close or BeginExclusive
 * is waiting. */

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "feed_guard.h"

struct SS4S_Mutex {
    pthread_mutex_t inner;
};

struct SS4S_Cond {
    pthread_cond_t inner;
};

static atomic_int g_broadcast_count = 0;

SS4S_Mutex *SS4S_MutexCreate(void) {
    SS4S_Mutex *m = malloc(sizeof(*m));
    assert(m != NULL);
    pthread_mutex_init(&m->inner, NULL);
    return m;
}

void SS4S_MutexLockEx(SS4S_Mutex *m, const char *caller) {
    (void) caller;
    pthread_mutex_lock(&m->inner);
}

void SS4S_MutexUnlockEx(SS4S_Mutex *m, const char *caller) {
    (void) caller;
    pthread_mutex_unlock(&m->inner);
}

void SS4S_MutexDestroy(SS4S_Mutex *m) {
    pthread_mutex_destroy(&m->inner);
    free(m);
}

SS4S_Cond *SS4S_CondCreate(void) {
    SS4S_Cond *c = malloc(sizeof(*c));
    assert(c != NULL);
    pthread_cond_init(&c->inner, NULL);
    return c;
}

void SS4S_CondWait(SS4S_Cond *c, SS4S_Mutex *m) {
    pthread_cond_wait(&c->inner, &m->inner);
}

void SS4S_CondBroadcast(SS4S_Cond *c) {
    atomic_fetch_add(&g_broadcast_count, 1);
    pthread_cond_broadcast(&c->inner);
}

void SS4S_CondDestroy(SS4S_Cond *c) {
    pthread_cond_destroy(&c->inner);
    free(c);
}

static int instance_a = 1;

static void *steady_feeder(void *arg) {
    SS4S_FeedGuard *g = arg;
    for (int i = 0; i < 500; i++) {
        void *inst = SS4S_FeedGuardAcquire(g);
        assert(inst == &instance_a);
        SS4S_FeedGuardRelease(g);
    }
    return NULL;
}

static void test_steady_state_zero_broadcasts(void) {
    atomic_store(&g_broadcast_count, 0);

    SS4S_FeedGuard g;
    SS4S_FeedGuardInit(&g);
    assert(SS4S_FeedGuardOpen(&g, &instance_a));

    /* Single-threaded steady-state cycles. */
    for (int i = 0; i < 1000; i++) {
        void *inst = SS4S_FeedGuardAcquire(&g);
        assert(inst == &instance_a);
        SS4S_FeedGuardRelease(&g);
    }
    assert(atomic_load(&g_broadcast_count) == 0);

    /* Multi-threaded steady-state cycles. */
    pthread_t threads[4];
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&threads[i], NULL, steady_feeder, &g) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
    }
    assert(atomic_load(&g_broadcast_count) == 0);

    assert(SS4S_FeedGuardClose(&g) == &instance_a);
    assert(atomic_load(&g_broadcast_count) == 0);
    SS4S_FeedGuardDeinit(&g);
}

typedef struct {
    SS4S_FeedGuard *guard;
    void *result;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
} waiter_ctx_t;

static void *close_waiter(void *arg) {
    waiter_ctx_t *ctx = arg;
    ctx->result = SS4S_FeedGuardClose(ctx->guard);
    pthread_mutex_lock(&ctx->mu);
    ctx->done = true;
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

static void *exclusive_waiter(void *arg) {
    waiter_ctx_t *ctx = arg;
    ctx->result = SS4S_FeedGuardBeginExclusive(ctx->guard);
    if (ctx->result != NULL) {
        SS4S_FeedGuardEndExclusive(ctx->guard);
    }
    pthread_mutex_lock(&ctx->mu);
    ctx->done = true;
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->mu);
    return NULL;
}

static void wait_until_guard_has_waiter(SS4S_FeedGuard *g) {
    for (int i = 0; i < 1000; i++) {
        SS4S_MutexLockEx(g->mutex, NULL);
        int w = g->waiters;
        SS4S_MutexUnlockEx(g->mutex, NULL);
        if (w > 0) {
            return;
        }
        usleep(1000);
    }
    assert(false && "timed out waiting for waiter to block in SS4S_CondWait");
}

static void test_close_waiter_wakes_with_broadcast(void) {
    atomic_store(&g_broadcast_count, 0);

    SS4S_FeedGuard g;
    SS4S_FeedGuardInit(&g);
    assert(SS4S_FeedGuardOpen(&g, &instance_a));

    /* Hold an in-flight feed reference. */
    assert(SS4S_FeedGuardAcquire(&g) == &instance_a);

    waiter_ctx_t ctx = {
        .guard = &g,
        .result = NULL,
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
        .done = false,
    };
    pthread_t t;
    assert(pthread_create(&t, NULL, close_waiter, &ctx) == 0);

    wait_until_guard_has_waiter(&g);
    assert(atomic_load(&g_broadcast_count) == 0);

    /* Releasing the last in-flight ref must broadcast and wake Close. */
    SS4S_FeedGuardRelease(&g);
    pthread_join(t, NULL);
    assert(ctx.done);
    assert(ctx.result == &instance_a);
    assert(atomic_load(&g_broadcast_count) == 1);

    SS4S_FeedGuardDeinit(&g);
}

static void test_exclusive_waiter_wakes_with_broadcast(void) {
    atomic_store(&g_broadcast_count, 0);

    SS4S_FeedGuard g;
    SS4S_FeedGuardInit(&g);
    assert(SS4S_FeedGuardOpen(&g, &instance_a));

    assert(SS4S_FeedGuardAcquire(&g) == &instance_a);

    waiter_ctx_t ctx = {
        .guard = &g,
        .result = NULL,
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
        .done = false,
    };
    pthread_t t;
    assert(pthread_create(&t, NULL, exclusive_waiter, &ctx) == 0);

    wait_until_guard_has_waiter(&g);
    assert(atomic_load(&g_broadcast_count) == 0);

    /* Release wakes BeginExclusive (+1 broadcast), and EndExclusive also broadcasts (+1). */
    SS4S_FeedGuardRelease(&g);
    pthread_join(t, NULL);
    assert(ctx.done);
    assert(ctx.result == &instance_a);
    assert(atomic_load(&g_broadcast_count) == 2);

    assert(SS4S_FeedGuardClose(&g) == &instance_a);
    SS4S_FeedGuardDeinit(&g);
}

int main(void) {
    test_steady_state_zero_broadcasts();
    printf("test_steady_state_zero_broadcasts: OK\n");
    test_close_waiter_wakes_with_broadcast();
    printf("test_close_waiter_wakes_with_broadcast: OK\n");
    test_exclusive_waiter_wakes_with_broadcast();
    printf("test_exclusive_waiter_wakes_with_broadcast: OK\n");
    return 0;
}
