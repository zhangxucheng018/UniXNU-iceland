// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus single-wire keyboard frames. Protocol reference: Linux oneplus-pogo-kbd.c.
#pragma once
#include <string.h>
#include "PogoPointer.h"

extern "C" int iceland_pogo_report(const uint8_t *keys);
extern "C" int iceland_pogo_consumer(uint8_t bits);
extern "C" void iceland_backlight_step(int step);

namespace {

uint64_t nowMs();

constexpr uint8_t kSync = 0x55u;
constexpr uint8_t kStart = 0xf1u;
constexpr uint8_t kStartRep = 0xf2u;
constexpr uint8_t kEnd = 0xfeu;
constexpr uint8_t kTail = 0xaau;
constexpr uint8_t kAddrKbd = 0xa1u;
constexpr uint8_t kAddrPad = 0xa2u;

struct Parser {
    PogoPointer pointer;
    uint8_t consumer = 0;
    bool pointerOff = false;
    uint16_t shortcut = 0;
    unsigned mediaFrames = 0, lightAcks = 0;
    unsigned lightChange = 0;
    uint8_t lightLevel = 50;
    bool lightHeld = false;
    uint64_t lastMedia = 0, nextRepeat = 0;
    int brightness = 0;
    bool toggleHeld = false;
    uint8_t frame[5 + 128 + 5];
    uint32_t length = 0;
    uint32_t expected = 0;
    uint32_t syncCount = 0;
    bool inFrame = false;
    uint32_t frames = 0;
    uint32_t badCrc = 0;
    uint32_t badTrailer = 0;
    uint32_t keyFrames = 0;
    uint32_t touchFrames = 0;
    uint32_t syncFrames = 0;
    uint32_t plugFrames = 0;
    uint32_t heartbeats = 0;
    uint32_t wakeAcks = 0;
    uint32_t echoes = 0;
    uint32_t reports = 0;
    uint32_t rejected = 0;
    uint64_t lastRx = 0;
    bool forward = false;
    bool held = false;
    bool releasePending = false;
};

void sendKeys(Parser &parser, const uint8_t *keys) {
    static constexpr uint8_t released[8] = {};
    if (!parser.forward) return;
    // A failed key-up must be retried even if heartbeats keep lastRx fresh.
    const bool down = memcmp(keys, released, 8) != 0;
    if (iceland_pogo_report(keys) != 0) {
        if (!down && parser.held) parser.releasePending = true;
        parser.rejected++;
        return;
    }
    parser.reports++;
    parser.held = down;
    parser.releasePending = false;
}

// The dock sends two little-endian consumer usages in a separate OWB frame.
// Never replace a held physical key with a synthetic shortcut.
void shortcutCode(uint16_t usage, uint8_t (&out)[8]) {
    switch (usage) {
    case 0x224:
        out[0] = 8;
        out[2] = 0x2f;
        break; // Command-[
    case 0x38e:
        out[0] = 9;
        out[2] = 0x14;
        break; // Control-Command-Q
    case 0x390:
        out[0] = 1;
        out[2] = 0x2c;
        break; // Control-Space
    case 0x393:
        out[0] = 8;
        out[2] = 0x2c;
        break; // Spotlight
    case 0x394:
        out[0] = 9;
        out[2] = 0x09;
        break; // Control-Command-F
    case 0x395:
        out[0] = 10;
        out[2] = 0x21;
        break; // Command-Shift-4
    case 0x244:
        out[0] = 8;
        out[2] = 0x2b;
        break; // Command-Tab
    }
}

void mediaReport(Parser &p, const uint8_t *data) {
    if (!p.forward) return;
    uint8_t bits = 0, keys[8] = {};
    uint16_t shortcut = 0;
    int step = 0;
    bool toggle = false;
    int light = 0;
    for (unsigned i = 0; i < 4; i += 2) {
        uint16_t u = data[i] | (uint16_t(data[i + 1]) << 8);
        switch (u) {
        case 0xe9: bits |= 4; break;
        case 0xea: bits |= 8; break;
        case 0xe2: bits |= 16; break;
        case 0xcd: bits |= 32; break;
        case 0xb5: bits |= 64; break;
        case 0xb6: bits |= 128; break;
        case 0x70: step = -1; break;
        case 0x6f: step = 1; break;
        case 0x392: toggle = true; break;
        case 0x398: light = -1; break; // programmable key 1
        case 0x399: light = 1; break;  // programmable key 2
        case 0x224:
        case 0x38e:
        case 0x390:
        case 0x393:
        case 0x394:
        case 0x395:
        case 0x244: shortcut = u; break;
        }
    }
    p.lastMedia = nowMs();
    if (bits != p.consumer) {
        if (iceland_pogo_consumer(bits))
            ++p.rejected;
        else
            p.consumer = bits;
    }
    if (step && step != p.brightness) {
        iceland_backlight_step(step);
        p.nextRepeat = p.lastMedia + 450;
    }
    p.brightness = step;
    if (toggle && !p.toggleHeld) {
        p.pointer.release();
        p.pointerOff = !p.pointerOff;
    }
    p.toggleHeld = toggle;
    if (light && !p.lightHeld) {
        int level = p.lightLevel + light * 25;
        p.lightLevel = static_cast<uint8_t>(level < 0 ? 0 : level > 100 ? 100 : level);
        ++p.lightChange;
    }
    p.lightHeld = light != 0;
    if (shortcut != p.shortcut && (!p.held || p.shortcut)) {
        shortcutCode(shortcut, keys);
        sendKeys(p, keys);
        p.shortcut = shortcut;
    }
}

void releaseMedia(Parser &p) {
    const uint8_t empty[4] = {};
    mediaReport(p, empty);
}

uint16_t crc16(const uint8_t *data, uint32_t length) {
    uint16_t crc = 0xc596u;
    for (uint32_t i = 0; i < length; ++i) {
        uint8_t value = data[i];
        for (unsigned bit = 0; bit < 8u; ++bit) {
            const uint32_t combined = ((uint32_t)crc ^ ((uint32_t)value << 8));
            const bool feedback = (combined & 0x8000u) != 0;
            crc = (uint16_t)(crc << 1);
            if (feedback) crc = (uint16_t)(crc ^ 0x8005u);
            value = (uint8_t)(value << 1);
        }
    }
    return crc;
}

void finishFrame(Parser &parser) {
    const uint8_t *frame = parser.frame;
    const uint32_t length = parser.length;
    if (length < 10u || frame[length - 3u] != kEnd || frame[length - 2u] != kTail ||
        frame[length - 1u] != kTail) {
        parser.badTrailer++;
        return;
    }
    const uint16_t received = (uint16_t)((frame[length - 5u] << 8) | frame[length - 4u]);
    if (received != crc16(frame, length - 5u)) {
        parser.badCrc++;
        return;
    }
    parser.frames++;
    const uint8_t src = frame[1];
    const uint8_t cmd = frame[3];
    const uint8_t payloadLength = frame[4];
    if (src == kAddrPad && frame[2] == kAddrKbd && cmd == 0x3au && payloadLength == 3u && frame[5] == 2u &&
        frame[6] == 1u && frame[7] == 0u) {
        parser.echoes++;
    }
    if (src == kAddrKbd && frame[2] == kAddrPad) {
        parser.lastRx = nowMs();
        if (cmd == 0x01u && payloadLength >= 8u) {
            parser.keyFrames++;
            parser.shortcut = 0;
            sendKeys(parser, frame + 5);
        } else if (cmd == 0x02u && payloadLength >= 4u) {
            ++parser.mediaFrames;
            mediaReport(parser, frame + 5);
        } else if (cmd == 0x3bu && payloadLength >= 3u && frame[5] == 0x1cu) {
            ++parser.lightAcks;
        } else if (cmd == 0x03u) {
            parser.touchFrames++;
            if (parser.forward && !parser.pointerOff) {
                parser.pointer.feed(frame + 5, payloadLength, parser.held || parser.shortcut);
                if (parser.pointer.swipeKey && !parser.held && !parser.shortcut) {
                    const uint8_t chord[8] = {1, 0, parser.pointer.swipeKey};
                    const uint8_t up[8] = {};
                    sendKeys(parser, chord);
                    if (parser.held) sendKeys(parser, up);
                }
            }
        } else if (cmd == 0x2fu && payloadLength >= 2u) {
            parser.syncFrames++;
            if (frame[5] == 1u && frame[6] == 2u && payloadLength >= 9u) parser.plugFrames++;
            if (frame[5] == 5u && frame[6] == 2u && payloadLength >= 10u) {
                parser.heartbeats++;
                parser.pointer.release();
            }
        } else if (cmd == 0x3bu && payloadLength == 4u && frame[5] == 2u && frame[6] == 2u &&
                   frame[7] == 0u && frame[8] == 1u) {
            parser.wakeAcks++;
        }
    }
}

// After a sync run: start, source, destination, command, payload size,
// payload, big-endian CRC over header + payload, end and at least two tails.
void parserByte(Parser &parser, uint8_t value) {
    if (!parser.inFrame) {
        if (value == kSync) {
            parser.syncCount++;
            return;
        }
        if ((value == kStart || value == kStartRep) && parser.syncCount >= 4u) {
            parser.inFrame = true;
            parser.length = 0;
            parser.expected = 0;
            parser.frame[parser.length++] = value;
        }
        parser.syncCount = 0;
        return;
    }
    parser.frame[parser.length++] = value;
    if (parser.length == 5u) {
        parser.expected = 5u + (uint32_t)value + 5u;
        if (parser.expected > sizeof(parser.frame)) {
            parser.inFrame = false;
            parser.length = 0;
            return;
        }
    }
    if (!parser.expected || parser.length < parser.expected) return;
    parser.inFrame = false;
    finishFrame(parser);
}

} // namespace
