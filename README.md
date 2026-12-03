
# mi_malloc

A dynamic memory allocator written in C from scratch with an explicit API (`mi_malloc` / `mi_free`). This is a learning project: the goal was to understand how `malloc` works under the hood (block sizes, free lists, coalescing, returning pages to the OS, concurrency), not to compete with production allocators.

> **Note on the name:** The name comes from *"mi malloc"* ("my malloc" in Spanish) — I only found out later that Microsoft's well-known `mimalloc` already exists. This is an independent educational project built from scratch to learn memory management in C.

- Three size classes with **chained fallback**: small → medium → large → `NULL`.
- Thread-safe (one mutex per size class) and supports cross-thread freeing (freeing from a different thread than the one that allocated the block).
- Returns unused pages back to the operating system via `madvise`.
- Unit test suite featuring heap invariant checks, stress tests, and concurrency tests.

> **Not a drop-in replacement for `malloc`.** It does not export `malloc`/`free`, cannot be used with `LD_PRELOAD`, and does not implement `calloc`, `realloc`, or `aligned_alloc`.

## Platform

- Linux x86_64 with 4 KiB pages.
- Requires `pthreads` (compile with `-pthread`).

## Quick Start

The release archive includes `mimalloc.h` and `libmimalloc.so`.

```c
#include "mimalloc.h"

int main(void) {
    int *v = mi_malloc(100 * sizeof *v);
    if (v == NULL) return 1;          /* out of memory */
    for (int i = 0; i < 100; i++) v[i] = i;
    mi_free(v);
    return 0;
}
````

Bash

```
gcc example.c -I. -L. -lmimalloc -Wl,-rpath,'$ORIGIN' -pthread -o example
```

## API

C

```
void *mi_malloc(size_t size);
void  mi_free(void *ptr);
```

|**Function**|**Behavior**|
|---|---|
|`mi_malloc(n)`|Returns a 16-byte aligned block of at least `n` bytes with uninitialized contents. `mi_malloc(0)` returns a valid minimum-sized block (never `NULL`). Returns `NULL` if out of memory or if `n` is large enough to overflow.|
|`mi_free(p)`|Frees a block previously obtained from `mi_malloc`. `mi_free(NULL)` is a no-op.|

A **double free** on a small or medium block terminates the process with `abort()`. On a large block, behavior is undefined. Freeing a pointer that did not come from `mi_malloc` is also undefined.

## How It Works

Requested sizes are rounded up to a multiple of 16 and routed as follows:

|**Class**|**Requested Size**|**Memory Source**|**Per-Block Overhead**|
|---|---|---|---|
|Small|0 – 16 bytes|A single 4096-byte page split into 256 16-byte slots, tracked by a 32-byte bitmap|0 (headerless)|
|Medium|17 – 512 bytes|64 GiB virtual reservation (`mmap` with `PROT_NONE`), committed page-by-page with `mprotect`|16 bytes|
|Large|> 512 bytes|Direct `mmap` per allocation, `munmap` on free|16 bytes + page rounding|

If a size class cannot fulfill the request (exhausted slots, full reservation, or failed reservation `mmap`), the request falls back to the next class. It only returns `NULL` if all three fail.

`mi_free` determines a block's class **by address** (checking whether it falls within the small-block page) and otherwise by a header bit (medium vs. large). Classifying by requested size would be incorrect, as an unsplit medium block can be larger than the original request.

### Small Blocks

The backing page is mapped on the first small allocation request. Each bit in the bitmap indicates whether its corresponding slot is in use. Free slot lookup scans the 32-byte bitmap from back to front, with all access serialized by `smallMutex`.

### Medium Blocks

Each block consists of a 16-byte header followed by its payload:

```
 ┌────────────┬────────────┬──────────────────────────┐
 │  size      │ prev_size  │  payload ...             │
 │  (8 bytes) │ (8 bytes)  │                          │
 └────────────┴────────────┴──────────────────────────┘
   bit 0 = free            bit 0 = previous block is free
   bit 1 = medium block    (remaining bits store size, multiple of 16)
```

- **Free list:** Doubly linked list stored inline inside the payload of free blocks (`next_free`, `prev_free`), using LIFO insertion and _first-fit_ search.
    
- **Splitting:** If the selected block is larger than requested and the remainder can fit a new block (header + 32 bytes), it is split and the remainder is returned to the free list.
    
- **Coalescing:** On free, the block merges with adjacent next and previous blocks if they are free. The `prev_size` field allows jumping directly to the previous block without traversal.
    
- **Returning memory to the OS:** If a free block spans whole pages, those pages are released via `madvise(MADV_DONTNEED)`, preserving the pages holding the block's header, free-list pointers, and the next block's header.
    
- All operations are protected by `mediumMutex`.
    

### Large Blocks

Each large block is backed by its own independent `mmap` with its own header, so there is no shared state and no locking required. Freeing simply calls `munmap`.

## Building from Source

The release build is compiled with `-DRELEASE`, which exposes the public header `mimalloc.h`:

Bash

```
gcc -std=gnu11 -O2 -fPIC -shared -pthread -fvisibility=hidden -DRELEASE \
    mimalloc.c -o libmimalloc.so
```

The testing build uses `mimalloc_testing.h`, which exposes internal structures, constants, and global state required by the test suite.

## Tests

> **IMPORTANT NOTE:** To avoid author bias when testing my own code, the unit test suites were generated using **AI**.

```
Bash

gcc -std=gnu11 -g -O0 -Wall -Wextra -pthread v8tests.c mimalloc.c -o v8tests
./v8tests
```

Each test runs in its own forked child process so a `SIGSEGV`, `abort()`, or deadlock does not crash the entire suite, and every test starts with a clean allocator state. Available options:

| **Command**               | **Description**                                  |
| ------------------------- | ------------------------------------------------ |
| `./v8tests`               | Run all tests                                    |
| `./v8tests small`         | Run only tests whose name contains `small`       |
| `./v8tests --list`        | List all available tests                         |
| `./v8tests --fast`        | Skip slow tests (stress and multithreaded tests) |
| `./v8tests --nofork NAME` | Run a single test in-process (useful with `gdb`) |

What the suite verifies:

- **Medium heap invariants:** Walks the heap block-by-block checking alignment, `prev_size` consistency, "previous free" flags, absence of adjacent uncoalesced free blocks, and exact parity between free blocks in memory and the free list.
    
- **Small blocks:** Size routing, slot exhaustion and fallback to medium, slot reuse, and double-free detection.
    
- **Fallback paths:** Reservation `mmap` failure, full medium reservation, and total out-of-memory conditions.
    
- **Pages returned to the OS:** Verified via `mincore` across different payload-to-page offsets.
    
- **Stress & concurrency:** Randomized allocation/free workloads, fragmentation scenarios, multithreaded contention, cross-thread frees, and verifying that the same small slot is never handed out twice simultaneously.
    

To trigger the medium reservation exhaustion test, compile with a small reservation size:

Bash

```
gcc -std=gnu11 -g -O0 -pthread -DREGION_SIZE='(256UL*1024)' \
    v8tests.c mimalloc.c -o v8_small
```

## Known Limitations

- **Not a `malloc` replacement:** Lacks `calloc`, `realloc`, and `aligned_alloc`.
    
- **Low 512-byte threshold:** Any request above 512 bytes triggers its own `mmap`/`munmap` and consumes at least one 4 KiB page, creating a performance and memory overhead jump right past that cutoff.
    
- **Hardcoded 4096-byte page size:** On platforms with larger page sizes (e.g., ARM64 configured with 16 KiB or 64 KiB pages), `mprotect` and `madvise` calls will not align properly.
    
- **64 GiB virtual reservation:** Can fail under a low `RLIMIT_AS` or when `vm.overcommit_memory=2`. In those cases, medium requests fall back to large blocks.
    
- **Double free on large blocks:** Undefined behavior. Detection on medium blocks is best-effort (if a block has already coalesced with a neighbor, its old header may contain stale data).
    
- **Formal data race in `mi_free`:** Reads the small-section bounds (`smallSectionStart` / `smallSectionEnd`) without acquiring the mutex while `smallMalloc` may concurrently initialize them.
    
- **Fragmentation:** Uses _first-fit_ on a single LIFO free list without size-segregated bins, making search linear in the number of free blocks.
    
- **Debug logging:** Compiling with `-DDEBUGGIN=1` prints `printf` traces on every operation. It is very slow and meant strictly for debugging.
    

## Files

| **File**             | **Description**                                       |
| -------------------- | ----------------------------------------------------- |
| `mimalloc.h`         | Public header (API only)                              |
| `mimalloc_testing.h` | Testing header exposing internal structures and state |
| `mimalloc.c`         | Allocator implementation                              |
| `vntests.c`          | Unit test suite (2 <= n <= 8)                         |

## License

See [LICENSE](LICENSE).
