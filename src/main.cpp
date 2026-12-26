#include <Arduino.h>
#include <Bluepad32.h>
#include <Adafruit_ST7789.h>
#include <SD.h>
#include <esp_partition.h>
#include <ff.h>
#include <nvs.h>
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
constexpr int pageSize=LIST_ROWS; // whole screens, or listPage() would read past the page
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

struct {ControllerPtr c; bool picked;} waiting[BP32_MAX_CONTROLLERS];
void connected(ControllerPtr c) {
    // Its class and buttons are zero, or left from the last pad, until a report arrives.
    waiting[c->index()]={c,gamepads_picked(c->getProperties().btaddr)};
}
void adopt(ControllerPtr c,bool picked){
    if(c->getClass()==UNI_CONTROLLER_CLASS_NONE) uiPadTouch();
    if(!c->isGamepad()) return;
    auto info=c->getProperties();
    gamepads_remember(info.btaddr);
    for(auto &p:pads) if(!p || p==c){p=c;break;}
    if(pad && !picked) return;
    pad=c;
    Serial.println(c->getModelName());
    uiPadConnected();
}
void disconnected(ControllerPtr c) {
    waiting[c->index()].c=nullptr;
    for(auto &p:pads) if(p==c) p=nullptr;
    if(c!=pad) return;
    pad=nullptr;
    for(auto p:pads) if(p) pad=p; // another connected gamepad takes over
}

// ---- Game list ----
// The names stay on the card. A game is kept as the place of its folder entry, in the order
// shown, so that a page load reads only the entries it shows. This uses FatFs directly:
// readdir() cannot start in the middle of a folder.
struct Folder {FFOBJID obj; char *path;};           // path: no final slash, "" for the root
struct Stretch {DWORD clust,sect,dptr; int folder;}; // the part of a folder in one cluster
struct Place {uint16_t entry; uint16_t stretch:15, tied:1;}; // entry: counted from the stretch
// Heap to leave: a very long list must not take what a game needs, nor sorting what Bluetooth needs.
constexpr size_t LIST_RESERVE=60000, SORT_RESERVE=20000;

template<class T> struct List {
    T *data;
    int size,room;
    bool add(const T &item,size_t borrowed){ // borrowed: heap that will be free again soon
        if(size==room){
            int more=room+1024/sizeof(T);
            if(room*sizeof(T)>=16384 && ESP.getFreeHeap()+borrowed<LIST_RESERVE) return false;
            T *grown=(T *)realloc(data,more*sizeof(T));
            if(!grown) return false;
            data=grown;room=more;
        }
        data[size++]=item;
        return true;
    }
    void clear(){free(data);data=nullptr;size=room=0;}
};
List<Folder> folders;
List<Stretch> stretches;
List<Place> games;
int testIndex=-1;
String searched;
bool wantAZ=false, shownAZ=false; // the saved setting, and the order of the list

void clearGames(){
    for(int i=0;i<folders.size;i++) free(folders.data[i].path);
    folders.clear();stretches.clear();games.clear();
    count=selected=pageStart=0;testIndex=-1;
}
bool isGame(const FILINFO &f){
    size_t n=strlen(f.fname);
    return n>4 && f.fname[0]!='.' && !(f.fattrib&AM_DIR) && !strcasecmp(f.fname+n-4,".nes");
}
bool isWanted(const char *name){ // name: of a game
    size_t n=strlen(name)-4, m=searched.length(); // without .nes
    for(size_t i=0;i+m<=n;i++) if(!strncasecmp(name+i,searched.c_str(),m)) return true;
    return false;
}
// Read one folder entry again, continuing as f_readdir() did during the scan.
bool readGame(const Place &p,FILINFO &f){
    const Stretch &s=stretches.data[p.stretch];
    FF_DIR d={};
    d.obj=folders.data[s.folder].obj;
    FATFS *fs=d.obj.fs;
    d.dptr=s.dptr+p.entry*32u;
    d.clust=s.clust;
    d.sect=s.sect+d.dptr/fs->ssize-s.dptr/fs->ssize;
    d.dir=fs->win+d.dptr%fs->ssize;
    return f_readdir(&d,&f)==FR_OK && isGame(f);
}

// Stable merge sort of titles, as they are added. Takes heap in small pieces.
struct Sorter {
    struct Record {Record *next; int index; char key[1];};
    struct Chunk {Chunk *next; char data[4000];};
    Record *bins[24]={}; // bin i is empty or has 2^i sorted records. Higher bins are older
    Chunk *chunks=nullptr;
    size_t used=0, bytes=0;

    ~Sorter(){clear();}
    void clear(){
        while(chunks){Chunk *c=chunks;chunks=c->next;free(c);}
        for(auto &b:bins) b=nullptr;
        used=bytes=0;
    }
    static Record *merge(Record *a,Record *b){ // a wins ties
        Record *first=nullptr,**end=&first;
        while(a && b){
            Record *&from=strcmp(b->key,a->key)<0?b:a;
            *end=from;
            end=&from->next;
            from=*end;
        }
        *end=a?a:b;
        return first;
    }
    bool add(int index,const char *name,size_t limit){
        size_t n=std::min(strlen(name)-4,limit); // without .nes
        size_t need=(offsetof(Record,key)+n+1+alignof(Record)-1)&~(alignof(Record)-1);
        if(!chunks || used+need>sizeof(chunks->data)){
            if(ESP.getFreeHeap()<SORT_RESERVE+sizeof(Chunk)) return false;
            auto c=(Chunk *)malloc(sizeof(Chunk));
            if(!c) return false;
            c->next=chunks;chunks=c;
            used=0;bytes+=sizeof(Chunk);
        }
        auto r=(Record *)(chunks->data+used);
        used+=need;
        r->next=nullptr;r->index=index;
        for(size_t i=0;i<n;i++) r->key[i]=name[i]>='A' && name[i]<='Z'?name[i]+32:name[i];
        r->key[n]=0;
        int i=0;
        for(;i<23 && bins[i];i++){r=merge(bins[i],r);bins[i]=nullptr;}
        bins[i]=merge(bins[i],r);
        return true;
    }
    Record *finish(){
        Record *all=nullptr;
        for(auto &b:bins){all=merge(b,all);b=nullptr;}
        return all;
    }
};
// The scan sorts by the start of each title only, to save heap. Then the games that are
// still equal are read again and sorted by the whole title.
constexpr size_t KEY=15;
bool sortGames(Sorter &sorter){
    auto sorted=(Place *)malloc((games.size+1)*sizeof(Place));
    if(!sorted) return false;
    int n=0;
    Sorter::Record *last=nullptr;
    for(auto r=sorter.finish();r;last=r,r=r->next){
        sorted[n]=games.data[r->index];
        if(last && strlen(r->key)==KEY && !strcmp(r->key,last->key)){
            games.data[last->index].tied=games.data[r->index].tied=1;
            sorted[n-1].tied=sorted[n].tied=1;
        }
        n++;
    }
    sorter.clear();
    bool ok=true;
    FILINFO f;
    for(int i=0;i<games.size;i++) if(games.data[i].tied){
        games.data[i].tied=0;
        ok=ok && readGame(games.data[i],f) && sorter.add(i,f.fname,sizeof(f.fname));
    }
    if(!ok){free(sorted);return false;}
    auto r=sorter.finish(); // these fill the tied positions from the first to the last
    for(int i=0;i<n;i++) if(sorted[i].tied){sorted[i]=games.data[r->index];r=r->next;}
    free(games.data);
    games.data=sorted;games.room=games.size;
    return true;
}
int findPlace(const Place &p){
    for(int i=0;i<games.size;i++)
        if(games.data[i].entry==p.entry && games.data[i].stretch==p.stretch) return i;
    return -1;
}
// Lists the card root, then /roms with two levels of subfolders.
void listGames(){
    clearGames();
    FF_DIR dir[3];
    int folder[3], level=0;
    String path;
    FILINFO f;
    Sorter sorter;
    Place test={};
    bool sorting=wantAZ, failed=false, full=false, tested=false;
    auto open=[&]{
        folder[level]=-1;
        FRESULT r=f_opendir(&dir[level],("0:"+(path.length()?path:String("/"))).c_str());
        if(r!=FR_OK && r!=FR_NO_PATH && r!=FR_NO_FILE) failed=true;
        if(r!=FR_OK) dir[level].obj.fs=nullptr; // reading it then ends at once
    };
    open();
    while(level>=0 && !full){
        auto &d=dir[level];
        Stretch here={d.clust,d.sect,d.dptr,0};
        FRESULT r=d.obj.fs?f_readdir(&d,&f):FR_OK;
        if(!d.obj.fs || r!=FR_OK || !f.fname[0]){ // the end of this folder
            if(r!=FR_OK) failed=true;
            if(!path.length()){path="/roms";open();}
            else {path.remove(path.lastIndexOf('/'));level--;}
            continue;
        }
        if(f.fname[0]=='.') continue;
        if(f.fattrib&AM_DIR){
            if(path.length() && level<2){path+="/";path+=f.fname;level++;open();}
            continue;
        }
        if(!isGame(f) || !isWanted(f.fname)) continue;
        if(folder[level]<0){
            Folder added={d.obj,strdup(path.c_str())};
            if(!added.path || !folders.add(added,sorter.bytes)){free(added.path);full=true;break;}
            folder[level]=folders.size-1;
        }
        here.folder=folder[level];
        auto s=stretches.size?&stretches.data[stretches.size-1]:nullptr;
        if(!s || s->folder!=here.folder || s->clust!=here.clust){
            if(stretches.size==32767 || !stretches.add(here,sorter.bytes)){full=true;break;}
            s=&stretches.data[stretches.size-1];
        }
        Place p;
        p.entry=(here.dptr-s->dptr)/32;p.stretch=stretches.size-1;p.tied=0;
        if(!games.add(p,sorter.bytes)){
            if(sorting){sorting=false;sorter.clear();} // showing every game matters more
            if(!games.add(p,0)){full=true;break;}
        }
        if(path=="/roms" && !strcmp(f.fname,"ButtonTest.nes")){test=p;tested=true;}
        if(sorting && !sorter.add(games.size-1,f.fname,KEY)){sorting=false;sorter.clear();}
    }
    if(sorting) sorting=sortGames(sorter);
    shownAZ=sorting;
    if(wantAZ && !shownAZ) Serial.println("Cannot sort the games. Showing the order on the card");
    if(full) Serial.println("Too many games. Showing the first ones");
    if(failed) Serial.println("SD read error during the scan");
    count=games.size;
    if(tested) testIndex=findPlace(test);
    problem=count?nullptr:"No .nes on SD";
}
void loadPage(){
    pageStart=selected/pageSize*pageSize;
    for(auto &p:paths) p=""; // no stale names if the card fails halfway
    FILINFO f;
    for(int i=pageStart;i<std::min(count,pageStart+pageSize);i++){
        const Place &p=games.data[i];
        if(!readGame(p,f)){count=selected=pageStart=0;problem="Rescan SD card";return;}
        paths[i-pageStart]=String(folders.data[stretches.data[p.stretch].folder].path)+"/"+f.fname;
    }
}
String cachedRom; // the ROM that the flash is known to hold, or empty
void scan() {
    clearGames(); // its places are only valid until the card is unmounted
    cachedRom="";
    searched="";
    shownAZ=wantAZ;
    if(mounted) SD.end();
    unsigned start=millis();
    mounted=SD.begin(SD_CS,SPI,10000000,"/sd",2); // each file slot costs 4 KB
    if(!mounted){problem="SD mount failed";return;}
    unsigned opened=millis();
    listGames();
    unsigned listed=millis();
    loadPage();
    unsigned done=millis();
    Serial.printf("Found %d ROMs, order=%s, mount=%ums list=%ums page=%ums heap=%u largest=%u\n",count,
        shownAZ?"AZ":"card",opened-start,listed-opened,done-listed,ESP.getFreeHeap(),ESP.getMaxAllocHeap());
}

void selectGame(int i){
    selected=i;
    if(selected<pageStart || selected>=pageStart+pageSize) loadPage();
}

// Where a game's entry is on the card. Its Place differs between a search and the full list.
struct Spot {DWORD clust,dptr;};
Spot spotOf(int i){
    const Place &p=games.data[i];
    const Stretch &s=stretches.data[p.stretch];
    return {s.clust,s.dptr+p.entry*32u};
}
bool searchGames(const String &text){
    unsigned start=millis();
    Spot spot={};
    bool had=count>0;
    if(had) spot=spotOf(selected);
    String name=had?game(selected):String();
    searched=text;
    listGames();
    bool found=count>0;
    if(!found && searched.length()){searched="";listGames();}
    if(had) for(int i=0;i<count;i++){ // stay on the same game if it is listed
        Spot at=spotOf(i);
        if(at.clust==spot.clust && at.dptr==spot.dptr){selected=i;break;}
    }
    loadPage();
    if(selected && game(selected)!=name){selected=0;loadPage();}
    Serial.printf("Search '%s': %d in %ums\n",text.c_str(),found?count:0,unsigned(millis()-start));
    return found;
}
bool sortedAZ(){return shownAZ;}
void loadOrder(){ // before the first scan
    nvs_handle_t nvs;
    uint8_t az=0;
    if(nvs_open("library",NVS_READONLY,&nvs)!=ESP_OK) return;
    if(nvs_get_u8(nvs,"az",&az)==ESP_OK) wantAZ=az;
    nvs_close(nvs);
}
void setSortedAZ(bool on){
    nvs_handle_t nvs;
    if(nvs_open("library",NVS_READWRITE,&nvs)==ESP_OK){
        if(nvs_set_u8(nvs,"az",on)==ESP_OK) nvs_commit(nvs);
        nvs_close(nvs);
    }
    wantAZ=shownAZ=on;
    if(!count) return; // no card. The next scan sorts
    String name=game(selected);
    Place place=games.data[selected];
    unsigned start=millis();
    listGames();
    selected=std::max(findPlace(place),0);
    loadPage();
    if(count && game(selected)!=name){selected=0;loadPage();}
    Serial.printf("Order=%s in %ums\n",shownAZ?"AZ":"card",unsigned(millis()-start));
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

// ---- Flash cache ----
constexpr size_t SECTOR=sizeof(block), ERASE_BLOCK=65536;
struct {unsigned erased,written,longest;} load; // sectors, sectors, ms

// Sectors that already match are left alone. That also repairs what a power cut left.
const char *cacheRom(File &f,const esp_partition_t *part,size_t size){
    // Erasing 64 KB takes about as long as three or four sectors. Bluetooth stops meanwhile,
    // and a BLE gamepad is lost after 720 ms, so a slow flash chip goes back to sectors.
    static bool blocks=true;
    size_t blank=0; // the flash is erased from the current sector up to here
    load={};
    for(size_t pos=0;pos<size;pos+=SECTOR){
        size_t n=std::min(SECTOR,size-pos);
        if(f.read(block,n)!=n) return "SD read failed";
        bool different=pos<blank;
        for(size_t k=0;k<n && !different;k+=sizeof(cached)){
            size_t bytes=std::min(sizeof(cached),n-k);
            if(esp_partition_read(part,pos+k,cached,bytes)!=ESP_OK) return "Flash read failed";
            different=memcmp(block+k,cached,bytes)!=0;
        }
        if(different && pos>=blank){
            size_t span=SECTOR;
            if(blocks && pos%ERASE_BLOCK==0 && size-pos>4*SECTOR && part->size-pos>=ERASE_BLOCK) span=ERASE_BLOCK;
            unsigned start=millis();
            if(esp_partition_erase_range(part,pos,span)!=ESP_OK) return "Flash write failed";
            unsigned took=millis()-start;
            load.longest=std::max(load.longest,took);
            load.erased+=span/SECTOR;
            if(span==ERASE_BLOCK && took>300) blocks=false;
            blank=pos+span;
        }
        if(different){
            if(esp_partition_write(part,pos,block,n)!=ESP_OK) return "Flash write failed";
            load.written++;
        }
        if(pos/SECTOR%4==3 || pos+n==size){uiProgress(100*(pos+n)/size);delay(1);}
    }
    return nullptr;
}
const char *launch() {
    unsigned start=millis();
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
    load={};
    bool known=cachedRom==game(selected); // played last, and the card was not changed since
    if(!known){
        cachedRom="";
        const char *error=cacheRom(f,part,size);
        if(error) return error;
        cachedRom=game(selected);
    }
    const void *data;

    if(esp_partition_mmap(part,0,size,SPI_FLASH_MMAP_DATA,&data,&handle)!=ESP_OK)
        return "Flash mapping failed";
    if(!beginGame(data,size)){spi_flash_munmap(handle);return "Mapper or RAM error";}
    playing=true;
    Serial.printf("Launch: %u bytes, erased=%u written=%u sectors, longest erase=%ums, total=%ums%s\n",
        size,load.erased,load.written,load.longest,unsigned(millis()-start),known?", already in flash":"");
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
    loadOrder();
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
        since=now+SCROLL_MS;
        return pressed&16?EV_UP:pressed&32?EV_DOWN:pressed&64?EV_PGUP:EV_PGDN;
    }
    if((keys&0xf0) && int32_t(now-since)>=0){
        since=now+REPEAT_MS;
        if(keys&0x30) return keys&16?EV_UP_REP:EV_DOWN_REP;
        since+=REPEAT_MS;
        return keys&64?EV_PGUP_REP:EV_PGDN_REP;
    }
    return EV_NONE;
}

void loop(){
    static uint32_t exitSince=0;
    static uint8_t last=0;
    static unsigned frame=0;
    BP32.update();
    for(auto &w:waiting) if(w.c && w.c->hasData()){
        auto c=w.c;
        w.c=nullptr;
        adopt(c,w.picked);
    }
    int report=pc_read();
    if(pc!=(report>=0)){
        pc=report>=0;
    }
    static bool discovering=true;
    if(discovering!=((!pc && !pad) || uiScanning())){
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
    if(cmd=='G') gamepads_raw_toggle();
    gamepads_raw_poll();
    if(cmd=='F') printPerf();
    if(cmd=='M'){
        displayDrain();
        Serial.printf("LCD DMA=%d\n",displayToggleDma());
    }
    if(cmd=='R') Serial.printf("LCD 12-bit=%d\n",displayToggle12());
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
    uiButton(buttonsGet());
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
