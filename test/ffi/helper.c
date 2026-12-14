#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <stddef.h>

int ffi_abs(int x) { return x < 0 ? -x : x; }
void* ffi_new(void) { return malloc(16); }
void ffi_drop(void* p) { free(p); }
void* ffi_null(void) { return NULL; }
float ffi_float(float a, float b) { return a + b; }
double ffi_mixed(int a, double b, int c, float d) { return a+b+c+d; }
int64_t ffi_many(int64_t a,int64_t b,int64_t c,int64_t d,int64_t e,int64_t f,int64_t g,int64_t h) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h;
}
double ffi_floats(double a,double b,double c,double d,double e,double f,double g,double h,double i,double j) {
    return a+2*b+3*c+4*d+5*e+6*f+7*g+8*h+9*i+10*j;
}
int ffi_bytes(unsigned char* p, uint64_t n) {
    if (!n) return p == NULL ? 7 : -1;
    if (n < 4 || p[0] != 0 || p[1] != 255 || p[2] != 128) return -1;
    p[0] = 255; p[1] = 0; p[2] = 128; p[3] = 'X';
    errno = EINVAL;
    return -1;
}
int ffi_fail(int code) { errno=code;return -1; }
int ffi_duplicate(unsigned char* a,unsigned char* b) { (void)a; (void)b; abort(); }
int ffi_increment(unsigned char* p) {
    unsigned char value=*p;
    struct timespec pause={0,1000000};nanosleep(&pause,NULL);
    *p=value+1;return 0;
}
int8_t ffi_i8(int8_t x) { return x; }
uint8_t ffi_u8(uint8_t x) { return x; }
int16_t ffi_i16(int16_t x) { return x; }
_Bool ffi_bool(_Bool b) { return !b; }

int ffi_stack(int input) {
    volatile unsigned char buffer[65536];
    for (size_t i=0;i<sizeof buffer;i++) buffer[i]=(unsigned char)(input+i);
    return buffer[0]+buffer[65535];
}
