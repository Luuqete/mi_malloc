# mi_malloc

Un allocator de memoria dinámica escrito en C desde cero, con una API explícita (`mi_malloc` / `mi_free`). Es un proyecto de aprendizaje: el objetivo fue entender cómo funciona un `malloc` por dentro (tamaños de bloque, listas de libres, coalescing, devolución de páginas al sistema operativo, concurrencia), no competir con los allocators de producción.

>**Nota del nombre:** El nombre viene de "mi malloc" — me enteré después de que ya existe el famoso `mimalloc` de Microsoft. Este es un proyecto educativo hecho desde cero para aprender gestión de memoria en C.

- Tres clases de bloque según el tamaño, con **fallback en cadena**: chico → mediano → grande → `NULL`.
- Seguro entre threads (un mutex por clase) y se puede liberar desde un thread distinto al que alocó.
- Devuelve páginas al sistema operativo con `madvise` cuando quedan libres.
- Suite de tests unitarios con verificación de invariantes del heap, tests de estrés y de concurrencia.

> **No es un reemplazo de `malloc`.** No exporta `malloc`/`free`, no se puede usar con `LD_PRELOAD` y no implementa `calloc`, `realloc` ni `aligned_alloc`.

## Plataforma

- Linux x86_64, con páginas de 4 KiB.
- Requiere `pthreads` (compilar con `-pthread`).

## Uso rápido

El zip de la release trae `mimalloc.h` y `libmimalloc.so`.

```c
#include "mimalloc.h"

int main(void) {
    int *v = mi_malloc(100 * sizeof *v);
    if (v == NULL) return 1;          /* sin memoria */
    for (int i = 0; i < 100; i++) v[i] = i;
    mi_free(v);
    return 0;
}
```

```sh
gcc ejemplo.c -I. -L. -lmimalloc -Wl,-rpath,'$ORIGIN' -pthread -o ejemplo
```

## API

```c
void *mi_malloc(size_t size);
void  mi_free(void *ptr);
```

| Función | Comportamiento |
|---|---|
| `mi_malloc(n)` | Devuelve un bloque de al menos `n` bytes, alineado a 16 bytes, con contenido sin inicializar. `mi_malloc(0)` devuelve un bloque mínimo válido (nunca `NULL`). Devuelve `NULL` si no hay memoria o si `n` es tan grande que desborda. |
| `mi_free(p)` | Libera un bloque obtenido con `mi_malloc`. `mi_free(NULL)` no hace nada. |

Un **double free** de un bloque chico o mediano termina el proceso con `abort()`. En un bloque grande el comportamiento es indefinido. Liberar un puntero que no vino de `mi_malloc` también es indefinido.

## Cómo funciona

El tamaño pedido se redondea a múltiplo de 16 y se enruta así:

| Clase | Tamaño pedido | Origen de la memoria | Overhead por bloque |
|---|---|---|---|
| Chico | 0 – 16 bytes | Una página de 4096 bytes dividida en 256 slots de 16 bytes, con un bitmap de 32 bytes | 0 (sin header) |
| Mediano | 17 – 512 bytes | Reserva virtual de 64 GiB (`mmap` con `PROT_NONE`), habilitada página a página con `mprotect` | 16 bytes |
| Grande | más de 512 bytes | `mmap` directo por cada bloque, `munmap` al liberar | 16 bytes + redondeo a página |

Si una clase no puede satisfacer el pedido (slots agotados, reserva llena, o el `mmap` de la reserva falló), el pedido cae a la siguiente. Solo si las tres fallan se devuelve `NULL`.

`mi_free` decide la clase del bloque **por dirección** (si cae en la página de bloques chicos) y, si no, por un bit del header (mediano o grande). Clasificar por tamaño sería incorrecto, porque un bloque mediano entregado sin partir puede ser más grande que lo pedido.

### Bloques chicos

La página se reserva la primera vez que se pide un bloque chico. Cada bit del bitmap indica si su slot está ocupado. La búsqueda de un slot libre recorre el bitmap (32 bytes) de atrás hacia adelante, y todo el acceso está protegido por `smallMutex`.

### Bloques medianos

Cada bloque lleva un header de 16 bytes seguido del payload:

```
 ┌────────────┬────────────┬──────────────────────────┐
 │  size      │ prev_size  │  payload ...             │
 │  (8 bytes) │ (8 bytes)  │                          │
 └────────────┴────────────┴──────────────────────────┘
   bit 0 = libre           bit 0 = el bloque anterior está libre
   bit 1 = bloque mediano  (el resto es el tamaño, múltiplo de 16)
```

- **Lista de libres** doblemente enlazada, guardada dentro del payload de los bloques libres (`next_free`, `prev_free`). Inserción LIFO y búsqueda *first-fit*.
- **Split:** si el bloque elegido es más grande que lo pedido y el sobrante entra (header + 32 bytes), se parte y el sobrante vuelve a la lista.
- **Coalescing:** al liberar, el bloque se fusiona con el siguiente y con el anterior si están libres. El campo `prev_size` permite llegar al anterior sin recorrer nada.
- **Devolución de memoria:** si un bloque libre abarca páginas completas, se devuelven con `madvise(MADV_DONTNEED)`, respetando la página donde viven el header y los punteros de la lista y el header del bloque siguiente.
- Todo está protegido por `mediumMutex`.

### Bloques grandes

Cada uno es un `mmap` independiente con su header, así que no comparten estado ni necesitan lock. Al liberarlos se hace `munmap`.

## Compilar desde el código fuente

La versión de release se compila con `-DRELEASE`, que usa el header público `mimalloc.h`:

```sh
gcc -std=gnu11 -O2 -fPIC -shared -pthread -fvisibility=hidden -DRELEASE \
    mimalloc.c -o libmimalloc.so
```

El build de testing usa `mimalloc_testing.h`, que expone los internos (estructuras, constantes y estado global) que necesita la suite.

## Tests

>**NOTA IMPORTANTE:** Debido a que no es correcto testear mi propio código, las suites de tests unitarios fueron generadas con **IA**

```sh
gcc -std=gnu11 -g -O0 -Wall -Wextra -pthread v8tests.c mimalloc.c -o v8tests
./v8tests
```

Cada test corre en un proceso hijo propio, así que un `SIGSEGV`, un `abort()` o un deadlock no tumban la suite, y cada test arranca con el allocator virgen. Opciones:

| Comando                     | Qué hace                                           |
| --------------------------- | -------------------------------------------------- |
| `./v8tests`                 | Corre todos los tests                              |
| `./v8tests small`           | Solo los tests cuyo nombre contiene `small`        |
| `./v8tests --list`          | Lista los tests                                    |
| `./v8tests --fast`          | Saltea los tests lentos (estrés y threads)         |
| `./v8tests --nofork NOMBRE` | Corre un test en el mismo proceso (útil con `gdb`) |

Qué verifica la suite:

- **Invariantes del heap mediano**, recorriéndolo bloque a bloque: alineación, `prev_size`, bits de "anterior libre", ausencia de dos libres consecutivos, y que la lista de libres contenga exactamente los bloques libres.
- **Bloques chicos:** ruteo por tamaño, agotamiento y caída a mediano, reutilización de slots, double free.
- **Fallback:** falla del `mmap` de la reserva, reserva mediana llena y falta total de memoria.
- **Páginas devueltas al SO**, comprobadas con `mincore`, con distintos desfases del payload respecto de la página.
- **Estrés y concurrencia:** operaciones aleatorias, fragmentación, varios threads, liberación cruzada entre threads y una prueba de que nunca se entrega dos veces el mismo slot chico.

Para activar el test de agotamiento de la reserva mediana, compilar con una reserva chica:

```sh
gcc -std=gnu11 -g -O0 -pthread -DREGION_SIZE='(256UL*1024)' \
    v8tests.c mimalloc.c -o v8_small
```

## Limitaciones conocidas

- **No es un reemplazo de `malloc`:** sin `calloc`, `realloc` ni `aligned_alloc`.
- **El umbral de 512 bytes es bajo.** Cualquier pedido mayor hace su propio `mmap`/`munmap` y ocupa al menos una página de 4 KiB, así que hay un salto de rendimiento y de memoria justo por encima de ese tamaño.
- **Tamaño de página fijo en 4096.** En plataformas con páginas más grandes (por ejemplo ARM64 con páginas de 16 o 64 KiB) `mprotect` y `madvise` no funcionarían correctamente.
- **La reserva virtual de 64 GiB** puede fallar con `RLIMIT_AS` bajo o con `vm.overcommit_memory=2`. En ese caso los pedidos medianos caen a bloques grandes.
- **Double free de bloques grandes:** comportamiento indefinido. La detección en bloques medianos es de mejor esfuerzo (si el bloque ya se fusionó con un vecino, su header viejo puede ser basura).
- **Data race formal** en `mi_free`: lee el rango de la sección chica (`smallSectionStart` / `smallSectionEnd`) sin tomar el mutex mientras `smallMalloc` puede estar creándola.
- **Fragmentación:** *first-fit* con lista LIFO, sin bins por tamaño; la búsqueda es lineal en la cantidad de bloques libres.
- **Debug:** compilar con `-DDEBUGGIN=1` imprime trazas con `printf` en cada operación. Es muy lento y solo sirve para depurar.

## Archivos

| Archivo              | Contenido |
|---|---|
| `mimalloc.h`         | Header público (solo la API) |
| `mimalloc_testing.h` | Header de testing, con los internos |
| `mimalloc.c`         | Implementación |
| `vntests.c`          | Suite de tests unitarios (2 <= n <= 8) |

## Licencia

Ver [LICENSE](LICENSE).
