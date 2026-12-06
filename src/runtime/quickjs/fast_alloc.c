#include <malloc.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <quickjs.h>

#define ALIGNMENT 16
#define SMALL_MAX 1024
#define CLASSES (SMALL_MAX / ALIGNMENT)
#define ARENA_BYTES (64u * 1024u)

typedef union {
    size_t size;
    unsigned char alignment[ALIGNMENT];
} BlockHeader;

typedef struct FreeBlock FreeBlock;
struct FreeBlock {
    FreeBlock *next;
};

typedef struct Arena Arena;
struct Arena {
    Arena *next;
    size_t used;
    _Alignas(ALIGNMENT) unsigned char data[ARENA_BYTES];
};

typedef struct {
    Arena *arenas;
    FreeBlock *free_lists[CLASSES];
} FastHeap;

static size_t fast_size(const void *ptr)
{
    return ptr ? ((const BlockHeader *)ptr)[-1].size : 0;
}

static void *allocate_block(FastHeap *heap, size_t size)
{
    BlockHeader *header;
    if (size > SMALL_MAX) {
        header = memalign(ALIGNMENT, size + sizeof(*header));
        if (!header)
            return NULL;
    } else {
        FreeBlock **list = &heap->free_lists[size / ALIGNMENT - 1];
        if (*list) {
            FreeBlock *block = *list;
            *list = block->next;
            return block;
        }
        Arena *arena = heap->arenas;
        size_t span = sizeof(*header) + size;
        if (!arena || span > ARENA_BYTES - arena->used) {
            arena = memalign(ALIGNMENT, sizeof(*arena));
            if (!arena)
                return NULL;
            arena->next = heap->arenas;
            arena->used = 0;
            heap->arenas = arena;
        }
        header = (BlockHeader *)(arena->data + arena->used);
        arena->used += span;
    }
    header->size = size;
    return header + 1;
}

static void recycle_block(FastHeap *heap, void *ptr)
{
    size_t size = fast_size(ptr);
    if (size > SMALL_MAX) {
        free((BlockHeader *)ptr - 1);
    } else {
        FreeBlock **list = &heap->free_lists[size / ALIGNMENT - 1];
        FreeBlock *block = ptr;
        block->next = *list;
        *list = block;
    }
}

static size_t capacity(size_t size)
{
    if (!size || size > SIZE_MAX - sizeof(BlockHeader) - (ALIGNMENT - 1))
        return 0;
    return size <= SMALL_MAX ? (size + ALIGNMENT - 1) & ~(size_t)(ALIGNMENT - 1) : size;
}

static void *fast_malloc(JSMallocState *state, size_t size)
{
    size_t usable = capacity(size);
    if (!usable || state->malloc_size > state->malloc_limit ||
        usable + sizeof(BlockHeader) > state->malloc_limit - state->malloc_size)
        return NULL;

    FastHeap *heap = state->opaque;
    if (!heap) {
        heap = calloc(1, sizeof(*heap));
        if (!heap)
            return NULL;
    }
    void *ptr = allocate_block(heap, usable);
    if (!ptr) {
        if (!state->opaque)
            free(heap);
        return NULL;
    }
    state->opaque = heap;
    state->malloc_count++;
    state->malloc_size += usable + sizeof(BlockHeader);
    return ptr;
}

static void fast_free(JSMallocState *state, void *ptr)
{
    if (!ptr)
        return;
    FastHeap *heap = state->opaque;
    state->malloc_size -= fast_size(ptr) + sizeof(BlockHeader);
    bool last = --state->malloc_count == 0;
    if (last)
        state->opaque = NULL;
    recycle_block(heap, ptr);
    if (last) {
        while (heap->arenas) {
            Arena *arena = heap->arenas;
            heap->arenas = arena->next;
            free(arena);
        }
        free(heap);
    }
}

static void *fast_realloc(JSMallocState *state, void *ptr, size_t size)
{
    if (!ptr)
        return fast_malloc(state, size);
    if (!size) {
        fast_free(state, ptr);
        return NULL;
    }

    size_t usable = capacity(size), old = fast_size(ptr);
    size_t other = state->malloc_size - old;
    if (!usable || other > state->malloc_limit || usable > state->malloc_limit - other)
        return NULL;
    if (usable == old)
        return ptr;
    FastHeap *heap = state->opaque;
    void *replacement = allocate_block(heap, usable);
    if (!replacement)
        return NULL;
    memcpy(replacement, ptr, size < old ? size : old);
    recycle_block(heap, ptr);
    state->malloc_size = other + usable;
    return replacement;
}

JSRuntime *athena_js_new_fast_runtime(void)
{
    static const JSMallocFunctions allocator = {
        fast_malloc, fast_free, fast_realloc, fast_size,
    };
    return JS_NewRuntime2(&allocator, NULL);
}
