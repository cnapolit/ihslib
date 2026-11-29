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

/* The packets window on its own: Steam's receive window rules (see window.h), plus ihslib's restart. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "session/window.h"
#include "session/packet.h"

#define MS(ms) IHS_SESSION_PACKET_TIMESTAMP_FROM_MILLIS(ms)

static IHS_SessionPacketsWindowAddResult Add(IHS_SessionPacketsWindow *window, uint16_t id, bool head,
                                             int16_t fragmentId, uint32_t timestamp) {
    IHS_SessionPacket packet;
    memset(&packet, 0, sizeof(packet));
    packet.header.type = head ? IHS_SessionPacketTypeUnreliable : IHS_SessionPacketTypeUnreliableFrag;
    packet.header.packetId = id;
    packet.header.fragmentId = fragmentId;
    packet.header.sendTimestamp = timestamp;
    IHS_BufferInit(&packet.body, 4, 64);
    uint8_t byte = (uint8_t) id;
    IHS_BufferAppendMem(&packet.body, &byte, 1);
    IHS_SessionPacketsWindowAddResult result = IHS_SessionPacketsWindowAdd(window, &packet);
    IHS_BufferClear(&packet.body, true);
    return result;
}

/* A frame of `count` packets from `id`. */
static void AddFrame(IHS_SessionPacketsWindow *window, uint16_t id, uint16_t count, uint32_t timestamp) {
    assert(Add(window, id, true, (int16_t) (count - 1), timestamp) == IHS_SessionPacketsWindowAdded);
    for (uint16_t i = 1; i < count; i++) {
        assert(Add(window, (uint16_t) (id + i), false, (int16_t) i, timestamp) == IHS_SessionPacketsWindowAdded);
    }
}

/* Size of the next frame, or 0 when none is ready. */
static size_t PollSize(IHS_SessionPacketsWindow *window) {
    IHS_SessionFrame frame;
    memset(&frame, 0, sizeof(frame));
    IHS_BufferInit(&frame.body, 16, 1 << 20);
    size_t size = IHS_SessionPacketsWindowPoll(window, &frame) ? frame.body.size : 0;
    IHS_BufferClear(&frame.body, true);
    return size;
}

static void test_grows_for_a_frame_bigger_than_it(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    AddFrame(window, 10, 500, 0);
    assert(PollSize(window) == 500);
    assert(IHS_SessionPacketsWindowSize(window) == 0);
    IHS_SessionPacketsWindowDestroy(window);
}

static void test_ids_wrap(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    uint16_t id = 65530;
    for (int f = 0; f < 10; f++, id += 3) {
        AddFrame(window, id, 3, (uint32_t) f);
        assert(PollSize(window) == 3);
    }
    IHS_SessionPacketsWindowDestroy(window);
}

static void test_old_and_duplicate_packets_are_ignored(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    AddFrame(window, 100, 2, 0);
    assert(Add(window, 101, false, 1, 0) == IHS_SessionPacketsWindowIgnored);
    assert(PollSize(window) == 2);
    assert(Add(window, 100, true, 1, 0) == IHS_SessionPacketsWindowIgnored);
    IHS_SessionPacketsWindowDestroy(window);
}

static void test_head_less_fragments_are_dropped_at_once(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    /* The first thing seen is the tail of a frame whose head came before the window started. */
    assert(Add(window, 5, false, 1, 0) == IHS_SessionPacketsWindowAdded);
    assert(Add(window, 6, false, 2, 0) == IHS_SessionPacketsWindowAdded);
    AddFrame(window, 7, 2, 0);
    assert(PollSize(window) == 2);
    IHS_SessionPacketsWindowDestroy(window);
}

static void test_a_gap_waits_then_expires(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    AddFrame(window, 0, 1, MS(0));
    assert(PollSize(window) == 1);
    /* Packet 1 never comes; the frames after it wait while they are recent. */
    AddFrame(window, 2, 1, MS(16));
    AddFrame(window, 3, 1, MS(50));
    assert(IHS_SessionPacketsWindowExpire(window, MS(100)) == 0);
    assert(PollSize(window) == 0);
    /* A gap carries the time of the packet after it (16 ms), so once the newest is 100 ms past that, the gap and the
     * frame that waited behind it go together; the frames after them play. */
    AddFrame(window, 4, 1, MS(120));
    assert(IHS_SessionPacketsWindowExpire(window, MS(100)) == 1);
    assert(PollSize(window) == 1);
    assert(PollSize(window) == 1);
    assert(PollSize(window) == 0);
    IHS_SessionPacketsWindowDestroy(window);
}

static void test_far_ahead_is_refused_then_restarts(void) {
    IHS_SessionPacketsWindow *window = IHS_SessionPacketsWindowCreate(64);
    AddFrame(window, 0, 1, 0);
    assert(PollSize(window) == 1);
    /* Over 16383 ids ahead: dropped, like Steam, until enough arrive in a row that the window starts over. */
    uint16_t id = 20000;
    IHS_SessionPacketsWindowAddResult result;
    int refused = 0;
    while ((result = Add(window, id, true, 0, 0)) == IHS_SessionPacketsWindowRefused) {
        refused++;
        id++;
    }
    assert(result == IHS_SessionPacketsWindowRestarted);
    assert(refused == 1023);
    assert(PollSize(window) == 1);
    AddFrame(window, (uint16_t) (id + 1), 2, 0);
    assert(PollSize(window) == 2);
    IHS_SessionPacketsWindowDestroy(window);
}

int main(void) {
    test_grows_for_a_frame_bigger_than_it();
    test_ids_wrap();
    test_old_and_duplicate_packets_are_ignored();
    test_head_less_fragments_are_dropped_at_once();
    test_a_gap_waits_then_expires();
    test_far_ahead_is_refused_then_restarts();
    printf("packets window tests OK\n");
    return 0;
}
