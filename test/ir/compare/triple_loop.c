int main(void) {
    int s = 0;
    for (int i = 0; i < 12; i++) {
        for (int j = 0; j < 12; j++) {
            for (int k = 0; k < 12; k++) {
                if ((i + j + k) % 3 == 0) { s = s + i * j - k; }
                else { s = s + 1; }
            }
        }
    }
    return (s % 256 + 256) % 256;
}
