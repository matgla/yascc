/* 64-bit switches dispatched by their low word (source/frontend/gen/stmt/switch.c): values whose high word is no extension of the
 * low one, cases at the ends of the 32-bit ranges, an operand read once, 40-bit bit-fields. */
#include <stdio.h>
typedef unsigned long long U; typedef long long L;
static volatile L vl; static int reads; L *rd(void){static L t; reads++; t=vl; return &t;}
__attribute__((noinline)) int a(U x){switch(x){case 0xfffffffbu:return 1;case 0xfffffffcu:return 2;case 0xfffffffdu:return 3;case 0xfffffffeu:return 4;case 0xffffffffu:puts("top");return 5;}return 9;}
__attribute__((noinline)) int b(L x){switch(x){case -2147483648LL:return 1;case -2147483647:puts("min");return 2;case -2147483646:return 3;case -2147483645:return 4;}return 9;}
__attribute__((noinline)) int c(L x){switch(x){case 2147483647:return 1;case 2147483646:return 2;case 2147483645:puts("max");return 3;case 2147483644:return 4;}return 9;}
__attribute__((noinline)) int d(L x){switch(x){case 2147483647:return 1;case 2147483646:return 2;case 2147483645:return 3;case 2147483648LL:puts("2^31");return 4;}return 9;}
__attribute__((noinline)) int e(void){switch(*rd()){case -2:puts("-2");return 1;case -1:return 2;case 0:return 3;case 1 ... 3:puts("r");return 4;case 4:return 5;}return 9;}
struct B{L f:40;U g:40;}; 
__attribute__((noinline)) int f(struct B*p){int r=0;switch(p->f){case -1:puts("bf");r=1;break;case 0:r=2;break;case 1:r=3;break;case 2:r=4;break;}switch(p->g){case 0:puts("bg");r+=10;break;case 1:r+=20;break;case 2:r+=30;break;case 3:r+=40;break;}return r;}
int main(void){
 static const L v[]={0,1,2,3,4,5,-1,-2,-3,0xfffffffaLL,0xfffffffbLL,0xfffffffcLL,0xfffffffeLL,0xffffffffLL,0x100000000LL,0x100000001LL,-4294967296LL,-4294967295LL,-2147483648LL,-2147483647LL,-2147483645LL,-2147483649LL,2147483647,2147483648LL,2147483645,0x1fffffffbLL,(L)1<<63};
 for(unsigned i=0;i<sizeof v/sizeof*v;i++){vl=v[i];struct B t={v[i],v[i]};int q=e();printf("%u: %d %d %d %d %d %d\n",i,a(v[i]),b(v[i]),c(v[i]),d(v[i]),q,f(&t));}
 printf("reads %d\n",reads);return 0;}
