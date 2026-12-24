// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2513 dock, relative HID report 4: buttons, delta X, delta Y, vertical wheel, horizontal AC Pan.
#pragma once
#include <stdint.h>
extern "C" int iceland_pogo_pointer(const uint8_t *report);
struct PogoPointer {
    int x = 0, y = 0, wheel = 0, pan = 0;
    int swipeX = 0, swipeY = 0;
    bool swipeDone = false;
    uint8_t swipeKey = 0;
    unsigned swipes = 0, scrolls = 0;
    unsigned mask = 0, fingers = 0, accepted = 0, errors = 0;
    uint8_t buttons = 0;
    static uint8_t axis(int n) { return static_cast<uint8_t>(n < -127 ? -127 : n > 127 ? 127 : n); }
    void feed(const uint8_t *payload, unsigned bytes, bool keyHeld = false) {
        swipeKey = 0;
        if (!payload || bytes < 2) return;
        unsigned count = payload[bytes - 2];
        if (count > 5 || bytes < count * 5 + 2) return;
        unsigned ids = 0, active = 0;
        int cx = 0, cy = 0;
        for (unsigned i = 0; i < count; ++i) {
            auto *p = payload + 5 * i;
            if ((p[0] & 3) != 3) continue;
            const unsigned id = p[0] >> 4;
            if (id >= 10) return;
            const unsigned bit = 1u << id;
            int px = p[1] | (p[2] << 8), py = p[3] | (p[4] << 8);
            if (px > 2560 || py > 1440 || (ids & bit)) return;
            ids |= bit;
            ++active;
            cx += px;
            cy += py;
        }
        if (active) {
            cx /= active;
            cy /= active;
        }
        int dx = 0, dy = 0, scroll = 0, horizontal = 0;
        const uint8_t next = payload[bytes - 1] & 3;
        // A new contact set has a different centroid. Never integrate a jump
        // as motion. Require a full lift to re-arm after a desktop gesture.
        if (!active) swipeDone = false;
        if (active != fingers || ids != mask || next || buttons) {
            swipeX = cx;
            swipeY = cy;
            pan = wheel = 0;
        }
        const bool same = active == fingers && ids == mask;
        if (same) {
            if (active == 1) {
                dx = cx - x;
                dy = cy - y;
            }
            if (!swipeDone && !next && !buttons) {
                if (active == 2) {
                    wheel += y - cy;
                    pan += cx - x;
                    scroll = wheel / 36;
                    horizontal = pan / 36;
                    wheel %= 36;
                    pan %= 36;
                    if (scroll || horizontal) ++scrolls;
                } else if (!keyHeld && (active == 3 || active == 4)) {
                    int sx = cx - swipeX, sy = cy - swipeY;
                    int ax = sx < 0 ? -sx : sx, ay = sy < 0 ? -sy : sy;
                    // Control + arrows. Finger movement to the left shows
                    // the next Space on the right, matching natural swipes.
                    if (ax >= 240 && ax * 2 >= ay * 3) swipeKey = sx < 0 ? 0x4f : 0x50;
                    if (ay >= 180 && ay * 2 >= ax * 3) swipeKey = sy < 0 ? 0x52 : 0x51;
                    if (swipeKey) {
                        swipeDone = true;
                        ++swipes;
                    }
                }
            }
        }
        x = cx;
        y = cy;
        mask = ids;
        fingers = active;
        if (!dx && !dy && !scroll && !horizontal && next == buttons) return;
        const uint8_t report[] = {4, next, axis(dx), axis(dy), axis(scroll), axis(horizontal)};
        if (!iceland_pogo_pointer(report)) {
            buttons = next;
            ++accepted;
        } else
            ++errors;
    }
    void release() {
        const uint8_t up[2] = {};
        feed(up, 2);
    }
};
