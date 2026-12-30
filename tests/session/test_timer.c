/*
 *  _____  _   _  _____  _  _  _     
 * |_   _|| | | |/  ___|| |(_)| |     Steam    
 *   | |  | |_| |\ `--. | | _ | |__     In-Home
 *   | |  |  _  | `--. \| || || '_ \      Streaming
 *  _| |_ | | | |/\__/ /| || || |_) |       Library
 *  \___/ \_| |_/\____/ |_||_||_.__/
 *
 * Copyright (c) 2022 Mariotaku <https://github.com/mariotaku>.
 * 
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 * 
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 */
#include <unistd.h>
#include <stdio.h>
#include <assert.h>
#include <stdatomic.h>
#include "ihs_timer.h"
#include "ihs_thread.h"

typedef struct task_t {
    int timer;
    int id;
    // The counter is read from the main test thread and written from the timer
    // thread without any external lock; mark it atomic so TSan doesn't (correctly)
    // flag the access as a data race.
    atomic_int counter;
    int until;
} task_ctx_t;

static uint64_t task_run(int runCount, void *context);

static void task_end(void *context);

// For the re-entrancy regression test below.
typedef struct {
    IHS_Timer *timer;
    atomic_int reentrantCounter;
    atomic_int endFired;
} reentrant_ctx_t;

static uint64_t reentrant_inner_run(int runCount, void *context);
static void reentrant_end(void *context);

/** Waits for the timer's thread to count to `target`, however busy the machine is. */
static void wait_for(atomic_int *counter, int target) {
    for (int waited = 0; atomic_load(counter) < target; ++waited) {
        assert(waited < 10000);
        usleep(1000);
    }
}

static uint64_t count_run(int runCount, void *context) {
    (void) runCount;
    atomic_fetch_add((atomic_int *) context, 1);
    return 1;
}

static void create_and_destroy(void *context) {
    (void) context;
    for (int i = 0; i < 200; ++i) {
        IHS_Timer *timer = IHS_TimerCreate();
        atomic_int counter = 0;
        IHS_TimerTaskStart(timer, count_run, NULL, 0, &counter);
        wait_for(&counter, 1);
        IHS_TimerDestroy(timer);
        // Not run again once destroyed.
        int destroyed = atomic_load(&counter);
        if (i % 20 == 0) usleep(3000);
        assert(atomic_load(&counter) == destroyed);
    }
}

/** As sessions start and end on threads of their own: a timer made while the last other one goes runs all the same. */
static void test_create_while_destroyed(void) {
    IHS_Thread *threads[2];
    for (int i = 0; i < 2; ++i) threads[i] = IHS_ThreadCreate(create_and_destroy, "timers", NULL);
    for (int i = 0; i < 2; ++i) IHS_ThreadJoin(threads[i]);
}

int main(int argc, char *argv[]) {
    (void) argc;
    (void) argv;

    IHS_TimerInit();
    IHS_Timer *timer1 = IHS_TimerCreate();
    IHS_Timer *timer2 = IHS_TimerCreate();

    task_ctx_t timer1_ctx1 = {.timer = 1, .id = 2, .counter = 0};
    IHS_TimerTask *timer1_task1 = IHS_TimerTaskStart(timer1, task_run, task_end, 0, &timer1_ctx1);
    task_ctx_t timer1_ctx2 = {.timer = 1, .id = 1, .counter = 0, .until = 3};
    IHS_TimerTaskStart(timer1, task_run, NULL, 0, &timer1_ctx2);
    task_ctx_t timer2_ctx1 = {.timer = 2, .id = 1, .counter = 0, .until = 5};
    IHS_TimerTaskStart(timer2, task_run, NULL, 0, &timer2_ctx1);
    task_ctx_t timer2_ctx2 = {.timer = 2, .id = 2, .counter = 0, 7};
    IHS_TimerTaskStart(timer2, task_run, NULL, 0, &timer2_ctx2);

    sleep(1);
    assert(IHS_TimerTaskGetContext(timer1_task1) == &timer1_ctx1);
    // Not after this: the timer's thread frees the task as it ends it.
    IHS_TimerTaskStop(timer1_task1);
    sleep(1);

    // Regression: IHS_TimerTaskStopImmediate previously passed `timer` instead of `task`
    // to the queue predicate, so the task was never removed and kept firing.
    task_ctx_t stopImmCtx = {.timer = 99, .id = 99, .counter = 0, .until = 0};
    IHS_TimerTask *stopImmTask = IHS_TimerTaskStart(timer1, task_run, task_end, 100, &stopImmCtx);
    wait_for(&stopImmCtx.counter, 2);
    IHS_TimerTaskStopImmediate(stopImmTask);
    int atStop = stopImmCtx.counter;
    usleep(350 * 1000);
    assert(stopImmCtx.counter == atStop);

    // Contract guard: IHS_TimerTaskStopImmediate's end callback must be safe to call
    // back into the timer subsystem. Today the SDL mutex backend is recursive so even
    // a same-mutex re-entry would succeed, but the refactor (snapshot end+context
    // under the lock, invoke after unlock) protects against an AB-BA deadlock with
    // the timer worker thread (which acquires state.lock then timer->mutex). This
    // test exercises the re-entry path so any regression — including switching to a
    // non-recursive mutex backend — surfaces here.
    reentrant_ctx_t reentrantCtx = {.timer = timer1, .reentrantCounter = 0, .endFired = 0};
    IHS_TimerTask *outer = IHS_TimerTaskStart(timer1, task_run,
        reentrant_end, 1000000, &reentrantCtx);
    IHS_TimerTaskStopImmediate(outer);
    assert(reentrantCtx.endFired == 1);
    // The inner task (started from the end callback) must fire.
    wait_for(&reentrantCtx.reentrantCounter, 1);

    IHS_TimerDestroy(timer1);
    IHS_TimerDestroy(timer2);
    test_create_while_destroyed();
    IHS_TimerQuit();

    // And once more, after it was quit; without a timer, too.
    IHS_TimerInit();
    create_and_destroy(NULL);
    IHS_TimerQuit();
    IHS_TimerInit();
    IHS_TimerQuit();

    assert(timer1_ctx1.counter < 20);
    assert(timer1_ctx2.counter == 3);
    assert(timer2_ctx1.counter == 5);
    assert(timer2_ctx2.counter == 7);
    return 0;
}

static uint64_t task_run(int runCount, void *context) {
    task_ctx_t *task = context;
    assert(runCount == task->counter);
    task->counter++;
    printf("Timer #%d task %d counter %d\n", task->timer, task->id, task->counter);
    if (task->until > 0 && task->counter >= task->until) {
        return 0;
    }
    return 100;
}

static void task_end(void *context) {
    (void) context;
    printf("Timer has ended\n");
}

static uint64_t reentrant_inner_run(int runCount, void *context) {
    (void) runCount;
    reentrant_ctx_t *ctx = context;
    ctx->reentrantCounter++;
    if (ctx->reentrantCounter >= 3) return 0;
    return 50;
}

static void reentrant_end(void *context) {
    reentrant_ctx_t *ctx = context;
    ctx->endFired++;
    // Re-enter the timer subsystem from inside the end callback. Pre-fix this
    // would deadlock on timer->mutex; post-fix it succeeds because StopImmediate
    // released the lock before invoking us.
    IHS_TimerTaskStart(ctx->timer, reentrant_inner_run, NULL, 50, ctx);
}