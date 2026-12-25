#define APP_STRING  "Nofrendo"
#define APP_VERSION "3.0"

/* Nothing plays the sound on this hardware. Only emulate what the CPU can see of
   the APU (length counters, IRQs, DMC transfers). Comment out to get samples. */
#define NOFRENDO_NO_AUDIO

/* Uncomment to enable debugging messages */
// #define NOFRENDO_DEBUG

/* Uncomment to enable live dissassembler */
// #define NES6502_DISASM

/* Uncomment to save/load a game's SRAM to disk */
// #define USE_SRAM_FILE

/* Uncomment on big-endian machines */
// #define IS_BIG_ENDIAN
