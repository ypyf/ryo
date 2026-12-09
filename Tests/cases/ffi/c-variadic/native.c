#include <stdarg.h>
#include <string.h>

int inspect_varargs(int tag, ...) {
    va_list args;
    va_start(args, tag);
    int narrow = va_arg(args, int);
    int wide = va_arg(args, int);
    double floating = va_arg(args, double);
    int boolean = va_arg(args, int);
    const char *text = va_arg(args, const char *);
    va_end(args);
    return tag == 1 && narrow == -7 && wide == 60000 && floating == 1.25
        && boolean == 1 && strcmp(text, "ok") == 0 ? 1234 : -1;
}

int read_text(const char *text) { return strcmp(text, "ok") == 0; }
void touch_native(void) {}
