int scale(int x) { return x * 3 + 1; }
int shiftDown(int x) { return x / 2; }
int combine(int a, int b) { return scale(a) - shiftDown(b); }
int main(void) {
    int acc = 5;
    for (int i = 0; i < 50; i++) {
        acc = combine(acc, i) + shiftDown(scale(acc));
    }
    return acc % 256;
}
