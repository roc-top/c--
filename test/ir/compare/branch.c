int classify(int x) {
    if (x < 0) {
        return -1;
    }
    else if (x == 0) {
        return 0;
    }
    else {
        return 1;
    }
}
int main(void) {
    int s = 0;
    for (int i = -50; i <= 50; i++) {
        s = s + classify(i);
    }
    return s == 0 ? 0 : 1;
}
