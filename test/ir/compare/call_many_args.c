int mix8(int a, int b, int c, int d, int e, int f, int g, int h) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8;
}
int main(void) {
    int s = 0;
    for (int i = 0; i < 32; i++) {
        s = s + mix8(i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7);
    }
    return s % 256;
}
