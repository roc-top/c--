typedef struct { int lo; int hi; } Box;
void Box_init(Box* b, int a, int c) { b->lo = a; b->hi = c; }
void Box_widen(Box* b, int d) { b->lo -= d; b->hi += d; }
int Box_span(Box* b) { return b->hi - b->lo; }

int main(void) {
    Box b;
    Box_init(&b, 10, 20);
    int s = 0;
    for (int i = 0; i < 25; i++) {
        Box_widen(&b, i % 4);
        s = s + Box_span(&b);
    }
    return s % 256;
}
