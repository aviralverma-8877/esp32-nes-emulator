#include "ui.h"
#include "app.h"
#include "display.h"
#include "gamepads.h"

namespace {
constexpr uint16_t BG=0x0000, C_HEAD=0x07FF, C_LBL=0x8410, C_VAL=0xFFFF, C_OK=0x07E0,
    C_WARN=0xFFE0, C_BAD=0xF800, C_SEP=0x2124, C_SEL=0x0013;
constexpr int W=320;
constexpr uint32_t CONFIRM_MS=5000, CONNECT_MS=25000;

enum Screen {SC_LIBRARY,SC_MENU,SC_PADS,SC_GAME} scr=SC_LIBRARY;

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
constexpr int LIST_Y=28, ROW_H=22, ROWS=9;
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

// ---- Menu ----
enum Item {IT_RESUME,IT_EXIT,IT_PADS,IT_PC,IT_SCAN,IT_FORGET,IT_BACK};
const Item libraryMenu[]={IT_PADS,IT_PC,IT_SCAN,IT_FORGET,IT_BACK};
const Item gameMenu[]={IT_RESUME,IT_PADS,IT_PC,IT_EXIT};
constexpr int MENU_Y=30;
int menuSel;
bool armed;          // the row waits for its second BOOT press
uint32_t armedMs;
bool lost;           // paused because the gamepad went away
const Item *items(){return playing?gameMenu:libraryMenu;}
int itemCount(){return playing?4:5;}
void menuRow(int i){
    String s;
    uint16_t fg=C_VAL;
    switch(items()[i]){
        case IT_RESUME: s="Resume game"; break;
        case IT_EXIT: s="Exit to library"; break;
        case IT_PADS: s=padOn()?"BT gamepads (on)":"BT gamepads"; break;
        case IT_PC: s=String("PC keyboard: ")+(pcOn()?"on":pcStarted()?"waiting":"off"); break;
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
            case IT_RESUME: resume(); return;
            case IT_EXIT: leaveGame(); uiLibrary(); return;
            case IT_PADS: uiPads(); return;
            case IT_PC:
                startPc();
                menuRow(menuSel);
                message("Run controller.py on the PC",C_OK);
                return;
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
    titleBar("NES games");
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

void uiEvent(BtnEvent e){
    if(e==EV_NONE) return;
    switch(scr){
        case SC_GAME: // board buttons only
            if(e==EV_BACK){leaveGame();uiLibrary();}
            else if(e!=EV_UP_REP && e!=EV_DOWN_REP){lost=false;menuEnter();}
            break;
        case SC_MENU: menuEvent(e); break;
        case SC_PADS: padsEvent(e); break;
        case SC_LIBRARY: switch(e){
            case EV_UP: case EV_UP_REP: listMove(selected-1); break;
            case EV_DOWN: case EV_DOWN_REP: listMove(selected+1); break;
            case EV_PGUP: listMove(max(selected-ROWS,0)); break;
            case EV_PGDN: listMove(min(selected+ROWS,count-1)); break;
            case EV_SEL:
                if(count) play();
                else {uiBusy("NES games","Reading SD card...");scan();buttonsFlush();uiLibrary();}
                break;
            default: menuEnter(); break;
        }
    }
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
