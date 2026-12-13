double poly(double x) {
    return ((x * x + 1.5) * x - 2.25) / 0.5;
}
int main(void) {
    double acc = 0.0;
    for (int i = 1; i <= 20; i++) {
        acc = acc + poly((double)i);
    }
    return ((int)acc) % 256;
}
