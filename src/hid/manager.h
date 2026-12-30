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

#include "ihslib/hid.h"
#include "ihs_arraylist.h"
#include "ihs_thread.h"
#include "ihs_timer.h"
#include "report.h"

typedef struct IHS_HIDDevice IHS_HIDDevice;

typedef struct IHS_HIDManagedDevice IHS_HIDManagedDevice;

struct IHS_HIDManager {
    IHS_Session *session;
    /**
     * Stores `IHS_HIDManagedDevice *` (not the struct). Each slot owns one managed device,
     * and the `IHS_HIDDevice` in it, for the lifetime of the manager: once a device is closed
     * its slot's `closed` flag flips true, but the slot stays in place so any concurrent
     * holder of the pointer it returned from a Find* call sees stable memory. All
     * reads/writes of this list are protected by `devicesLock`.
     */
    IHS_ArrayList devices;
    IHS_Mutex *devicesLock;
    /**
     * Read through IHS_HIDManagerAcquireProviders, and changed with `providersLock` held. A provider's callbacks run
     * without it, as they may block, or take locks held by those who call into the session.
     */
    IHS_ArrayList providers;
    IHS_Mutex *providersLock;
    /** How many hold the list now. Once none do, `providersReleased` is signalled. */
    int providersInUse;
    IHS_Cond *providersReleased;
    uint32_t lastDeviceId;
    /**
     * 125 Hz poll task that drains every device whose class implements `poll`, then calls
     * IHS_SessionHIDSendReport once if anything was added. Created lazily on the first
     * IHS_HIDManagerAddProvider call; stopped in IHS_HIDManagerStop.
     */
    IHS_TimerTask *pollTimer;
};

struct IHS_HIDManagedDevice {
    IHS_HIDDevice *device;
    IHS_HIDManager *manager;
    uint32_t id;
    IHS_HIDReportHolder reportHolder;
    IHS_Mutex *lock;
    /**
     * Set true by IHS_HIDManagerMarkDeviceClosed, with both `lock` and the manager's
     * `devicesLock` held, so either is enough to read it. Find* skip closed slots; the slot
     * (this struct and `device`) live until IHS_HIDManagerDestroy reclaims them — that keeps
     * every IHS_HIDManagedDevice * stable for the lifetime of the manager.
     */
    bool closed;
};


/**
 * @param value Value to compare
 * @param device Pointer to the entry in devices list
 * @return 0 if matched
 */
typedef int(*IHS_HIDDeviceComparator)(const void *value, const IHS_HIDDevice **device);

IHS_HIDManager *IHS_HIDManagerCreate();

/**
 * Stop polling and close every device. Before the session's channels are destroyed, as each device closed is told to
 * the host.
 */
void IHS_HIDManagerStop(IHS_HIDManager *manager);

/**
 * Only once stopped.
 */
void IHS_HIDManagerDestroy(IHS_HIDManager *manager);

void IHS_HIDManagerCloseAll(IHS_HIDManager *manager);

IHS_HIDManagedDevice *IHS_HIDManagerOpenDevice(IHS_HIDManager *manager, const char *path);

IHS_HIDManagedDevice *IHS_HIDManagerFindDeviceByID(IHS_HIDManager *manager, uint32_t id);

IHS_HIDManagedDevice *IHS_HIDManagerFindDevice(IHS_HIDManager *manager, IHS_HIDDeviceComparator predicate,
                                               const void *value);

bool IHS_HIDManagerNotifyDeviceClosed(IHS_HIDManager *manager, IHS_HIDManagedDevice *managed);

/**
 * @return false if it was closed already
 */
bool IHS_HIDManagerMarkDeviceClosed(IHS_HIDManager *manager, IHS_HIDManagedDevice *managed);

void IHS_HIDManagerAddProvider(IHS_HIDManager *manager, IHS_HIDProvider *provider);

/**
 * Waits for the provider's callbacks under way on other threads, after which it may be destroyed. Not to be called from
 * one of its callbacks.
 */
void IHS_HIDManagerRemoveProvider(IHS_HIDManager *manager, IHS_HIDProvider *provider);

/**
 * The providers, none of which is removed until they are given back with IHS_HIDManagerReleaseProviders.
 *
 * @return NULL when there are none, to be given back all the same
 */
IHS_HIDProvider **IHS_HIDManagerAcquireProviders(IHS_HIDManager *manager, size_t *count);

void IHS_HIDManagerReleaseProviders(IHS_HIDManager *manager, IHS_HIDProvider **providers);

/**
 * Walk the device list under `devicesLock` and copy every still-open managed device
 * pointer into a freshly-malloc'd array. Returns NULL with `*count = 0` when there are
 * no open devices. Caller owns the returned array and must `free()` it.
 *
 * This is the only sanctioned way to iterate devices from outside `manager.c` — direct
 * traversal of `manager->devices` would race with concurrent Open/Close on other threads.
 */
IHS_HIDManagedDevice **IHS_HIDManagerSnapshotOpenDevices(IHS_HIDManager *manager, size_t *count);
