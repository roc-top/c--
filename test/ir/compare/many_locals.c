int main(void) {
    int a = 1;
    int b = 2;
    int c = 3;
    int d = 4;
    int e = 5;
    int f = 6;
    int g = 7;
    int h = 8;
    int i = 9;
    int j = 10;
    int k = 11;
    int l = 12;
    for (int n = 0; n < 20; n++) {
        a = a + b;
        b = b + c;
        c = c + d;
        d = d + e;
        e = e + f;
        f = f + g;
        g = g + h;
        h = h + i;
        i = i + j;
        j = j + k;
        k = k + l;
        l = l + 1;
        a = a ^ (b & 7);
        b = b ^ (c & 7);
        c = c ^ (d & 7);
    }
    return (a + b + c + d + e + f + g + h + i + j + k + l) % 256;
}
