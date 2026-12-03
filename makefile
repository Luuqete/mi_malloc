CFLAGS = -Wall -Wextra
ASAN = -fsanitize=address,undefined
TSAN = -fsanitize=thread
SMALL_REGION = -DREGION_SIZE='(256UL*1024)'
DEBUGGIN=-DDEBUGGIN=1
testAsan:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(ASAN) -o v8tests

testThread:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(TSAN) -o v8tests

testSmall:
	gcc mimalloc.c v8tests.c $(CFLAGS) $(SMALL_REGION) -o v8tests

testDebuggin:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(DEBUGGIN) -o v8tests

testMinimal:
	gcc mimalloc.c minimalTest.c $(CFLAGS) $(DEBUGGIN) -o v8tests

v2tests:
	gcc mimalloc.c v2tests.c $(CFLAGS) -o v2tests

v3tests:
	gcc mimalloc.c v3tests.c $(CFLAGS) -o v3tests

v4tests:
	gcc mimalloc.c v4tests.c $(CFLAGS) -o v4tests

v5tests:
	gcc mimalloc.c v5tests.c $(CFLAGS) -o v5tests

v6tests:
	gcc mimalloc.c v6tests.c $(CFLAGS) -o v6tests

v7tests:
	gcc mimalloc.c v7tests.c $(CFLAGS) -o v7tests

v8tests:
	gcc mimalloc.c v8tests.c $(CFLAGS) -o v8tests

test:
	gcc mimalloc.c v7tests.c $(CFLAGS) -o v8tests
	
release:
	gcc -c -fPIC mimalloc.c -o mimalloc.o
	gcc -shared -DRELEASE mimalloc.o -o libmimalloc.so
