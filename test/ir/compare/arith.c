int main(void) {
    int a = 7;
    int b = 3;
    int c = a + b * 2 - 1;
    c = c / b;
    c = c % 2;
    c = c << 2;
    c = c >> 1;
    c = c & 255;
    c = c | 1;
    c = c ^ 3;
    long long d = c;
    d = d * 2;
    return c;
}
