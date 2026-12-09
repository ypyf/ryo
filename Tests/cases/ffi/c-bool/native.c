#include <stdbool.h>
#include <stddef.h>

typedef struct { _Bool flag; unsigned char marker; } BoolRecord;

_Bool c_bool_toggle(_Bool value) { return !value; }
BoolRecord c_bool_record(BoolRecord value) {
    value.flag = !value.flag;
    value.marker += 1;
    return value;
}
size_t c_bool_layout_size(void) { return sizeof(BoolRecord); }

extern _Bool ryo_bool(_Bool value);
_Bool call_ryo_bool(void) { return ryo_bool(false) && !ryo_bool(true); }

size_t c_bool_size(void) { return sizeof(_Bool); }
size_t c_bool_align(void) { return _Alignof(_Bool); }
size_t c_record_align(void) { return _Alignof(BoolRecord); }
int c_bool_bytes(_Bool *value) {
    unsigned char before = *(unsigned char *)value;
    *value = 42; /* C conversion must produce the canonical true representation. */
    return before == 0 && *(unsigned char *)value == 1;
}
_Bool c_bool_callback(_Bool (*callback)(_Bool)) {
    return callback(0) && !callback(42);
}
extern BoolRecord ryo_bool_record(BoolRecord);
_Bool c_check_record(void) {
    BoolRecord result = ryo_bool_record((BoolRecord){1, 9});
    return !result.flag && result.marker == 10 && *(unsigned char *)&result.flag == 0;
}
