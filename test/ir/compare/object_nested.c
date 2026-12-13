typedef struct { int v; } Inner;
int Inner_twice(Inner* i) { return i->v * 2; }

typedef struct { int base; } Outer;
int Outer_apply(Outer* o, int k) { return o->base * k + 1; }
int Outer_chain(Outer* o, int k) { return Outer_apply(o, Outer_apply(o, k)); }

int main(void) {
    Inner i; i.v = 9;
    Outer o; o.base = 3;
    int s = 0;
    for (int n = 0; n < 20; n++) {
        s = s + Inner_twice(&i) + Outer_chain(&o, n);
    }
    return s % 256;
}
