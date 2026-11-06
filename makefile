CFLAGS = -Wall -Wextra
ASAN = -fsanitize=address,undefined
TSAN = -fsanitize=thread
SMALL_REGION = -DREGION_SIZE='(256UL*1024)'
DEBUGGIN=-DDEBUGGIN=1
testAsan:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(ASAN) -o v7tests

testThread:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(TSAN) -o v7tests

testSmall:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(SMALL_REGION) -o v7tests

testDebuggin:
	gcc mimalloc.c v7tests.c $(CFLAGS) $(DEBUGGIN) -o v7tests

test:
	gcc mimalloc.c v7tests.c $(CFLAGS) -o v7tests
