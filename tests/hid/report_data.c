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
#include <assert.h>
#include <string.h>
#include "hid/report.h"
#include "crc32.h"

/**
 * Reports pile up while none are sent. Growing for the next one moves those before it, and the message pointed at where
 * they had been.
 */
static void TestManyReports(size_t reportLength) {
    IHS_HIDReportHolder holder;
    IHS_HIDReportHolderInit(&holder, 3);
    IHS_HIDReportHolderSetReportLength(&holder, reportLength);
    uint8_t states[41][48] = {{0}};
    IHS_HIDReportHolderAddFull(&holder, states[0], 48);
    for (int i = 1; i <= 40; ++i) {
        // Every byte changes: the longest a delta gets.
        memset(states[i], i, 48);
        IHS_HIDReportHolderAddDelta(&holder, states[i - 1], states[i], 48);
    }
    IHS_HIDDeviceReportMessage *report = IHS_HIDReportHolderGetMessage(&holder);
    assert(report->n_reports == 41);
    assert(report->reports[0]->full_report.len == 48);
    assert(memcmp(report->reports[0]->full_report.data, states[0], 48) == 0);
    const size_t bitmap = (reportLength + 7) / 8;
    for (int i = 1; i <= 40; ++i) {
        assert(report->reports[i]->delta_report.len == bitmap + 48);
        assert(memcmp(report->reports[i]->delta_report.data + bitmap, states[i], 48) == 0);
    }
    IHS_HIDReportHolderResetMessage(&holder);
    assert(IHS_HIDReportHolderGetMessage(&holder) == NULL);
    IHS_HIDReportHolderDeinit(&holder);
}

/** What is left of many reports the host never took: the state they end in, which the next delta builds on. */
static void TestKeepLatest(void) {
    IHS_HIDReportHolder holder;
    IHS_HIDReportHolderInit(&holder, 3);
    uint8_t states[4][48] = {{0}, {1}, {2}, {3}};
    IHS_HIDReportHolderKeepLatest(&holder);
    assert(IHS_HIDReportHolderGetMessage(&holder) == NULL);

    // None before the host asked for reports, which it gets a full one for.
    IHS_HIDReportHolderAddDelta(&holder, states[0], states[1], 48);
    IHS_HIDReportHolderKeepLatest(&holder);
    assert(IHS_HIDReportHolderGetMessage(&holder) == NULL);

    IHS_HIDReportHolderSetReportLength(&holder, 65);
    IHS_HIDReportHolderAddFull(&holder, states[0], 48);
    IHS_HIDReportHolderAddDelta(&holder, states[0], states[1], 48);
    IHS_HIDReportHolderKeepLatest(&holder);
    IHS_HIDReportHolderAddDelta(&holder, states[1], states[2], 48);
    IHS_HIDReportHolderKeepLatest(&holder);
    IHS_HIDReportHolderKeepLatest(&holder);
    IHS_HIDReportHolderAddDelta(&holder, states[2], states[3], 48);
    IHS_HIDDeviceReportMessage *report = IHS_HIDReportHolderGetMessage(&holder);
    assert(report->n_reports == 2);
    assert(report->reports[0]->has_full_report && !report->reports[0]->has_delta_report);
    assert(report->reports[0]->full_report.len == 48);
    assert(memcmp(report->reports[0]->full_report.data, states[2], 48) == 0);
    assert(report->reports[1]->has_delta_report);
    assert(report->reports[1]->delta_report_crc == IHS_CRC32(states[3], 48));
    IHS_HIDReportHolderResetMessage(&holder);
    assert(IHS_HIDReportHolderGetMessage(&holder) == NULL);
    IHS_HIDReportHolderDeinit(&holder);
}

int main() {
    TestKeepLatest();
    TestManyReports(65);
    // As long as the state itself, which leaves less room than the bitmap and every byte take.
    TestManyReports(48);

    // Nothing is pressed
    uint8_t a[48] = {
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    // Menu is pressed
    uint8_t b[48] = {
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    IHS_HIDReportHolder holder;
    IHS_HIDReportHolderInit(&holder, 3);

    IHS_HIDReportHolderSetReportLength(&holder, 65);

    assert(IHS_HIDReportHolderGetMessage(&holder) == NULL);

    IHS_HIDReportHolderAddFull(&holder, a, 48);
    IHS_HIDReportHolderAddDelta(&holder, a, b, 48);

    IHS_HIDDeviceReportMessage *report = IHS_HIDReportHolderGetMessage(&holder);
    assert(report->has_device);
    assert(report->device == 3);
    assert(report->n_reports == 2);
    assert(report->reports[0]->full_report.len == 48);
    assert(memcmp(report->reports[0]->full_report.data, a, 48) == 0);

    assert(report->reports[1]->delta_report_size == 48);
    assert(report->reports[1]->delta_report.len == 10);
    uint8_t deltaExpected[] = {0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40};
    assert(memcmp(report->reports[1]->delta_report.data, deltaExpected, 10) == 0);
    assert(report->reports[1]->delta_report_crc == 406293423);

    IHS_HIDReportHolderResetMessage(&holder);

    IHS_HIDReportHolderDeinit(&holder);
}