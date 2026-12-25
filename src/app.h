// What the screens in ui.cpp need from main.cpp.
#pragma once
#include <Arduino.h>

extern int count, selected;     // ROMs on the SD card
extern bool playing;            // a game is loaded, running or paused
extern const char *problem;     // why there are no ROMs, or nullptr
String title(int i);            // must be on the loaded page, see selectGame
void selectGame(int i);
void scan();
const char *launch();           // starts the selected ROM, or returns the error
void leaveGame();
void resumeGame();              // restarts the frame clock
void forgetPads();              // and restarts the board
void startPc();                 // keyboard service for controller.py
bool pcStarted();
bool padOn();
bool pcOn();
String padName();
