int main(void) {
    int a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int s = 0;
    for (int i = 0; i < 8; i++) {
        s = s + a[i];
    }
    a[0] = 100;
    a[7] = 200;
    return s - 300;
}
