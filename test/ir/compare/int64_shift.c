int main(void) {
    long long acc = 1;
    unsigned long long mask = 0;
    for (int i = 0; i < 40; i++) {
        acc = acc << 3;
        acc = acc ^ (long long)i;
        acc = acc >> 2;
        mask = mask | ((unsigned long long)1 << (i % 64));
    }
    return (int)((acc % 251) + (long long)(mask % 251)) % 256;
}
