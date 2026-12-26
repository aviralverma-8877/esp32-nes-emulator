// Screens: game library, menu, BT gamepads. The look and the button functions
// follow esp32-ioptron_smart_eq_controller. The panel belongs to the game while
// uiActive() is false.
#pragma once
#include "buttons.h"

void uiLibrary();
void uiEvent(BtnEvent e);
void uiTick();                      // call every loop: status, timeouts, pausing
bool uiActive();
bool uiScanning();                  // looking for new gamepads
void uiButton(BtnEvent e);          // from the board's own buttons
void uiPads();
void uiPadConnected();
void uiPadTouch();
void uiBusy(const char *title, const char *line1, const char *line2="");
void uiProgress(int percent);
