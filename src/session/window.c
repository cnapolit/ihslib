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
#include "window.h"

#include <memory.h>
#include <stdlib.h>
#include <assert.h>

/* Steam's ceiling (kMaxWindowSize, asserted at 0x27404c), and the furthest ahead it places a packet (0x273dc4). */
#define WINDOW_MAX_CAPACITY 16384
#define WINDOW_MAX_OFFSET 0x3fff
#define WINDOW_MIN_CAPACITY 64
/* Packets in a row that can't be placed before the window starts again (ihslib's own, see Restarted). */
#define WINDOW_RESTART_REFUSALS 1024

struct IHS_SessionPacketsWindow {
    IHS_SessionWindowItem *data;
    /* Per slot: the packet's send time, or for a gap the send time of the first packet after it. */
    uint32_t *timestamps;
    uint32_t capacity;
    uint32_t mask;
    /* The oldest id still waited on, and one past the newest. Equal when empty. */
    uint16_t start;
    uint16_t end;
    bool started;
    uint32_t refusals;
};

static inline bool FrameItemIsHead(const IHS_SessionWindowItem *item);

static inline bool FrameItemIsUsed(const IHS_SessionWindowItem *item);

static inline void FrameItemUsePacket(IHS_SessionWindowItem *item, IHS_SessionPacket *packet);

static inline void FrameItemRecycle(IHS_SessionWindowItem *item);

static inline IHS_SessionWindowItem *ItemAt(const IHS_SessionPacketsWindow *window, uint16_t id) {
    return &window->data[id & window->mask];
}

static void Allocate(IHS_SessionPacketsWindow *window, uint32_t capacity) {
    window->capacity = capacity;
    window->mask = capacity - 1;
    window->data = calloc(capacity, sizeof(IHS_SessionWindowItem));
    window->timestamps = calloc(capacity, sizeof(uint32_t));
}

static uint32_t CapacityFor(uint32_t wanted) {
    uint32_t capacity = WINDOW_MIN_CAPACITY;
    while (capacity < wanted && capacity < WINDOW_MAX_CAPACITY) capacity *= 2;
    return capacity;
}

/* Re-places what the window holds into a ring big enough for `wanted` ids from the start. */
static void Grow(IHS_SessionPacketsWindow *window, uint32_t wanted) {
    IHS_SessionPacketsWindow old = *window;
    Allocate(window, CapacityFor(wanted));
    for (uint16_t id = old.start; id != old.end; id++) {
        window->data[id & window->mask] = old.data[id & old.mask];
        window->timestamps[id & window->mask] = old.timestamps[id & old.mask];
    }
    free(old.data);
    free(old.timestamps);
}

static void Clear(IHS_SessionPacketsWindow *window) {
    for (uint32_t i = 0; i < window->capacity; i++) {
        if (FrameItemIsUsed(&window->data[i])) FrameItemRecycle(&window->data[i]);
    }
    window->start = window->end = 0;
    window->started = false;
    window->refusals = 0;
}

IHS_SessionPacketsWindow *IHS_SessionPacketsWindowCreate(uint16_t capacity) {
    IHS_SessionPacketsWindow *window = calloc(1, sizeof(IHS_SessionPacketsWindow));
    Allocate(window, CapacityFor(capacity));
    return window;
}

void IHS_SessionPacketsWindowDestroy(IHS_SessionPacketsWindow *window) {
    Clear(window);
    free(window->data);
    free(window->timestamps);
    free(window);
}

static IHS_SessionPacketsWindowAddResult Store(IHS_SessionPacketsWindow *window, IHS_SessionPacket *packet) {
    const uint16_t id = packet->header.packetId;
    if (!window->started) {
        window->start = window->end = id;
        window->started = true;
    }
    const int16_t fromStart = (int16_t) (uint16_t) (id - window->start);
    if (fromStart < 0) return IHS_SessionPacketsWindowIgnored;
    if (fromStart > WINDOW_MAX_OFFSET) return IHS_SessionPacketsWindowRefused;
    if ((uint32_t) fromStart >= window->capacity) Grow(window, (uint32_t) fromStart + 1);

    IHS_SessionWindowItem *item = ItemAt(window, id);
    if (FrameItemIsUsed(item)) return IHS_SessionPacketsWindowIgnored;
    FrameItemUsePacket(item, packet);
    const uint32_t timestamp = item->header.sendTimestamp;
    window->timestamps[id & window->mask] = timestamp;
    if ((int16_t) (uint16_t) (window->end - id) < 1) {
        /* Newer than anything so far: the ids it skipped are gaps sent no later than it. */
        for (uint16_t gap = window->end; gap != id; gap++) {
            window->timestamps[gap & window->mask] = timestamp;
        }
        window->end = (uint16_t) (id + 1);
    }
    return IHS_SessionPacketsWindowAdded;
}

IHS_SessionPacketsWindowAddResult IHS_SessionPacketsWindowAdd(IHS_SessionPacketsWindow *window,
                                                              IHS_SessionPacket *packet) {
    IHS_SessionPacketsWindowAddResult result = Store(window, packet);
    if (result == IHS_SessionPacketsWindowAdded) {
        window->refusals = 0;
        return result;
    }
    /* Steam drops these and goes on dropping until the ids come back into its window, which after a long enough loss
     * is tens of seconds of a frozen stream. ihslib starts again at the newest packet instead. */
    if (++window->refusals < WINDOW_RESTART_REFUSALS) return result;
    Clear(window);
    result = Store(window, packet);
    assert(result == IHS_SessionPacketsWindowAdded);
    return IHS_SessionPacketsWindowRestarted;
}

bool IHS_SessionPacketsWindowPoll(IHS_SessionPacketsWindow *window, IHS_SessionFrame *frame) {
    while (window->start != window->end) {
        IHS_SessionWindowItem *head = ItemAt(window, window->start);
        if (!FrameItemIsUsed(head)) {
            /* A gap: it may still come, or expire. */
            return false;
        }
        if (!FrameItemIsHead(head)) {
            /* Fragments whose head is behind the start: nothing can complete them. */
            while (window->start != window->end) {
                IHS_SessionWindowItem *item = ItemAt(window, window->start);
                if (!FrameItemIsUsed(item) || FrameItemIsHead(item)) break;
                FrameItemRecycle(item);
                window->start++;
            }
            continue;
        }
        /* A head's fragment id is the number of fragments after it. */
        const uint16_t packetsCount = (uint16_t) (1 + (head->header.fragmentId > 0 ? head->header.fragmentId : 0));
        if ((uint16_t) (window->end - window->start) < packetsCount) {
            return false;
        }
        size_t frameBodyLen = 0;
        for (uint16_t i = 0; i < packetsCount; i++) {
            const IHS_SessionWindowItem *item = ItemAt(window, (uint16_t) (window->start + i));
            if (!FrameItemIsUsed(item)) {
                return false;
            }
            frameBodyLen += item->body.size;
        }
        frame->header = head->header;
        IHS_BufferEnsureMaxSize(&frame->body, frameBodyLen);
        for (uint16_t i = 0; i < packetsCount; i++) {
            IHS_SessionWindowItem *item = ItemAt(window, (uint16_t) (window->start + i));
            IHS_BufferAppend(&frame->body, &item->body);
            FrameItemRecycle(item);
        }
        assert(frame->body.size == frameBodyLen);
        window->start = (uint16_t) (window->start + packetsCount);
        return true;
    }
    return false;
}

uint16_t IHS_SessionPacketsWindowExpire(IHS_SessionPacketsWindow *window, uint32_t maxDelay) {
    if (window->start == window->end) return 0;
    const uint32_t newest = window->timestamps[(uint16_t) (window->end - 1) & window->mask];
    uint16_t lost = 0;
    while (window->start != window->end) {
        const uint32_t sent = window->timestamps[window->start & window->mask];
        if ((int32_t) (newest - sent) <= (int32_t) maxDelay) break;
        IHS_SessionWindowItem *item = ItemAt(window, window->start);
        if (FrameItemIsUsed(item)) {
            FrameItemRecycle(item);
        } else {
            lost++;
        }
        window->start++;
    }
    return lost;
}

void IHS_SessionPacketsWindowReleaseFrame(IHS_SessionFrame *frame) {
    IHS_SessionFrameClear(frame, false);
}

uint16_t IHS_SessionPacketsWindowSize(const IHS_SessionPacketsWindow *window) {
    return (uint16_t) (window->end - window->start);
}

static inline bool FrameItemIsHead(const IHS_SessionWindowItem *item) {
    return item->header.type == IHS_SessionPacketTypeReliable || item->header.type == IHS_SessionPacketTypeUnreliable;
}

static inline bool FrameItemIsUsed(const IHS_SessionWindowItem *item) {
    return !IHS_BufferIsNull(&item->body);
}

static inline void FrameItemUsePacket(IHS_SessionWindowItem *item, IHS_SessionPacket *packet) {
    item->header = packet->header;
    IHS_BufferTransferOwnership(&packet->body, &item->body);
}

static inline void FrameItemRecycle(IHS_SessionWindowItem *item) {
    IHS_BufferClear(&item->body, true);
    memset(item, 0, sizeof(IHS_SessionWindowItem));
}
