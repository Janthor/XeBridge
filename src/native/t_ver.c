#include <stdio.h>
#include <stdint.h>
typedef struct { uint16_t major, minor, patch, reserved; } ver;
int xessGetVersion(ver *v);
int main(){ ver v={0}; int r=xessGetVersion(&v); printf("r=%d version %u.%u.%u\n",r,v.major,v.minor,v.patch); return 0; }
