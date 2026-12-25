#include "gamepads.h"
#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <nvs.h>
#include <uni.h>

#define REMEMBERED 4

// The hook runs in the Bluetooth task on core 0, everything else in the loop on core 1.
static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static found_pad_t found[GAMEPADS_LISTED];
static int count;
static uint32_t version;
static bool listing, picking;
static uint8_t wanted[6];
static uint8_t known[REMEMBERED][6]; // most recent first, zero if unused
static uni_error_t (*original)(bd_addr_t,const char *,uint16_t,uint8_t);

static int known_index(const uint8_t *addr){
    for(int i=0;i<REMEMBERED;i++) if(!memcmp(known[i],addr,6)) return i;
    return -1;
}
static uni_error_t discovered(bd_addr_t addr,const char *name,uint16_t cod,uint8_t rssi){
    if(original && original(addr,name,cod,rssi)!=UNI_ERROR_SUCCESS) return UNI_ERROR_IGNORE_DEVICE;
    // Plain keyboards and mice are no use here. Combined devices may be gamepads.
    if((cod&UNI_BT_COD_MINOR_KEYBOARD_AND_MICE) && !(cod&UNI_BT_COD_MINOR_REMOTE_CONTROL))
        return UNI_ERROR_IGNORE_DEVICE;
    char text[sizeof(found[0].name)];
    bool named=name && *name;
    if(named){
        strlcpy(text,name,sizeof(text));
        for(char *c=text;*c;c++) if(*c<32 || *c>126) *c='?';
    } else snprintf(text,sizeof(text),"%02X:%02X:%02X:%02X:%02X:%02X",addr[0],addr[1],addr[2],addr[3],addr[4],addr[5]);

    portENTER_CRITICAL(&lock);
    bool accept=picking?!memcmp(wanted,addr,6):known_index(addr)>=0;
    if(listing && !accept){
        int i=0;
        while(i<count && memcmp(found[i].addr,addr,6)) i++;
        if(i<GAMEPADS_LISTED && (i==count || (named && strcmp(found[i].name,text)))){
            memcpy(found[i].addr,addr,6);
            memcpy(found[i].name,text,sizeof(text));
            if(i==count) count++;
            version++;
        }
    }
    portEXIT_CRITICAL(&lock);
    return accept?UNI_ERROR_SUCCESS:UNI_ERROR_IGNORE_DEVICE;
}

static void save(void){
    nvs_handle_t nvs;
    if(nvs_open("gamepads",NVS_READWRITE,&nvs)!=ESP_OK) return;
    if(nvs_set_blob(nvs,"known",known,sizeof(known))==ESP_OK) nvs_commit(nvs);
    nvs_close(nvs);
}
void gamepads_begin(void){
    nvs_handle_t nvs;
    size_t size=sizeof(known);
    if(nvs_open("gamepads",NVS_READONLY,&nvs)==ESP_OK){
        if(nvs_get_blob(nvs,"known",known,&size)!=ESP_OK || size!=sizeof(known)) memset(known,0,sizeof(known));
        nvs_close(nvs);
    }
    struct uni_platform *platform=uni_get_platform();
    original=platform->on_device_discovered;
    platform->on_device_discovered=discovered;
}
void gamepads_list(bool enabled){
    portENTER_CRITICAL(&lock);
    listing=enabled;
    picking=false;
    count=0;
    version++;
    portEXIT_CRITICAL(&lock);
}
uint32_t gamepads_version(void){
    portENTER_CRITICAL(&lock);
    uint32_t v=version;
    portEXIT_CRITICAL(&lock);
    return v;
}
int gamepads_get(found_pad_t *out){
    portENTER_CRITICAL(&lock);
    int n=count;
    memcpy(out,found,n*sizeof(*out));
    portEXIT_CRITICAL(&lock);
    return n;
}
void gamepads_pick(const uint8_t *addr){
    portENTER_CRITICAL(&lock);
    picking=addr!=NULL;
    if(addr) memcpy(wanted,addr,6);
    portEXIT_CRITICAL(&lock);
}
bool gamepads_picked(const uint8_t *addr){
    portENTER_CRITICAL(&lock);
    bool yes=picking && !memcmp(wanted,addr,6);
    portEXIT_CRITICAL(&lock);
    return yes;
}
void gamepads_remember(const uint8_t *addr){
    static const uint8_t none[6];
    if(!memcmp(addr,none,6)) return;
    portENTER_CRITICAL(&lock);
    int i=known_index(addr);
    if(i!=0){
        if(i<0) i=REMEMBERED-1; // drops the oldest
        memmove(known[1],known[0],i*6);
        memcpy(known[0],addr,6);
    }
    portEXIT_CRITICAL(&lock);
    if(i!=0) save(); // flash is only written when the order changes
}
void gamepads_forget(void){
    portENTER_CRITICAL(&lock);
    memset(known,0,sizeof(known));
    portEXIT_CRITICAL(&lock);
    save();
}
