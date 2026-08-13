/*
 * arturo-ffi C probe library
 *
 * A tiny shared library with a known ABI, used to test the adapter's
 * struct-by-value arguments and returns, arrays, char buffers, and
 * multi-argument calls without depending on any particular platform
 * library. Build with `make probe`.
 */

#include <string.h>
#include <stdlib.h>
#include <math.h>

typedef struct { float x, y; } Vec2;

typedef struct { unsigned char r, g, b, a; } Color;

typedef struct { float m[4]; } Vec4;

typedef struct { unsigned char m[1]; } Byte1;

typedef struct { unsigned int m[40000]; } LargeZero;

typedef struct { char name[32]; int parent; } Bone;

int probe_add(int a, int b) { return a + b; }

signed char probe_neg_i8(void) { return (signed char)-7; }

short probe_neg_i16(void) { return (short)-1234; }

int probe_neg_i32(void) { return -1234567; }

int probe_sum3(int a, int b, int c) { return a + b + c; }

float probe_half(float x) { return x / 2.0f; }

double probe_double(double x) { return x * 2.0; }

int probe_strlen(const char *s) { return (int)strlen(s); }

const char *probe_null_str(void) { return NULL; }

const char *probe_empty_str(void) { return ""; }

const char *probe_hello_str(void) { return "hello"; }

int probe_streq(const char *a, const char *b) { return strcmp(a, b) == 0; }

void probe_noop(void) { }

Vec2 probe_make_vec2(float x, float y) {
    Vec2 v;
    v.x = x;
    v.y = y;
    return v;
}

float probe_vec2_len(Vec2 v) { return sqrtf(v.x * v.x + v.y * v.y); }

Vec2 probe_vec2_add(Vec2 a, Vec2 b) {
    Vec2 v;
    v.x = a.x + b.x;
    v.y = a.y + b.y;
    return v;
}

unsigned int probe_color_to_int(Color c) {
    return ((unsigned int)c.r << 24) | ((unsigned int)c.g << 16)
         | ((unsigned int)c.b << 8) | (unsigned int)c.a;
}

Color probe_int_to_color(unsigned int packed) {
    Color c;
    c.r = (unsigned char)(packed >> 24);
    c.g = (unsigned char)(packed >> 16);
    c.b = (unsigned char)(packed >> 8);
    c.a = (unsigned char)packed;
    return c;
}

float probe_vec4_sum(Vec4 v) { return v.m[0] + v.m[1] + v.m[2] + v.m[3]; }

unsigned int probe_byte1(Byte1 v) { return v.m[0]; }

LargeZero probe_large_zero(void) {
    LargeZero v = {{0}};
    return v;
}

int probe_bone_parent(Bone b) { return b.parent; }

int probe_bone_namelen(Bone b) { return (int)strlen(b.name); }

void probe_fill_u8(void *p, int n, int v) {
    if (p && n > 0) memset(p, v, (size_t)n);
}

int probe_sum_u8(const unsigned char *p, int n) {
    int s = 0;
    int i;
    if (!p || n <= 0) return 0;
    for (i = 0; i < n; i++) s += p[i];
    return s;
}

void probe_write_doubles(double *out) {
    if (!out) return;
    out[0] = 1.0;
    out[1] = 0.0;
    out[2] = 0.0;
    out[3] = 0.0;
    out[4] = 1.0;
    out[5] = 42.0;
}

int probe_out_string(char **out) {
    char *s;
    if (!out) return 1;
    s = (char *)malloc(6);
    if (!s) return 1;
    memcpy(s, "hello", 6);
    *out = s;
    return 0;
}

void probe_free(void *p) {
    free(p);
}
