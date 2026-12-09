#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

typedef void (*Log)(int, const char *, size_t);
static void forward_log(Log callback, const char *format, va_list args) {
    char buffer[1024];
    va_list copy;
    va_copy(copy, args);
    int n = vsnprintf(buffer, sizeof buffer, format, copy);
    va_end(copy);
    if (n < 0) return;
    size_t length = (size_t)n < sizeof buffer ? (size_t)n : sizeof buffer - 1;
    callback(3, buffer, length);
}
void emit_log(Log callback, const char *format, ...) {
    va_list args;
    va_start(args, format);
    forward_log(callback, format, args);
    va_end(args);
}

struct Flags { unsigned enabled : 1; unsigned mode : 3; };
const struct Flags *make_flags(void) {
    static const struct Flags flags = {1, 5};
    return &flags;
}
unsigned flags_mode(const struct Flags *value) { return value->mode; }
