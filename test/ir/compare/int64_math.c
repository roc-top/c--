long long mix(long long a, long long b) {
    long long h = a * 1000003;
    h = h ^ (b << 13);
    h = h + (b >> 7);
    return h;
}
int main(void) {
    long long acc = 1;
    for (int i = 1; i <= 100; i++) {
        acc = mix(acc, (long long)i);
    }
    return (int)(acc % 251);
}
