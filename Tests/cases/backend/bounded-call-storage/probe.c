#include <stdbool.h>
#include <stdint.h>
typedef struct { uint8_t r, g, b, a; } Color;
typedef struct { int64_t a, b, c, d; } Large;
bool color(Color value) {
    static uintptr_t first;
    volatile unsigned char marker = 0;
    uintptr_t current = (uintptr_t)&marker;
    if (!first) first = current;
    uintptr_t distance = first > current ? first - current : current - first;
    return distance < 4096 && value.r == 1 && value.g == 2 && value.b == 3 && value.a == 4;
}
Large large(int64_t value) { return (Large){ value, 2, 3, 4 }; }
bool consume(Large value) { return value.b == 2 && value.c == 3 && value.d == 4; }
