// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <vector>
#include "../PogoProtocol.h"

namespace {
uint64_t nowMs() { return 100; }
uint8_t media, kbd[8], mouse[6];
int steps;
bool rejectKeys;
std::vector<int> strokes;
} // namespace

extern "C" int iceland_pogo_report(const uint8_t *p) {
    if (rejectKeys) return -1;
    memcpy(kbd, p, 8);
    strokes.push_back(p[0] * 256 + p[2]);
    return 0;
}
extern "C" int iceland_pogo_consumer(uint8_t bits) {
    media = bits;
    return 0;
}
extern "C" void iceland_backlight_step(int step) { steps += step; }
extern "C" int iceland_pogo_pointer(const uint8_t *r) {
    memcpy(mouse, r, 6);
    return 0;
}

int main() {
    PogoPointer pointer;
    uint8_t frame[] = {3, 100, 0, 100, 0, 1, 0};
    pointer.feed(frame, 7);
    assert(pointer.accepted == 0);
    frame[1] = 110;
    frame[3] = 95;
    frame[6] = 1;
    pointer.feed(frame, 7);
    assert(mouse[0] == 4 && mouse[1] == 1 && mouse[2] == 10 && mouse[3] == 251);
    pointer.release();
    assert(mouse[1] == 0);
    uint8_t two[] = {3, 50, 0, 120, 0, 19, 100, 0, 120, 0, 2, 0};
    pointer.feed(two, 12);
    two[3] = two[8] = 84;
    pointer.feed(two, 12);
    assert(mouse[4] == 1 && mouse[2] == 0);

    two[5] = 3;
    two[1] = 0;
    pointer.feed(two, sizeof(two));
    assert(pointer.mask == 3 && pointer.x == 75);
    two[5] = 19;
    two[2] = 11;
    pointer.feed(two, sizeof(two));
    assert(pointer.x == 75);
    pointer.release();
    puts("PASS pointer motion, buttons, duplicate IDs and invalid coordinates");
    Parser g{};
    g.forward = true;
    auto contacts = [&](int n, int x, int y) {
        int len = 5 * n + 2;
        uint8_t *a = g.frame;
        a[0] = kStart;
        a[1] = kAddrKbd;
        a[2] = kAddrPad;
        a[3] = 3;
        a[4] = len;
        for (int i = 0; i < n; i++) {
            auto b = a + 5 + 5 * i;
            int px = x + 140 * i;
            b[0] = 3 + i * 16;
            b[1] = px;
            b[2] = px >> 8;
            b[3] = y;
            b[4] = y >> 8;
        }
        a[5 + len - 2] = n;
        a[5 + len - 1] = 0;
        auto crc = crc16(a, 5 + len);
        a[5 + len] = crc >> 8;
        a[6 + len] = crc;
        a[7 + len] = kEnd;
        a[8 + len] = a[9 + len] = kTail;
        g.length = len + 10;
        finishFrame(g);
    };
    contacts(2, 500, 500);
    contacts(2, 572, 500);
    assert(mouse[5] == 2 && mouse[4] == 0);
    contacts(2, 572, 572);
    assert(mouse[4] == 254 && mouse[5] == 0);
    contacts(0, 0, 0);
    for (int nf : {3, 4})
        for (int key : {0x4f, 0x50, 0x51, 0x52}) {
            strokes.clear();
            contacts(nf, 900, 600);
            contacts(nf, 930, 640);
            assert(strokes.empty());
            contacts(nf,
                     900 + (key == 0x4f   ? -250
                            : key == 0x50 ? 250
                                          : 0),
                     600 + (key == 0x51   ? 200
                            : key == 0x52 ? -200
                                          : 0));
            contacts(nf, 1200, 900);
            contacts(2, 800, 600);
            contacts(1, 400, 300);
            contacts(0, 0, 0);
            assert(strokes.size() == 2 && strokes[0] == 256 + key && strokes[1] == 0 && !g.held);
        }
    g.held = true;
    strokes.clear();
    contacts(3, 900, 600);
    contacts(3, 900, 300);
    assert(strokes.empty());
    contacts(0, 0, 0);
    g.held = false;
    puts("PASS 2-axis wheel, 3/4 fingers in four directions, key release, no retrigger, held-key protection");
    Parser p{};
    p.forward = true;
    auto inject = [&](unsigned code, unsigned second = 0, unsigned size = 4, bool bad = false,
                      uint8_t cmd = 2) {
        uint8_t packet[30] = {kStart,
                              kAddrKbd,
                              kAddrPad,
                              cmd,
                              uint8_t(size),
                              uint8_t(code),
                              uint8_t(code >> 8),
                              uint8_t(second),
                              uint8_t(second >> 8)};
        auto check = crc16(packet, 5 + size);
        packet[5 + size] = (check >> 8);
        packet[6 + size] = check ^ bad;
        packet[7 + size] = kEnd;
        packet[8 + size] = packet[9 + size] = kTail;
        for (int i = 0; i < 8; i++) parserByte(p, kSync);
        for (unsigned i = 0; i < 10 + size; i++) parserByte(p, packet[i]);
    };
    inject(0x21c, 0x100, 4, false, 0x3b);
    assert(p.lightAcks == 1);
    inject(0xea, 0, 3);
    inject(0xe9, 0, 4, true);
    assert(!media && p.badCrc == 1);
    inject(0xea, 0xe2);
    assert(media == 24);
    inject(0xe9);
    assert(media == 4);
    inject(0xcd);
    assert(media == 32);
    inject(0);
    assert(media == 0);
    inject(0x6f);
    inject(0x6f);
    assert(steps == 1);
    inject(0x70);
    assert(steps == 0);
    inject(0x392);
    inject(0x392);
    assert(p.pointerOff);
    inject(0);
    inject(0x392);
    assert(!p.pointerOff);
    inject(0x399);
    inject(0x399);
    assert(p.lightLevel == 75);
    inject(0);
    inject(0x398);
    assert(p.lightLevel == 50);
    inject(0);
    inject(0x393);
    assert(kbd[0] == 8 && kbd[2] == 44);
    releaseMedia(p);
    assert(!kbd[0] && !kbd[2] && !p.held);
    inject(0, 0x395);
    assert(kbd[0] == 10 && kbd[2] == 33);
    inject(0);
    assert(!p.held);
    puts("PASS light ack, dual usages, short packet, CRC, volume, mute, playback, brightness, trackpad "
         "toggle, search, screenshot and release");

    // Physical Shift+A blocks shortcuts until the key-up report.
    inject(2, 4, 8, false, 1);
    assert(kbd[0] == 2 && kbd[2] == 4 && p.held);
    inject(0x393);
    releaseMedia(p);
    assert(kbd[0] == 2 && kbd[2] == 4 && p.held);
    inject(0, 0, 8, true, 1);
    assert(p.held && p.badCrc == 2);
    inject(0, 0, 8, false, 1);
    assert(!p.held && kbd[0] == 0 && kbd[2] == 0);
    const uint8_t oversized[] = {kSync, kSync, kSync, kSync, kStart, kAddrKbd, kAddrPad, 1, 129};
    for (auto b : oversized) parserByte(p, b);
    assert(!p.inFrame);
    const uint8_t truncated[] = {kSync, kSync, kSync, kSync, kStart, kAddrKbd, kAddrPad, 1, 8, 2};
    for (auto b : truncated) parserByte(p, b);
    assert(p.inFrame);
    for (int i = 0; i < 12; ++i) parserByte(p, 0);
    assert(!p.inFrame && p.badTrailer == 1 && !p.held);
    inject(0, 5, 8, false, 1);
    assert(kbd[2] == 5);
    rejectKeys = true;
    inject(0, 0, 8, false, 1);
    assert(p.held && p.releasePending && p.rejected == 1);
    rejectKeys = false;
    const uint8_t up[8] = {};
    sendKeys(p, up);
    assert(!p.held && !p.releasePending);
    puts("PASS ordinary keys, held modifiers, CRC rejection and frame recovery");
}
