typedef int (*Callback)(int, void *);
typedef struct { Callback increment; } Callbacks;
int invoke_table(Callbacks callbacks, void *data) { return callbacks.increment(7, data); }
int invoke_factory(Callback (*factory)(void), void *data) { return factory()(7, data); }
typedef struct { float x, y, z; } Vec;
typedef Vec (*Transform)(Vec);
extern int ryo_increment(int, void *);

static int increment(int value, void *data) { return *(int *)data += value; }
int invoke(Callback callback, void *data) { return callback(7, data); }
Callback get_callback(void) { return increment; }
Vec invoke_transform(Transform callback, Vec value) { return callback(value); }
int call_export(void) { int value = 5; return ryo_increment(7, &value); }

extern int only_called_from_c(void);
int call_unused_export(void) { return only_called_from_c(); }

int reenter(Callback callback, int depth, void *data) { return callback(depth, data); }
