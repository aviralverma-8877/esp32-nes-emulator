// LCD output on core 0. Emulation on core 1 queues native 256-pixel rows here,
// so it does not wait for the 31 ms a full picture takes at 40 MHz.
#include "display.h"
#include <SPI.h>
#include <algorithm>
#include <atomic>
#include <driver/spi_master.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <soc/spi_struct.h>

namespace {
constexpr int BAND=4, BANDS=240/BAND, PIXELS=320*BAND, ROW=256;
constexpr int CS=25, DC=26;

alignas(4) uint16_t chunk[2][PIXELS]; // static DRAM, so DMA can read it
int chunkBytes=PIXELS*2;
const uint16_t *colors;
uint16_t colors12[256];               // the same palette as RGB444
std::atomic<bool> want12{false};
uint8_t *ring;
uint32_t ringRows;                    // power of two
std::atomic<uint32_t> head{0}, tail{0};
std::atomic<bool> stale{true};
SemaphoreHandle_t space, ready;
TaskHandle_t task;
StaticTask_t taskMemory;
StackType_t stack[3584];

std::atomic<uint32_t> frames{0}, bandsSent{0}, sendMax{0}, gapMax{0}, lastSend{0}, picture{0};
uint32_t stalled;

// The Arduino and ESP-IDF drivers share SPI3. Keep Arduino's setup around each
// DMA run. slave is left alone: it holds the ESP-IDF interrupt enable.
volatile uint32_t *const registers[]={
    &SPI3.ctrl.val,&SPI3.ctrl1.val,&SPI3.ctrl2.val,&SPI3.clock.val,&SPI3.user.val,
    &SPI3.user1.val,&SPI3.user2.val,&SPI3.mosi_dlen.val,&SPI3.miso_dlen.val,
    &SPI3.pin.val,&SPI3.dma_conf.val,&SPI3.dma_out_link.val,&SPI3.dma_in_link.val};
uint32_t saved[sizeof(registers)/sizeof(*registers)];
void saveBus(){int i=0;for(auto r:registers) saved[i++]=*r;}
void restoreBus(){int i=0;for(auto r:registers) *r=saved[i++];}

spi_device_handle_t device;
spi_transaction_t transfers[2];
int inFlight, nextChunk;
std::atomic<bool> dmaReady{false}, dmaOn{false};
bool usingDma;

void waitOne(){
    spi_transaction_t *done;
    if(spi_device_get_trans_result(device,&done,pdMS_TO_TICKS(1000))==ESP_OK) inFlight--;
    else {dmaReady=dmaOn=usingDma=false;inFlight=0;restoreBus();stale=true;} // fall back to polling, redraw all
}
void openRun(int band){
    lcd.setAddrWindow(0,band*BAND,320,240-band*BAND);
    if(usingDma) saveBus();
}
void closeRun(){
    if(!usingDma) return;
    while(inFlight) waitOne();
    if(usingDma) restoreBus();
}
uint16_t *freeChunk(){
    if(usingDma && inFlight==2) waitOne();
    return chunk[nextChunk];
}
void sendChunk(){
    if(usingDma){
        auto &t=transfers[nextChunk];
        t={};
        t.length=chunkBytes*8;
        t.tx_buffer=chunk[nextChunk];
        if(spi_device_queue_trans(device,&t,pdMS_TO_TICKS(1000))==ESP_OK) inFlight++;
        nextChunk^=1;
    } else lcd.writePixels(chunk[nextChunk],chunkBytes/2,true,true);
}

// The converters are not inlined, so that their loops get enough registers.
NOINLINE_ATTR void convert(const uint8_t *src,uint16_t *dst){
    // Expand groups of four native pixels to five, keeping the full scanline.
    auto pal=colors;
    for(auto end=src+BAND*ROW;src!=end;src+=4,dst+=5){
        dst[0]=pal[src[0]];
        dst[1]=pal[src[1]];
        dst[2]=dst[3]=pal[src[2]];
        dst[4]=pal[src[3]];
    }
}
// The same picture with two pixels in three bytes.
NOINLINE_ATTR void convert12(const uint8_t *src,uint16_t *out){
    auto pal=colors12;
    auto dst=(uint8_t *)out;
    auto put=[&dst](uint32_t a,uint32_t b){
        a=a<<12|b;
        dst[0]=a>>16; dst[1]=a>>8; dst[2]=a;
        dst+=3;
    };
    for(auto end=src+BAND*ROW;src!=end;src+=8){
        put(pal[src[0]],pal[src[1]]);
        uint32_t c=pal[src[2]];
        put(c,c);
        put(pal[src[3]],pal[src[4]]);
        c=pal[src[6]];
        put(pal[src[5]],c);
        put(c,pal[src[7]]);
    }
}
void pixelFormat(int bits){ // between startWrite and endWrite
    lcd.writeCommand(ST77XX_COLMOD);
    lcd.spiWrite(bits==12?0x53:0x55);
}
uint32_t hashBand(const uint8_t *src){
    auto p=(const uint32_t *)src;
    uint32_t h=0x811c9dc5;
    for(auto end=p+BAND*ROW/4;p!=end;p++){
        h=(h^*p)*0x9e3779b1u;
        h^=h>>15;
    }
    return h;
}
void raise(std::atomic<uint32_t> &m,uint32_t v){if(v>m) m=v;}

void initDma(){
    spi_bus_config_t bus={};
    bus.mosi_io_num=bus.miso_io_num=bus.sclk_io_num=-1; // Arduino already routed them
    bus.quadwp_io_num=bus.quadhd_io_num=-1;
    bus.max_transfer_sz=sizeof(chunk[0]);
    spi_device_interface_config_t dev={};
    dev.clock_speed_hz=40000000;
    dev.spics_io_num=-1;
    dev.queue_size=2;
    dev.flags=SPI_DEVICE_NO_DUMMY;
    lcd.startWrite();
    saveBus(); // bus init resets the peripheral
    bool ok=spi_bus_initialize(SPI3_HOST,&bus,SPI_DMA_CH_AUTO)==ESP_OK;
    if(ok && spi_bus_add_device(SPI3_HOST,&dev,&device)!=ESP_OK){
        spi_bus_free(SPI3_HOST);
        ok=false;
    }
    restoreBus();
    lcd.endWrite();
    dmaReady=ok;
}
// Send three chunks, then read pixels back through the Arduino driver. This
// checks chained DMA, byte order and that the bus settings were restored.
bool testTransfer(bool dma,int phase){
    static const uint16_t c[]={0xf800,0x07e0,0x001f,0xffff,0x0000};
    usingDma=dma;
    lcd.startWrite();
    openRun(0);
    for(int n=0;n<3;n++){
        auto dst=freeChunk();
        for(int i=0;i<PIXELS;i++) dst[i]=__builtin_bswap16(c[(i+n+phase)%5]);
        sendChunk();
    }
    closeRun();
    lcd.endWrite();
    if(usingDma!=dma) return false;
    for(int n=0;n<3;n++) for(int x:{0,161,318})
        if(readPixel(x,n*BAND+3)!=c[(x+n+phase)%5]) return false;
    return true;
}

void run(void *){
    if(testTransfer(false,0)){ // without readback there is no way to check DMA
        initDma();
        // Twice: the second run starts from restored registers, like every later one.
        if(dmaReady && !(testTransfer(true,2) && testTransfer(true,4))) dmaReady=false;
    }
    dmaOn=dmaReady.load();
    xSemaphoreGive(ready);

    static uint32_t shown[BANDS];
    int band=0, refresh=0, next=0; // next: band that would continue the open run
    bool open=false, all=false, is12=false;
    uint32_t busy=0, hash=0;
    int64_t began=0, left=0, wired=0; // wired: when the queued chunks will be on the panel
    for(;;){
        uint32_t t=tail.load(std::memory_order_relaxed);
        while(head.load(std::memory_order_acquire)-t<BAND) ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        int64_t start=esp_timer_get_time();
        if(band==0){
            usingDma=dmaOn;
            // Polling keeps core 0 busy, so then share it equally with BTstack.
            vTaskPrioritySet(NULL,usingDma?2:1);
            all=stale.exchange(false);
            if(want12!=is12){is12=!is12;all=true;}
            chunkBytes=is12?PIXELS*3/2:PIXELS*2;
            if(!all) raise(gapMax,start-began);
            began=start;
            busy=hash=0;
            refresh=(refresh+1)%BANDS;
            left=wired=0;
            lcd.startWrite();
            if(is12) pixelFormat(12);
        }
        // DMA also runs while this task waits for rows. Count that as LCD time.
        busy+=std::max<int64_t>(std::min(start,wired)-left,0);
        auto src=ring+(t&(ringRows-1))*ROW;
        uint32_t h=hashBand(src);
        hash=hash*33+h;
        // Send changed bands only, plus one in rotation to heal any mismatch.
        if(all || h!=shown[band] || band==refresh){
            shown[band]=h;
            // Convert before waiting for the last run to end, so DMA overlaps this work.
            auto dst=freeChunk();
            if(is12) convert12(src,dst);
            else convert(src,dst);
            if(open && band!=next){closeRun();open=false;}
            if(!open){openRun(band);open=true;}
            sendChunk();
            if(usingDma) wired=std::max(esp_timer_get_time(),wired)+chunkBytes/5; // 40 Mbit/s
            next=band+1;
            bandsSent++;
        }
        bool last=++band==BANDS;
        if(last){
            if(open){closeRun();open=false;}
            if(is12) pixelFormat(16); // menus and readback use RGB565
            lcd.endWrite();
            band=0;
        }
        left=esp_timer_get_time();
        busy+=left-start;
        if(last){
            picture=hash;
            lastSend=busy;
            raise(sendMax,busy);
            frames++;
        }
        tail.store(t+BAND,std::memory_order_release);
        xSemaphoreGive(space);
        if(last && !usingDma) vTaskDelay(1); // let the watched idle task run
    }
}
}

extern "C" void output_row(int y,uint8_t *src){
    uint32_t h=head.load(std::memory_order_relaxed);
    if(h-tail.load(std::memory_order_acquire)>=ringRows){
        int64_t start=esp_timer_get_time();
        while(h-tail.load(std::memory_order_acquire)>=ringRows) xSemaphoreTake(space,2);
        stalled+=esp_timer_get_time()-start;
    }
    memcpy(ring+(h&(ringRows-1))*ROW,src,ROW);
    head.store(h+1,std::memory_order_release);
    if(y%BAND==BAND-1) xTaskNotifyGive(task);
}

void displayBegin(){
    space=xSemaphoreCreateBinary();
    ready=xSemaphoreCreateBinary();
    if(!space || !ready) ESP.restart();
    task=xTaskCreateStaticPinnedToCore(run,"display",sizeof(stack),NULL,1,stack,&taskMemory,0);
    xSemaphoreTake(ready,portMAX_DELAY);
}
bool displayStart(const uint16_t *palette){
    // 128 rows absorb most of the LCD time. Leave heap for Bluetooth.
    for(uint32_t rows=128;rows>=32 && !ring;rows/=2){
        if(rows>32 && ESP.getFreeHeap()<rows*ROW+40000) continue;
        ring=(uint8_t *)heap_caps_malloc(rows*ROW,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
        ringRows=rows;
    }
    if(!ring) return false;
    colors=palette;
    for(int i=0;i<256;i++){ // nearest RGB444
        int c=__builtin_bswap16(palette[i]);
        colors12[i]=((c>>11)*15+15)/31<<8|((c>>5&63)*15+31)/63<<4|((c&31)*15+15)/31;
    }
    stalled=0;
    stale=true;
    displayTakeStats();
    return true;
}
void displayDrain(){
    while(head.load()!=tail.load(std::memory_order_acquire)) xSemaphoreTake(space,2);
    stale=true; // the caller may draw over the picture
}
void displayStop(){
    displayDrain();
    free(ring);
    ring=nullptr;
}
int displayQueued(){return head.load()-tail.load();}
int displayQueueSize(){return ring?ringRows:0;}
int displayLastSend(){return lastSend;}
uint32_t displayStall(){uint32_t s=stalled;stalled=0;return s;}
uint32_t displayHash(){return picture;}
DisplayStats displayTakeStats(){
    return {frames.exchange(0),bandsSent.exchange(0),sendMax.exchange(0),gapMax.exchange(0)};
}
bool displayDma(){return dmaOn;}
bool displayToggleDma(){dmaOn=dmaReady && !dmaOn;return dmaOn;}
bool displayToggle12(){want12=!want12;return want12;}

uint16_t readPixel(int x,int y){
    lcd.startWrite();
    lcd.setAddrWindow(x,y,1,1);
    lcd.endWrite();
    SPI.beginTransaction(SPISettings(4000000,MSBFIRST,SPI_MODE0));
    digitalWrite(CS,LOW);
    digitalWrite(DC,LOW);
    SPI.transfer(0x2e);
    digitalWrite(DC,HIGH);
    SPI.transfer(0);
    uint8_t r=SPI.transfer(0);
    uint8_t g=SPI.transfer(0);
    uint8_t b=SPI.transfer(0);
    digitalWrite(CS,HIGH);
    SPI.endTransaction();
    return lcd.color565(r,g,b);
}

// SHOT 320 240 / R<y> <rgb565>[*<count>] ... / SHOTEND <ms>, read back from the panel
void displayShot(){
    static uint8_t row[320*3];
    displayDrain();
    Serial.printf("\nSHOT 320 240\n");
    lcd.startWrite();
    lcd.setAddrWindow(0,0,320,240);
    lcd.endWrite();
    SPI.beginTransaction(SPISettings(4000000,MSBFIRST,SPI_MODE0));
    digitalWrite(CS,LOW);
    digitalWrite(DC,LOW);
    SPI.transfer(0x2e);
    digitalWrite(DC,HIGH);
    SPI.transfer(0);
    for(int y=0;y<240;y++){
        memset(row,0,sizeof(row));
        SPI.transfer(row,sizeof(row));
        Serial.printf("R%d",y);
        int run=0,last=0;
        for(int x=0;x<=320;x++){
            int c=x<320?(row[x*3]&0xf8)<<8|(row[x*3+1]&0xfc)<<3|row[x*3+2]>>3:-1;
            if(run && c==last){run++;continue;}
            if(run>1) Serial.printf(" %04x*%d",last,run);
            else if(run) Serial.printf(" %04x",last);
            last=c;run=1;
        }
        Serial.println();
    }
    digitalWrite(CS,HIGH);
    SPI.endTransaction();
    Serial.printf("SHOTEND %u\n",(unsigned)millis());
}
