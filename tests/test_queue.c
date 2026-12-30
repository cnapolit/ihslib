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

// IHS_QueuePollEach while its callbacks change the queue, as a timer's task does when it starts another.

#include <assert.h>
#include <stdio.h>

#include "ihs_queue.h"

struct IHS_QueueItem {
    int id;
    int append;     // the id of an item its predicate appends; 0 for none
    bool finished;  // what its predicate returns
    int seen;
};

static int destroyed;

static IHS_QueueItem *Append(IHS_Queue *queue, int id, int append, bool finished) {
    IHS_QueueItem *item = IHS_QueueItemObtain(queue);
    item->id = id;
    item->append = append;
    item->finished = finished;
    IHS_QueueAppend(queue, item);
    return item;
}

static bool Visit(IHS_QueueItem *item, void *context) {
    item->seen++;
    if (item->append) {
        Append(context, item->append, 0, false);
        item->append = 0;
    }
    return item->finished;
}

static void Destroy(IHS_QueueItem *item, void *context) {
    (void) item;
    (void) context;
    destroyed++;
}

static bool HasId(IHS_QueueItem *item, void *context) {
    return item->id == *(int *) context;
}

// The item the predicate appended is in the queue afterwards.
static void Check(bool before, bool finished) {
    IHS_Queue *queue = IHS_QueueCreate(sizeof(IHS_QueueItem));
    destroyed = 0;
    if (before) {
        Append(queue, 1, 0, false);
    }
    Append(queue, 2, 3, finished);
    IHS_QueuePollEach(queue, Visit, queue, Destroy, NULL);
    assert(destroyed == (finished ? 1 : 0));

    int appended = 3;
    IHS_QueueItem *item = IHS_QueuePollBy(queue, HasId, &appended);
    assert(item != NULL);
    IHS_QueueItemFree(item);
    IHS_QueueDestroy(queue, NULL, NULL);
}

int main(void) {
    Check(false, false);
    Check(true, false);
    Check(false, true);
    Check(true, true);
    printf("queue tests OK\n");
    return 0;
}
