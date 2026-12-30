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

#pragma once

#include <stdint.h>

typedef struct IHS_Timer IHS_Timer;
typedef struct IHS_TimerTask IHS_TimerTask;

typedef uint64_t (IHS_TimerRunFunction)(int runCount, void *context);

typedef void (IHS_TimerEndFunction)(void *context);

void IHS_TimerInit();

void IHS_TimerQuit();

/**
 * Create tasks instance. Start timer thread if not started
 * @return Timers instance
 */
IHS_Timer *IHS_TimerCreate();

/**
 * Destroy tasks instance. If all references are removed, destroy the timer
 * @param timer
 */
void IHS_TimerDestroy(IHS_Timer *timer);

/**
 * Hold off the timer's tasks: until it is unlocked, none of them runs or ends on the timer's thread.
 *
 * A task that ends, by itself or because it was stopped, is freed. So a handle to one that may end by itself is only
 * safe to keep where its run or end function clears it, and to read, use or replace with this lock held.
 *
 * Tasks run with this lock held, and take other locks (IHS_BaseLock) from there: take it before those, never after.
 * It is recursive, so a task may take it too.
 */
void IHS_TimerLock(IHS_Timer *timer);

void IHS_TimerUnlock(IHS_Timer *timer);

IHS_TimerTask *IHS_TimerTaskStart(IHS_Timer *timer, IHS_TimerRunFunction *run, IHS_TimerEndFunction *end,
                                  uint64_t timeout, void *context);

/**
 * Ask a timer task to stop. It will be ended and freed in next timer loop, so don't use it after this.
 * Its run function is not called again once this returns, unless this is called from that function.
 * @param task Timer task to stop
 */
void IHS_TimerTaskStop(IHS_TimerTask *task);

/**
 * Free the timer task without calling its end function, which is then left to the caller. Not from another task: it may
 * be the one the timer's thread goes to next.
 * @param task Timer task to remove
 */
void IHS_TimerTaskRemove(IHS_TimerTask *task);

/**
 * Stop and free the timer task immediately. Not from another task: it may be the one the timer's thread goes to next.
 * @param task Timer task to stop
 */
void IHS_TimerTaskStopImmediate(IHS_TimerTask *task);

void *IHS_TimerTaskGetContext(IHS_TimerTask *task);

int IHS_TimerTaskGetRunCount(const IHS_TimerTask *task);

uint64_t IHS_TimerNow();