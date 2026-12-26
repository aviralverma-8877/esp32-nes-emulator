#pragma once
#include <Adafruit_ST7789.h>

extern Adafruit_ST7789 lcd;

struct DisplayStats {
    uint32_t frames, bands; // displayed frames, 4-line bands sent
    uint32_t sendMax;       // longest LCD time for one frame, us
    uint32_t gapMax;        // longest time between displayed frames, us
};

void displayBegin();                         // after lcd is set up; tests DMA
bool displayStart(const uint16_t *palette);  // big-endian RGB565, 256 entries
void displayDrain();                         // waits for queued rows; frees the bus
void displayStop();                          // drain and release the row queue
int displayQueued();
int displayQueueSize();
int displayLastSend();                       // LCD time of the last frame, us
uint32_t displayStall();                     // us emulation waited since last call
uint32_t displayHash();
DisplayStats displayTakeStats();
bool displayDma();
bool displayToggleDma();
bool displayToggle12();                      // RGB444 for games, from the next frame. Off at boot
uint16_t readPixel(int x,int y);
void displayShot();                          // print the panel for tools/tftshot.py
