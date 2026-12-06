#ifndef ATHENA_DISC_IO_H
#define ATHENA_DISC_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ATHENA_DISC_READ_CHUNK 16384u

typedef struct {
    unsigned acquisitions;
    uint64_t wait_ticks;
} AthenaDiscIoStats;

/* Opt-in coordination for cdfs:/ and cdrom paths (also relative to CWD).
 * Thread context only. Limit each transaction to ATHENA_DISC_READ_CHUNK
 * bytes and release the returned token once. Locks are not recursive. */
bool athena_disc_io_path(const char *path);
bool athena_disc_io_begin(bool optical);
void athena_disc_io_end(bool acquired);
bool athena_disc_io_set_enabled(bool enabled);
void athena_disc_io_stats(AthenaDiscIoStats *out);

#endif
