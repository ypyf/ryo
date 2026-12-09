#include <raylib.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

typedef void (*RyoLog)(int, const char *, size_t);
static RyoLog sink;

static void log_bridge(int level, const char *format, va_list args) {
    char text[1024];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(text, sizeof text, format, copy);
    va_end(copy);
    if (n < 0 || !sink) return;
    size_t length = (size_t)n < sizeof text ? (size_t)n : sizeof text - 1;
    sink(level, text, length);
}

void ryo_raylib_set_log(RyoLog callback) {
    sink = callback;
    SetTraceLogCallback(callback ? log_bridge : NULL);
}
