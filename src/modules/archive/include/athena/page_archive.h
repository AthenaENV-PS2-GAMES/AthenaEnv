#ifndef ATHENA_PAGE_ARCHIVE_H
#define ATHENA_PAGE_ARCHIVE_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    ATHENA_PAGE_OK,
    ATHENA_PAGE_IO,
    ATHENA_PAGE_FORMAT,
    ATHENA_PAGE_RANGE,
    ATHENA_PAGE_MEMORY,
} AthenaPageResult;

typedef struct AthenaPageArchive AthenaPageArchive;
typedef struct {
    unsigned width, height, bpp;
    size_t pixel_bytes, clut_bytes, compressed_bytes;
    const uint8_t *clut, *compressed;
} AthenaPackedPage;

/* Input and output cannot overlap. Success requires exactly output_size bytes. */
AthenaPageResult athena_lz4_decode(const void *input, size_t input_size,
    void *output, size_t output_size);

/* Index is validated once. One caller per open archive. Reopen after IOP reset. */
AthenaPageArchive *athena_page_archive_open(const char *path, AthenaPageResult *result);
void athena_page_archive_close(AthenaPageArchive *archive);
unsigned athena_page_archive_count(const AthenaPageArchive *archive);
/* Reads one entry. The caller frees *data on success. */
AthenaPageResult athena_page_archive_read(AthenaPageArchive *archive, unsigned index,
    void **data, size_t *size);
/* The parsed pointers borrow the entry data. */
AthenaPageResult athena_packed_page_parse(const void *data, size_t size, AthenaPackedPage *page);

#endif
