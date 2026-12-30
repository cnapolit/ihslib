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

// Retransmissions end on the timer's thread, while the ACK that cancels one comes in on the session's: a cancel that
// arrives just as its packet is due must not touch what the timer has freed. Run under ASan and TSan to catch it.

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "session/session_pri.h"
#include "session/channels/channel.h"
#include "test_session.h"

#define CHANNEL IHS_SessionChannelIdDiscovery

static void Queue(IHS_Session *session, uint16_t packetId) {
    IHS_SessionPacket packet;
    IHS_SessionChannelInitializePacket(IHS_SessionChannelFor(session, CHANNEL), &packet, IHS_SessionPacketTypeConnect,
                                       true, packetId);
    assert(IHS_RetransmissionQueue(&session->retransmission, &packet));
    assert(packet.body.data == NULL);
}

static bool Cancel(IHS_Session *session, uint16_t packetId) {
    return IHS_RetransmissionCancel(&session->retransmission, CHANNEL, packetId, 0);
}

// Whether anything went back to the send queue. No worker runs in this test, so it stays there.
static bool Sent(IHS_Session *session) {
    IHS_MutexLock(session->sendQueueMutex);
    bool sent = !IHS_QueueIsEmpty(session->sendQueue);
    IHS_MutexUnlock(session->sendQueueMutex);
    return sent;
}

static void test_cancelled_is_not_sent(void) {
    IHS_Session *session = IHS_TestSessionCreate();
    Queue(session, 1);
    assert(!Cancel(session, 2));
    assert(Cancel(session, 1));
    assert(!Cancel(session, 1));
    usleep(50 * 1000);
    assert(!Sent(session));
    IHS_SessionDestroy(session);
}

static void test_sent_once_due(void) {
    IHS_Session *session = IHS_TestSessionCreate();
    Queue(session, 1);
    usleep(50 * 1000);
    assert(Sent(session));
    // The send queue has it now, and queues it for retransmission again once sent.
    assert(!Cancel(session, 1));
    IHS_SessionDestroy(session);
}

static void test_destroyed_while_waiting(void) {
    IHS_Session *session = IHS_TestSessionCreate();
    Queue(session, 1);
    Queue(session, 2);
    assert(Cancel(session, 1));
    IHS_SessionDestroy(session);
}

// The application's log function, slow enough for the timer to reach a packet while its cancel is being logged.
static void SlowLog(IHS_LogLevel level, const char *tag, const char *message) {
    (void) level;
    (void) tag;
    if (strncmp(message, "Cancelling", strlen("Cancelling")) == 0) {
        usleep(30 * 1000);
    }
}

static void test_falls_due_during_cancel(void) {
    IHS_Session *session = IHS_TestSessionCreate();
    IHS_SessionSetLogFunction(session, SlowLog);
    Queue(session, 1);
    assert(Cancel(session, 1));
    assert(!Sent(session));
    IHS_SessionDestroy(session);
}

static void test_cancel_as_it_falls_due(void) {
    IHS_Session *session = IHS_TestSessionCreate();
    for (int round = 0; round < 60; ++round) {
        for (uint16_t id = 0; id < 64; ++id) {
            Queue(session, id);
        }
        // They are due after 10 ms, and the timer's thread looks every 1 ms.
        usleep(8000 + (round % 12) * 300);
        for (uint16_t id = 0; id < 64; ++id) {
            Cancel(session, id);
        }
    }
    IHS_SessionDestroy(session);
}

int main(void) {
    IHS_Init();
    test_cancelled_is_not_sent();
    test_sent_once_due();
    test_destroyed_while_waiting();
    test_falls_due_during_cancel();
    test_cancel_as_it_falls_due();
    IHS_Quit();
    printf("retransmission tests OK\n");
    return 0;
}
