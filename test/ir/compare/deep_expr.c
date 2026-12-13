int f(int x) { return x + 1; }
int main(void) {
    int a = 1;
    int b = 2;
    int c = 3;
    int d = 4;
    int e = 5;
    int r = ((a + b) * (c - d) + (e * a - b * c) * (d + e * a) - f(a + b + c)) *
            ((a ^ b) | (c & d)) + ((e << 2) - (a >> 1)) * f(f(f(a)));
    return r % 256;
}
