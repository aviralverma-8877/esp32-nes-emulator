// Three board buttons, sampled every 10 ms by a timer so that presses are not lost
// while the loop is busy. Same functions as esp32-ioptron_smart_eq_controller:
//   A = GPIO36  up      } active low, external pull-ups. Hold to scroll fast.
//   B = GPIO39  down    }
//   BOOT = GPIO0  short press: select, hold: back
#pragma once
#include <stdint.h>

enum BtnEvent : uint8_t {
    EV_NONE,
    EV_UP,      // A pressed
    EV_UP_REP,  // A held, repeats
    EV_DOWN,    // B pressed
    EV_DOWN_REP,
    EV_SEL,     // BOOT released before the hold time
    EV_BACK,    // BOOT held, sent once
    // Only sent by a gamepad or the serial console
    EV_PGUP, EV_PGDN, EV_PGUP_REP, EV_PGDN_REP, EV_MENU
};
constexpr uint32_t HOLD_MS=600;                     // BOOT: back
constexpr uint32_t SCROLL_MS=350, REPEAT_MS=60;     // up and down: first repeat, then the next ones

void buttonsBegin();
BtnEvent buttonsGet();  // next queued event, EV_NONE if there is none
void buttonsFlush();    // drops queued events
bool buttonsAnyDown();
