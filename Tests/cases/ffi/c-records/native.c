#include <stddef.h>
typedef struct { float x, y; } Vector2;
typedef struct { float x, y, z; } Vector3;
typedef struct { unsigned char r, g, b, a; } Color;
typedef struct { unsigned int id; int width, height, mipmaps, format; } Texture;
typedef struct { double x; int y; } Mixed;

Vector2 vector2(Vector2 v) { return (Vector2){v.y, v.x}; }
Vector3 vector3(Vector3 v) { return (Vector3){v.z, v.x, v.y}; }
Color color(Color c) { return (Color){c.a, c.b, c.g, c.r}; }
Texture texture(Texture t) { return (Texture){t.id + 1, t.height, t.width, t.mipmaps, t.format}; }
Mixed mixed(Mixed m) { return (Mixed){m.x * 2, m.y + 1}; }
double crowded(long long a, long long b, long long c, long long d, long long e, long long f, Mixed m) {
    return a + b + c + d + e + f + m.x + m.y;
}

typedef struct { double elements[4]; } Matrix;
typedef struct { Color colors[2]; Vector2 value; } Nested;
typedef struct { unsigned char tag; long long value; } Padded;
Matrix matrix(Matrix m) { return (Matrix){{m.elements[3], m.elements[2], m.elements[1], m.elements[0]}}; }
Nested nested(Nested n) { return (Nested){{n.colors[1], n.colors[0]}, {n.value.y, n.value.x}}; }
Padded padded(void) { return (Padded){7, 0x1122334455667788LL}; }
size_t matrix_size(void) { return sizeof(Matrix); }
size_t matrix_align(void) { return _Alignof(Matrix); }
size_t padded_size(void) { return sizeof(Padded); }
size_t padded_align(void) { return _Alignof(Padded); }
size_t nested_size(void) { return sizeof(Nested); }
size_t nested_align(void) { return _Alignof(Nested); }
