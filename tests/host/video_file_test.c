#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <athena/disc_io.h>

static bool locked;
static unsigned acquisitions, transactions;
static size_t cursor, length, short_limit, fail_at;
static bool fail_open, fail_seek;

bool athena_disc_io_path(const char *path)
{
	return strcmp(path, "clip.m2v") == 0;
}

bool athena_disc_io_begin(bool optical)
{
	assert(optical && !locked);
	locked = true;
	acquisitions++;
	return true;
}

void athena_disc_io_end(bool acquired)
{
	assert(acquired && locked && acquisitions == transactions);
	locked = false;
}

static void transaction(void)
{
	assert(locked && ++transactions == acquisitions);
}

static int mock_open(const char *path, int flags)
{
	transaction();
	assert(strcmp(path, "clip.m2v") == 0 && flags == O_RDONLY);
	return fail_open ? -1 : 0; /* Zero is a valid descriptor. */
}

static ssize_t mock_read(int fd, void *out, size_t size)
{
	transaction();
	assert(fd == 0 && size > 0 && size <= ATHENA_DISC_READ_CHUNK);
	if (cursor == fail_at)
		return -1;
	if (size > length - cursor)
		size = length - cursor;
	if (size > short_limit)
		size = short_limit;
	for (size_t i = 0; i < size; i++)
		((unsigned char *)out)[i] = (unsigned char)(cursor++ % 251);
	return (ssize_t)size;
}

static off_t mock_lseek(int fd, off_t offset, int whence)
{
	transaction();
	assert(fd == 0 && offset == 0 && whence == SEEK_SET);
	if (fail_seek)
		return -1;
	cursor = 0;
	return 0;
}

static int mock_close(int fd)
{
	transaction();
	assert(fd == 0);
	return 0;
}

#define open mock_open
#define read mock_read
#define lseek mock_lseek
#define close mock_close
#include "../../src/modules/video/native/video_file.h"

int main(void)
{
	VideoFile file;
	unsigned char buffer[64 * 1024];

	short_limit = ATHENA_DISC_READ_CHUNK;
	length = sizeof(buffer) + 701;
	fail_at = (size_t)-1;
	assert(video_file_open(&file, "clip.m2v") && file.optical);
	assert(video_file_read(&file, buffer, sizeof(buffer)) == sizeof(buffer));
	assert(acquisitions == 5); /* Open and four separate reads. */
	assert(video_file_read(&file, buffer, sizeof(buffer)) == 701);
	assert(acquisitions == 7 && !file.failed); /* Tail then EOF. */
	assert(video_file_read(&file, buffer, sizeof(buffer)) == 0 && !file.failed);

	/* Rewind at EOF, then refill even if every read comes back short. */
	assert(video_file_rewind(&file));
	short_limit = 10000;
	assert(video_file_read(&file, buffer, sizeof(buffer)) == sizeof(buffer));
	assert(acquisitions == 16);
	for (size_t i = 0; i < sizeof(buffer); i++)
		assert(buffer[i] == i % 251);

	assert(video_file_rewind(&file));
	fail_at = short_limit;
	assert(video_file_read(&file, buffer, sizeof(buffer)) == short_limit);
	assert(file.failed && acquisitions == 19);
	assert(video_file_read(&file, buffer, sizeof(buffer)) == 0 && acquisitions == 19);
	fail_seek = true;
	assert(!video_file_rewind(&file) && file.failed);
	fail_seek = false;
	assert(video_file_rewind(&file) && !file.failed);
	video_file_close(&file);
	assert(!locked && acquisitions == 22);

	fail_open = true;
	assert(!video_file_open(&file, "clip.m2v"));
	video_file_close(&file);
	assert(!locked && acquisitions == 23);

	assert(video_file_open(&file, "/dev/null") && !file.optical);
	assert(video_file_read(&file, buffer, sizeof(buffer)) == 0);
	assert(video_file_rewind(&file));
	video_file_close(&file);
	assert(acquisitions == 23);
	puts("video file I/O: PASS");
	return 0;
}
