# arturo-ffi development tasks
#
#   make native   build the native adapter (requires libffi)
#   make test     build adapter + probe lib, run the non-interactive suite
#   make probe    build the C probe library (tests/cprobe.c)
#   make example  run examples/libc.art

.PHONY: native probe test example

native:
	bash native/build.sh

UNAME := $(shell uname -s)
ifeq ($(UNAME),Darwin)
PROBE_FLAGS := -dynamiclib
PROBE_LIB := tests/libcprobe.dylib
else
PROBE_FLAGS := -shared -fPIC
PROBE_LIB := tests/libcprobe.so
endif

probe:
	cc -O2 $(PROBE_FLAGS) -o $(PROBE_LIB) tests/cprobe.c

test: native probe
	./tests/run_tests.sh

example:
	arturo examples/libc.art
