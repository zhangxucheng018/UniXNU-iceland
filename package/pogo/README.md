# OPD2513 pogo keyboard

The Tinno cover connects via a half-duplex UART on QUP3 SE4. The driver
waits for the combined HID device to register, waits eight seconds for
board initialization, then checks the clock and UART firmware. It uses
GPIO151 for attachment, PMIC GPIOs for power and TX direction, and polls
the RX FIFO every millisecond during an active session.

With `offline-hid-input=1 pogo-kbd=4`, the Iceland build of NativeHidInput
uses the existing keyboard report (1), four spare bits in the consumer
report (2) and a relative mouse report (4). The touchscreen report (3)
is unchanged. The build helper edits a generated copy and checks the
expected layout against the shared Sheng source.

## Device checks

1. Boot with the flags above and attach the cover. Check typing, modifiers,
   pointer motion, dragging and button release. Detach and reconnect it.
2. Scroll a long page vertically and a wide page horizontally with two fingers.
3. With the default Mission Control shortcuts enabled, swipe up or down
   with three or four fingers. Try left and right with two Spaces.
   Each swipe sends one Control + arrow chord. Lift all fingers to rearm.
4. Check volume, mute, playback and the trackpad toggle. With the
   backlight driver enabled, check the display brightness keys. The
   programmable keys request cover lighting in 25% steps, starting at 50%.
5. Boot without `pogo-kbd` to check the original touchscreen and side buttons.

The gesture mapping does not support pinch, rotation or continuous Space
transitions. Cover lighting and individual top-row mappings need further
device checks. The host-awake packet initializes the cover. Waking the
tablet from system sleep is outside the scope of this driver.

## Host test

Run from the repository root with a C++17 compiler. No firmware is needed.

```sh
clang++ -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
  package/pogo/tests/PogoProtocolTest.cpp -o /tmp/iceland-pogo-test
/tmp/iceland-pogo-test
```

## References

- OPD2513 device tree and live GENI register observations on the board.
- LineageOS `iceland-oplus-pogopin-kb.dtsi` and `pinctrl-canoe.c` for board wiring.
- Yibo Wang's [Linux input driver proposal, v6](https://lore.kernel.org/linux-input/20261016163859.1070138-3-wyibo6109@gmail.com/)
  for the wire format, command IDs and consumer usages.
