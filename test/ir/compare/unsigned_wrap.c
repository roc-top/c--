int main(void) {
    unsigned acc = 4000000000u;
    for (unsigned i = 0; i < 40; i++) {
        acc = acc + 123456789u;
        acc = acc * 3u;
        acc = acc - 7u;
        acc = acc ^ 0xDEADBEEFu;
    }
    return (int)(acc % 256);
}
