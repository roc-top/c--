int table[16] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3};
int weights[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
int main(void) {
    int s = 0;
    for (int i = 0; i < 16; i++) {
        s = s + table[i] * weights[i];
    }
    return s % 256;
}
