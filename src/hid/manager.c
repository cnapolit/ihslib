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

#include <stdlib.h>
#include <assert.h>
#include "manager.h"
#include "device.h"
#include "provider.h"
#include "session/channels/ch_control.h"
#include "protobuf/pb_utils.h"
#include "session/session_pri.h"

#define HID_POLL_INTERVAL_MS 8u

static uint64_t HIDPollTick(int runCount, void *context);

IHS_HIDManager *IHS_HIDManagerCreate() {
    IHS_HIDManager *manager = calloc(1, sizeof(IHS_HIDManager));
    IHS_ArrayListInit(&manager->providers, sizeof(IHS_HIDProvider *));
    IHS_ArrayListInit(&manager->devices, sizeof(IHS_HIDManagedDevice *));
    manager->devicesLock = IHS_MutexCreate();
    manager->providersLock = IHS_MutexCreate();
    manager->providersReleased = IHS_CondCreate();
    return manager;
}

void IHS_HIDManagerStop(IHS_HIDManager *manager) {
    if (manager->pollTimer != NULL) {
        IHS_TimerTaskStop(manager->pollTimer);
        manager->pollTimer = NULL;
    }
    // Usually closed by now, as the session disconnected, but a session may be destroyed without that.
    IHS_HIDManagerCloseAll(manager);
}

void IHS_HIDManagerDestroy(IHS_HIDManager *manager) {
    assert(manager->pollTimer == NULL);
    for (size_t i = 0, j = manager->providers.size; i < j; ++i) {
        IHS_HIDProvider *provider = *((IHS_HIDProvider **) IHS_ArrayListGet(&manager->providers, i));
        assert(provider->manager == manager);
        provider->manager = NULL;
    }
    // Every slot holds a managed device that's already been through ManagedDeviceClose.
    // Reclaim the device, and the outer struct + its lock + holder.
    for (size_t i = 0, j = manager->devices.size; i < j; ++i) {
        IHS_HIDManagedDevice *managed = *((IHS_HIDManagedDevice **) IHS_ArrayListGet(&manager->devices, i));
        assert(managed->closed);
        managed->device->cls->free(managed->device);
        IHS_HIDReportHolderDeinit(&managed->reportHolder);
        IHS_MutexDestroy(managed->lock);
        free(managed);
    }
    IHS_ArrayListDeinit(&manager->devices);
    IHS_ArrayListDeinit(&manager->providers);
    IHS_MutexDestroy(manager->devicesLock);
    IHS_CondDestroy(manager->providersReleased);
    IHS_MutexDestroy(manager->providersLock);
    free(manager);
}

void IHS_HIDManagerCloseAll(IHS_HIDManager *manager) {
    // ManagedDeviceClose grabs per-device locks and re-enters the manager via
    // MarkDeviceClosed (which itself takes devicesLock). Snapshot under the list lock,
    // release it, then close each device — keeps the critical section tiny and avoids
    // lock-order entanglement with the per-device lock.
    size_t count;
    IHS_HIDManagedDevice **snapshot = IHS_HIDManagerSnapshotOpenDevices(manager, &count);
    for (size_t i = 0; i < count; ++i) {
        IHS_HIDManagedDeviceClose(snapshot[i]);
    }
    free(snapshot);
}

IHS_HIDManagedDevice *IHS_HIDManagerOpenDevice(IHS_HIDManager *manager, const char *path) {
    // Provider open callbacks can block on OS calls, so they run without devicesLock held;
    // only the list append at the end is locked.
    IHS_HIDDevice *device = NULL;
    size_t providerCount;
    IHS_HIDProvider **providers = IHS_HIDManagerAcquireProviders(manager, &providerCount);
    for (size_t i = 0; i < providerCount; ++i) {
        if (!IHS_HIDProviderSupportsDevice(providers[i], path)) continue;
        device = IHS_HIDProviderOpenDevice(providers[i], path);
        if (device != NULL) break;
    }
    IHS_HIDManagerReleaseProviders(manager, providers);
    if (device == NULL) return NULL;
    IHS_HIDManagedDevice *managed = calloc(1, sizeof(IHS_HIDManagedDevice));
    managed->manager = manager;
    managed->device = device;
    managed->lock = IHS_MutexCreate();
    // Before other threads can find it in the list.
    device->managed = managed;
    IHS_MutexLock(manager->devicesLock);
    managed->id = ++manager->lastDeviceId;
    IHS_HIDReportHolderInit(&managed->reportHolder, managed->id);
    IHS_ArrayListAppend(&manager->devices, &managed);
    IHS_MutexUnlock(manager->devicesLock);
    IHS_HIDManagedDeviceOpened(managed);
    return managed;
}

IHS_HIDManagedDevice *IHS_HIDManagerFindDeviceByID(IHS_HIDManager *manager, uint32_t id) {
    // IDs are assigned monotonically under devicesLock, so the list stays sorted — but
    // the closed flag means we can't use a plain binary search (a closed slot with the
    // right ID would match and we'd hand back a dead pointer). Linear scan from the end
    // finds recent devices fastest and naturally skips closed entries.
    IHS_MutexLock(manager->devicesLock);
    IHS_HIDManagedDevice *result = NULL;
    for (int i = (int) manager->devices.size - 1; i >= 0; --i) {
        IHS_HIDManagedDevice *managed = *((IHS_HIDManagedDevice **) IHS_ArrayListGet(&manager->devices, i));
        if (managed->closed) continue;
        if (managed->id == id) {
            result = managed;
            break;
        }
    }
    IHS_MutexUnlock(manager->devicesLock);
    return result;
}

IHS_HIDManagedDevice *IHS_HIDManagerFindDevice(IHS_HIDManager *manager, IHS_HIDDeviceComparator predicate,
                                               const void *value) {
    IHS_MutexLock(manager->devicesLock);
    IHS_HIDManagedDevice *result = NULL;
    for (size_t i = 0, j = manager->devices.size; i < j; ++i) {
        IHS_HIDManagedDevice *managed = *((IHS_HIDManagedDevice **) IHS_ArrayListGet(&manager->devices, i));
        if (managed->closed) continue;
        if (predicate(value, (const IHS_HIDDevice **) &managed->device) == 0) {
            result = managed;
            break;
        }
    }
    IHS_MutexUnlock(manager->devicesLock);
    return result;
}

IHS_HIDManagedDevice **IHS_HIDManagerSnapshotOpenDevices(IHS_HIDManager *manager, size_t *count) {
    IHS_MutexLock(manager->devicesLock);
    size_t total = manager->devices.size;
    IHS_HIDManagedDevice **out = total > 0 ? calloc(total, sizeof(IHS_HIDManagedDevice *)) : NULL;
    size_t n = 0;
    for (size_t i = 0; i < total; ++i) {
        IHS_HIDManagedDevice *managed = *((IHS_HIDManagedDevice **) IHS_ArrayListGet(&manager->devices, i));
        if (!managed->closed) out[n++] = managed;
    }
    IHS_MutexUnlock(manager->devicesLock);
    *count = n;
    return out;
}

bool IHS_HIDManagerNotifyDeviceClosed(IHS_HIDManager *manager, IHS_HIDManagedDevice *managed) {
    IHS_SessionChannel *channel = IHS_SessionChannelForType(manager->session, IHS_SessionChannelTypeControl);
    CHIDMessageFromRemote message = CHIDMESSAGE_FROM_REMOTE__INIT;
    CHIDMessageFromRemote__CloseDevice closeDevice = CHIDMESSAGE_FROM_REMOTE__CLOSE_DEVICE__INIT;
    PROTOBUF_C_SET_VALUE(closeDevice, device, managed->id);
    message.command_case = CHIDMESSAGE_FROM_REMOTE__COMMAND_CLOSE_DEVICE;
    message.close_device = &closeDevice;
    IHS_SessionLog(manager->session, IHS_LogLevelDebug, "HID", "Close device, id=%u", managed->id);
    return IHS_SessionChannelControlSendHIDMsg(channel, &message);
}

bool IHS_HIDManagerMarkDeviceClosed(IHS_HIDManager *manager, IHS_HIDManagedDevice *managed) {
    // Deferred-free model: flip `closed` under the list lock so concurrent Find* callers
    // stop returning this slot, but leave the IHS_HIDManagedDevice * and its device valid.
    // Any thread that already obtained the pointer before the flag flipped continues to see
    // live memory; the slot is reclaimed in IHS_HIDManagerDestroy. The device's own lock
    // waits for a poll to finish, and none starts after. Its other callbacks can still
    // overlap its `close`, which runs without the lock as they may take locks of their own.
    IHS_SessionLog(manager->session, IHS_LogLevelDebug, "HID", "MarkDeviceClosed, id=%u", managed->id);
    IHS_MutexLock(managed->lock);
    IHS_MutexLock(manager->devicesLock);
    bool first = !managed->closed;
    managed->closed = true;
    IHS_MutexUnlock(manager->devicesLock);
    IHS_MutexUnlock(managed->lock);
    return first;
}

void IHS_HIDManagerAddProvider(IHS_HIDManager *manager, IHS_HIDProvider *provider) {
    provider->manager = manager;
    IHS_MutexLock(manager->providersLock);
    IHS_ArrayListAppend(&manager->providers, &provider);
    IHS_MutexUnlock(manager->providersLock);
    if (manager->pollTimer == NULL && manager->session != NULL) {
        // Lazy-start the periodic poll task on the first provider so sessions that never
        // use HID pay no wakeup cost.
        manager->pollTimer = IHS_TimerTaskStart(manager->session->timers, HIDPollTick, NULL,
                                                HID_POLL_INTERVAL_MS, manager);
    }
}

void IHS_HIDManagerRemoveProvider(IHS_HIDManager *manager, IHS_HIDProvider *provider) {
    IHS_MutexLock(manager->providersLock);
    bool removed = IHS_ArrayListRemoveFirst(&manager->providers, &provider);
    while (manager->providersInUse > 0) {
        IHS_CondWait(manager->providersReleased, manager->providersLock);
    }
    // One signal wakes one thread, and another may be removing a provider as well.
    IHS_CondSignal(manager->providersReleased);
    IHS_MutexUnlock(manager->providersLock);
    provider->manager = NULL;
    assert(removed);
}

IHS_HIDProvider **IHS_HIDManagerAcquireProviders(IHS_HIDManager *manager, size_t *count) {
    IHS_MutexLock(manager->providersLock);
    size_t n = manager->providers.size;
    IHS_HIDProvider **out = n > 0 ? calloc(n, sizeof(IHS_HIDProvider *)) : NULL;
    for (size_t i = 0; i < n; ++i) {
        out[i] = *((IHS_HIDProvider **) IHS_ArrayListGet(&manager->providers, i));
    }
    manager->providersInUse++;
    IHS_MutexUnlock(manager->providersLock);
    *count = n;
    return out;
}

void IHS_HIDManagerReleaseProviders(IHS_HIDManager *manager, IHS_HIDProvider **providers) {
    IHS_MutexLock(manager->providersLock);
    if (--manager->providersInUse == 0) {
        IHS_CondSignal(manager->providersReleased);
    }
    IHS_MutexUnlock(manager->providersLock);
    free(providers);
}

// Mirrors CHIDDeviceReportThread::Run (0x20c8d0) → RunHIDDeviceReportThread (0x21d4c8):
// every tick, poll each device that implements `poll`. If anything returned data, batch
// into one SendReport call. Devices whose poll returns negative are dead — close them.
//
// Snapshot the device list under devicesLock and iterate the snapshot, so concurrent
// Open/Close on the SDL event thread or session worker can't race with the poll walk
// and so the slow poll callback runs without devicesLock held.
static uint64_t HIDPollTick(int runCount, void *context) {
    (void) runCount;
    IHS_HIDManager *manager = context;
    // If input streaming is disabled, skip the device drain entirely: nothing would be sent. The
    // timer keeps ticking so we resume immediately when the server flips streamingInput back on.
    if (!IHS_SessionInputEnabled(manager->session)) {
        return HID_POLL_INTERVAL_MS;
    }
    size_t count;
    IHS_HIDManagedDevice **snapshot = IHS_HIDManagerSnapshotOpenDevices(manager, &count);
    bool anyData = false;
    for (size_t i = 0; i < count; ++i) {
        IHS_HIDManagedDevice *managed = snapshot[i];
        if (managed->device->cls->poll == NULL) continue;
        IHS_MutexLock(managed->lock);
        // It may have been closed since the snapshot.
        int result = managed->closed ? 0 : managed->device->cls->poll(managed->device);
        IHS_MutexUnlock(managed->lock);
        if (result > 0) {
            anyData = true;
        } else if (result < 0) {
            IHS_SessionLog(manager->session, IHS_LogLevelInfo, "HID",
                           "Device id=%u poll failed (%d), closing", managed->id, result);
            IHS_HIDManagedDeviceClose(managed);
        }
    }
    free(snapshot);
    if (anyData) {
        IHS_SessionHIDSendReport(manager->session);
    }
    return HID_POLL_INTERVAL_MS;
}