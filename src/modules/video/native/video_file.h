#ifndef ATHENA_VIDEO_FILE_H
#define ATHENA_VIDEO_FILE_H

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include <athena/disc_io.h>

typedef struct VideoFile {
	FILE *stdio_file;
	int fd;
	bool optical;
	bool failed;
} VideoFile;

static inline bool video_file_open(VideoFile *file, const char *path)
{
	*file = (VideoFile){.optical = athena_disc_io_path(path), .fd = -1};
	if (!file->optical) {
		file->stdio_file = fopen(path, "rb");
		return file->stdio_file != NULL;
	}
	bool locked = athena_disc_io_begin(file->optical);
	file->fd = open(path, O_RDONLY);
	athena_disc_io_end(locked);
	return file->fd >= 0;
}

static inline size_t video_file_read(VideoFile *file, void *out, size_t size)
{
	if (!file->optical)
		return fread(out, 1, size, file->stdio_file);
	if (file->failed)
		return 0;

	size_t done = 0;
	while (done < size) {
		size_t chunk = size - done;
		if (chunk > ATHENA_DISC_READ_CHUNK)
			chunk = ATHENA_DISC_READ_CHUNK;
		bool locked = athena_disc_io_begin(file->optical);
		ssize_t got = read(file->fd, (char *)out + done, chunk);
		athena_disc_io_end(locked);
		if (got <= 0) {
			file->failed = got < 0;
			break;
		}
		done += (size_t)got;
	}
	return done;
}

static inline bool video_file_rewind(VideoFile *file)
{
	if (!file->optical)
		return fseek(file->stdio_file, 0, SEEK_SET) == 0;

	bool locked = athena_disc_io_begin(file->optical);
	off_t position = lseek(file->fd, 0, SEEK_SET);
	athena_disc_io_end(locked);
	file->failed = position != 0;
	return !file->failed;
}

static inline void video_file_close(VideoFile *file)
{
	if (file->optical && file->fd >= 0) {
		bool locked = athena_disc_io_begin(file->optical);
		close(file->fd);
		athena_disc_io_end(locked);
	} else if (file->stdio_file) {
		fclose(file->stdio_file);
	}
}

#endif
