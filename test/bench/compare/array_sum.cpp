#include <cstdint>
#include <cstdio>

volatile int N = 4096;
volatile int ROUNDS = 20000;
int data[4096];

int arraySum(int n) {
    int s = 0;
    for (int i = 0; i < n; i++) {
        s = s + data[i];
    }
    return s;
}

int main() {
    for (int i = 0; i < N; i++) {
        data[i] = i;
    }
    int total = 0;
    for (int r = 0; r < ROUNDS; r++) {
        data[r & 4095] = r;
        total = total + arraySum(N);
    }
    std::printf("array_sum %d\n", total);
    return 0;
}
