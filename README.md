# arturo-ffi

A generic, signature-driven foreign-function interface for Arturo. One
native adapter (`native/ffi_adapter.c`, built as `libarturo_ffi.dylib`)
turns a single text protocol crossing into an arbitrary C call through
libffi.

Arturo's stock FFI takes two primitive arguments, has no structs, and
re-opens the library on every call (~126 µs). This adapter keeps the
target library resident, caches parsed signatures, and makes every
foreign call cost exactly one `call.external` crossing.

```bash
make native     # build the adapter (needs libffi)
make test       # build adapter + probe lib, run the suite
arturo examples/libc.art
```

```arturo
import "ffi"

do [
    print ffiCall "m" "cos" "f64" ["f64"] @[0.0]      ; 1.0
]
```

## The protocol

A call target is one string:

```
Lib::Symbol|retType|argType,argType,...
```

`Lib::` is optional; it names a library (or a path), resolved once and
cached. With no prefix, the symbol is looked up in the main program.

Types are plain strings:

```
void  bool  i8 u8 i16 u16 i32 u32 i64 u64  f32 f64  ptr  str
<StructName>{field:type;field:type;...}     ; struct by value
"elem[count]"                               ; fixed array (f32[4], str[32])
```

`adapter_call` returns an int64 in x0. For integer/boolean/pointer
results that *is* the result; for floating/string/struct results it is
a pointer to a static buffer holding the text form.

```
adapter_call("m::cos|f64|f64", "0.0")
adapter_call("probe::draw_rect|void|i32,i32,i32,i32,Color{r:u8;g:u8;b:u8;a:u8}",
             "230;41;55;255;{r=230;g=41;b=55;a=255}")
```

## The two layers

Low-level primitives (what a binding generator composes):

| name | purpose |
|---|---|
| `ffiRawCall` / `ffiRawCallS` | one crossing; integer vs string result |
| `ffiEncodeArgs` / `ffiEncodeValue` | Arturo values -> protocol text |
| `ffiDecodeValue` / `ffiDecodeStruct` | protocol text -> Arturo values |
| `ffiStructs` | struct layout table (name -> fields) |
| `ffiStructSig` | struct name -> full inline signature |
| `ffiSizeof` | ABI size of a type signature |
| `ffiError` / `ffiAdapterVersion` | diagnostics |
| `ffiAlloc` / `ffiFree` / `ffiLoadCString` | native buffers (one integer arg) |
| `ffiMemI` / `adapter_mem` | multi-scalar load/store via two strings |
| `ffiLoad*` / `ffiStore*` / `ffiMemset` / `ffiCopy` | typed buffers and `char**` out-slots |

High level:

```arturo
ffiStructs: #[ "Vec2": [[x "f32"] [y "f32"]] ]

v: ffiCall "probe" "probe_make_vec2" "Vec2" ["f32" "f32"] @[3.0 4.0]
```

Struct types are referenced by name (registered in `ffiStructs`); the
target string is expanded automatically.

## Built-in coercions

Arturo's native `:color` value passed to a struct named `Color` becomes
`{r g b a}`; a block `[x y]` becomes any struct's positional fields.

## Library discovery

`ARTURO_FFI_PATH` (colon-separated directories) is searched first;
`ARTURO_FFI_NATIVE` overrides the adapter path itself.

## Why one adapter instead of N wrappers

The signature string is simultaneously the schema, the documentation,
and the ABI description. The generator, the C side, and the
size/offset verification all agree on that one string, so a library
with an ordinary C ABI is bound mechanically rather than wrapper by
wrapper.
