#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <athena/iop_manager.h>
#include <athena/disc_io.h>
#include <athena/page_archive.h>

#define PAGE_HEADER_BYTES 24u
#define PAGE_LIMIT (1024u * 1024u)
#define PAGE_ENTRY_LIMIT (PAGE_LIMIT + PAGE_LIMIT / 255 + 16 + 1024 + PAGE_HEADER_BYTES)
#define INDEX_LIMIT 65536u

typedef struct {
    uint32_t offset, bytes;
} PageEntry;

struct AthenaPageArchive {
    int fd;
    bool optical;
    unsigned count, reset;
    PageEntry entries[];
};

static uint32_t le32(const uint8_t *value)
{
    return value[0] | (uint32_t)value[1] << 8 |
        (uint32_t)value[2] << 16 | (uint32_t)value[3] << 24;
}

static int read_all(int fd, void *data, size_t size, bool optical)
{
    uint8_t *cursor = data;
    while (size) {
        bool locked = athena_disc_io_begin(optical);
        size_t chunk = optical && size > ATHENA_DISC_READ_CHUNK ? ATHENA_DISC_READ_CHUNK : size;
        ssize_t length = read(fd, cursor, chunk);
        athena_disc_io_end(locked);
        if (length <= 0)
            return -1;
        cursor += length;
        size -= length;
    }
    return 0;
}

static int lz4_length(const uint8_t **source, const uint8_t *end, size_t limit, size_t *length)
{
    if (*length > limit)
        return -1;
    if (*length < 15)
        return 0;
    unsigned byte;
    do {
        if (*source == end)
            return -1;
        byte = *(*source)++;
        if (byte > limit - *length)
            return -1;
        *length += byte;
    } while (byte == 255);
    return 0;
}

AthenaPageResult athena_lz4_decode(const void *input, size_t input_size,
    void *output, size_t output_size)
{
    if (!input || !output || !input_size || input_size > PTRDIFF_MAX ||
        output_size > PTRDIFF_MAX)
        return ATHENA_PAGE_RANGE;
    const uint8_t *src = input, *end = src + input_size;
    uint8_t *dst = output, *limit = dst + output_size;

    while (src != end) {
        unsigned token = *src++;
        size_t literals = token >> 4;
        if (lz4_length(&src, end, limit - dst, &literals) < 0 ||
            literals > (size_t)(end - src))
            return ATHENA_PAGE_FORMAT;
        memcpy(dst, src, literals);
        dst += literals;
        src += literals;
        if (src == end)
            return dst == limit ? ATHENA_PAGE_OK : ATHENA_PAGE_FORMAT;
        if (end - src < 2 || limit - dst < 4)
            return ATHENA_PAGE_FORMAT;

        size_t distance = src[0] | (size_t)src[1] << 8;
        src += 2;
        size_t match = token & 15;
        if (!distance || distance > (size_t)(dst - (uint8_t *)output) ||
            lz4_length(&src, end, limit - dst - 4, &match) < 0)
            return ATHENA_PAGE_FORMAT;
        match += 4;
        const uint8_t *previous = dst - distance;
        if (distance == 1) {
            memset(dst, *previous, match);
            dst += match;
            continue;
        }
        if (distance >= 8) {
            for (; match >= 8; match -= 8, dst += 8, previous += 8)
                memcpy(dst, previous, 8);
        }
        while (match--)
            *dst++ = *previous++;
    }
    return ATHENA_PAGE_FORMAT;
}

AthenaPageArchive *athena_page_archive_open(const char *path, AthenaPageResult *result)
{
    AthenaPageArchive *archive = NULL;
    AthenaPageResult status = ATHENA_PAGE_IO;
    unsigned reset = iopman_reset_count();
    bool optical = athena_disc_io_path(path);
    bool locked = athena_disc_io_begin(optical);
    int fd = path ? open(path, O_RDONLY) : -1;
    athena_disc_io_end(locked);
    if (fd < 0)
        goto done;

    uint8_t header[8];
    off_t length = lseek(fd, 0, SEEK_END);
    if (length < 0 || lseek(fd, 0, SEEK_SET) != 0)
        goto done;
    status = ATHENA_PAGE_FORMAT;
    if (length < (off_t)sizeof(header) || read_all(fd, header, sizeof(header), optical) ||
        (memcmp(header, "ATPK", 4) && memcmp(header, "CF2K", 4)))
        goto done;
    uint32_t count = le32(header + 4);
    if (!count || count > INDEX_LIMIT || 8 + count * 8 > (uint64_t)length)
        goto done;
    archive = malloc(sizeof(*archive) + count * sizeof(PageEntry));
    if (!archive) {
        status = ATHENA_PAGE_MEMORY;
        goto done;
    }
    archive->fd = fd;
    archive->count = count;
    archive->reset = reset;
    archive->optical = optical;
    uint8_t *index = (uint8_t *)archive->entries;
    if (read_all(fd, index, count * 8, optical))
        goto done;
    uint32_t end = 8 + count * 8;
    for (unsigned i = 0; i < count; i++) {
        uint32_t offset = le32(index + i * 8);
        uint32_t bytes = le32(index + i * 8 + 4);
        if (offset < end || bytes < PAGE_HEADER_BYTES || bytes > PAGE_ENTRY_LIMIT ||
            (uint64_t)offset + bytes > (uint64_t)length || offset > INT32_MAX - bytes)
            goto done;
        archive->entries[i] = (PageEntry){offset, bytes};
        end = offset + bytes;
    }
    status = ATHENA_PAGE_OK;

done:
    if (status != ATHENA_PAGE_OK) {
        free(archive);
        archive = NULL;
        if (fd >= 0 && reset == iopman_reset_count())
            close(fd);
    }
    if (result)
        *result = status;
    return archive;
}

void athena_page_archive_close(AthenaPageArchive *archive)
{
    if (!archive)
        return;
    if (archive->reset == iopman_reset_count())
        close(archive->fd);
    free(archive);
}

unsigned athena_page_archive_count(const AthenaPageArchive *archive)
{
    return archive ? archive->count : 0;
}

AthenaPageResult athena_page_archive_read(AthenaPageArchive *archive, unsigned index,
    void **data, size_t *size)
{
    if (!archive || !data || !size || index >= archive->count)
        return ATHENA_PAGE_RANGE;
    *data = NULL;
    *size = 0;
    if (archive->reset != iopman_reset_count())
        return ATHENA_PAGE_IO;

    PageEntry entry = archive->entries[index];
    void *buffer = malloc(entry.bytes);
    if (!buffer)
        return ATHENA_PAGE_MEMORY;
    bool locked = athena_disc_io_begin(archive->optical);
    off_t offset = lseek(archive->fd, entry.offset, SEEK_SET);
    athena_disc_io_end(locked);
    if (offset != entry.offset ||
        read_all(archive->fd, buffer, entry.bytes, archive->optical)) {
        free(buffer);
        return ATHENA_PAGE_IO;
    }
    *data = buffer;
    *size = entry.bytes;
    return ATHENA_PAGE_OK;
}

AthenaPageResult athena_packed_page_parse(const void *data, size_t size, AthenaPackedPage *page)
{
    const uint8_t *header = data;
    if (!header || !page || size < PAGE_HEADER_BYTES ||
        (memcmp(header, "ATPG", 4) && memcmp(header, "CF2P", 4)))
        return ATHENA_PAGE_FORMAT;
    uint32_t dimensions = le32(header + 4);
    unsigned width = dimensions & 0xffff, height = dimensions >> 16;
    unsigned bpp = le32(header + 8);
    if (!width || width > 1024 || !height || height > 1024 ||
        (bpp != 4 && bpp != 8) || (bpp == 4 && width % 2))
        return ATHENA_PAGE_FORMAT;

    size_t pixels = le32(header + 12), clut = le32(header + 16);
    size_t compressed = le32(header + 20);
    if (pixels != width * height * bpp / 8 || clut != (bpp == 4 ? 64 : 1024) ||
        clut > size - PAGE_HEADER_BYTES || compressed != size - PAGE_HEADER_BYTES - clut ||
        !compressed || compressed > pixels + pixels / 255 + 16)
        return ATHENA_PAGE_FORMAT;
    const uint8_t *palette = header + PAGE_HEADER_BYTES;
    for (size_t i = 3; i < clut; i += 4) {
        if (palette[i] > 128)
            return ATHENA_PAGE_FORMAT;
    }
    *page = (AthenaPackedPage){width, height, bpp, pixels, clut, compressed,
        palette, palette + clut};
    return ATHENA_PAGE_OK;
}
