/* Own host resources outside the extracted PostgreSQL module. Its allocator
 * and writable globals have request lifetime, including PostgreSQL's caches. */
#include "runtime.h"
#include <stddef.h>
#include <stdio.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#ifndef __EMSCRIPTEN__
#include <pthread.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#endif

#define HEAP_LIMIT ((size_t)512 * 1024 * 1024)
#define INPUT_LIMIT ((size_t)128 * 1024 * 1024)

typedef union Allocation Allocation;
union Allocation {
    struct {
        Allocation *prev, *next;
        size_t size;
    } block;
    max_align_t alignment;
};

static int initialized;
static Allocation *blocks;
static size_t allocated;
static unsigned long checkpoints;
static jmp_buf escape;
static const char *failure;

static void fail(const char *message)
{
    failure = message;
    longjmp(escape, 1);
}

/* The extractor supplies LLVM symbol names from the pinned build. */
void pgwhatif_fail_service(const char *name)
{
    static char message[384];
    snprintf(message, sizeof(message),
             "{\"error\":\"planner input requires unavailable service: %.300s\"}", name);
    fail(message);
}

void pgwhatif_checkpoint(void)
{
    if (++checkpoints > 10000000)
        fail("{\"error\":\"planner request exceeded its work limit\"}");
}

void *pgwhatif_heap_malloc(size_t size)
{
    Allocation *a;
    if (size > HEAP_LIMIT - sizeof(*a) || allocated > HEAP_LIMIT - sizeof(*a) - size)
        fail("{\"error\":\"planner request exceeded its memory limit\"}");
    a = malloc(sizeof(*a) + size);
    if (!a)
        fail("{\"error\":\"unable to allocate planner memory\"}");
    a->block.prev = NULL;
    a->block.next = blocks;
    a->block.size = size;
    if (blocks)
        blocks->block.prev = a;
    blocks = a;
    allocated += sizeof(*a) + size;
    return a + 1;
}

void pgwhatif_heap_free(void *ptr)
{
    Allocation *a;
    if (!ptr)
        return;
    a = (Allocation *)ptr - 1;
    if (a->block.prev)
        a->block.prev->block.next = a->block.next;
    else
        blocks = a->block.next;
    if (a->block.next)
        a->block.next->block.prev = a->block.prev;
    allocated -= a->block.size + sizeof(*a);
    free(a);
}

void *pgwhatif_heap_realloc(void *ptr, size_t size)
{
    Allocation *old, *a;
    if (!ptr)
        return pgwhatif_heap_malloc(size);
    old = (Allocation *)ptr - 1;
    if (size > HEAP_LIMIT || allocated - old->block.size > HEAP_LIMIT - size)
        fail("{\"error\":\"planner request exceeded its memory limit\"}");
    {
        size_t previous = old->block.size;
        a = realloc(old, sizeof(*a) + size);
        if (!a)
            fail("{\"error\":\"unable to allocate planner memory\"}");
        allocated -= previous;
    }
    a->block.size = size;
    allocated += size;
    if (a->block.prev)
        a->block.prev->block.next = a;
    else
        blocks = a;
    if (a->block.next)
        a->block.next->block.prev = a;
    return a + 1;
}

void *pgwhatif_heap_calloc(size_t count, size_t size)
{
    if (size && count > HEAP_LIMIT / size)
        fail("{\"error\":\"planner request exceeded its memory limit\"}");
    size *= count;
    return memset(pgwhatif_heap_malloc(size), 0, size);
}

char *pgwhatif_heap_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    return memcpy(pgwhatif_heap_malloc(n), s, n);
}

unsigned pgwhatif_abi_version(void)
{
    return 3;
}

char *pgwhatif_request(const char *input)
{
    char *result;
    int original_errno = errno;
    if (!input || strnlen(input, INPUT_LIMIT + 1) > INPUT_LIMIT)
        return strdup("{\"error\":\"missing input or request exceeds 128 MiB\"}");
#ifndef __EMSCRIPTEN__
    pthread_mutex_lock(&lock);
#endif
    if (!initialized) {
        pgwhatif_globals(0);
        initialized = 1;
    }
    checkpoints = 0;
    failure = "{\"error\":\"planner request failed\"}";
    if (setjmp(escape) == 0)
        result = strdup(pgwhatif_compute(input));
    else
        result = strdup(failure);
    pgwhatif_globals(1);
    while (blocks)
        pgwhatif_heap_free(blocks + 1);
    allocated = 0;
#ifndef __EMSCRIPTEN__
    pthread_mutex_unlock(&lock);
#endif
    errno = original_errno;
    return result;
}

void pgwhatif_free(char *result)
{
    free(result);
}
