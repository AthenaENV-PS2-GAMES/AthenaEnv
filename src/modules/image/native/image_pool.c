#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <athena/graphics.h>
#include <athena/image.h>

#if ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_IMAGE
#include <athena/memory_tags.h>
#endif

#define CLUT_BYTES 1024u

typedef struct {
    AthenaImagePool *pool;
    uint8_t *pixels;
    bool used;
} ImageSlot;

struct AthenaImagePool {
    uint8_t *storage;
    size_t pixel_bytes;
    AthenaImagePoolStats stats;
    ImageSlot slots[];
};

AthenaImagePool *athena_image_pool_create(unsigned slots, size_t pixel_bytes)
{
    if (!slots || !pixel_bytes || pixel_bytes > 1024u * 1024u ||
        slots > (SIZE_MAX - sizeof(AthenaImagePool)) / sizeof(ImageSlot))
        return NULL;
    pixel_bytes = (pixel_bytes + 127) & ~(size_t)127;
    size_t stride = pixel_bytes + CLUT_BYTES;
    if (slots > SIZE_MAX / stride)
        return NULL;

    AthenaImagePool *pool = calloc(1, sizeof(*pool) + slots * sizeof(ImageSlot));
    if (!pool)
        return NULL;
    pool->storage = memalign(128, slots * stride);
    if (!pool->storage) {
        free(pool);
        return NULL;
    }

    pool->pixel_bytes = pixel_bytes;
    pool->stats.slots = slots;
    for (unsigned i = 0; i < slots; i++) {
        pool->slots[i].pool = pool;
        pool->slots[i].pixels = pool->storage + i * stride;
    }
    return pool;
}

bool athena_image_pool_destroy(AthenaImagePool *pool)
{
    if (!pool)
        return true;
    if (pool->stats.used)
        return false;
    free(pool->storage);
    free(pool);
    return true;
}

void athena_image_pool_stats(const AthenaImagePool *pool, AthenaImagePoolStats *out)
{
    if (out)
        *out = pool ? pool->stats : (AthenaImagePoolStats){0};
}

static void release_slot(void *owner)
{
    ImageSlot *slot = owner;
    slot->used = false;
    slot->pool->stats.used--;
}

AthenaImage *athena_image_pool_acquire(AthenaImagePool *pool, unsigned width,
    unsigned height, unsigned bpp)
{
    if (!pool)
        return NULL;

    for (unsigned i = 0; i < pool->stats.slots; i++) {
        ImageSlot *slot = &pool->slots[i];
        if (slot->used)
            continue;
        AthenaImage *image = athena_image_create_indexed_borrowed(width, height, bpp,
            slot->pixels, pool->pixel_bytes, slot->pixels + pool->pixel_bytes,
            bpp == 4 ? 64 : CLUT_BYTES);
        if (!image)
            break;

        slot->used = true;
        image->surface->PartialUpload = 1;
        image->pixel_owner = slot;
        image->release_pixel_owner = release_slot;
        if (++pool->stats.used > pool->stats.peak)
            pool->stats.peak = pool->stats.used;
        return image;
    }
    pool->stats.failures++;
    return NULL;
}

static AthenaPageResult decode_into(AthenaImage *image, const AthenaPackedPage *page)
{
    AthenaPageResult result = athena_lz4_decode(page->compressed, page->compressed_bytes,
        image->surface->Mem, page->pixel_bytes);
    if (result != ATHENA_PAGE_OK)
        return result;
    size_t padded_bytes = (page->pixel_bytes + 15) & ~(size_t)15;
    memset((uint8_t *)image->surface->Mem + page->pixel_bytes, 0, padded_bytes - page->pixel_bytes);
    memcpy(image->surface->Clut, page->clut, page->clut_bytes);
    return ATHENA_PAGE_OK;
}

AthenaPageResult athena_image_pool_decode_page(AthenaImagePool *pool, const void *data,
    size_t size, AthenaImage **out)
{
    if (!out)
        return ATHENA_PAGE_RANGE;
    *out = NULL;
    AthenaPackedPage page;
    AthenaPageResult result = athena_packed_page_parse(data, size, &page);
    if (result != ATHENA_PAGE_OK)
        return result;
    AthenaImage *image = athena_image_pool_acquire(pool, page.width, page.height, page.bpp);
    if (!image)
        return ATHENA_PAGE_MEMORY;

    result = decode_into(image, &page);
    if (result != ATHENA_PAGE_OK) {
        athena_image_destroy(image);
        return result;
    }
    *out = image;
    return ATHENA_PAGE_OK;
}

static void release_heap_page(void *owner)
{
    free(owner);
}

AthenaPageResult athena_image_decode_page(const void *data, size_t size, AthenaImage **out)
{
    if (!out)
        return ATHENA_PAGE_RANGE;
    *out = NULL;
    AthenaPackedPage page;
    AthenaPageResult result = athena_packed_page_parse(data, size, &page);
    if (result != ATHENA_PAGE_OK)
        return result;

    size_t surface_bytes = athena_surface_size(page.width, page.height,
        page.bpp == 4 ? GS_PSM_T4 : GS_PSM_T8);
    if (surface_bytes < page.pixel_bytes)
        surface_bytes = page.pixel_bytes;
    size_t pixel_bytes = (surface_bytes + 127) & ~(size_t)127;
    size_t clut_bytes = page.bpp == 4 ? 64 : CLUT_BYTES;
    uint8_t *storage = memalign(128, pixel_bytes + clut_bytes);
    if (!storage)
        return ATHENA_PAGE_MEMORY;
    memset(storage + page.pixel_bytes, 0, pixel_bytes - page.pixel_bytes);
    AthenaImage *image = athena_image_create_indexed_borrowed(page.width, page.height, page.bpp,
        storage, pixel_bytes, storage + pixel_bytes, clut_bytes);
    if (!image) {
        free(storage);
        return ATHENA_PAGE_FORMAT;
    }
    image->pixel_owner = storage;
    image->release_pixel_owner = release_heap_page;
    image->surface->PartialUpload = 1;

    result = decode_into(image, &page);
    if (result != ATHENA_PAGE_OK) {
        athena_image_destroy(image);
        return result;
    }
    *out = image;
    return ATHENA_PAGE_OK;
}
