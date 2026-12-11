#include <stdbool.h>
#include <stdint.h>
bool stack_bounded(void) {
    volatile unsigned char marker = 0;
    static uintptr_t first;
    uintptr_t current = (uintptr_t)&marker;
    if (!first) first = current;
    uintptr_t distance = current > first ? current - first : first - current;
    return distance < 4096;
}
