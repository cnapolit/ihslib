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

/*
 * Packet loss on a video data channel, end to end: packets go in through the channel's `received` hook
 * (as the session's receive thread delivers them) and come out of the data worker thread as submitted
 * frames. A stream must keep playing through any loss; what it may lose is the frames the lost packets
 * carried, never every frame after them.
 */

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "session/session_pri.h"
#include "session/channels/ch_data.h"
#include "session/channels/video/ch_data_video.h"
#include "endianness.h"
#include "ihs_queue.h"
#include "protobuf/pb_utils.h"

#include "test_session.h"

/** Mirrors session.c — the queue item layout is private there. */
typedef struct IHS_QueueItem {
    IHS_SessionPacket packet;
    bool retransmit;
} QueuedPacket;

/* Packets per frame: one head and two fragments. */
#define FRAME_PACKETS 3
/* 60 frames a second, in the wire's 1/65536 s. */
#define FRAME_TICKS (65536 / 60)

static atomic_int submitted = 0;
/* The id of the frame submitted last, which SendFrame puts at the front of its data. */
static atomic_int lastSubmitted = 0;

static IHS_StreamVideoSubmitResult OnSubmit(IHS_Session *session, IHS_Buffer *data, IHS_StreamVideoFrameFlag flags,
                                            void *context) {
    (void) session;
    (void) flags;
    (void) context;
    uint16_t frameId;
    IHS_ReadUInt16LE(IHS_BufferPointer(data), &frameId);
    atomic_fetch_add(&submitted, 1);
    atomic_store(&lastSubmitted, frameId);
    return IHS_StreamVideoSubmitOK;
}

static const IHS_StreamVideoCallbacks videoCallbacks = {
        .submit = OnSubmit,
};

static IHS_Session *session = NULL;
static IHS_SessionChannel *channel = NULL;

/* The stream as the host sends it. */
static uint16_t nextPacketId = 1;
static uint16_t nextFrameId = 1;
static uint16_t nextSequence = 0;
static uint32_t nextTimestamp = 0x10000;

static void SleepMillis(long ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static size_t TakeLossReports(void) {
    size_t count = 0;
    IHS_QueueItem *item;
    IHS_MutexLock(session->sendQueueMutex);
    while ((item = IHS_QueuePoll(session->sendQueue)) != NULL) {
        QueuedPacket *queued = (QueuedPacket *) item;
        assert(IHS_BufferPointerAt(&queued->packet.body, 0)[0] == k_EStreamDataLost);
        IHS_SessionPacketClear(&queued->packet, true);
        IHS_QueueItemFree(item);
        count++;
    }
    IHS_MutexUnlock(session->sendQueueMutex);
    return count;
}

static void Deliver(uint16_t packetId, int fragment, uint32_t timestamp, const uint8_t *body, size_t len) {
    IHS_SessionPacket packet;
    memset(&packet, 0, sizeof(packet));
    packet.header.type = fragment == 0 ? IHS_SessionPacketTypeUnreliable : IHS_SessionPacketTypeUnreliableFrag;
    packet.header.channelId = channel->id;
    packet.header.packetId = packetId;
    /* The head says how many fragments follow; each fragment carries its index. */
    packet.header.fragmentId = (int16_t) (fragment == 0 ? FRAME_PACKETS - 1 : fragment);
    packet.header.sendTimestamp = timestamp;
    IHS_BufferInit(&packet.body, len, 4096);
    IHS_BufferAppendMem(&packet.body, body, len);
    channel->cls->received(channel, &packet);
    IHS_BufferClear(&packet.body, true);
}

/* A keyframe every this many frames, as a host sends one now and then; between them, a lost frame stops the picture. */
#define KEYFRAME_INTERVAL 30

/** Send one frame as FRAME_PACKETS packets, leaving out those for which `drop` says so. Returns whether it is whole. */
static bool SendFrame(bool keyframe, bool (*drop)(long index), long *packetIndex) {
    uint8_t head[1 + IHS_SESSION_DATA_FRAME_HEADER_SIZE + 7 + 4];
    size_t offset = 0;
    const uint16_t frameId = nextFrameId++;
    head[offset++] = k_EStreamDataPacket;
    offset += IHS_WriteUInt16LE(&head[offset], frameId);
    offset += IHS_WriteUInt32LE(&head[offset], nextTimestamp);
    offset += IHS_WriteUInt16LE(&head[offset], 0);
    offset += IHS_WriteUInt32LE(&head[offset], 0);
    offset += IHS_WriteUInt16LE(&head[offset], nextSequence++);
    head[offset++] = (keyframe ? VideoFrameFlagKeyFrame : 0) | VideoFrameFlagSubFrameAdvance | VideoFrameFlagFrameFinish;
    offset += IHS_WriteUInt16LE(&head[offset], 0);
    offset += IHS_WriteUInt16LE(&head[offset], 0);
    offset += IHS_WriteUInt16LE(&head[offset], frameId);
    offset += IHS_WriteUInt16LE(&head[offset], 0xABAB);
    const uint8_t fragment[16] = {0};
    bool whole = true;
    for (int i = 0; i < FRAME_PACKETS; i++) {
        uint16_t id = nextPacketId++;
        long index = (*packetIndex)++;
        if (drop != NULL && drop(index)) {
            whole = false;
            continue;
        }
        if (i == 0) {
            Deliver(id, 0, nextTimestamp, head, offset);
        } else {
            Deliver(id, i, nextTimestamp, fragment, sizeof(fragment));
        }
    }
    nextTimestamp += FRAME_TICKS;
    return whole;
}

/* What is lost holds back the frames after it until they are 100 ms newer. */
#define LOSS_FRAMES 10

static bool WorkerTookAll(void) {
    IHS_SessionChannelData *dataCh = (IHS_SessionChannelData *) channel;
    IHS_MutexLock(dataCh->windowLock);
    bool empty = IHS_SessionPacketsWindowSize(dataCh->window) == 0;
    IHS_MutexUnlock(dataCh->windowLock);
    return empty;
}

/**
 * Sends `frames` frames, the last of which must play, and returns how many did. Waits for the worker every few frames
 * rather than for some time: 100 ms of stream behind, which it soon is on a busy machine, it rightly drops frames.
 */
static int Stream(long frames, bool (*drop)(long index)) {
    long packetIndex = 0;
    int sinceLoss = LOSS_FRAMES;
    for (long f = 0; f < frames; f++) {
        sinceLoss = SendFrame(f % KEYFRAME_INTERVAL == 0, drop, &packetIndex) ? sinceLoss + 1 : 0;
        if (f % 4 != 3) continue;
        if (sinceLoss < LOSS_FRAMES) {
            SleepMillis(1);
            continue;
        }
        for (int waited = 0; !WorkerTookAll(); waited++) {
            assert(waited < 5000 && "the worker must take every frame");
            SleepMillis(1);
        }
    }
    for (int waited = 0; atomic_load(&lastSubmitted) != (uint16_t) (nextFrameId - 1); waited++) {
        assert(waited < 5000 && "the last frame must play");
        SleepMillis(1);
    }
    return atomic_load(&submitted);
}

static void SetUp(void) {
    IHS_Init();
    session = IHS_TestSessionCreate();
    IHS_SessionSetVideoCallbacks(session, &videoCallbacks, NULL);
    CStartVideoDataMsg message = CSTART_VIDEO_DATA_MSG__INIT;
    message.channel = 4;
    PROTOBUF_C_SET_VALUE(message, codec, k_EStreamVideoCodecH264);
    PROTOBUF_C_SET_VALUE(message, width, 1280);
    PROTOBUF_C_SET_VALUE(message, height, 720);
    channel = IHS_SessionChannelDataVideoCreate(session, &message);
    assert(channel != NULL);
    atomic_store(&submitted, 0);
    atomic_store(&lastSubmitted, 0);
    nextPacketId = 1;
    nextFrameId = 1;
    nextSequence = 0;
    nextTimestamp = 0x10000;
}

static void TearDown(void) {
    channel->cls->stopped(channel);
    IHS_SessionChannelDestroy(channel);
    TakeLossReports();
    IHS_SessionDestroy(session);
    IHS_Quit();
}

static long dropFrom, dropTo;

static bool DropRange(long index) {
    return index >= dropFrom && index < dropTo;
}

static void test_every_frame_arrives_without_loss(void) {
    SetUp();
    int got = Stream(300, NULL);
    printf("no loss: %d of 300 frames, %zu loss reports\n", got, TakeLossReports());
    assert(got == 300);
    TearDown();
}

/* One fragment lost: that frame is gone, and the frames up to the next keyframe can't be decoded, but the ones after
 * must play. */
static void test_a_lost_fragment_costs_one_frame(void) {
    SetUp();
    dropFrom = 30 * FRAME_PACKETS + 1;
    dropTo = dropFrom + 1;
    int got = Stream(300, DropRange);
    printf("lost fragment: %d of 300 frames\n", got);
    assert(got >= 300 - KEYFRAME_INTERVAL - 5 && "frames after a lost fragment must keep coming");
    assert(TakeLossReports() > 0 && "the lost frame is reported so the host sends a keyframe");
    TearDown();
}

/* A lost frame head leaves its fragments at the front of the window, which must not hold it forever. */
static void test_a_lost_frame_head_costs_one_frame(void) {
    SetUp();
    dropFrom = 30 * FRAME_PACKETS;
    dropTo = dropFrom + 1;
    int got = Stream(300, DropRange);
    printf("lost head: %d of 300 frames\n", got);
    assert(got >= 300 - KEYFRAME_INTERVAL - 5 && "frames after a lost head must keep coming");
    TearDown();
}

/* More packets lost in a row than the window holds (2048): the stream must pick up again after them. */
static void test_a_long_outage_resumes(void) {
    SetUp();
    dropFrom = 30 * FRAME_PACKETS + 1; /* mid-frame, as a real outage starts */
    dropTo = dropFrom + 3000;
    int got = Stream(1300, DropRange);
    long lostFrames = (dropTo - dropFrom) / FRAME_PACKETS + 2;
    printf("long outage: %d of 1300 frames (%ld lost to the outage)\n", got, lostFrames);
    assert(got >= 1300 - lostFrames - KEYFRAME_INTERVAL - 5 && "frames after a long outage must keep coming");
    assert(TakeLossReports() > 0 && "an outage is reported so the host sends a keyframe");
    TearDown();
}

/* Packet ids are 16 bits: a stream outlives many wraps of them. */
static void test_packet_ids_wrap(void) {
    SetUp();
    nextPacketId = 65536 - 600;
    assert(Stream(600, NULL) == 600);
    TearDown();
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_every_frame_arrives_without_loss();
    test_packet_ids_wrap();
    test_a_lost_fragment_costs_one_frame();
    test_a_lost_frame_head_costs_one_frame();
    test_a_long_outage_resumes();
    printf("data loss tests OK\n");
    return 0;
}
