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

#include <stdio.h>
#include "ch_control.h"
#include "base.h"
#include "session/session_pri.h"

static uint64_t SendKeepAlive(int runCount, void *data);

void IHS_SessionChannelControlStartHeartbeat(IHS_SessionChannel *channel) {
    IHS_SessionChannelControl *control = (IHS_SessionChannelControl *) channel;
    IHS_Timer *timers = channel->session->timers;
    IHS_TimerLock(timers);
    if (!control->keepAliveTimer) {
        control->keepAliveTimer = IHS_TimerTaskStart(timers, SendKeepAlive, NULL, 5000, control);
    }
    IHS_TimerUnlock(timers);
}

void IHS_SessionChannelControlStopHeartbeat(IHS_SessionChannel *channel) {
    IHS_SessionChannelControl *control = (IHS_SessionChannelControl *) channel;
    IHS_Timer *timers = channel->session->timers;
    IHS_TimerLock(timers);
    if (control->keepAliveTimer) {
        IHS_TimerTaskStop(control->keepAliveTimer);
        control->keepAliveTimer = NULL;
    }
    IHS_TimerUnlock(timers);
}

static uint64_t SendKeepAlive(int runCount, void *data) {
    (void) runCount;
    IHS_SessionChannel *channel = data;
    CKeepAliveMsg message = CKEEP_ALIVE_MSG__INIT;
    IHS_SessionChannelControlSend(channel, k_EStreamControlKeepAlive, (const ProtobufCMessage *) &message,
                                  IHS_PACKET_ID_NEXT);
    return 10000;
}