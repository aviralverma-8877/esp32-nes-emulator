// What the screens in ui.cpp need from main.cpp.
#pragma once
#include <Arduino.h>

constexpr int LIST_ROWS=9;      // games on one library screen

extern int count, selected;     // ROMs on the SD card
extern bool playing;            // a game is loaded, running or paused
extern const char *problem;     // why there are no ROMs, or nullptr
String title(int i);            // must be on the loaded page, see selectGame
void selectGame(int i);
void scan();
bool sortedAZ();                // the list is in alphabetical order, not in card order
void setSortedAZ(bool on);      // saved; reorders the list
extern String searched;         // the list only has titles with this text, empty for all games
bool searchGames(const String &text); // false if there are none: then all games are listed
const char *launch();           // starts the selected ROM, or returns the error
void leaveGame();
void resumeGame();              // restarts the frame clock
void forgetPads();              // and restarts the board
void startPc();                 // keyboard service for controller.py
bool pcStarted();
bool padOn();
bool pcOn();
String padName();
