int depth(int n) {
    if (n <= 0) { return 0; }
    return 1 + depth(n - 1);
}
int ack(int m, int n) {
    if (m == 0) { return n + 1; }
    if (n == 0) { return ack(m - 1, 1); }
    return ack(m - 1, ack(m, n - 1));
}
int main(void) {
    int s = depth(500);
    for (int i = 0; i < 5; i++) {
        s = s + ack(2, i);
    }
    return s % 256;
}
