#include <stdint.h>
#include <stdio.h>
#include <assert.h>
uint16_t *start_nes(const void *,size_t);
void run_frame(uint8_t,_Bool);
static int rows,color;
void output_row(int y,uint8_t *p){
    assert(y==rows%240);
    rows++;color=p[128]&63;
}
int main(void){
    static uint8_t data[24592];
    FILE *f=fopen("dist/ButtonTest.nes","rb");
    assert(f && fread(data,1,sizeof(data),f)==sizeof(data));
    assert(start_nes(data,sizeof(data)));
    for(int i=0;i<60;i++){
        run_frame((i/10)%2,i%3==0);
        if(i%10==9){printf("%d %d\n",rows,color);assert(color==((i/10)%2?22:33));}
    }
    assert(rows==19*240);
}
