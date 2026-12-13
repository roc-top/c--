typedef struct { int value; int step; } Counter;
void Counter_init(Counter* c, int v, int s) { c->value = v; c->step = s; }
int Counter_tick(Counter* c) { c->value += c->step; return c->value; }
int Counter_peek(Counter* c) { return c->value; }

int main(void) {
    Counter a; Counter b;
    Counter_init(&a, 0, 2);
    Counter_init(&b, 100, -3);
    int s = 0;
    for (int i = 0; i < 30; i++) {
        s = s + Counter_tick(&a);
        s = s + Counter_tick(&b);
        if (i % 5 == 0) { s = s + Counter_peek(&a) - Counter_peek(&b); }
    }
    return s % 256;
}
