#pragma once
#include <stdint.h>

// Turbo A and turbo B, like Nestopia: while held, the button is pressed for two
// frames and released for two, 15 presses per second. Games that read the
// controller only every other frame still see each press.
struct Turbo {
    // Call once per emulated frame. held: bit 0 = turbo A, bit 1 = turbo B.
    uint8_t next(uint8_t held){
        uint8_t out=0;
        for(int i=0;i<2;i++){
            if(!(held>>i&1)){phase[i]=0;continue;} // the next press starts at once
            if(phase[i]<2) out|=1<<i;
            phase[i]=(phase[i]+1)%4;
        }
        return out;
    }
private:
    uint8_t phase[2]={};
};
