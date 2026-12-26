#pragma once
#include <stdint.h>

// Chooses how many emulated frames pass per displayed frame. The interval is
// held constant so motion is evenly spaced; it only changes after sustained
// overload, or after a long clean run with measured room to spare.
struct Pace {
    static constexpr int FRAME_US=16667, MAX_INTERVAL=4;
    int interval=2;

    // Call once per emulated frame. Returns true if this one is displayed.
    // lateUs: how far behind schedule it starts. queuedRows: rows not yet sent.
    bool next(int lateUs,int queuedRows){
        ++age;
        if(++since<interval) return false;
        bool trouble=lateUs>8000 || queuedRows>64;
        if(trouble){
            clean=0;
            // One full redraw at 60 fps costs one skipped picture, not the interval.
            if(interval==1 && ++bumps<6){calm=0;return false;}
            if(++strikes>=(interval==1?1:3) && interval<MAX_INTERVAL){
                if(lowered && age<240) hold=hold*2<3600?hold*2:3600;
                change(interval+1);
                lowered=false;
                return false;
            }
        } else {
            strikes=0;
            if(++calm>=30) bumps=0;
            clean+=since;
            if(clean>=hold){
                if(interval>1 && fits(interval-1)){change(interval-1);lowered=true;}
                clean=0;
                drawMax=skipMax=sendMax=0;
            }
        }
        since=0;
        return true;
    }
    // Emulation time including display stalls, and LCD time per displayed frame.
    void emulated(bool drawn,int us){int &m=drawn?drawMax:skipMax; if(us>m) m=us;}
    void sent(int us){if(us>sendMax) sendMax=us;}

private:
    int since=0,strikes=0,clean=0,hold=120,age=0;
    int drawMax=0,skipMax=0,sendMax=0;
    int bumps=0,calm=0;
    bool lowered=false;
    bool fits(int n) const {
        int budget=n*FRAME_US-1000;
        return sendMax<budget && drawMax+(n-1)*skipMax<budget;
    }
    void change(int n){interval=n;strikes=clean=age=bumps=calm=0;drawMax=skipMax=sendMax=0;}
};
