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

#include <stdbool.h>
#include <time.h>
#include <assert.h>
#include <unistd.h>

#include "ihs_timer.h"
#include "ihs_thread.h"
#include "ihs_queue.h"

struct IHS_Timer {
    IHS_Queue *tasks;
    IHS_Mutex *mutex;
};

struct IHS_TimerTask {
    IHS_Timer *timer;
    IHS_TimerRunFunction *run;
    IHS_TimerEndFunction *end;
    void *context;
    uint64_t nextExecution;
    int runCount;
};

static struct {
    IHS_Queue *timers;
    IHS_Mutex *lock;
    /** Signalled as there is a timer to run, or `quit` is set. */
    IHS_Cond *changed;
    /** Runs every timer, from the first one created until IHS_TimerQuit; it sleeps while there is none. */
    IHS_Thread *thread;
    bool quit;
} state = {NULL, NULL, NULL, NULL, false};

static void TimerThreadWorker();

static bool ItemIdentical(IHS_QueueItem *item, void *context);

/*
 * Timer functions
 */


static bool TimerExecute(IHS_Timer *timer, void *context);

static void TimerDestroy(IHS_Timer *timer, void *context);

/*
 * Task functions
 */

static bool TaskExecute(IHS_TimerTask *task, IHS_Timer *timer);

static void TaskDestroy(IHS_TimerTask *task, IHS_Timer *timer);

void IHS_TimerInit() {
    state.lock = IHS_MutexCreate();
    state.changed = IHS_CondCreate();
    state.quit = false;
    state.timers = IHS_QueueCreate(sizeof(IHS_Timer));
}

void IHS_TimerQuit() {
    IHS_MutexLock(state.lock);
    state.quit = true;
    IHS_CondSignal(state.changed);
    IHS_Thread *thread = state.thread;
    state.thread = NULL;
    IHS_MutexUnlock(state.lock);
    if (thread != NULL) {
        IHS_ThreadJoin(thread);
    }
    IHS_MutexLock(state.lock);
    IHS_QueueDestroy(state.timers, (IHS_QueueConsumerFunction *) TimerDestroy, NULL);
    IHS_MutexUnlock(state.lock);
    IHS_CondDestroy(state.changed);
    IHS_MutexDestroy(state.lock);
}

IHS_Timer *IHS_TimerCreate() {
    IHS_MutexLock(state.lock);
    IHS_Timer *timer = (IHS_Timer *) IHS_QueueItemObtain(state.timers);
    timer->tasks = IHS_QueueCreate(sizeof(IHS_TimerTask));
    timer->mutex = IHS_MutexCreate();
    IHS_QueueAppend(state.timers, (IHS_QueueItem *) timer);
    if (state.thread == NULL) {
        state.thread = IHS_ThreadCreate(TimerThreadWorker, "IHS.Timer", NULL);
    }
    IHS_CondSignal(state.changed);
    IHS_MutexUnlock(state.lock);
    return (IHS_Timer *) timer;
}

void IHS_TimerDestroy(IHS_Timer *timer) {
    // The timers' thread holds this while it runs them, so it isn't at this one, and won't be again. It is left running:
    // stopping it with the last timer raced a timer created meanwhile, which then never ran.
    IHS_MutexLock(state.lock);
    IHS_Timer *matched = (IHS_Timer *) IHS_QueuePollBy(state.timers, ItemIdentical, timer);
    assert(matched == timer);
    TimerDestroy(matched, NULL);
    IHS_QueueItemFree((IHS_QueueItem *) matched);
    IHS_MutexUnlock(state.lock);
}

void IHS_TimerLock(IHS_Timer *timer) {
    assert(timer != NULL);
    IHS_MutexLock(timer->mutex);
}

void IHS_TimerUnlock(IHS_Timer *timer) {
    assert(timer != NULL);
    IHS_MutexUnlock(timer->mutex);
}

IHS_TimerTask *IHS_TimerTaskStart(IHS_Timer *timer, IHS_TimerRunFunction *run, IHS_TimerEndFunction *end,
                                  uint64_t timeout, void *context) {
    assert(timer != NULL);
    IHS_MutexLock(timer->mutex);
    if (timer->tasks == NULL) {
        IHS_MutexUnlock(timer->mutex);
        return NULL;
    }
    IHS_TimerTask *task = (IHS_TimerTask *) IHS_QueueItemObtain(timer->tasks);
    task->timer = timer;
    task->run = run;
    task->end = end;
    task->context = context;
    task->nextExecution = IHS_TimerNow() + timeout;
    IHS_QueueAppend(timer->tasks, (IHS_QueueItem *) task);
    IHS_MutexUnlock(timer->mutex);
    return task;
}

void IHS_TimerTaskStop(IHS_TimerTask *task) {
    assert(task != NULL);
    IHS_Timer *timer = task->timer;
    assert(timer != NULL);
    IHS_MutexLock(timer->mutex);
    task->nextExecution = 0;
    IHS_MutexUnlock(timer->mutex);
}

void IHS_TimerTaskRemove(IHS_TimerTask *task) {
    assert(task != NULL);
    IHS_Timer *timer = task->timer;
    assert(timer != NULL);
    IHS_MutexLock(timer->mutex);
    IHS_QueueItem *removed = IHS_QueuePollBy(timer->tasks, ItemIdentical, task);
    assert(removed != NULL);
    IHS_QueueItemFree(removed);
    IHS_MutexUnlock(timer->mutex);
}

void IHS_TimerTaskStopImmediate(IHS_TimerTask *task) {
    assert(task != NULL);
    IHS_Timer *timer = task->timer;
    assert(timer != NULL);
    // Snapshot the end callback under timer->mutex, then release before invoking it.
    // SDL mutexes are recursive so the same-thread re-entry on timer->mutex would
    // succeed — but the timer worker thread acquires state.lock then timer->mutex,
    // so a callback that touches state.lock (e.g. IHS_TimerDestroy from a user
    // disconnect handler) would create an AB-BA deadlock against the worker. The
    // refactor makes the contract explicit: end callbacks always run unlocked.
    IHS_MutexLock(timer->mutex);
    IHS_TimerTask *removed = (IHS_TimerTask *) IHS_QueuePollBy(timer->tasks, ItemIdentical, task);
    IHS_TimerEndFunction *end = NULL;
    void *context = NULL;
    if (removed != NULL) {
        end = removed->end;
        context = removed->context;
        IHS_QueueItemFree((IHS_QueueItem *) removed);
    }
    IHS_MutexUnlock(timer->mutex);
    if (end != NULL) {
        end(context);
    }
}

void *IHS_TimerTaskGetContext(IHS_TimerTask *task) {
    assert(task != NULL);
    return task->context;
}

int IHS_TimerTaskGetRunCount(const IHS_TimerTask *task) {
    assert(task != NULL);
    return task->runCount;
}

uint64_t IHS_TimerNow() {
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    // Cast to uint64_t before multiply: on platforms where time_t is 32-bit,
    // `tp.tv_sec * 1000` overflows at ~2.4M seconds of monotonic uptime.
    return (uint64_t) tp.tv_sec * 1000 + tp.tv_nsec / 1000000;
}

static void TimerThreadWorker() {
    while (true) {
        IHS_MutexLock(state.lock);
        while (!state.quit && IHS_QueueIsEmpty(state.timers)) {
            IHS_CondWait(state.changed, state.lock);
        }
        if (state.quit) {
            IHS_MutexUnlock(state.lock);
            return;
        }
        IHS_QueuePollEach(state.timers, (IHS_QueuePredicateFunction *) TimerExecute, NULL,
                          (IHS_QueueConsumerFunction *) TimerDestroy, NULL);
        IHS_MutexUnlock(state.lock);
        usleep(1000);
    }
}

static bool ItemIdentical(IHS_QueueItem *item, void *context) {
    return (void *) item == context;
}

/*
 * Timer functions
 */

static bool TimerExecute(IHS_Timer *timer, void *context) {
    (void) context;
    if (timer->tasks == NULL) {
        return true;
    }
    IHS_MutexLock(timer->mutex);
    IHS_QueuePollEach(timer->tasks, (IHS_QueuePredicateFunction *) TaskExecute, timer,
                      (IHS_QueueConsumerFunction *) TaskDestroy, timer);
    IHS_MutexUnlock(timer->mutex);
    return false;
}

static void TimerDestroy(IHS_Timer *timer, void *context) {
    (void) context;
    IHS_MutexLock(timer->mutex);
    IHS_QueueDestroy(timer->tasks, (IHS_QueueConsumerFunction *) TaskDestroy, timer);
    timer->tasks = NULL;
    IHS_MutexUnlock(timer->mutex);
    IHS_MutexDestroy(timer->mutex);
}

/*
 * Task functions
 */

static bool TaskExecute(IHS_TimerTask *task, IHS_Timer *timer) {
    (void) timer;
    if (task->nextExecution == 0) {
        return true;
    }
    if (task->nextExecution > IHS_TimerNow()) {
        return false;
    }
    uint64_t timeout = task->run(task->runCount, task->context);
    task->runCount += 1;
    if (timeout == 0) {
        return true;
    }
    task->nextExecution = IHS_TimerNow() + timeout;
    return false;
}

static void TaskDestroy(IHS_TimerTask *task, IHS_Timer *timer) {
    (void) timer;
    if (task->end) {
        task->end(task->context);
    }
}