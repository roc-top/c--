int hot(int x) { return x > 10; }
int cold(int x) { return x < -10; }
int main(void) {
    int s = 0;
    for (int i = -30; i < 30; i++) {
        int a = hot(i);
        int b = cold(i);
        int c = a || b;
        int d = !a && !b;
        if (c) { s = s + 1; }
        if (d) { s = s - 1; }
        if (a == b) { s = s + 2; }
    }
    return (s + 1000) % 256;
}
