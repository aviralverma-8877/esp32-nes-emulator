#include "ui.h"
#include "app.h"
#include "display.h"
#include "gamepads.h"

namespace {
constexpr uint16_t BG=0x0000, C_HEAD=0x07FF, C_LBL=0x8410, C_VAL=0xFFFF, C_OK=0x07E0,
    C_WARN=0xFFE0, C_BAD=0xF800, C_SEP=0x2124, C_SEL=0x0013;
constexpr int W=320;
constexpr uint32_t CONFIRM_MS=5000, CONNECT_MS=25000;

enum Screen {SC_LIBRARY,SC_MENU,SC_PADS,SC_SEARCH,SC_GAME} scr=SC_LIBRARY;

void txt(int x,int y,const char *s,uint16_t fg,uint8_t size,uint16_t bg=BG){
    lcd.setTextSize(size);
    lcd.setTextColor(fg,bg);
    lcd.setCursor(x,y);
    lcd.print(s);
}
void titleBar(const char *t){ // clears the screen
    displayDrain();
    lcd.fillScreen(BG);
    txt(4,5,t,C_HEAD,2);
    lcd.drawFastHLine(0,26,W,C_HEAD);
}
void row(int y,int h,const char *s,bool sel,uint16_t fg=C_VAL){
    uint16_t bg=sel?C_SEL:BG;
    lcd.fillRect(0,y,W,h,bg);
    if(sel) lcd.fillRect(0,y,4,h,C_HEAD); // focus bar
    char b[26];
    // 25 characters fit
    if(strlen(s)>25) snprintf(b,sizeof(b),"%.23s..",s);
    else strlcpy(b,s,sizeof(b));
    txt(14,y+(h-14)/2,b,fg,2,bg);
}

// ---- Hint line, also used for messages ----
const char *hint="";
String msg;
uint16_t msgColor;
uint32_t msgMs, msgFor; // msgFor: 0 if there is no message
void footer(){
    String s=hint;
    uint16_t c=C_LBL;
    if(msgFor){s=msg;c=msgColor;}
    else if(playing && !padOn() && !pcOn()){s="No gamepad. Turn it on, or open BT gamepads";c=C_WARN;}
    char b[53];
    snprintf(b,sizeof(b),"%-52.52s",s.c_str());
    lcd.drawFastHLine(0,227,W,C_SEP);
    txt(4,231,b,c,1);
}
void message(const String &s,uint16_t color,uint32_t ms=4000){
    msg=s;msgColor=color;msgMs=millis();msgFor=ms;
    if(scr!=SC_GAME) footer();
}
// Right end of the title: how the game is controlled
void badge(){
    bool on=padOn() || pcOn();
    lcd.fillRoundRect(W-30,5,26,15,3,on?C_OK:C_SEP);
    txt(W-23,9,pcOn()?"PC":"BT",on?BG:C_LBL,1,on?C_OK:C_SEP);
}

// ---- Library ----
constexpr int LIST_Y=28, ROW_H=22, ROWS=LIST_ROWS;
void listRow(int i){
    int y=LIST_Y+i%ROWS*ROW_H;
    if(i<count) row(y,ROW_H,title(i).c_str(),i==selected);
    else lcd.fillRect(0,y,W,ROW_H,BG);
}
void listPage(){
    int top=selected/ROWS*ROWS;
    for(int i=top;i<top+ROWS;i++) listRow(i);
}
void listCount(){
    char p[12],b[12];
    snprintf(p,sizeof(p),"%d/%d",count?selected+1:0,count);
    snprintf(b,sizeof(b),"%9s",p);
    txt(W-36-9*12,5,b,C_LBL,2);
}
void listMove(int to){
    if(!count) return;
    to=(to%count+count)%count;
    int old=selected;
    if(to==old) return;
    selectGame(to);
    if(!count){uiLibrary();return;} // the card is gone
    if(old/ROWS!=selected/ROWS) listPage();
    else {listRow(old);listRow(selected);}
    listCount();
}
void play(){
    const char *error=launch();
    buttonsFlush();
    if(error){
        uiLibrary();
        message(error,C_BAD);
    } else {
        msgFor=0;
        scr=SC_GAME;
        resumeGame();
    }
}

// ---- Search ----
// 36 characters, then space, delete, clear and go
const char KEYS[]="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
enum {K_SPACE=36,K_DELETE,K_CLEAR,K_GO,KEY_COUNT};
constexpr int KEY_COLS=10, KEY_W=32, KEY_H=36, KEY_Y=72;
constexpr unsigned QUERY_MAX=16;
String query;
int keySel;
void keyDraw(int i){
    static const char *const names[]={"SPC","DEL","CLR","GO"};
    char s[2]={i<K_SPACE?KEYS[i]:' ',0};
    int x=i%KEY_COLS*KEY_W, y=KEY_Y+i/KEY_COLS*KEY_H;
    uint16_t bg=i==keySel?C_SEL:BG;
    lcd.fillRect(x+1,y+1,KEY_W-2,KEY_H-2,bg);
    lcd.drawRect(x+1,y+1,KEY_W-2,KEY_H-2,i==keySel?C_HEAD:C_SEP);
    if(i<K_SPACE) txt(x+11,y+11,s,C_VAL,2,bg);
    else if(i==K_GO) txt(x+5,y+11,"GO",C_OK,2,bg);
    else txt(x+7,y+14,names[i-K_SPACE],C_WARN,1,bg);
}
void queryDraw(){
    char b[24];
    snprintf(b,sizeof(b),"%-18s",(query+"_").c_str());
    txt(14,42,b,C_VAL,2);
}
void searchEnter(){
    scr=SC_SEARCH;
    query=searched;
    keySel=0;
    titleBar("Search games");
    badge();
    queryDraw();
    for(int i=0;i<KEY_COUNT;i++) keyDraw(i);
    hint=padOn() || pcOn()?"D-pad:move  A:type  B:delete  Select:leave"
        :"A/B:move  BOOT:type  hold BOOT:delete, leave";
    footer();
}
void searchRun(const String &text){
    uiBusy("Search games",text.length()?"Searching...":"Reading SD card...");
    bool found=searchGames(text);
    buttonsFlush();
    uiLibrary();
    if(!found && text.length()) message("No game has \""+text+"\" in its name",C_WARN);
}
void searchEvent(BtnEvent e){
    int old=keySel;
    switch(e){
        case EV_UP: case EV_UP_REP: keySel=(keySel+KEY_COUNT-KEY_COLS)%KEY_COUNT; break;
        case EV_DOWN: case EV_DOWN_REP: keySel=(keySel+KEY_COLS)%KEY_COUNT; break;
        case EV_PGUP: case EV_PGUP_REP: keySel=(keySel+KEY_COUNT-1)%KEY_COUNT; break;
        case EV_PGDN: case EV_PGDN_REP: keySel=(keySel+1)%KEY_COUNT; break;
        case EV_MENU: uiLibrary(); return;
        case EV_BACK:
            if(!query.length()){uiLibrary();return;}
            query.remove(query.length()-1);
            queryDraw();
            return;
        case EV_SEL:
            if(keySel==K_GO){query.trim();searchRun(query);return;}
            if(keySel==K_CLEAR) query="";
            else if(keySel==K_DELETE){if(query.length()) query.remove(query.length()-1);}
            else if(query.length()<QUERY_MAX) query+=keySel==K_SPACE?' ':KEYS[keySel];
            queryDraw();
            return;
        default: return;
    }
    keyDraw(old);
    keyDraw(keySel);
}

// ---- Menu ----
enum Item {IT_FIND,IT_ALL,IT_RESUME,IT_EXIT,IT_PADS,IT_PC,IT_SORT,IT_SCAN,IT_FORGET,IT_BACK};
const Item libraryMenu[]={IT_FIND,IT_PADS,IT_PC,IT_SORT,IT_SCAN,IT_FORGET,IT_BACK};
const Item searchedMenu[]={IT_FIND,IT_ALL,IT_PADS,IT_PC,IT_SORT,IT_SCAN,IT_FORGET,IT_BACK};
const Item gameMenu[]={IT_RESUME,IT_PADS,IT_PC,IT_EXIT};
constexpr int MENU_Y=30;
int menuSel;
bool armed;          // the row waits for its second BOOT press
uint32_t armedMs;
bool lost;           // paused because the gamepad went away
const Item *items(){return playing?gameMenu:searched.length()?searchedMenu:libraryMenu;}
int itemCount(){return playing?4:searched.length()?8:7;}
void menuRow(int i){
    String s;
    uint16_t fg=C_VAL;
    switch(items()[i]){
        case IT_FIND: s="Search games"; break;
        case IT_ALL: s="Show all games"; break;
        case IT_RESUME: s="Resume game"; break;
        case IT_EXIT: s="Exit to library"; break;
        case IT_PADS: s=padOn()?"BT gamepads (on)":"BT gamepads"; break;
        case IT_PC: s=String("PC keyboard: ")+(pcOn()?"on":pcStarted()?"waiting":"off"); break;
        case IT_SORT: s=sortedAZ()?"Order: A to Z":"Order: as on SD card"; break;
        case IT_SCAN: s="Rescan SD card"; break;
        case IT_FORGET:
            s="Forget all gamepads";
            if(armed){s="Forget: BOOT again=ERASE";fg=C_BAD;}
            break;
        case IT_BACK: s="Back"; break;
    }
    row(MENU_Y+i*ROW_H,ROW_H-1,s.c_str(),i==menuSel,fg);
}
void menuDraw(){
    scr=SC_MENU;
    armed=false;
    titleBar(playing?"Paused":"Menu");
    badge();
    if(menuSel>=itemCount()) menuSel=0;
    for(int i=0;i<itemCount();i++) menuRow(i);
    hint="A:up  B:down  BOOT:select  hold BOOT:back";
    footer();
}
void menuEnter(){menuSel=0;menuDraw();}
void resume(){
    if(!padOn() && !pcOn()) return; // the hint line says why
    lost=false;
    msgFor=0;
    scr=SC_GAME;
    resumeGame();
}
void menuEvent(BtnEvent e){
    if(armed && e!=EV_SEL){
        armed=false;
        menuRow(menuSel);
        if(e==EV_BACK) return;
    }
    int n=itemCount(), old=menuSel;
    switch(e){
        case EV_UP: case EV_UP_REP: menuSel=(menuSel+n-1)%n; break;
        case EV_DOWN: case EV_DOWN_REP: menuSel=(menuSel+1)%n; break;
        case EV_BACK: case EV_MENU: if(playing) resume(); else uiLibrary(); return;
        case EV_SEL: switch(items()[menuSel]){
            case IT_FIND: searchEnter(); return;
            case IT_ALL: searchRun(""); return;
            case IT_RESUME: resume(); return;
            case IT_EXIT: leaveGame(); uiLibrary(); return;
            case IT_PADS: uiPads(); return;
            case IT_PC:
                startPc();
                menuRow(menuSel);
                message("Run controller.py on the PC",C_OK);
                return;
            case IT_SORT: {
                bool on=!sortedAZ();
                uiBusy("Menu","Sorting games...");
                setSortedAZ(on);
                buttonsFlush();
                uiLibrary();
                if(sortedAZ()!=on) message("Could not sort the games",C_BAD);
                return;
            }
            case IT_SCAN:
                uiBusy("Menu","Reading SD card...");
                scan();
                buttonsFlush();
                uiLibrary();
                return;
            case IT_FORGET:
                if(armed) forgetPads(); // restarts
                armed=true;armedMs=millis();
                menuRow(menuSel);
                return;
            case IT_BACK: uiLibrary(); return;
        }
        default: return;
    }
    menuRow(old);
    menuRow(menuSel);
}

// ---- BT gamepads ----
constexpr int PAD_H=20;
found_pad_t found[GAMEPADS_LISTED];
int foundCount, padSel;
uint32_t foundVersion, connectMs;
bool connecting;
String padStatus;
void padRow(int i){
    const char *s=i<foundCount?found[i].name:i==foundCount?"Scan again":"Back";
    row(MENU_Y+i*PAD_H,PAD_H-2,s,i==padSel,connecting && i==padSel?C_WARN:C_VAL);
}
void padStatusLine(){
    String s=connecting?String("Connecting to ")+found[padSel].name:
        foundCount?"Pick a gamepad to connect it":"Scanning. Put the gamepad in pairing mode";
    if(!connecting && padOn()) s="Connected: "+padName();
    if(s==padStatus) return;
    padStatus=s;
    char b[53];
    snprintf(b,sizeof(b),"%-52.52s",s.c_str());
    txt(4,214,b,connecting?C_WARN:padOn()?C_OK:C_LBL,1);
}
void padsMove(int d){
    int n=foundCount+2, old=padSel;
    padSel=(padSel+d+n)%n;
    padRow(old);
    padRow(padSel);
}
void padsLeave(){
    gamepads_list(false);
    connecting=false;
    menuDraw();
}
void padsEvent(BtnEvent e){
    if(connecting){ // any button cancels
        gamepads_pick(nullptr);
        connecting=false;
        padRow(padSel);
        padStatusLine();
        message("Cancelled",C_WARN,2000);
        return;
    }
    switch(e){
        case EV_UP: case EV_UP_REP: padsMove(-1); break;
        case EV_DOWN: case EV_DOWN_REP: padsMove(1); break;
        case EV_BACK: case EV_MENU: padsLeave(); break;
        case EV_SEL:
            if(padSel<foundCount){
                gamepads_pick(found[padSel].addr);
                connecting=true;connectMs=millis();
                padRow(padSel);
                padStatusLine();
            } else if(padSel==foundCount) uiPads();
            else padsLeave();
            break;
        default: break;
    }
}
void padsTick(){
    if(connecting && millis()-connectMs>CONNECT_MS){
        gamepads_pick(nullptr);
        connecting=false;
        padRow(padSel);
        message("No answer. Is it in pairing mode?",C_BAD);
    }
    uint32_t v=gamepads_version();
    if(v!=foundVersion){
        foundVersion=v;
        int old=foundCount;
        foundCount=gamepads_get(found);
        // New gamepads go above "Scan again". Stay on the same row, but offer the first one.
        if(padSel>=old && (old || padSel)) padSel+=foundCount-old;
        for(int i=0;i<foundCount+2;i++) padRow(i);
        Serial.printf("Gamepads found=%d\n",foundCount);
    }
    padStatusLine();
}
}

void uiLibrary(){
    scr=SC_LIBRARY;
    titleBar(searched.length()?("\""+searched.substring(0,11)+"\"").c_str():"NES games");
    badge();
    listCount();
    if(count) listPage();
    else {
        txt(14,70,problem?problem:"No games",C_WARN,2);
        txt(14,100,"BOOT: read SD card again",C_LBL,2);
    }
    hint=count?"A:up  B:down  hold:fast  BOOT:play  hold BOOT:menu":"BOOT:rescan  hold BOOT:menu";
    footer();
}
void uiPads(){
    scr=SC_PADS;
    connecting=false;
    gamepads_list(true);
    foundVersion=gamepads_version();
    foundCount=padSel=0;
    padStatus="";
    titleBar("BT gamepads");
    badge();
    padRow(0);
    padRow(1);
    hint="A:up  B:down  BOOT:select  hold BOOT:back";
    footer();
    padStatusLine();
}
void uiPadConnected(){
    if(scr==SC_PADS) padsLeave();
    message("Connected: "+padName(),C_OK);
}
void uiPadTouch(){
    if(scr==SC_PADS) padsLeave();
    message("Gamepad is in touch mode. Switch its mode",C_BAD,15000);
}
void uiBusy(const char *t,const char *line1,const char *line2){
    titleBar(t);
    char b[26];
    snprintf(b,sizeof(b),"%.25s",line1);
    txt(14,60,b,C_VAL,2);
    snprintf(b,sizeof(b),"%.25s",line2);
    txt(14,84,b,C_WARN,2);
}
void uiProgress(int percent){
    lcd.drawRect(14,120,292,12,C_LBL);
    lcd.fillRect(16,122,288*percent/100,8,C_HEAD);
}
bool uiActive(){return scr!=SC_GAME;}
bool uiScanning(){return scr==SC_PADS;}

// Held up or down: one game at a time at first, then a screen at a time. Stops at the ends.
constexpr int SLOW_REPEATS=12;
void listScroll(int direction,int repeats){
    int step=repeats>SLOW_REPEATS?ROWS:1;
    if(count) listMove(constrain(selected+direction*step,0,count-1));
}
void uiEvent(BtnEvent e){
    static int repeats=0;
    static bool skip=false;
    if(e==EV_NONE) return;
    bool upDown=e==EV_UP_REP || e==EV_DOWN_REP, page=e==EV_PGUP_REP || e==EV_PGDN_REP;
    repeats=upDown?repeats+1:0;
    // The short menus scroll at half speed and have no pages.
    if(scr==SC_SEARCH && page){skip=!skip;if(skip) return;}
    else if(scr!=SC_LIBRARY && (page || (upDown && repeats%2==0))) return;
    switch(scr){
        case SC_GAME: // board buttons only
            if(e==EV_BACK){leaveGame();uiLibrary();}
            else if(e!=EV_UP_REP && e!=EV_DOWN_REP){lost=false;menuEnter();}
            break;
        case SC_MENU: menuEvent(e); break;
        case SC_PADS: padsEvent(e); break;
        case SC_SEARCH: searchEvent(e); break;
        case SC_LIBRARY: switch(e){
            case EV_UP: listMove(selected-1); break;
            case EV_UP_REP: listScroll(-1,repeats); break;
            case EV_DOWN: listMove(selected+1); break;
            case EV_DOWN_REP: listScroll(1,repeats); break;
            case EV_PGUP: case EV_PGUP_REP: listMove(max(selected-ROWS,0)); break;
            case EV_PGDN: case EV_PGDN_REP: listMove(min(selected+ROWS,count-1)); break;
            case EV_SEL:
                if(count) play();
                else {uiBusy("NES games","Reading SD card...");scan();buttonsFlush();uiLibrary();}
                break;
            default: menuEnter(); break;
        }
    }
}
// Two buttons cannot move up, down, left and right: step through the keys instead.
void uiButton(BtnEvent e){
    if(scr==SC_SEARCH) switch(e){
        case EV_UP: e=EV_PGUP; break;
        case EV_UP_REP: e=EV_PGUP_REP; break;
        case EV_DOWN: e=EV_PGDN; break;
        case EV_DOWN_REP: e=EV_PGDN_REP; break;
        default: break;
    }
    uiEvent(e);
}
void uiTick(){
    static bool wasPad,wasPc;
    bool pad=padOn(), pc=pcOn();
    if(scr==SC_GAME){
        if(!pad && !pc){lost=true;menuEnter();}
    } else {
        if(pad!=wasPad || pc!=wasPc){
            badge();
            if(scr==SC_MENU) for(int i=0;i<itemCount();i++) menuRow(i);
            footer();
        }
        if(msgFor && millis()-msgMs>=msgFor){msgFor=0;footer();}
        if(armed && millis()-armedMs>CONFIRM_MS){armed=false;if(scr==SC_MENU) menuRow(menuSel);}
        if(scr==SC_PADS) padsTick();
        if(playing && lost && (pad || pc) && !connecting){
            if(scr==SC_PADS) gamepads_list(false);
            resume();
        }
    }
    wasPad=pad;wasPc=pc;
}
