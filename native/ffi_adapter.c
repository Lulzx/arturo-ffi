/*
 * arturo-ffi generic native adapter
 *
 * A single generic, signature-driven bridge between Arturo's limited
 * `call.external` FFI and arbitrary C functions in any dynamic library.
 *
 * Arturo's FFI can only pass primitives with a fixed set of signatures,
 * and it dlopen/dlclose's the library on every single call. To keep every
 * foreign call down to a single FFI crossing, this adapter accepts a
 * textual target+args description and performs the real native call
 * itself through libffi:
 *
 *     adapter_call("m::cos|f64|f64",
 *                  "0.0")
 *
 *     adapter_call("probe::draw_rect|void|i32,i32,i32,i32,Color{r:u8;g:u8;b:u8;a:u8}",
 *                  "230;41;55;255;{r=230;g=41;b=55;a=255}")
 *
 * The function returns an int64 in x0. For integer/boolean/pointer/void
 * results that int64 *is* the result. For floating/string/struct results
 * it is a pointer to a static buffer holding the textual representation.
 *
 * The "Lib::" prefix in a target is optional; when present the library is
 * resolved (dlopen) once and cached. An absent prefix means "look the
 * symbol up in the main program" (RTLD_DEFAULT).
 *
 * Signatures are parsed once and cached. Per-call scratch (string
 * buffers, argument slots) comes from a reset arena so a hot loop
 * does not leak. Library handles stay resident.
 *
 * Built for macOS arm64 (and intended for Linux/Windows) with libffi
 * statically linked.
 */

/* glibc exposes RTLD_DEFAULT only with GNU extensions enabled. Define this
 * before any system header so Linux builds can resolve unqualified symbols. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <stdint.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ffi.h"

#define ADAPTER_VERSION 3
#define MAX_CALL_ARGS 64
#define MAX_ARRAY_ELEMENTS 65536
#define MAX_CACHED_CALLS 256
#define CALL_HASH_BUCKETS 257

/* ------------------------------------------------------------------ */
/* Static state (valid for the lifetime of one loaded instance)       */
/* ------------------------------------------------------------------ */

static char return_buffer[65536];
static char last_error[256] = { 0 };

/* Per-call scratch. Reset at the start of every adapter_call. */
static unsigned char arena[256 * 1024];
static size_t arena_used = 0;

static void arena_reset(void) { arena_used = 0; }

static void *arena_alloc(size_t n) {
    n = (n + 7u) & ~(size_t)7;
    if (arena_used + n > sizeof(arena)) return NULL;
    void *p = arena + arena_used;
    arena_used += n;
    return p;
}

const char *adapter_error(void) { return last_error; }

int64_t adapter_version(void) { return ADAPTER_VERSION; }

static void set_error(const char *msg) {
    snprintf(last_error, sizeof(last_error), "%s", msg);
}

#define RET_TEXT() ((int64_t)(intptr_t)return_buffer)

/* ------------------------------------------------------------------ */
/* Library handle cache                                                */
/* ------------------------------------------------------------------ */

typedef struct LibEntry {
    char *name;
    void *handle;
    struct LibEntry *next;
} LibEntry;

static LibEntry *lib_cache = NULL;

static void *try_dlopen(const char *path) {
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

static void *lib_resolve(const char *name) {
    char buf[1024];

    /* an explicit path, or a name that already looks like a library file */
    if (strchr(name, '/') || strstr(name, ".dylib")
        || strstr(name, ".so") || strstr(name, ".dll")) {
        void *h = try_dlopen(name);
        if (h) return h;
    }

    /* conventional names */
    const char *fmts[] = {
        "lib%s.dylib", "lib%s.so", "lib%s.so.6", "lib%s",
        "%s.dylib", "%s.so", "%s.so.6", "%s", NULL
    };
    for (int i = 0; fmts[i]; i++) {
        snprintf(buf, sizeof(buf), fmts[i], name);
        void *h = try_dlopen(buf);
        if (h) return h;
    }

    /* ARTURO_FFI_PATH: colon-separated directories to search first */
    const char *env = getenv("ARTURO_FFI_PATH");
    if (env && env[0]) {
        const char *start = env;
        while (start && *start) {
            const char *end = strchr(start, ':');
            size_t len = end ? (size_t)(end - start) : strlen(start);
            if (len > 0) {
                snprintf(buf, sizeof(buf), "%.*s/lib%s.dylib", (int)len, start, name);
                void *h = try_dlopen(buf);
                if (h) return h;
                snprintf(buf, sizeof(buf), "%.*s/lib%s.so", (int)len, start, name);
                h = try_dlopen(buf);
                if (h) return h;
                snprintf(buf, sizeof(buf), "%.*s/%s", (int)len, start, name);
                h = try_dlopen(buf);
                if (h) return h;
            }
            start = end ? end + 1 : NULL;
        }
    }

    /* common system library directories (homebrew, standard Unix) */
    const char *sysdirs[] = {
        "/opt/homebrew/lib", "/usr/local/lib", "/usr/lib", "/lib", NULL
    };
    for (int d = 0; sysdirs[d]; d++) {
        snprintf(buf, sizeof(buf), "%s/lib%s.dylib", sysdirs[d], name);
        void *h = try_dlopen(buf);
        if (h) return h;
        snprintf(buf, sizeof(buf), "%s/lib%s.so", sysdirs[d], name);
        h = try_dlopen(buf);
        if (h) return h;
        snprintf(buf, sizeof(buf), "%s/lib%s.so.6", sysdirs[d], name);
        h = try_dlopen(buf);
        if (h) return h;
    }
    return NULL;
}

static void *lib_get(const char *name) {
    for (LibEntry *e = lib_cache; e; e = e->next)
        if (strcmp(e->name, name) == 0) return e->handle;

    void *h = lib_resolve(name);
    if (!h) return NULL;

    LibEntry *e = calloc(1, sizeof(LibEntry));
    if (!e) return h;
    e->name = strdup(name);
    e->handle = h;
    e->next = lib_cache;
    lib_cache = e;
    return h;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* Parse a signed/unsigned decimal; accepts an optional leading '-' */
static int64_t parse_i64(const char **pp) {
    const char *p = *pp;
    int64_t sign = 1;
    if (*p == '-') { sign = -1; p++; }
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        p++;
    }
    *pp = p;
    return (int64_t)v * sign;
}

static int parse_f64(const char **pp, double *out) {
    char *end = NULL;
    *out = strtod(*pp, &end);
    if (end == *pp) return 0;
    *pp = end;
    return 1;
}

/* Skip whitespace */
static void skipws(const char **pp) {
    while (**pp == ' ' || **pp == '\t') (*pp)++;
}

/* ------------------------------------------------------------------ */
/* Type representation                                                 */
/* ------------------------------------------------------------------ */

enum {
    TK_VOID = 0, TK_BOOL, TK_I8, TK_U8, TK_I16, TK_U16, TK_I32, TK_U32,
    TK_I64, TK_U64, TK_F32, TK_F64, TK_PTR, TK_STR
};

typedef struct Type Type;
static void type_free(Type *t);
struct Type {
    int scalar;          /* TK_* when scalar; -1 for struct/array */
    int elem_count;      /* array length */
    int is_strbuf;       /* fixed-size char buffer (string semantics) */
    int size;            /* byte size */
    int align;           /* byte alignment */
    ffi_type *ftype;     /* libffi descriptor */
    char *name;          /* struct name (for messages) */
    int nfields;
    struct {
        char *name;
        Type *type;
        int offset;
    } *fields;
    Type *elem;          /* element type for arrays */
};

static ffi_type *primitive_ffi(int scalar) {
    switch (scalar) {
        case TK_VOID:  return &ffi_type_void;
        case TK_BOOL:  return &ffi_type_uint8;
        case TK_I8:    return &ffi_type_sint8;
        case TK_U8:    return &ffi_type_uint8;
        case TK_I16:   return &ffi_type_sint16;
        case TK_U16:   return &ffi_type_uint16;
        case TK_I32:   return &ffi_type_sint32;
        case TK_U32:   return &ffi_type_uint32;
        case TK_I64:   return &ffi_type_sint64;
        case TK_U64:   return &ffi_type_uint64;
        case TK_F32:   return &ffi_type_float;
        case TK_F64:   return &ffi_type_double;
        case TK_PTR:   return &ffi_type_pointer;
        case TK_STR:   return &ffi_type_pointer;
        default:       return &ffi_type_void;
    }
}

static int primitive_size(int scalar) {
    switch (scalar) {
        case TK_VOID:  return 0;
        case TK_BOOL:
        case TK_I8:
        case TK_U8:    return 1;
        case TK_I16:
        case TK_U16:   return 2;
        case TK_I32:
        case TK_U32:
        case TK_F32:   return 4;
        case TK_I64:
        case TK_U64:
        case TK_F64:
        case TK_PTR:
        case TK_STR:   return 8;
        default:       return 0;
    }
}

static int primitive_align(int scalar) {
    int s = primitive_size(scalar);
    return s ? s : 1;
}

static int align_up(int x, int a) {
    if (x < 0 || a <= 0 || x > INT_MAX - (a - 1)) return -1;
    return (x + a - 1) & ~(a - 1);
}

static Type *type_new(void) {
    Type *t = calloc(1, sizeof(Type));
    if (!t) return NULL;
    t->scalar = -1;
    return t;
}

/* ------------------------------------------------------------------ */
/* Type parsing                                                        */
/* ------------------------------------------------------------------ */

static const char *type_token(const char *p, char *buf, int buflen) {
    int i = 0;
    while (*p && *p != ',' && *p != ';' && *p != '{' && *p != '}'
           && *p != '[' && *p != ']' && *p != ':' && *p != '='
           && i < buflen - 1)
        buf[i++] = *p++;
    buf[i] = 0;
    return p;
}

static int scalar_token(const char *tok) {
    if (strcmp(tok, "void") == 0) return TK_VOID;
    if (strcmp(tok, "bool") == 0) return TK_BOOL;
    if (strcmp(tok, "i8") == 0)   return TK_I8;
    if (strcmp(tok, "u8") == 0)   return TK_U8;
    if (strcmp(tok, "i16") == 0)  return TK_I16;
    if (strcmp(tok, "u16") == 0)  return TK_U16;
    if (strcmp(tok, "i32") == 0)  return TK_I32;
    if (strcmp(tok, "u32") == 0)  return TK_U32;
    if (strcmp(tok, "i64") == 0)  return TK_I64;
    if (strcmp(tok, "u64") == 0)  return TK_U64;
    if (strcmp(tok, "f32") == 0)  return TK_F32;
    if (strcmp(tok, "f64") == 0)  return TK_F64;
    if (strcmp(tok, "ptr") == 0)  return TK_PTR;
    if (strcmp(tok, "str") == 0 ||
        strcmp(tok, "char") == 0) return TK_STR;
    return -1;
}

/* Parse a type starting at *pp. Returns NULL on error. */
static Type *parse_type(const char **pp);
static Type *parse_type_maybe_array(const char **pp);

static int parse_array_count(const char **pp, int *out) {
    const char *p = *pp;
    unsigned value = 0;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = (unsigned)(*p - '0');
        if (value > (MAX_ARRAY_ELEMENTS - digit) / 10u) return 0;
        value = value * 10u + digit;
        p++;
    }
    if (value == 0 || value > MAX_ARRAY_ELEMENTS) return 0;
    *out = (int)value;
    *pp = p;
    return 1;
}

/* Parse struct fields after '{': name:type;name:type;...} */
static Type *parse_struct_body(const char **pp, const char *sname) {
    Type *t = type_new();
    if (!t) return NULL;
    t->name = strdup(sname);
    if (!t->name) { type_free(t); return NULL; }
    t->nfields = 0;
    t->fields = NULL;
    int cap = 0;
    const char *p = *pp;

    for (;;) {
        if (*p == '}') { p++; break; }
        if (*p == 0) { type_free(t); return NULL; }

        /* field name */
        char fname[256];
        p = type_token(p, fname, sizeof(fname));
        if (*p != ':') { type_free(t); return NULL; }
        p++;
        /* field type */
        Type *ft = parse_type_maybe_array(&p);
        if (!ft) { type_free(t); return NULL; }

        if (t->nfields >= cap) {
            if (cap > INT_MAX / 2) { type_free(t); return NULL; }
            cap = cap ? cap * 2 : 8;
            void *grown = realloc(t->fields, sizeof(*t->fields) * (size_t)cap);
            if (!grown) { type_free(t); return NULL; }
            t->fields = grown;
        }
        t->fields[t->nfields].name = strdup(fname);
        if (!t->fields[t->nfields].name) { type_free(ft); type_free(t); return NULL; }
        t->fields[t->nfields].type = ft;
        t->nfields++;

        if (*p == ';') p++;
    }
    *pp = p;

    /* compute layout */
    int offset = 0;
    int max_align = 1;
    for (int i = 0; i < t->nfields; i++) {
        int fa = t->fields[i].type->align;
        int fs = t->fields[i].type->size;
        if (fa <= 0 || fs < 0) { type_free(t); return NULL; }
        if (fa > max_align) max_align = fa;
        offset = align_up(offset, fa);
        if (offset < 0 || fs > INT_MAX - offset) { type_free(t); return NULL; }
        t->fields[i].offset = offset;
        offset += fs;
    }
    t->size = align_up(offset, max_align);
    if (t->size < 0) { type_free(t); return NULL; }
    t->align = max_align;

    /* build libffi type */
    ffi_type **elems = calloc((size_t)t->nfields + 1u, sizeof(ffi_type *));
    if (!elems) { type_free(t); return NULL; }
    for (int i = 0; i < t->nfields; i++)
        elems[i] = t->fields[i].type->ftype;
    elems[t->nfields] = NULL;
    t->ftype = calloc(1, sizeof(ffi_type));
    if (!t->ftype) { free(elems); type_free(t); return NULL; }
    t->ftype->size = (size_t)t->size;
    t->ftype->alignment = (unsigned short)t->align;
    t->ftype->type = FFI_TYPE_STRUCT;
    t->ftype->elements = elems;
    return t;
}

static Type *parse_array(Type *elem, int count) {
    if (!elem || count <= 0 || count > MAX_ARRAY_ELEMENTS ||
        elem->size < 0 || (elem->size && count > INT_MAX / elem->size))
        return NULL;
    Type *t = type_new();
    if (!t) return NULL;
    t->elem = elem;
    t->elem_count = count;
    t->align = elem->align;
    t->size = elem->size * count;
    /* represent the array as a libffi struct of `count` elements */
    ffi_type **elems = calloc((size_t)count + 1u, sizeof(ffi_type *));
    if (!elems) { type_free(t); return NULL; }
    for (int i = 0; i < count; i++) elems[i] = elem->ftype;
    elems[count] = NULL;
    t->ftype = calloc(1, sizeof(ffi_type));
    if (!t->ftype) { free(elems); type_free(t); return NULL; }
    t->ftype->size = (size_t)t->size;
    t->ftype->alignment = (unsigned short)t->align;
    t->ftype->type = FFI_TYPE_STRUCT;
    t->ftype->elements = elems;
    return t;
}

static Type *parse_type(const char **pp) {
    const char *p = *pp;
    char tok[256];
    p = type_token(p, tok, sizeof(tok));

    int sc = scalar_token(tok);
    if (sc >= 0) {
        Type *t = type_new();
        if (!t) return NULL;
        t->scalar = sc;
        t->size = primitive_size(sc);
        t->align = primitive_align(sc);
        t->ftype = primitive_ffi(sc);
        *pp = p;
        return t;
    }

    /* named struct: Name{...} */
    if (*p == '{') {
        p++;
        Type *t = parse_struct_body(&p, tok);
        if (!t) return NULL;
        *pp = p;
        return t;
    }

    return NULL;
}

/* Parse `Type<array suffix>`: name{N} or base type followed by [N] */
static Type *parse_type_maybe_array(const char **pp) {
    Type *t = parse_type(pp);
    if (!t) return NULL;
    const char *p = *pp;
    if (*p == '[') {
        p++;
        const char *q = p;
        int n = 0;
        if (parse_array_count(&q, &n) && *q == ']') {
            if (t->scalar == TK_STR) {
                /* fixed-size character buffer, string semantics */
                ffi_type **elems = calloc((size_t)n + 1, sizeof(ffi_type *));
                if (!elems) { type_free(t); return NULL; }
                for (int i = 0; i < n; i++) elems[i] = &ffi_type_uint8;
                elems[n] = NULL;
                t->is_strbuf = 1;
                t->elem_count = n;
                t->size = n;
                t->align = 1;
                t->ftype = calloc(1, sizeof(ffi_type));
                if (!t->ftype) { free(elems); type_free(t); return NULL; }
                t->ftype->size = (size_t)n;
                t->ftype->alignment = 1;
                t->ftype->type = FFI_TYPE_STRUCT;
                t->ftype->elements = elems;
                *pp = q + 1;
                return t;
            }
            Type *arr = parse_array(t, n);
            if (!arr) type_free(t);
            *pp = q + 1;
            return arr;
        }
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* Value parsing (text -> native)                                      */
/* ------------------------------------------------------------------ */

/* Write one value of `type` from text into native memory at `dst`. */
static int parse_value(const char **pp, Type *type, unsigned char *dst);

static int parse_struct_value(const char **pp, Type *type, unsigned char *dst) {
    const char *p = *pp;
    if (*p != '{') return 0;
    p++;
    for (;;) {
        if (*p == '}') { p++; break; }
        if (*p == 0) return 0;
        char fname[256];
        p = type_token(p, fname, sizeof(fname));
        if (*p != '=') return 0;
        p++;
        int found = -1;
        for (int i = 0; i < type->nfields; i++) {
            if (strcmp(type->fields[i].name, fname) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) return 0;
        if (!parse_value(&p, type->fields[found].type,
                         dst + type->fields[found].offset))
            return 0;
        if (*p == ';') p++;
    }
    *pp = p;
    return 1;
}

static int parse_array_value(const char **pp, Type *type, unsigned char *dst) {
    const char *p = *pp;
    if (*p != '[') return 0;
    p++;
    int count = type->elem_count;
    for (int i = 0; i < count; i++) {
        if (i > 0) {
            if (*p == ';') p++;
        }
        if (!parse_value(&p, type->elem,
                         dst + (size_t)i * (size_t)type->elem->size))
            return 0;
    }
    if (*p != ']') return 0;
    p++;
    *pp = p;
    return 1;
}

static int parse_string_value(const char **pp, unsigned char *dst) {
    /* dst points to a `char*` slot */
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    const char *q = p;
    size_t need = 0;
    while (*q && *q != '"') {
        if (*q == '\\' && q[1]) q += 2;
        else q++;
        need++;
    }
    if (*q != '"') return 0;
    char *buf = arena_alloc(need + 1);
    if (!buf) return 0;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') buf[n++] = '\n';
            else if (*p == 't') buf[n++] = '\t';
            else if (*p == '\\') buf[n++] = '\\';
            else if (*p == '"') buf[n++] = '"';
            else buf[n++] = *p;
            p++;
        } else {
            buf[n++] = *p++;
        }
    }
    p++;
    buf[n] = 0;
    *(char **)dst = buf;
    *pp = p;
    return 1;
}

static int parse_strbuf_value(const char **pp, Type *type, unsigned char *dst) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    int n = 0;
    while (*p && *p != '"' && n < type->elem_count - 1) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') dst[n++] = '\n';
            else if (*p == 't') dst[n++] = '\t';
            else if (*p == '\\') dst[n++] = '\\';
            else if (*p == '"') dst[n++] = '"';
            else dst[n++] = (unsigned char)*p;
            p++;
        } else {
            dst[n++] = (unsigned char)*p++;
        }
    }
    if (*p != '"') return 0;
    p++;
    while (n < type->elem_count) dst[n++] = 0;
    *pp = p;
    return 1;
}

static int parse_value(const char **pp, Type *type, unsigned char *dst) {
    skipws(pp);

    if (type->is_strbuf)
        return parse_strbuf_value(pp, type, dst);

    if (type->elem)
        return parse_array_value(pp, type, dst);

    switch (type->scalar) {
        case TK_VOID:
            return 1;
        case TK_BOOL: {
            int64_t v = parse_i64(pp);
            *(uint8_t *)dst = (uint8_t)(v != 0);
            return 1;
        }
        case TK_I8:  *(int8_t *)dst = (int8_t)parse_i64(pp); return 1;
        case TK_U8:  *(uint8_t *)dst = (uint8_t)parse_i64(pp); return 1;
        case TK_I16: *(int16_t *)dst = (int16_t)parse_i64(pp); return 1;
        case TK_U16: *(uint16_t *)dst = (uint16_t)parse_i64(pp); return 1;
        case TK_I32: *(int32_t *)dst = (int32_t)parse_i64(pp); return 1;
        case TK_U32: *(uint32_t *)dst = (uint32_t)parse_i64(pp); return 1;
        case TK_I64: *(int64_t *)dst = parse_i64(pp); return 1;
        case TK_U64: *(uint64_t *)dst = (uint64_t)parse_i64(pp); return 1;
        case TK_F32: {
            double d;
            if (!parse_f64(pp, &d)) return 0;
            *(float *)dst = (float)d;
            return 1;
        }
        case TK_F64: {
            double d;
            if (!parse_f64(pp, &d)) return 0;
            *(double *)dst = d;
            return 1;
        }
        case TK_PTR: {
            uint64_t v = (uint64_t)parse_i64(pp);
            *(void **)dst = (void *)(uintptr_t)v;
            return 1;
        }
        case TK_STR:
            return parse_string_value(pp, dst);
        default:
            return parse_struct_value(pp, type, dst);
    }
}

/* ------------------------------------------------------------------ */
/* Return formatting (native -> text)                                  */
/* ------------------------------------------------------------------ */

static int format_value(unsigned char *src, Type *type, char *out, int cap);

static int append_format(char *out, int cap, int *used, const char *fmt, ...) {
    if (!out || !used || cap <= 0 || *used < 0 || *used >= cap) return 0;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(out + *used, (size_t)(cap - *used), fmt, ap);
    va_end(ap);
    if (w < 0) return 0;
    if (w >= cap - *used) { *used = cap - 1; return 0; }
    *used += w;
    return 1;
}

static int format_struct_value(unsigned char *src, Type *type, char *out, int cap) {
    int n = 0;
    if (!append_format(out, cap, &n, "{")) return n;
    for (int i = 0; i < type->nfields; i++) {
        if (i > 0 && !append_format(out, cap, &n, ";")) return n;
        if (!append_format(out, cap, &n, "%s=", type->fields[i].name)) return n;
        int k = format_value(src + type->fields[i].offset, type->fields[i].type,
                             out + n, cap - n);
        n += k;
        if (n >= cap - 1) return cap - 1;
    }
    append_format(out, cap, &n, "}");
    return n;
}

static int format_array_value(unsigned char *src, Type *type, char *out, int cap) {
    int n = 0;
    if (!append_format(out, cap, &n, "[")) return n;
    for (int i = 0; i < type->elem_count; i++) {
        if (i > 0 && !append_format(out, cap, &n, ";")) return n;
        int k = format_value(src + (size_t)i * (size_t)type->elem->size, type->elem,
                             out + n, cap - n);
        n += k;
        if (n >= cap - 1) return cap - 1;
    }
    append_format(out, cap, &n, "]");
    return n;
}

static int format_string_value(unsigned char *src, char *out, int cap) {
    if (!out || cap <= 0) return 0;
    char *s = *(char **)src;
    int n = 0;
    if (!s) {
        append_format(out, cap, &n, "\"\"");
        return n;
    }
    if (!append_format(out, cap, &n, "\"")) return n;
    for (char *c = s; *c && n < cap - 8; c++) {
        char b[4];
        if (*c == '"')      { b[0] = '\\'; b[1] = '"'; b[2] = 0; }
        else if (*c == '\\'){ b[0] = '\\'; b[1] = '\\'; b[2] = 0; }
        else if (*c == '\n'){ b[0] = '\\'; b[1] = 'n'; b[2] = 0; }
        else if (*c == '\t'){ b[0] = '\\'; b[1] = 't'; b[2] = 0; }
        else {
            b[0] = *c; b[1] = 0;
        }
        if (!append_format(out, cap, &n, "%s", b)) return n;
    }
    append_format(out, cap, &n, "\"");
    return n;
}

static int format_value(unsigned char *src, Type *type, char *out, int cap) {
    if (!out || cap <= 0) return 0;
    if (type->is_strbuf) {
        int n = 0;
        if (!append_format(out, cap, &n, "\"")) return n;
        for (int i = 0; i < type->elem_count && src[i] != 0 && n < cap - 8; i++) {
            char b[4];
            if (src[i] == '"')       { b[0] = '\\'; b[1] = '"'; b[2] = 0; }
            else if (src[i] == '\\') { b[0] = '\\'; b[1] = '\\'; b[2] = 0; }
            else if (src[i] == '\n') { b[0] = '\\'; b[1] = 'n'; b[2] = 0; }
            else if (src[i] == '\t') { b[0] = '\\'; b[1] = 't'; b[2] = 0; }
            else {
                b[0] = (char)src[i]; b[1] = 0;
            }
            if (!append_format(out, cap, &n, "%s", b)) return n;
        }
        append_format(out, cap, &n, "\"");
        return n;
    }

    int n = 0;
    switch (type->scalar) {
        case TK_VOID:  out[0] = 0; return 0;
        case TK_BOOL:  append_format(out, cap, &n, "%d", *(uint8_t *)src != 0); return n;
        case TK_I8:    append_format(out, cap, &n, "%d", *(int8_t *)src); return n;
        case TK_U8:    append_format(out, cap, &n, "%u", *(uint8_t *)src); return n;
        case TK_I16:   append_format(out, cap, &n, "%d", *(int16_t *)src); return n;
        case TK_U16:   append_format(out, cap, &n, "%u", *(uint16_t *)src); return n;
        case TK_I32:   append_format(out, cap, &n, "%d", *(int32_t *)src); return n;
        case TK_U32:   append_format(out, cap, &n, "%u", *(uint32_t *)src); return n;
        case TK_I64:   append_format(out, cap, &n, "%lld", (long long)*(int64_t *)src); return n;
        case TK_U64:   append_format(out, cap, &n, "%llu", (unsigned long long)*(uint64_t *)src); return n;
        case TK_F32:
            append_format(out, cap, &n, "%.9g", (double)*(float *)src); return n;
        case TK_F64:
            append_format(out, cap, &n, "%.17g", *(double *)src); return n;
        case TK_PTR:
            append_format(out, cap, &n, "%llu", (unsigned long long)(uintptr_t)*(void **)src); return n;
        case TK_STR:
            return format_string_value(src, out, cap);
        default:
            if (type->elem) return format_array_value(src, type, out, cap);
            return format_struct_value(src, type, out, cap);
    }
}

/* ------------------------------------------------------------------ */
/* Call dispatch                                                       */
/* ------------------------------------------------------------------ */

typedef struct CachedCall {
    char *target;
    char libname[512];
    char symbol[256];
    Type *ret;
    Type *args_types[MAX_CALL_ARGS];
    int nargs;
    ffi_cif cif;
    ffi_type **at;
    void *handle;
    void *fn;
    int resolved;
    unsigned hash;
    struct CachedCall *hash_next;
    struct CachedCall *prev;
    struct CachedCall *next;
} CachedCall;

static CachedCall *call_cache = NULL;
static CachedCall *call_cache_tail = NULL;
static CachedCall *call_hash[CALL_HASH_BUCKETS];
static int call_cache_size = 0;

static void type_free(Type *t) {
    if (!t) return;
    if (t->fields) {
        for (int i = 0; i < t->nfields; i++) {
            free(t->fields[i].name);
            type_free(t->fields[i].type);
        }
        free(t->fields);
    }
    if (t->elem) type_free(t->elem);
    if (t->ftype && (t->scalar < 0 || t->is_strbuf)) {
        free(t->ftype->elements);
        free(t->ftype);
    }
    free(t->name);
    free(t);
}

static unsigned target_hash(const char *s) {
    unsigned h = 2166136261u;
    while (*s) { h = (h ^ (unsigned char)*s++) * 16777619u; }
    return h;
}

static void cache_free(CachedCall *c) {
    if (!c) return;
    free(c->target);
    type_free(c->ret);
    for (int i = 0; i < c->nargs; i++) type_free(c->args_types[i]);
    free(c->at);
    free(c);
}

static void cache_unlink(CachedCall *c) {
    unsigned bucket = c->hash % CALL_HASH_BUCKETS;
    CachedCall **link = &call_hash[bucket];
    while (*link && *link != c) link = &(*link)->hash_next;
    if (*link) *link = c->hash_next;
    if (c->prev) c->prev->next = c->next; else call_cache = c->next;
    if (c->next) c->next->prev = c->prev; else call_cache_tail = c->prev;
    call_cache_size--;
}

static void cache_promote(CachedCall *c) {
    if (c == call_cache) return;
    if (c->prev) c->prev->next = c->next;
    if (c->next) c->next->prev = c->prev;
    if (c == call_cache_tail) call_cache_tail = c->prev;
    c->prev = NULL;
    c->next = call_cache;
    if (call_cache) call_cache->prev = c;
    call_cache = c;
    if (!call_cache_tail) call_cache_tail = c;
}

static void cache_insert(CachedCall *c) {
    unsigned bucket = c->hash % CALL_HASH_BUCKETS;
    c->hash_next = call_hash[bucket];
    call_hash[bucket] = c;
    c->prev = NULL;
    c->next = call_cache;
    if (call_cache) call_cache->prev = c;
    call_cache = c;
    if (!call_cache_tail) call_cache_tail = c;
    call_cache_size++;
    if (call_cache_size > MAX_CACHED_CALLS) {
        CachedCall *old = call_cache_tail;
        cache_unlink(old);
        cache_free(old);
    }
}

/* Byte size of a type signature, e.g. "Color{r:u8;g:u8;b:u8;a:u8}". */
int64_t adapter_sizeof(const char *sig) {
    if (!sig) return -1;
    const char *p = sig;
    Type *t = parse_type_maybe_array(&p);
    if (!t || *p != 0) { type_free(t); return -1; }
    int64_t sz = t->size;
    type_free(t);
    return sz;
}

static CachedCall *cache_lookup(const char *target) {
    unsigned hash = target_hash(target);
    for (CachedCall *c = call_hash[hash % CALL_HASH_BUCKETS]; c; c = c->hash_next) {
        if (strcmp(c->target, target) == 0) {
            cache_promote(c);
            return c;
        }
    }
    return NULL;
}

static CachedCall *cache_build(const char *target) {
    const char *p = target;

    /* optional "Lib::" prefix */
    char libname[512] = { 0 };
    const char *colon = strstr(target, "::");
    if (colon) {
        size_t ln = (size_t)(colon - target);
        if (ln >= sizeof(libname)) ln = sizeof(libname) - 1;
        memcpy(libname, target, ln);
        libname[ln] = 0;
        p = colon + 2;
    }

    char symbol[256];
    int i = 0;
    while (*p && *p != '|' && i < 255) symbol[i++] = *p++;
    symbol[i] = 0;
    if (*p != '|') { set_error("bad target format"); return NULL; }
    p++;
    const char *rets = p;
    while (*p && *p != '|') p++;
    if (*p != '|') { set_error("bad target format"); return NULL; }
    char retbuf[4096];
    int rlen = (int)(p - rets);
    if (rlen > (int)sizeof(retbuf) - 1) rlen = (int)sizeof(retbuf) - 1;
    memcpy(retbuf, rets, (size_t)rlen);
    retbuf[rlen] = 0;
    p++;
    const char *argsig = p;

    Type *ret = NULL;
    {
        const char *q = retbuf;
        ret = parse_type_maybe_array(&q);
        if (!ret || *q != 0) { type_free(ret); set_error("bad return type"); return NULL; }
    }

    CachedCall *c = calloc(1, sizeof(CachedCall));
    if (!c) { type_free(ret); set_error("out of memory"); return NULL; }
    c->target = strdup(target);
    memcpy(c->libname, libname, sizeof(libname));
    memcpy(c->symbol, symbol, sizeof(symbol));
    c->ret = ret;

    {
        const char *q = argsig;
        while (*q) {
            if (c->nargs == MAX_CALL_ARGS) { set_error("too many arguments"); goto fail; }
            Type *t = parse_type_maybe_array(&q);
            if (!t) { set_error("bad argument type"); goto fail; }
            c->args_types[c->nargs++] = t;
            if (*q == 0) break;
            if (*q != ',') { set_error("bad argument signature"); goto fail; }
            q++;
            if (*q == 0) { set_error("bad argument signature"); goto fail; }
        }
    }

    if (c->nargs > 0) {
        c->at = malloc(sizeof(ffi_type *) * (size_t)c->nargs);
        for (i = 0; i < c->nargs; i++) c->at[i] = c->args_types[i]->ftype;
    }
    ffi_status st = ffi_prep_cif(&c->cif, FFI_DEFAULT_ABI, (unsigned)c->nargs,
                                 c->ret ? c->ret->ftype : &ffi_type_void, c->at);
    if (st != FFI_OK) {
        set_error("ffi_prep_cif failed");
        cache_free(c);
        return NULL;
    }

    c->hash = target_hash(target);
    cache_insert(c);
    return c;

fail:
    cache_free(c);
    return NULL;
}

static CachedCall *cache_get(const char *target) {
    CachedCall *c = cache_lookup(target);
    if (c) return c;
    return cache_build(target);
}

/* Called from Arturo as:  adapter_call(target, args)
 *   target = "Lib::Symbol|retType|argType,..."
 *   args   = "value;value;..."
 *
 * Returns int64 (x0):
 *   - integer/boolean/pointer results are the value itself
 *   - void returns 0
 *   - floating/string/struct results are a pointer into return_buffer
 */
/* Single call: parse args, resolve, ffi_call. Shared by adapter_call and
 * adapter_batch. `args` must be a NUL-terminated string for the last value. */
static int64_t do_call(const char *target, const char *args) {
    if (!target || !args) { set_error("null args"); return 0; }

    CachedCall *c = cache_get(target);
    if (!c) return 0;

    unsigned char argmem[2048];
    void *avalue[MAX_CALL_ARGS];
    int used = 0;
    int i;
    for (i = 0; i < c->nargs; i++) {
        Type *t = c->args_types[i];
        unsigned char *slot;
        int slot_size = align_up(t->size, 8);
        if (slot_size < 0) { set_error("argument size overflow"); return 0; }
        if (used > (int)sizeof(argmem) - slot_size) {
            slot = arena_alloc((size_t)t->size);
            if (!slot) { set_error("arena exhausted"); return 0; }
        } else {
            slot = argmem + used;
            used += slot_size;
        }
        memset(slot, 0, (size_t)t->size);
        if (!parse_value(&args, t, slot)) { set_error("bad argument value"); return 0; }
        avalue[i] = slot;
        if (i + 1 < c->nargs) {
            if (*args != ';') { set_error("missing argument value"); return 0; }
            args++;
        }
    }
    skipws(&args);
    if (*args != 0) { set_error("extra argument value"); return 0; }

    if (!c->resolved) {
        if (c->libname[0]) {
            c->handle = lib_get(c->libname);
            if (!c->handle) {
                set_error("library not found");
                c->resolved = 1;
                return 0;
            }
            c->fn = dlsym(c->handle, c->symbol);
        } else {
            c->fn = dlsym(RTLD_DEFAULT, c->symbol);
        }
        c->resolved = 1;
    }
    if (!c->fn) {
        set_error("symbol not found");
        if (c->ret && (c->ret->scalar < 0
                       || c->ret->scalar == TK_F32
                       || c->ret->scalar == TK_F64
                       || c->ret->scalar == TK_STR))
            return RET_TEXT();
        return 0;
    }

    Type *ret = c->ret;
    if (ret && ret->scalar != TK_VOID) {
        switch (ret->scalar) {
            case TK_BOOL:
            case TK_I8:
            case TK_U8:
            case TK_I16:
            case TK_U16:
            case TK_I32:
            case TK_U32:
            case TK_I64:
            case TK_U64:
            case TK_PTR: {
                uint64_t rv = 0;
                ffi_call(&c->cif, (void (*)(void))c->fn, &rv, avalue);
                switch (ret->scalar) {
                    case TK_BOOL: return (int64_t)(*(uint8_t *)&rv != 0);
                    case TK_I8:   return (int64_t)*(int8_t *)&rv;
                    case TK_U8:   return (int64_t)*(uint8_t *)&rv;
                    case TK_I16:  return (int64_t)*(int16_t *)&rv;
                    case TK_U16:  return (int64_t)*(uint16_t *)&rv;
                    case TK_I32:  return (int64_t)*(int32_t *)&rv;
                    case TK_U32:  return (int64_t)*(uint32_t *)&rv;
                    default:      return (int64_t)rv;
                }
            }
            case TK_F32:
            case TK_F64: {
                unsigned char buf[8];
                ffi_call(&c->cif, (void (*)(void))c->fn, buf, avalue);
                format_value(buf, ret, return_buffer, sizeof(return_buffer));
                return RET_TEXT();
            }
            case TK_STR: {
                unsigned char *buf = NULL;
                ffi_call(&c->cif, (void (*)(void))c->fn, &buf, avalue);
                if (!buf) {
                    /* C NULL, not "". Bindings map SOH to Arturo null. */
                    return_buffer[0] = 1;
                    return_buffer[1] = 0;
                    return RET_TEXT();
                }
                strncpy(return_buffer, (char *)buf, sizeof(return_buffer) - 1);
                return_buffer[sizeof(return_buffer) - 1] = 0;
                return RET_TEXT();
            }
            default: {
                unsigned char *buf = arena_alloc((size_t)ret->size);
                if (!buf) { set_error("arena exhausted"); return RET_TEXT(); }
                ffi_call(&c->cif, (void (*)(void))c->fn, buf, avalue);
                format_value(buf, ret, return_buffer, sizeof(return_buffer));
                return RET_TEXT();
            }
        }
    }
    ffi_call(&c->cif, (void (*)(void))c->fn, NULL, avalue);
    return 0;
}

int64_t adapter_call(const char *target, const char *args) {
    arena_reset();
    return_buffer[0] = 0;
    last_error[0] = 0;
    return do_call(target, args);
}

/* Execute a script of calls in ONE adapter crossing.
 *
 *   script = "target\nargs\ntarget\nargs..."  (alternating lines)
 *
 * Every call shares the same arena and the single return_buffer; it is
 * intended for void drawing calls. Returns 0.
 */
int64_t adapter_batch(const char *script) {
    arena_reset();
    return_buffer[0] = 0;
    last_error[0] = 0;
    if (!script) return 0;

    const char *p = script;
    int line = 0;
    char target[2048];
    static char argline[16384];
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (line % 2 == 0) {
            if (len >= sizeof(target)) len = sizeof(target) - 1;
            memcpy(target, p, len);
            target[len] = 0;
        } else {
            if (len >= sizeof(argline)) len = sizeof(argline) - 1;
            memcpy(argline, p, len);
            argline[len] = 0;
            do_call(target, argline);
        }
        if (!nl) break;
        p = nl + 1;
        line++;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Native buffers and out-slots (adapter version 3)                   */
/*                                                                    */
/* Independent of adapter_call's text protocol. Pointers are int64    */
/* addresses. Binding generators use these for RasterIO,              */
/* output doubles, and char** out-strings without a per-library       */
/* C wrapper. Existing adapter_call / sizeof / error entry points     */
/* are unchanged.                                                     */
/* ------------------------------------------------------------------ */

int64_t adapter_alloc(int64_t n) {
    if (n < 0) {
        set_error("adapter_alloc: negative size");
        return 0;
    }
    size_t sz = (n == 0) ? (size_t)1 : (size_t)n;
    void *p = malloc(sz);
    if (!p) {
        set_error("adapter_alloc: out of memory");
        return 0;
    }
    memset(p, 0, sz);
    return (int64_t)(intptr_t)p;
}

int64_t adapter_free(int64_t p) {
    if (p) free((void *)(intptr_t)p);
    return 0;
}

const char *adapter_load_cstr(int64_t p) {
    if (!p) return NULL;
    return (const char *)(intptr_t)p;
}

/* Copy a NUL-terminated string into the buffer at p (caller ensures
 * capacity). Mirrors adapter_load_cstr; used to build CSL argv lists
 * and to persist Arturo strings in C memory.
 */
int64_t adapter_store_cstr(int64_t p, const char *s) {
    if (!p || !s) return 0;
    size_t n = strlen(s) + 1;
    memcpy((void *)(intptr_t)p, s, n);
    return (int64_t)n;
}

/* Multi-operand memory ops. Arturo's call.external only reliably
 * passes the first integer argument, so everything with more than
 * one scalar goes through this two-string protocol (same shape as
 * adapter_call).
 *
 *   adapter_mem("u8=",  "ptr;off;val")   store integer
 *   adapter_mem("u8",   "ptr;off")       load integer → value
 *   adapter_mem("f64=", "ptr;off;3.5")   store float
 *   adapter_mem("f64",  "ptr;off")       load float → text in return_buffer
 *   adapter_mem("ptr=", "ptr;off;val")
 *   adapter_mem("ptr",  "ptr;off")
 *   adapter_mem("memset","ptr;byte;n")
 *   adapter_mem("copy", "dst;src;n")
 */
static int mem_need(const char **pp, int64_t *out) {
    skipws(pp);
    if (**pp == 0) return 0;
    *out = parse_i64(pp);
    if (**pp == ';') (*pp)++;
    return 1;
}

static unsigned char *mem_at(int64_t p, int64_t off) {
    if (!p) return NULL;
    return (unsigned char *)(intptr_t)p + (size_t)off;
}

int64_t adapter_mem(const char *op, const char *args) {
    return_buffer[0] = 0;
    last_error[0] = 0;
    if (!op || !args) {
        set_error("adapter_mem: null");
        return 0;
    }

    if (strcmp(op, "memset") == 0) {
        int64_t p = 0, byte = 0, n = 0;
        if (!mem_need(&args, &p) || !mem_need(&args, &byte) || !mem_need(&args, &n)) {
            set_error("adapter_mem: memset args");
            return 0;
        }
        if (p && n > 0) memset((void *)(intptr_t)p, (int)(byte & 0xff), (size_t)n);
        return 0;
    }
    if (strcmp(op, "copy") == 0) {
        int64_t dst = 0, src = 0, n = 0;
        if (!mem_need(&args, &dst) || !mem_need(&args, &src) || !mem_need(&args, &n)) {
            set_error("adapter_mem: copy args");
            return 0;
        }
        if (dst && src && n > 0)
            memmove((void *)(intptr_t)dst, (const void *)(intptr_t)src, (size_t)n);
        return 0;
    }

    int64_t p = 0, off = 0;
    if (!mem_need(&args, &p) || !mem_need(&args, &off)) {
        set_error("adapter_mem: ptr;off");
        return 0;
    }
    unsigned char *at = mem_at(p, off);
    if (!at) {
        set_error("adapter_mem: null ptr");
        return 0;
    }

    if (strcmp(op, "u8=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        uint8_t x = (uint8_t)v;
        memcpy(at, &x, 1);
        return 0;
    }
    if (strcmp(op, "i8=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        int8_t x = (int8_t)v;
        memcpy(at, &x, 1);
        return 0;
    }
    if (strcmp(op, "u16=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        uint16_t x = (uint16_t)v;
        memcpy(at, &x, 2);
        return 0;
    }
    if (strcmp(op, "i16=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        int16_t x = (int16_t)v;
        memcpy(at, &x, 2);
        return 0;
    }
    if (strcmp(op, "u32=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        uint32_t x = (uint32_t)v;
        memcpy(at, &x, 4);
        return 0;
    }
    if (strcmp(op, "i32=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        int32_t x = (int32_t)v;
        memcpy(at, &x, 4);
        return 0;
    }
    if (strcmp(op, "u64=") == 0 || strcmp(op, "i64=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        uint64_t x = (uint64_t)v;
        memcpy(at, &x, 8);
        return 0;
    }
    if (strcmp(op, "ptr=") == 0) {
        int64_t v = 0;
        mem_need(&args, &v);
        void *x = (void *)(intptr_t)v;
        memcpy(at, &x, sizeof(void *));
        return 0;
    }
    if (strcmp(op, "f32=") == 0) {
        double d = 0.0;
        parse_f64(&args, &d);
        float x = (float)d;
        memcpy(at, &x, 4);
        return 0;
    }
    if (strcmp(op, "f64=") == 0) {
        double d = 0.0;
        parse_f64(&args, &d);
        memcpy(at, &d, 8);
        return 0;
    }

    if (strcmp(op, "u8") == 0) {
        uint8_t v;
        memcpy(&v, at, 1);
        return (int64_t)v;
    }
    if (strcmp(op, "i8") == 0) {
        int8_t v;
        memcpy(&v, at, 1);
        return (int64_t)v;
    }
    if (strcmp(op, "u16") == 0) {
        uint16_t v;
        memcpy(&v, at, 2);
        return (int64_t)v;
    }
    if (strcmp(op, "i16") == 0) {
        int16_t v;
        memcpy(&v, at, 2);
        return (int64_t)v;
    }
    if (strcmp(op, "u32") == 0) {
        uint32_t v;
        memcpy(&v, at, 4);
        return (int64_t)v;
    }
    if (strcmp(op, "i32") == 0) {
        int32_t v;
        memcpy(&v, at, 4);
        return (int64_t)v;
    }
    if (strcmp(op, "u64") == 0 || strcmp(op, "i64") == 0) {
        uint64_t v;
        memcpy(&v, at, 8);
        return (int64_t)v;
    }
    if (strcmp(op, "ptr") == 0) {
        void *v = NULL;
        memcpy(&v, at, sizeof(void *));
        return (int64_t)(intptr_t)v;
    }
    if (strcmp(op, "f32") == 0) {
        float v;
        memcpy(&v, at, 4);
        snprintf(return_buffer, sizeof(return_buffer), "%.9g", (double)v);
        return RET_TEXT();
    }
    if (strcmp(op, "f64") == 0) {
        double v;
        memcpy(&v, at, 8);
        snprintf(return_buffer, sizeof(return_buffer), "%.17g", v);
        return RET_TEXT();
    }

    set_error("adapter_mem: unknown op");
    return 0;
}
