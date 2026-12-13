int main(void) {
    signed char a = 120;
    signed char b = 20;
    short c = (short)(a + b);
    int d = c * 100;
    long long e = d;
    e = e * 100000;
    unsigned char u = 250;
    u = (unsigned char)(u + 10);
    short back = (short)e;
    signed char narrow = (signed char)back;
    return (int)((e % 251) + u + narrow + 256) % 256;
}
