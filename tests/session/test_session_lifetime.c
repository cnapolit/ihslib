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
 * How a session ends while its other threads are still at work. Each test's comment says what went wrong; most show
 * only under the address or the thread sanitizer.
 */

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "session/session_pri.h"
#include "session/channels/ch_control.h"
#include "session/channels/ch_discovery.h"
#include "ihs_buffer.h"
#include "ihs_buffer_ext.h"
#include "ihs_thread.h"
#include "protobuf/pb_utils.h"

#include "test_session.h"

static atomic_int disconnects = 0;

static void OnDisconnected(IHS_Session *session, void *context) {
    (void) session;
    (void) context;
    atomic_fetch_add(&disconnects, 1);
}

static const IHS_StreamSessionCallbacks sessionCallbacks = {
        .disconnected = OnDisconnected,
};

/** How many video channels have a thread. */
static atomic_int videoRunning = 0;

static int OnVideoStart(IHS_Session *session, const IHS_StreamVideoConfig *config, void *context) {
    (void) session;
    (void) config;
    (void) context;
    atomic_fetch_add(&videoRunning, 1);
    return 0;
}

static void OnVideoStop(IHS_Session *session, void *context) {
    (void) session;
    (void) context;
    atomic_fetch_sub(&videoRunning, 1);
}

static const IHS_StreamVideoCallbacks videoCallbacks = {
        .start = OnVideoStart,
        .stop = OnVideoStop,
};

static IHS_Session *CreateSession(void) {
    atomic_store(&disconnects, 0);
    IHS_Session *session = IHS_TestSessionCreate();
    IHS_SessionSetSessionCallbacks(session, &sessionCallbacks, NULL);
    IHS_SessionSetVideoCallbacks(session, &videoCallbacks, NULL);
    return session;
}

/** As a control message of the host's, on the session's thread. */
static void HostSends(IHS_Session *session, EStreamControlMessage type, const ProtobufCMessage *message) {
    IHS_Buffer payload = IHS_BUFFER_INIT(64, 1024);
    if (message != NULL) IHS_BufferAppendMessage(&payload, message);
    IHS_SessionPacketHeader header;
    memset(&header, 0, sizeof(header));
    IHS_SessionChannel *control = IHS_SessionChannelFor(session, IHS_SessionChannelIdControl);
    IHS_SessionChannelControlOnMessageReceived(control, type, &payload, &header);
    IHS_BufferClear(&payload, true);
}

static void HostStartsAudio(IHS_Session *session, uint32_t channel) {
    CStartAudioDataMsg message = CSTART_AUDIO_DATA_MSG__INIT;
    message.channel = channel;
    PROTOBUF_C_SET_VALUE(message, codec, k_EStreamAudioCodecOpus);
    PROTOBUF_C_SET_VALUE(message, frequency, 48000);
    PROTOBUF_C_SET_VALUE(message, channels, 2);
    HostSends(session, k_EStreamControlStartAudioData, (const ProtobufCMessage *) &message);
}

static void HostStartsVideo(IHS_Session *session, uint32_t channel) {
    CStartVideoDataMsg message = CSTART_VIDEO_DATA_MSG__INIT;
    message.channel = channel;
    PROTOBUF_C_SET_VALUE(message, codec, k_EStreamVideoCodecH264);
    PROTOBUF_C_SET_VALUE(message, width, 1920);
    PROTOBUF_C_SET_VALUE(message, height, 1080);
    HostSends(session, k_EStreamControlStartVideoData, (const ProtobufCMessage *) &message);
}

static void HostStops(IHS_Session *session, EStreamControlMessage type) {
    HostSends(session, type, NULL);
}

/** The second call's task took the place of the first one's, which then ended on the channel after it was freed. */
static void TestDisconnectTwice(void) {
    IHS_Session *session = CreateSession();
    IHS_SessionDisconnect(session);
    usleep(5 * 1000);
    IHS_SessionDisconnect(session);
    IHS_SessionDestroy(session);
    // The application hears of it once, however many times it asked.
    assert(atomic_load(&disconnects) == 1);
}

static void DisconnectWorker(void *context) {
    IHS_SessionDisconnect(context);
}

/**
 * The whole life of a session with a host that never answers. Its thread waited for one more packet of the host's, so
 * joining it never returned.
 */
static void TestSilentHost(void) {
    IHS_Session *session = CreateSession();
    assert(IHS_SessionConnect(session));
    IHS_Thread *other = IHS_ThreadCreate(DisconnectWorker, "ihs-disconnect", session);
    IHS_SessionDisconnect(session);
    IHS_ThreadJoin(other);
    IHS_SessionThreadedJoin(session);
    IHS_SessionDisconnect(session);
    IHS_SessionDestroy(session);
    assert(atomic_load(&disconnects) == 1);
}

/** Removing any channel but the last left the last one in the list twice, and it was destroyed twice with the session. */
static void TestRemoveChannels(void) {
    IHS_Session *session = CreateSession();
    HostStartsAudio(session, 3);
    HostStartsVideo(session, 4);
    assert(session->numChannels == 5);
    HostStops(session, k_EStreamControlStopAudioData);
    assert(session->numChannels == 4);
    assert(IHS_SessionChannelFor(session, 3) == NULL);
    assert(IHS_SessionChannelFor(session, 4) == IHS_SessionChannelForType(session, IHS_SessionChannelTypeDataVideo));
    HostStartsAudio(session, 5);
    assert(session->numChannels == 5);
    HostStops(session, k_EStreamControlStopVideoData);
    assert(session->numChannels == 4);
    assert(IHS_SessionChannelFor(session, 5) == IHS_SessionChannelForType(session, IHS_SessionChannelTypeDataAudio));
    IHS_SessionDisconnect(session);
    IHS_SessionDestroy(session);
}

/** A channel whose id is taken was forgotten rather than destroyed, and its thread went on with a session long gone. */
static void TestChannelIdTaken(void) {
    IHS_Session *session = CreateSession();
    HostStartsAudio(session, 3);
    HostStartsVideo(session, 3);
    assert(session->numChannels == 4);
    assert(IHS_SessionChannelForType(session, IHS_SessionChannelTypeDataVideo) == NULL);
    // Its thread has ended, if it got as far as starting.
    assert(atomic_load(&videoRunning) == 0);
    IHS_SessionDisconnect(session);
    IHS_SessionDestroy(session);
}

/** A channel started as the session ended was never told to stop, so destroying the session waited for it for ever. */
static void TestChannelStartsAsSessionEnds(void) {
    IHS_Session *session = CreateSession();
    IHS_SessionDisconnect(session);
    // The timer's thread ends the session while this one, as the session's, starts and stops channels.
    while (!session->base.interrupted) {
        HostStartsAudio(session, 3);
        HostStartsVideo(session, 4);
        HostStops(session, k_EStreamControlStopAudioData);
        HostStops(session, k_EStreamControlStopVideoData);
    }
    HostStartsAudio(session, 3);
    HostStartsVideo(session, 4);
    IHS_SessionDestroy(session);
}

#define SENDERS 3
#define SENT_BY_EACH 500

static void SendWorker(void *context) {
    IHS_SessionChannel *control = context;
    for (int i = 0; i < SENT_BY_EACH; ++i) {
        CKeepAliveMsg message = CKEEP_ALIVE_MSG__INIT;
        assert(IHS_SessionChannelControlSend(control, k_EStreamControlKeepAlive, (const ProtobufCMessage *) &message,
                                             IHS_PACKET_ID_NEXT));
    }
}

/** Two messages sent at once could take the same packet id and encryption sequence, and the host then drops one. */
static void TestSendFromManyThreads(void) {
    IHS_Session *session = CreateSession();
    IHS_SessionChannelControl *control =
            (IHS_SessionChannelControl *) IHS_SessionChannelFor(session, IHS_SessionChannelIdControl);
    IHS_Thread *senders[SENDERS];
    for (int i = 0; i < SENDERS; ++i) {
        senders[i] = IHS_ThreadCreate(SendWorker, "ihs-send", control);
    }
    for (int i = 0; i < SENDERS; ++i) {
        IHS_ThreadJoin(senders[i]);
    }
    assert(control->base.nextPacketId == SENDERS * SENT_BY_EACH);
    assert(control->sendEncryptSequence == SENDERS * SENT_BY_EACH);
    IHS_SessionDisconnect(session);
    IHS_SessionDestroy(session);
}

int main(int argc, char *argv[]) {
    static const struct {
        const char *name;
        void (*run)(void);
        int times;
    } tests[] = {
            {"disconnect_twice",      TestDisconnectTwice,            20},
            {"silent_host",           TestSilentHost,                 1},
            {"remove_channels",       TestRemoveChannels,             5},
            {"channel_id_taken",      TestChannelIdTaken,             5},
            {"channel_starts_at_end", TestChannelStartsAsSessionEnds, 1},
            {"send_from_many",        TestSendFromManyThreads,        3},
    };
    IHS_Init();
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        // One by name, or all of them.
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        for (int time = 0; time < tests[i].times; ++time) {
            tests[i].run();
        }
        printf("%s OK\n", tests[i].name);
    }
    IHS_Quit();
    return 0;
}
