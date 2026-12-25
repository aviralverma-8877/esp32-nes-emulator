#include <btstack.h>
#include <ble/att_db_util.h>
#include <stdio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>

// Written by the BTstack task on core 0 and read by the loop on core 1.
static portMUX_TYPE lock=portMUX_INITIALIZER_UNLOCKED;
static uint32_t last_report;
static int buttons=-1;
static uint16_t report_handle;
static const uint8_t service[]={0xd3,0x61,0x61,0xa0,0x17,0xe8,0x45,0x7a,0x94,0xd2,0xb6,0x01,0xee,0xc1,0x1a,0x40};
static const uint8_t report[]={0xd3,0x61,0x61,0xa1,0x17,0xe8,0x45,0x7a,0x94,0xd2,0xb6,0x01,0xee,0xc1,0x1a,0x40};
static uint8_t adv[]={2,1,6,8,9,'N','E','S','-','P','A','D',17,7,
    0x40,0x1a,0xc1,0xee,0x01,0xb6,0xd2,0x94,0x7a,0x45,0xe8,0x17,0xa0,0x61,0x61,0xd3};

// Low byte: NES buttons. Bits 8 and 9: turbo A and turbo B.
void pc_input(uint16_t value){
    portENTER_CRITICAL(&lock);
    last_report=(uint32_t)(esp_timer_get_time()/1000);
    buttons=value;
    portEXIT_CRITICAL(&lock);
}
static int receive(hci_con_handle_t conn,uint16_t handle,uint16_t mode,uint16_t offset,uint8_t *buf,uint16_t len){
    if(handle==report_handle && (len==1 || len==2) && !offset && mode==ATT_TRANSACTION_MODE_NONE)
        pc_input(buf[0]|(len==2?buf[1]<<8:0));
    return 0;
}
static void setup_channel(void *arg){
    static bool started;
    if(started) return;
    started=true;
    att_db_util_init();
    att_db_util_add_service_uuid16(0x1800);
    att_db_util_add_characteristic_uuid16(0x2a00,ATT_PROPERTY_READ,0,0,(uint8_t*)"NES-PAD",7);
    att_db_util_add_service_uuid128(service);
    report_handle=att_db_util_add_characteristic_uuid128(report,
        ATT_PROPERTY_WRITE_WITHOUT_RESPONSE|ATT_PROPERTY_WRITE|ATT_PROPERTY_DYNAMIC,0,0,NULL,0);
    att_server_init(att_db_util_get_address(),NULL,receive);
    bd_addr_t empty={0};
    gap_advertisements_set_params(0x50,0x60,0,0,empty,7,0);
    gap_advertisements_set_data(sizeof(adv),adv);
    gap_advertisements_enable(1);
    printf("NES-PAD BLE ready %u\n",report_handle);
}
void pc_setup(void){
    static btstack_context_callback_registration_t reg;
    reg.callback=setup_channel;
    btstack_run_loop_execute_on_main_thread(&reg);
}
int pc_read(void){
    portENTER_CRITICAL(&lock);
    uint32_t age=(uint32_t)(esp_timer_get_time()/1000)-last_report;
    if(age>2200) buttons=-1;
    int value=buttons;
    portEXIT_CRITICAL(&lock);
    return value>=0 && age>350 ? 0 : value;
}
