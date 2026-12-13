typedef struct { int x; int y; int z; } Vec;

void Vec_init(Vec* v, int a, int b, int c) { v->x = a; v->y = b; v->z = c; }
int Vec_dot(Vec* v, Vec* o) { return v->x * o->x + v->y * o->y + v->z * o->z; }
void Vec_add(Vec* v, Vec* o) { v->x += o->x; v->y += o->y; v->z += o->z; }
int Vec_norm1(Vec* v) { return v->x + v->y + v->z; }

int main(void) {
    Vec a; Vec b;
    Vec_init(&a, 1, 2, 3);
    Vec_init(&b, 4, 5, 6);
    for (int i = 0; i < 10; i++) {
        Vec_add(&a, &b);
        Vec_add(&b, &a);
    }
    return (Vec_dot(&a, &b) + Vec_norm1(&a) - Vec_norm1(&b)) % 256;
}
