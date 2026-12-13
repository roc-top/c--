int pick(int n) {
    switch (n) {
        case 0: return 11;
        case 1: case 2: return 22;
        case 3: case 4: case 5: return 33;
        default: return 44;
    }
}
int main(void) {
    int s = 0;
    for (int i = 0; i < 8; i++) {
        s = s + pick(i);
    }
    return s % 256;
}
