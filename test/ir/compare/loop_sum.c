int sum(int n) {
    int s = 0;
    for (int i = 0; i < n; i++) {
        s = s + i;
    }
    return s;
}
int main(void) {
    int total = 0;
    for (int k = 0; k < 100; k++) {
        total = total + sum(k);
    }
    return total % 251;
}
