int main(void) {
    int s = 0;
    for (int i = 0; i < 64; i++) {
        for (int j = 0; j < 64; j++) {
            if (((i * j) & 3) == 0) {
                s = s + i;
            }
            else {
                s = s - j;
            }
        }
    }
    return s % 256;
}
