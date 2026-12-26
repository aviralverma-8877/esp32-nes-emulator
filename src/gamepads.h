#pragma once
#include <stdbool.h>
#include <stdint.h>

// Bluetooth gamepad discovery. Bluepad32 connects to the first gamepad it finds.
// Here a new one is only listed, and connects once it is picked in the menu.
// Remembered gamepads still connect on their own.
#ifdef __cplusplus
extern "C" {
#endif
#define GAMEPADS_LISTED 5
typedef struct {
    uint8_t addr[6];
    char name[26]; // the address if the gamepad did not send a name
} found_pad_t;

void gamepads_begin(void);                    // before Bluetooth starts scanning
void gamepads_list(bool enabled);             // empties the list; starts or stops filling it
uint32_t gamepads_version(void);              // changes whenever the list does
int gamepads_get(found_pad_t *out);           // copies up to GAMEPADS_LISTED entries
void gamepads_pick(const uint8_t *addr);      // connect to this one when next seen; NULL cancels
bool gamepads_picked(const uint8_t *addr);
void gamepads_remember(const uint8_t *addr);  // saved in NVS
void gamepads_forget(void);
void gamepads_raw_toggle(void);              // diagnosis: print raw input reports
void gamepads_raw_poll(void);
#ifdef __cplusplus
}
#endif
