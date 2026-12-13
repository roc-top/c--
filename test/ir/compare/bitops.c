unsigned int rotr(unsigned int x, int n) {
    unsigned int mask = 31;
    unsigned int s = (unsigned int)n & mask;
    unsigned int hi = x >> s;
    unsigned int lo = x << (32 - s);
    if (s == 0) {
        return x;
    }
    return hi | lo;
}
int main(void) {
    unsigned int v = 305419896;
    for (int i = 0; i < 10; i++) {
        v = rotr(v, i);
    }
    return (int)(v % 256);
}
