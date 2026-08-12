# arturo-ffi development tasks
#
#   make native   build the native adapter (requires libffi)
#   make test     build adapter + probe lib, run the non-interactive suite
#   make probe    build the C probe library (tests/cprobe.c)
#   make example  run examples/libc.art

.PHONY: native probe test example

native:
	bash native/build.sh

probe:
	cc -O2 -dynamiclib -o tests/libcprobe.dylib tests/cprobe.c

test: native probe
	./tests/run_tests.sh

example:
	arturo examples/libc.art
