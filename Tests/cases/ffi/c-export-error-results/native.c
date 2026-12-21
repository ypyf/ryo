#include <stdbool.h>
#include <stdint.h>
typedef struct {
    int32_t x, y;
} Small;
typedef struct {
    int64_t values[8];
} Large;
extern int32_t scalar(bool);
extern Small small(bool);
extern Large large(bool);
extern void unit(bool, int32_t *);
bool verify_exports(void)
{
    for (int fail = 0; fail < 2; ++fail) {
        int32_t expected = fail ? 42 : 7;
        Small a = small(fail);
        Large b = large(fail);
        int32_t value = 0;
        unit(fail, &value);
        if (scalar(fail) != expected || a.x != expected || a.y != expected + 1
            || b.values[0] != expected || b.values[7] != 8 || value != expected)
            return false;
    }
    return true;
}
