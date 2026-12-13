int counter = 3;
int step = 7;
int bump(void) {
    counter = counter + step;
    return counter;
}
int main(void) {
    for (int i = 0; i < 10; i++) {
        bump();
    }
    return counter % 256;
}
