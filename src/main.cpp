#include <Arduino.h>
#include <Bluepad32.h>
#include <Adafruit_ST7789.h>
#include <SD.h>
#include <esp_partition.h>
#include <dirent.h>
#include "display.h"
#include "gamepads.h"
#include "pace.h"
#include "turbo.h"
#include "app.h"
#include "buttons.h"
#include "ui.h"

extern "C" uint16_t *start_nes(const void *, size_t);
extern "C" void run_frame(uint8_t, bool);

constexpr int TFT_CS=25, SD_CS=33, TOUCH_CS=4;
Adafruit_ST7789 lcd(TFT_CS,26,27);
ControllerPtr pad=nullptr;
extern "C" void pc_setup();
extern "C" void pc_input(uint16_t);
extern "C" int pc_read();
bool pc=false;
constexpr int pageSize=112;
String paths[pageSize];
int pageStart=0;
const String &game(int i){return paths[i-pageStart];}
String title(int i){
    return game(i).substring(game(i).lastIndexOf('/')+1,game(i).length()-4);
}
int count=0, selected=0;
bool playing=false, mounted=false;
uint16_t *palette;
alignas(4) static uint8_t block[4096];
alignas(4) static uint8_t cached[1024];
const char *problem=nullptr;

ControllerPtr pads[BP32_MAX_CONTROLLERS];

uint8_t heldAtStart=0; // buttons ignored by the game until released

int64_t deadline=0;    // when the next frame is due, 0 to start afresh
bool padOn(){return pad!=nullptr;}
bool pcOn(){return pc;}
String padName(){return pad?pad->getModelName():String();}
static bool pcService=false;
bool pcStarted(){return pcService;}
void startPc(){pcService=true;pc_setup();}
void resumeGame(){
    deadline=0;
    heldAtStart=255;
}

void connected(ControllerPtr c) {
    if(!c->isGamepad()) return;
    auto info=c->getProperties();
    bool picked=gamepads_picked(info.btaddr);
    gamepads_remember(info.btaddr);
    for(auto &p:pads) if(!p || p==c){p=c;break;}
    if(pad && !picked) return;
    pad=c;
    Serial.println(c->getModelName());
    uiPadConnected();
}
void disconnected(ControllerPtr c) {
    for(auto &p:pads) if(p==c) p=nullptr;
    if(c!=pad) return;
    pad=nullptr;
    for(auto p:pads) if(p) pad=p; // another connected gamepad takes over
}

int testIndex=-1;
void scanDir(const String &path,int depth,int &index,bool initial){
    DIR *dir=opendir(("/sd"+path).c_str());
    if(!dir) return;
    while(initial || index<pageStart+pageSize){
        dirent *entry=readdir(dir);
        if(!entry) break;
        if(entry->d_name[0]=='.') continue;
        String name=entry->d_name;
        String full=(path=="/"?String("/"):path+"/")+name;
        if(entry->d_type==DT_DIR){
            if(depth>0) scanDir(full,depth-1,index,initial);
        } else {
            name.toLowerCase();
            if(!name.endsWith(".nes")) continue;
            if(full=="/roms/ButtonTest.nes") testIndex=index;
            if(index>=pageStart && index<pageStart+pageSize) paths[index-pageStart]=full;
            if(++index%128==0) delay(1);
        }
    }
    closedir(dir);
}
void loadPage(bool initial=false){
    pageStart=selected/pageSize*pageSize;
    int index=0;
    scanDir("/",0,index,initial);
    scanDir("/roms",2,index,initial);
    if(initial) count=index;
    else if(index<=selected){count=selected=pageStart=0;problem="Rescan SD card";}
}
void scan() {
    count=selected=0; testIndex=-1;
    if(mounted) SD.end();
    mounted=SD.begin(SD_CS,SPI,10000000);
    if(!mounted){problem="SD mount failed";return;}
    loadPage(true);
    Serial.printf("Found %d ROMs\n",count);
    problem=count?nullptr:"No .nes on SD";
}

void selectGame(int i){
    selected=i;
    if(selected<pageStart || selected>=pageStart+pageSize) loadPage();
}

extern "C" void nes_shutdown(void);
spi_flash_mmap_handle_t handle;
Pace pace;
struct {
    int64_t since;
    uint32_t frames,worst,stall,late,slips,taps[2];
} perf;
void resetPerf(){
    perf={};
    perf.since=esp_timer_get_time();
    displayTakeStats();
}
// On failure the emulator is shut down; the caller still owns the ROM mapping.
bool beginGame(const void *data,size_t size){
    palette=start_nes(data,size);
    if(!palette) return false;
    for(int i=0;i<256;i++) palette[i]=__builtin_bswap16(palette[i]); // LCD byte order
    if(!displayStart(palette)){
        nes_shutdown();
        free(palette);
        palette=nullptr;
        return false;
    }
    pace=Pace();
    resetPerf();
    return true;
}
void leaveGame(){
    displayStop();
    nes_shutdown();
    free(palette);
    palette=nullptr;
    spi_flash_munmap(handle);
    playing=false;
}

void status(){
    Serial.printf("mode=%s pad=%d count=%d selected=%s error=%s heap=%u\n",
        playing?"game":"menu",pad!=nullptr||pc,count,count?game(selected).c_str():"-",
        problem?problem:"none",ESP.getFreeHeap());
}

void printPerf(){
    if(!playing){Serial.println("Perf: no game running");return;}
    float s=(esp_timer_get_time()-perf.since)/1e6f;
    auto d=displayTakeStats();
    Serial.printf("Perf %.1fs emu=%.1f lcd=%.1f every=%d worst=%uus stall=%uus late=%u slips=%u ",
        s,perf.frames/s,d.frames/s,pace.interval,perf.worst,perf.stall,perf.late,perf.slips);
    Serial.printf("lcd_max=%uus gap_max=%uus sent=%u%% queue=%d dma=%d taps=%u,%u\n",
        d.sendMax,d.gapMax,d.frames?d.bands*100/(d.frames*60):0,displayQueueSize(),displayDma(),perf.taps[0],perf.taps[1]);
    resetPerf();
}

// Compare each sector before erasing to avoid rewriting an unchanged cartridge.
const char *launch() {
    File f=SD.open(game(selected));
    if(!f) return "Cannot open ROM";
    if(f.read(block,16)!=16 || memcmp(block,"NES\x1a",4) || !block[4])
        return "Invalid iNES file";
    if((block[7]&12)==8 || (block[6]&4)) return "NES2/trainer unsupported";
    size_t size=16+block[4]*16384u+block[5]*8192u;
    if(f.size()!=size || !f.seek(0)) return "Wrong iNES file length";
    auto part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"rom");
    if(!part || size>part->size) return "ROM cache too small";
    uiBusy("Loading game",title(selected).c_str());
    for(size_t pos=0;pos<size;pos+=sizeof(block)){
        size_t n=std::min(sizeof(block),size-pos);
        if(f.read(block,n)!=n) return "SD read failed";
        bool different=false;
        for(size_t k=0;k<n;k+=sizeof(cached)){
            size_t bytes=std::min(sizeof(cached),n-k);
            if(esp_partition_read(part,pos+k,cached,bytes)!=ESP_OK) return "Flash read failed";
            if(memcmp(block+k,cached,bytes)){different=true;break;}
        }
        if(different && (esp_partition_erase_range(part,pos,sizeof(block))!=ESP_OK ||
            esp_partition_write(part,pos,block,n)!=ESP_OK)) return "Flash write failed";
        uiProgress(100*(pos+n)/size);
        delay(1);
    }
    const void *data;

    if(esp_partition_mmap(part,0,size,SPI_FLASH_MMAP_DATA,&data,&handle)!=ESP_OK)
        return "Flash mapping failed";
    if(!beginGame(data,size)){spi_flash_munmap(handle);return "Mapper or RAM error";}
    playing=true;
    return nullptr;
}

uint8_t buttons(){
    uint8_t d=pad->dpad();
    int x=pad->axisX(),y=pad->axisY();
    return (pad->a()?1:0)|(pad->b()?2:0)|(pad->miscSelect()?4:0)|(pad->miscStart()?8:0)
        |((d&1)||y< -220?16:0)|((d&2)||y>220?32:0)
        |((d&8)||x< -220?64:0)|((d&4)||x>220?128:0);
}

extern "C" const uint8_t test_cart[];
void diagnostic(bool fromSD){
    if(fromSD){
        const char *path="/roms/ButtonTest.nes";
        if(!mounted || (!SD.exists("/roms") && !SD.mkdir("/roms"))){
            Serial.println("SD unavailable");return;
        }
        if(!SD.exists(path)){
            File out=SD.open(path,FILE_WRITE);
            if(!out || out.write(test_cart,24592)!=24592){
                out.close();
                SD.remove(path); // a partial file would fail every later test
                Serial.println("SD write failed");return;
            }
            out.close();
        }
        File in=SD.open(path);
        if(!in || in.size()!=24592){Serial.println("Different test file");return;}
        for(size_t i=0;i<24592;i+=sizeof(block)){
            size_t n=std::min(sizeof(block),24592-i);
            if(in.read(block,n)!=n || memcmp(block,test_cart+i,n)){
                Serial.println("Test file mismatch");return;
            }
        }
        in.close();
        scan();
        selected=testIndex<0?count:testIndex;
        if(selected>=count){selected=0;Serial.println("Test file missing from menu");return;}
        loadPage();
        if(!count){Serial.println(problem);uiLibrary();return;}
        const char *err=launch();
        if(err){Serial.println(err);uiLibrary();return;}
        Serial.println("SD cartridge verified and loaded");
    } else if(!beginGame(test_cart,24592)){
        Serial.println("TEST INIT FAILED");
        Serial.flush();
        ESP.restart();
    }
    int passed=0;
    for(int n=0;n<60;n++){
        bool draw=n%3==0;
        run_frame((n/10)%2,draw);
        if(n%10==9){
            displayDrain();
            // Reads the panel, so this covers the whole display path.
            if(readPixel(160,120)==__builtin_bswap16(palette[(n/10)%2?22:33])) passed++;
        }
        delay(10);
    }
    displayDrain();
    Serial.printf("NES TEST %d/6 heap=%u\n",passed,ESP.getFreeHeap());
    delay(500);
    ESP.restart();
}

void setup(){
    Serial.setTxBufferSize(1024); // printing must not stall a frame
    Serial.begin(115200);
    buttonsBegin();
    for(int pin:{TFT_CS,TOUCH_CS,SD_CS}) {pinMode(pin,OUTPUT);digitalWrite(pin,HIGH);}
    SPI.begin(18,19,23);
    scan(); // Put the card in SPI mode before sharing the bus with the TFT.
    lcd.init(240,320);
    lcd.setSPISpeed(40000000);
    lcd.invertDisplay(false);
    Serial.printf("SD mounted=%d games=%d %s\n",mounted,count,problem?problem:"OK");
    lcd.setRotation(1);
    lcd.cp437(true);
    lcd.setTextWrap(false);
    lcd.drawPixel(10,10,ST77XX_RED);
    lcd.drawPixel(11,10,ST77XX_GREEN);
    lcd.drawPixel(12,10,ST77XX_BLUE);
    Serial.printf("TFT RGB readback %04x %04x %04x\n",readPixel(10,10),readPixel(11,10),readPixel(12,10));
    displayBegin();
    Serial.printf("LCD DMA=%d\n",displayDma());
    uiBusy("NES games","Starting Bluetooth...");
    gamepads_begin();
    BP32.setup(&connected,&disconnected);

    BP32.enableVirtualDevice(false);
    BP32.enableNewBluetoothConnections(true);
    buttonsFlush();
    uiLibrary();
}

void forgetPads(){
    displayDrain();
    BP32.forgetBluetoothKeys();
    gamepads_forget();
    uiBusy("Forget all gamepads","Gamepads forgotten.","Restarting");
    // Restarting with BOOT held would enter the ROM bootloader.
    for(int i=0;i<75 || buttonsAnyDown();i++){BP32.update();delay(20);}
    ESP.restart();
}

// Menu events from a gamepad or the PC keyboard
BtnEvent padEvent(uint8_t keys,uint8_t pressed,uint32_t now){
    static uint32_t since=0;
    if(pressed&9) return EV_SEL;   // A, Start
    if(pressed&2) return EV_BACK;  // B
    if(pressed&4) return EV_MENU;  // Select
    if(pressed&0xf0){
        since=now+HOLD_MS;
        return pressed&16?EV_UP:pressed&32?EV_DOWN:pressed&64?EV_PGUP:EV_PGDN;
    }
    if((keys&0x30) && int32_t(now-since)>=0){
        since=now+REPEAT_MS;
        return keys&16?EV_UP_REP:EV_DOWN_REP;
    }
    return EV_NONE;
}

void loop(){
    static uint32_t exitSince=0;
    static uint8_t last=0;
    static unsigned frame=0;
    BP32.update();
    int report=pc_read();
    if(pc!=(report>=0)){
        pc=report>=0;
    }
    static bool discovering=true;
    if(discovering!=(!pc || uiScanning())){
        discovering=!discovering;
        BP32.enableNewBluetoothConnections(discovering);
    }
    int cmd=Serial.available()?Serial.read():-1;
    if(!playing && (cmd=='T'||cmd=='S')) diagnostic(cmd=='S');
    if(cmd=='?') status();
    if(cmd=='C') startPc();
    if(cmd=='!'){
        uint8_t value;
        if(Serial.readBytes(&value,1)) pc_input(value);
    }
    if(cmd=='F') printPerf();
    if(cmd=='M'){
        displayDrain();
        Serial.printf("LCD DMA=%d\n",displayToggleDma());
    }
    if(cmd=='P'){displayShot();deadline=0;}
    if(cmd=='V'){
        displayDrain();
        Serial.printf("Frames=%u LCD=%04x,%04x,%04x,%04x,%04x hash=%08x\n",
           frame,readPixel(0,15),readPixel(319,15),readPixel(0,170),readPixel(319,170),readPixel(160,120),displayHash());
        deadline=0;
    }
    uint32_t now=millis();
    uint8_t keys=(pad?buttons():0)|(pc?report:0), pressed=keys & ~last;
    if(pressed && Serial.availableForWrite()>=16) Serial.printf("Pad keys %02x\n",keys);
    last=keys;
    uiEvent(buttonsGet());
    switch(cmd){
        case 'U': uiEvent(EV_UP); break;
        case 'D': uiEvent(EV_DOWN); break;
        case 'A': uiEvent(EV_SEL); break;
        case 'B': uiEvent(EV_BACK); break;
    }
    if(uiActive()) uiEvent(padEvent(keys,pressed,now));
    uiTick();
    if(uiActive()){exitSince=0;delay(10);return;}
    if((keys&12)!=12) exitSince=0;
    else if(!exitSince) exitSince=now;
    if(exitSince && now-exitSince>1500){
        exitSince=0;leaveGame();uiLibrary();return;
    }
    int64_t t=esp_timer_get_time();
    if(deadline-t>1500){delay(1);return;} // keep polling input until it is close
    if(deadline>t){delayMicroseconds(deadline-t);t=esp_timer_get_time();}
    int late=0;
    if(!deadline){deadline=t;resetPerf();} // first frame after a pause
    else late=std::min<int64_t>(t-deadline,1000000);
    if(late>2000) perf.late++;
    // Absorb a short delay. After a longer one slip, instead of fast-forwarding.
    if(late>2*Pace::FRAME_US){deadline=t;perf.slips++;}
    deadline+=Pace::FRAME_US;

    heldAtStart&=keys;
    // Turbo: X and Y on the gamepad
    static Turbo turbo;
    static uint8_t sent=0;
    uint8_t held=(pad?(pad->x()?1:0)|(pad->y()?2:0):0)|(pc?report>>8&3:0);
    uint8_t out=(keys&~heldAtStart)|turbo.next(held);
    for(int i=0;i<2;i++) if((out&~sent)>>i&1) perf.taps[i]++;
    sent=out;
    bool draw=pace.next(late,displayQueued());
    run_frame(out,draw);
    uint32_t took=esp_timer_get_time()-t, stall=displayStall();
    pace.emulated(draw,took);
    pace.sent(displayLastSend());
    perf.worst=std::max(perf.worst,took);
    perf.stall=std::max(perf.stall,stall);
    perf.frames++;
    // A game too slow to ever wait above must still yield now and then.
    if(++frame%64==0 && late>2000) delay(1);
}
