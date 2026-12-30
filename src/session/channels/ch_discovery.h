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

#include "channel.h"

IHS_SessionChannel *IHS_SessionChannelDiscoveryCreate(IHS_Session *session);

/**
 * Tell the host that the session ends, and end it once the host answers or doesn't for a while. From any thread, any
 * number of times.
 */
void IHS_SessionChannelDiscoveryDisconnect(IHS_SessionChannel *channel);

/**
 * End a disconnect that is under way now, and let no more begin. First of all as the session is destroyed: a disconnect
 * goes through every channel, and the threads of the others may still ask for one.
 */
void IHS_SessionChannelDiscoveryClose(IHS_SessionChannel *channel);