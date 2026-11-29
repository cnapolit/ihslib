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
#include <stdbool.h>

#include "packet.h"
#include "frame.h"

typedef struct IHS_SessionPacketsWindow IHS_SessionPacketsWindow;

/*
 * Reassembles a channel's packets into frames, the way Steam's client keeps its per-channel receive window (Steam Link
 * 1.4.5.327: insert FUN_00273d60, assembly FUN_0026d130, expiry FUN_00271aa0). Packets sit in a power-of-two ring by
 * packet id between the window's start (the oldest id it still waits on) and its end (one past the newest). A frame is
 * taken only from the start. The ring grows as packets arrive further ahead, up to 16384 ids; ids are compared as signed
 * 16-bit differences, so they wrap freely.
 */

typedef enum IHS_SessionPacketsWindowAddResult {
    /** Stored. */
    IHS_SessionPacketsWindowAdded = 0,
    /** A duplicate, or older than the window's start (delivered or given up on already). Dropped. */
    IHS_SessionPacketsWindowIgnored,
    /** More than 16383 ids ahead of the window's start. Dropped. */
    IHS_SessionPacketsWindowRefused,
    /**
     * The window started again at this packet, after many packets in a row it could not place (a loss longer than the
     * window, or a host that started its ids again). Not in Steam: ihslib's own way out of what would otherwise drop
     * packets until the ids wrap back to the window. Everything it held is gone.
     */
    IHS_SessionPacketsWindowRestarted,
} IHS_SessionPacketsWindowAddResult;

/**
 * Create a packets window
 * @param capacity Packets it holds before it first grows (rounded up to a power of two, at least 64)
 */
IHS_SessionPacketsWindow *IHS_SessionPacketsWindowCreate(uint16_t capacity);

void IHS_SessionPacketsWindowDestroy(IHS_SessionPacketsWindow *window);

/**
 * Take a packet. When stored, the window owns its body afterwards; otherwise the caller still does.
 */
IHS_SessionPacketsWindowAddResult IHS_SessionPacketsWindowAdd(IHS_SessionPacketsWindow *window,
                                                              IHS_SessionPacket *packet);

/**
 * Take the frame at the window's start, if it is whole. Fragments at the start whose head is gone are dropped on the
 * way, as Steam does, since nothing can complete them.
 */
bool IHS_SessionPacketsWindowPoll(IHS_SessionPacketsWindow *window, IHS_SessionFrame *frame);

/**
 * Give up on everything at the window's start sent more than `maxDelay` (1/65536 s) before the newest packet it has
 * seen, frames and gaps alike. A gap carries the send time of the first packet after it.
 * @return How many of the packets given up on never arrived
 */
uint16_t IHS_SessionPacketsWindowExpire(IHS_SessionPacketsWindow *window, uint32_t maxDelay);

void IHS_SessionPacketsWindowReleaseFrame(IHS_SessionFrame *frame);

/** Ids between the window's start and its end, arrived or not. */
uint16_t IHS_SessionPacketsWindowSize(const IHS_SessionPacketsWindow *window);
