// Polled debounce, adapted from esp32-ioptron_smart_eq_controller. No GPIO
// interrupts: GPIO36/39 suffer spurious edges (ESP32 erratum 3.11).
#include "buttons.h"
#include <Arduino.h>
#include <esp_timer.h>

namespace {
constexpr int SAMPLE_MS=10, DEBOUNCE=3; // equal samples needed to accept a change
enum {A,B,SEL,COUNT};
struct Button {
    uint8_t pin;
    bool down, raw;
    uint8_t same;      // consecutive samples equal to raw
    bool held;         // hold time reached
    bool ignore;       // held since boot: no events until released
    uint32_t downMs, repeatMs;
} buttons[COUNT]={{36},{39},{0}};
QueueHandle_t events;
volatile bool anyDown;

void post(BtnEvent e){xQueueSend(events,&e,0);}
// A slow screen must not collect repeats and scroll on after the release.
void postRepeat(int i){
    if(!uxQueueMessagesWaiting(events)) post(i==A?EV_UP_REP:EV_DOWN_REP);
}
void sample(void *){
    uint32_t now=millis();
    bool any=false;
    for(int i=0;i<COUNT;i++){
        auto &b=buttons[i];
        bool r=digitalRead(b.pin)==LOW;
        if(r!=b.raw){b.raw=r;b.same=1;}
        else if(b.same<255) b.same++;
        if(b.same>=DEBOUNCE && r!=b.down){
            b.down=r;
            if(r){
                b.downMs=now;b.held=false;
                if(i==A) post(EV_UP);
                if(i==B) post(EV_DOWN);
            } else {
                if(i==SEL && !b.held && !b.ignore) post(EV_SEL);
                b.held=b.ignore=false;
            }
        }
        any|=b.down;
        if(b.ignore || !b.down) continue;
        if(!b.held && now-b.downMs>=(i==SEL?HOLD_MS:SCROLL_MS)){
            b.held=true;b.repeatMs=now;
            if(i==SEL) post(EV_BACK); else postRepeat(i);
        } else if(b.held && i!=SEL && now-b.repeatMs>=REPEAT_MS){
            b.repeatMs+=REPEAT_MS;
            postRepeat(i);
        }
    }
    anyDown=any;
}
}

void buttonsBegin(){
    pinMode(36,INPUT);
    pinMode(39,INPUT);
    pinMode(0,INPUT_PULLUP);
    for(auto &b:buttons){
        b.raw=b.down=b.ignore=digitalRead(b.pin)==LOW;
        b.same=DEBOUNCE;
    }
    events=xQueueCreate(16,sizeof(BtnEvent));
    esp_timer_create_args_t args={};
    args.callback=sample;
    args.name="buttons";
    args.skip_unhandled_events=true; // samples replayed after a flash write would defeat the debounce
    esp_timer_handle_t timer;
    if(!events || esp_timer_create(&args,&timer)!=ESP_OK) ESP.restart();
    esp_timer_start_periodic(timer,SAMPLE_MS*1000);
}
BtnEvent buttonsGet(){
    BtnEvent e;
    return xQueueReceive(events,&e,0)==pdTRUE?e:EV_NONE;
}
void buttonsFlush(){xQueueReset(events);}
bool buttonsAnyDown(){return anyDown;}
