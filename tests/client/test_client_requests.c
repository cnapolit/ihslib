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
 * A client's requests against a host on the loopback interface: the application starts and cancels them, the client's
 * thread takes the answers, and the timer's thread sends them again, ends them and frees them. For the thread sanitizer.
 */

#include <arpa/inet.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "client/client_pri.h"
#include "endianness.h"
#include "ihs_buffer.h"
#include "ihs_buffer_ext.h"
#include "ihs_thread.h"
#include "protobuf/discovery.pb-c.h"
#include "protobuf/pb_utils.h"

static const uint8_t magic[8] = {0xff, 0xff, 0xff, 0xff, 0x21, 0x4c, 0x5f, 0xa0};

static const uint8_t secretKey[32] = {1, 2, 3, 4};

static const IHS_ClientConfig clientConfig = {11451419190810, secretKey, "Test"};

static int hostSocket;
static atomic_bool hostQuit = false;
static atomic_int answers = 0;

static void HostAnswer(const struct sockaddr_in *to, ERemoteClientBroadcastMsg type, const ProtobufCMessage *message) {
    CMsgRemoteClientBroadcastHeader header = CMSG_REMOTE_CLIENT_BROADCAST_HEADER__INIT;
    PROTOBUF_C_SET_VALUE(header, client_id, 1);
    PROTOBUF_C_SET_VALUE(header, msg_type, type);
    IHS_Buffer buffer = IHS_BUFFER_INIT(256, 2048);
    IHS_BufferAppendMem(&buffer, magic, sizeof(magic));
    IHS_BufferAppendUInt32LE(&buffer, protobuf_c_message_get_packed_size(&header.base));
    IHS_BufferAppendMessage(&buffer, (const ProtobufCMessage *) &header);
    IHS_BufferAppendUInt32LE(&buffer, protobuf_c_message_get_packed_size(message));
    IHS_BufferAppendMessage(&buffer, message);
    sendto(hostSocket, IHS_BufferPointer(&buffer), buffer.size, 0, (const struct sockaddr *) to, sizeof(*to));
    IHS_BufferClear(&buffer, true);
}

/** Turns every request down, each twice: the second answer comes as the first one ends the request. */
static void HostWorker(void *context) {
    (void) context;
    while (!atomic_load(&hostQuit)) {
        uint8_t data[4096];
        struct sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        ssize_t len = recvfrom(hostSocket, data, sizeof(data), 0, (struct sockaddr *) &from, &fromLen);
        if (len < (ssize_t) sizeof(magic) + 8) continue;
        assert(memcmp(data, magic, sizeof(magic)) == 0);
        const uint8_t *at = data + sizeof(magic);
        uint32_t size;
        at += IHS_ReadUInt32LE(at, &size);
        CMsgRemoteClientBroadcastHeader *header = cmsg_remote_client_broadcast_header__unpack(NULL, size, at);
        assert(header != NULL);
        at += size;
        at += IHS_ReadUInt32LE(at, &size);
        for (int i = 0; i < 2; ++i) {
            if (header->msg_type == k_ERemoteDeviceStreamingRequest) {
                CMsgRemoteDeviceStreamingRequest *request =
                        cmsg_remote_device_streaming_request__unpack(NULL, size, at);
                assert(request != NULL);
                CMsgRemoteDeviceStreamingResponse response = CMSG_REMOTE_DEVICE_STREAMING_RESPONSE__INIT;
                response.request_id = request->request_id;
                response.result = k_ERemoteDeviceStreamingBusy;
                HostAnswer(&from, k_ERemoteDeviceStreamingResponse, &response.base);
                cmsg_remote_device_streaming_request__free_unpacked(request, NULL);
            } else if (header->msg_type == k_ERemoteDeviceAuthorizationRequest) {
                CMsgRemoteDeviceAuthorizationResponse response = CMSG_REMOTE_DEVICE_AUTHORIZATION_RESPONSE__INIT;
                response.result = k_ERemoteDeviceAuthorizationDenied;
                HostAnswer(&from, k_ERemoteDeviceAuthorizationResponse, &response.base);
            }
        }
        cmsg_remote_client_broadcast_header__free_unpacked(header, NULL);
    }
}

static void OnStreamingFailed(IHS_Client *client, const IHS_HostInfo *host, IHS_StreamingResult result, void *context) {
    (void) client;
    (void) context;
    assert(strcmp(host->hostname, "host") == 0);
    assert(result == IHS_StreamingBusy);
    atomic_fetch_add(&answers, 1);
}

static void OnAuthorizationFailed(IHS_Client *client, const IHS_HostInfo *host, IHS_AuthorizationResult result,
                                  void *context) {
    (void) client;
    (void) context;
    assert(strcmp(host->hostname, "host") == 0);
    assert(result == IHS_AuthorizationDenied);
    atomic_fetch_add(&answers, 1);
}

static const IHS_ClientStreamingCallbacks streamingCallbacks = {.failed = OnStreamingFailed};

static const IHS_ClientAuthorizationCallbacks authorizationCallbacks = {.failed = OnAuthorizationFailed};

static void WaitForAnswer(int before) {
    for (int waited = 0; atomic_load(&answers) == before; ++waited) {
        assert(waited < 5000);
        usleep(1000);
    }
}

static void TestStreaming(IHS_Client *client, const IHS_HostInfo *host) {
    const IHS_StreamingRequest request = {.pin = "1234", .streamingEnable = {.video = true}};
    for (int i = 0; i < 50; ++i) {
        const int before = atomic_load(&answers);
        // Turned away while the last one is still ending.
        while (!IHS_ClientStreamingRequest(client, host, &request)) usleep(200);
        WaitForAnswer(before);
    }
}

static void TestAuthorization(IHS_Client *client, const IHS_HostInfo *host) {
    for (int i = 0; i < 50; ++i) {
        const int before = atomic_load(&answers);
        while (!IHS_ClientAuthorizationRequest(client, host, "1234")) usleep(200);
        if (i % 2 == 0) {
            // About when the answer comes, which ends it as well.
            usleep(i * 100);
            IHS_ClientAuthorizationCancel(client);
        } else {
            WaitForAnswer(before);
        }
    }
}

static void TestDiscovery(IHS_Client *client, const IHS_HostInfo *host) {
    for (int i = 0; i < 50; ++i) {
        assert(IHS_ClientStartDiscovery(client, 1));
        assert(!IHS_ClientStartDiscovery(client, 1));
        IHS_ClientDiscoverAddress(client, &host->address);
        usleep(i * 50);
        assert(IHS_ClientStopDiscovery(client));
        assert(!IHS_ClientStopDiscovery(client));
    }
}

int main(void) {
    hostSocket = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(hostSocket, (struct sockaddr *) &address, sizeof(address)) == 0);
    socklen_t addressLen = sizeof(address);
    assert(getsockname(hostSocket, (struct sockaddr *) &address, &addressLen) == 0);
    const struct timeval timeout = {.tv_usec = 10000};
    setsockopt(hostSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    IHS_Init();
    IHS_Thread *hostThread = IHS_ThreadCreate(HostWorker, "ihs-host", NULL);
    IHS_Client *client = IHS_ClientCreate(&clientConfig);
    IHS_ClientSetStreamingCallbacks(client, &streamingCallbacks, NULL);
    IHS_ClientSetAuthorizationCallbacks(client, &authorizationCallbacks, NULL);
    const IHS_HostInfo host = {
            .clientId = 1,
            .address = {.ip.v4 = {IHS_IPAddressFamilyIPv4, {127, 0, 0, 1}}, .port = ntohs(address.sin_port)},
            .hostname = "host",
            .universe = IHS_SteamUniversePublic,
    };
    TestStreaming(client, &host);
    TestAuthorization(client, &host);
    TestDiscovery(client, &host);

    // Destroyed with a request under way.
    const IHS_StreamingRequest request = {.pin = "1234"};
    while (!IHS_ClientStreamingRequest(client, &host, &request)) usleep(200);
    IHS_ClientStop(client);
    IHS_ClientThreadedJoin(client);
    IHS_ClientDestroy(client);
    atomic_store(&hostQuit, true);
    IHS_ThreadJoin(hostThread);
    IHS_Quit();
    close(hostSocket);
    printf("client requests OK\n");
    return 0;
}
