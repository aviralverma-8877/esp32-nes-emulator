#include "gamepads.h"
#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <nvs.h>
#include <uni.h>
#include <btstack.h>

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
static void (*forward)(uni_hid_device_t *,uni_controller_t *);
static btstack_timer_source_t give_up;

// Bluetooth task. A touch-screen mode has a digitizer collection but no gamepad or joystick.
static bool touch_only(const uni_hid_device_t *d){
    if(!d->report_parser.parse_usage) return false; // the parser does not use the descriptor
    const uint8_t *p=d->hid_descriptor;
    int left=d->hid_descriptor_len;
    uint32_t page=0,usage=0;
    bool touch=false;
    hid_descriptor_item_t item;
    while(left>0 && btstack_hid_parse_descriptor_item(&item,p,left)){
        if(item.item_type==1 && item.item_tag==0) page=item.item_value&0xffff;
        else if(item.item_type==2 && item.item_tag==0)
            usage=item.data_size>2?(uint32_t)item.item_value:page<<16|(item.item_value&0xffff);
        else if(item.item_type==0){
            if(item.item_tag==10 && item.item_value==1){ // application collection
                if(usage==0x10004 || usage==0x10005) return false; // joystick, gamepad
                if(usage>>16==0x0d) touch=true;
            }
            usage=0;
        }
        p+=item.item_size;left-=item.item_size;
    }
    return touch;
}
static void controller_data(uni_hid_device_t *d,uni_controller_t *ctl){
    if(ctl->klass==UNI_CONTROLLER_CLASS_GAMEPAD && touch_only(d)){
        memset(ctl,0,sizeof(*ctl)); // coordinates, not sticks
        ctl->klass=UNI_CONTROLLER_CLASS_NONE; // main.cpp tells the user
    }
    forward(d,ctl);
}
static void connect_timeout(btstack_timer_source_t *t){
    gap_connect_cancel(); // does nothing unless still connecting
    if(uni_bt_enable_new_connections_is_enabled()) gap_start_scan();
}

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
    if(accept){ // Bluepad32 deletes the device after 20 s, but leaves BLE connecting
        btstack_run_loop_remove_timer(&give_up);
        btstack_run_loop_set_timer_handler(&give_up,connect_timeout);
        btstack_run_loop_set_timer(&give_up,21000);
        btstack_run_loop_add_timer(&give_up);
    }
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
    forward=platform->on_controller_data;
    platform->on_controller_data=controller_data;
    gap_set_link_supervision_timeout(3200); // 2 s instead of 20 s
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

// ---- Diagnosis: prints what a gamepad really sends (serial command G) ----
#define RAW_MAX 48
typedef struct { uint8_t slot, len, data[RAW_MAX]; } raw_t;
static bool raw_on;
static raw_t raw_queue[16];
static unsigned raw_head, raw_tail, raw_total;
static raw_t raw_last[CONFIG_BLUEPAD32_MAX_DEVICES];
static report_parse_input_report_fn_t raw_next[CONFIG_BLUEPAD32_MAX_DEVICES];

// Bluetooth task. Runs before the normal parser and passes the report on.
static void raw_capture(uni_hid_device_t *d,const uint8_t *report,uint16_t len){
    int slot=uni_hid_device_get_idx_for_instance(d);
    if(slot<0 || slot>=CONFIG_BLUEPAD32_MAX_DEVICES) return;
    if(raw_on){
        raw_t r={.slot=slot,.len=len<RAW_MAX?len:RAW_MAX};
        memcpy(r.data,report,r.len);
        portENTER_CRITICAL(&lock);
        raw_total++;
        if(memcmp(&r,&raw_last[slot],sizeof(r))){
            raw_last[slot]=r;
            if(raw_head-raw_tail<16) raw_queue[raw_head++%16]=r;
        }
        portEXIT_CRITICAL(&lock);
    }
    if(raw_next[slot]) raw_next[slot](d,report,len);
}
static void print_hex(const uint8_t *p,int n){
    for(int i=0;i<n;i++) printf("%02x%s",p[i],i%32==31&&i+1<n?"\n  ":" ");
    printf("\n");
}
static void raw_describe(int slot,const uni_hid_device_t *d){
    printf("RAW pad %d '%s' vid=%04x pid=%04x cod=%06x type=%d class=%d ble=%d\n",slot,d->name,
        d->vendor_id,d->product_id,(unsigned)d->cod,d->controller_type,d->controller.klass,d->hids_cid!=0);
    printf("RAW descriptor %d bytes\n  ",d->hid_descriptor_len);
    print_hex(d->hid_descriptor,d->hid_descriptor_len);
}
void gamepads_raw_toggle(void){
    raw_on=!raw_on;
    printf("RAW %s\n",raw_on?"on":"off");
    if(raw_on) for(int i=0;i<CONFIG_BLUEPAD32_MAX_DEVICES;i++){
        uni_hid_device_t *d=uni_hid_device_get_instance_for_idx(i);
        if(d && d->report_parser.parse_input_report==raw_capture) raw_describe(i,d);
    }
}
void gamepads_raw_poll(void){
    if(!raw_on) return;
    for(int i=0;i<CONFIG_BLUEPAD32_MAX_DEVICES;i++){
        uni_hid_device_t *d=uni_hid_device_get_instance_for_idx(i);
        if(!d || !d->conn.connected || !d->report_parser.init_report
            || (d->hids_cid && !d->hid_descriptor_len) // BLE: stored with the first report
            || d->report_parser.parse_input_report==raw_capture) continue;
        raw_next[i]=d->report_parser.parse_input_report;
        d->report_parser.parse_input_report=raw_capture;
        raw_describe(i,d);
    }
    raw_t r;
    portENTER_CRITICAL(&lock);
    bool have=raw_head!=raw_tail;
    if(have) r=raw_queue[raw_tail++%16];
    unsigned total=raw_total;
    portEXIT_CRITICAL(&lock);
    if(have){printf("RAW %d #%u len=%d: ",r.slot,total,r.len);print_hex(r.data,r.len);}
}
