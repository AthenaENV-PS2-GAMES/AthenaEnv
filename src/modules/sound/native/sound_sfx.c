#include <limits.h>
#include <fcntl.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <kernel.h>
#include <delaythread.h>
#include <sifrpc.h>
#include <audsrv.h>

#include <athena/debug.h>
#include <athena/disc_io.h>
#include <athena/iop_manager.h>
#include <athena/mutex.h>
#include <athena/sound.h>
#include <athena/thread.h>
#include <athena/job.h>

#include "sound_internal.h"

#if defined(ATHENA_MEMORY_DIAGNOSTICS) && ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_AUDIO
#include <athena/memory_tags.h>
#endif

/* Header written by adpenc in front of the SPU2 ADPCM blocks. */
typedef struct {
    char magic[4]; /* "APCM" */
    uint8_t version;
    uint8_t channels;
    uint8_t loop;
    uint8_t reserved;
    uint32_t pitch;
    uint32_t samples;
} AdpcmHeader;

#define ADPCM_HEADER_SIZE 16
#define ADPCM_BLOCK_SIZE 16
#define ADPCM_BLOCK_SAMPLES 28
/* Block flag: last block of the sample (with 0x2, jump to the loop start). */
#define ADPCM_FLAG_END 0x01
/* SPU2 voice pitch register: 14 bits, 0x1000 = 48 kHz. */
#define ADPCM_MAX_PITCH 0x3FFF
/* audsrv places samples from 0x5010 up to the end of the 2 MiB SPU2 RAM. */
#define SPU_SAMPLE_BASE 0x5010u
#define SPU_SAMPLE_END (2u * 1024 * 1024)
#define ADPCM_MAX_SIZE (SPU_SAMPLE_END - SPU_SAMPLE_BASE + ADPCM_HEADER_SIZE)
/* Not yet sent to the channel: forces the first volume/pan update. */
#define CHANNEL_LEVEL_UNKNOWN INT_MIN
/* audsrv IOP RPC server ID and native 14-bit SPU2 ADPCM volume command. */
#define AUDSRV_IRX_RPC_ID 0x0870884Eu
#define AUDSRV_RPC_SET_ADPCM_VOL 0x0019

struct AthenaSfx {
    /* Its address is the sample id on the IOP side: it must not move. */
    audsrv_adpcm_t adpcm;
    /* Kept to upload the sample again after an IOP reset. */
    char *path;
    uint32_t file_offset, file_size;
    uint8_t *memory;
    size_t memory_capacity;
    int memory_size;
    AdpcmHeader header;
    /* audsrv session the sample was uploaded to. */
    uint32_t generation;
    /* Mirror of audsrv's sample list, in upload order (see memory stats). */
    AthenaSfx *prev;
    AthenaSfx *next;
    bool resident;
    uint32_t spu_addr;
    uint32_t spu_size;
    uint32_t samples;
    int rate;
    float gain;
    float pan_f;
    bool loop;
};

static bool stereo_warned;

static AthenaSfx *channel_owner[ATHENA_SOUND_CHANNELS];
static uint32_t channel_generation[ATHENA_SOUND_CHANNELS];
/* Pre-master per-channel linear gains (0.0f..1.0f) for independent voices. */
static float channel_left_gain[ATHENA_SOUND_CHANNELS];
static float channel_right_gain[ATHENA_SOUND_CHANNELS];
/* Last 14-bit SPU2 volumes (0..0x3FFF) sent to audsrv.irx per channel. */
static int channel_spu_left[ATHENA_SOUND_CHANNELS];
static int channel_spu_right[ATHENA_SOUND_CHANNELS];
/* Muted by stop(): the voice may still run, but it no longer counts. */
static bool channel_stopped[ATHENA_SOUND_CHANNELS];
static int master_volume = ATHENA_SOUND_MAX_VOLUME;
static float master_gain = 1.0f;

/* Direct SIF RPC client to audsrv.irx for full 14-bit SPU2 voice volume. */
static SifRpcClientData_t sfx_rpc_cd __attribute__((aligned(64)));
static int sfx_rpc_buf[16] __attribute__((aligned(64)));
static uint32_t sfx_rpc_generation;

/*
 * audsrv appends each sample after the last one (tail) and only moves the
 * tail back when the last sample is freed, so this list is enough to know
 * where the next sample goes and how much memory freed samples still hold.
 */
static AthenaSfx *resident_head;
static AthenaSfx *resident_tail;
static uint32_t resident_bytes;
static uint32_t resident_count;
static size_t ee_bytes;
static size_t ee_budget = 2u * 1024 * 1024;
static uint32_t ee_evictions;

static void sfx_forget_channel_levels(void) {
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        channel_left_gain[i] = 0.0f;
        channel_right_gain[i] = 0.0f;
        channel_spu_left[i] = CHANNEL_LEVEL_UNKNOWN;
        channel_spu_right[i] = CHANNEL_LEVEL_UNKNOWN;
    }
    sfx_rpc_generation = 0;
}

static float sfx_clamp_gain(float gain) {
    if (!isfinite(gain) || gain <= 0.0f)
        return 0.0f;
    if (gain >= 1.0f)
        return 1.0f;
    return gain;
}

static float sfx_clamp_pan_f(float pan) {
    if (!isfinite(pan))
        return 0.0f;
    if (pan <= -1.0f)
        return -1.0f;
    if (pan >= 1.0f)
        return 1.0f;
    return pan;
}

static int sfx_gain_to_spu(float gain) {
    float clamped = sfx_clamp_gain(gain);
    int spu = (int)(clamped * (float)ATHENA_SOUND_SPU_MAX_VOLUME + 0.5f);
    if (spu < 0)
        spu = 0;
    if (spu > ATHENA_SOUND_SPU_MAX_VOLUME)
        spu = ATHENA_SOUND_SPU_MAX_VOLUME;
    return spu;
}

static void sfx_gain_pan_to_lr(float gain, float pan, float *left, float *right) {
    gain = sfx_clamp_gain(gain);
    pan = sfx_clamp_pan_f(pan);
    if (pan < 0.0f) {
        *left = gain;
        *right = gain * (1.0f + pan);
    } else if (pan > 0.0f) {
        *left = gain * (1.0f - pan);
        *right = gain;
    } else {
        *left = gain;
        *right = gain;
    }
}

static bool sfx_rpc_ensure_bound(void) {
    uint32_t gen = sound_iop_generation();
    if (!athena_sound_ready() || gen == 0)
        return false;
    if (sfx_rpc_generation == gen && sfx_rpc_cd.server != NULL)
        return true;
    memset(&sfx_rpc_cd, 0, sizeof(sfx_rpc_cd));
    for (int tries = 0; tries < 100; tries++) {
        if (SifBindRpc(&sfx_rpc_cd, AUDSRV_IRX_RPC_ID, 0) < 0)
            return false;
        if (sfx_rpc_cd.server != NULL) {
            sfx_rpc_generation = gen;
            return true;
        }
        DelayThread(1000);
    }
    return false;
}

/*
 * Sends native 14-bit SPU2 left/right voice volumes (0..0x3FFF) directly to
 * audsrv.irx (AUDSRV_SET_ADPCM_VOL), bypassing libaudsrv's 26-step 0..100 table.
 */
/* Serialize all libaudsrv SIF RPCs against the streaming thread. */
static int sfx_audsrv_is_playing(int channel, audsrv_adpcm_t *adpcm) {
    sound_rpc_lock();
    int r = audsrv_is_adpcm_playing(channel, adpcm);
    sound_rpc_unlock();
    return r;
}

static int sfx_audsrv_free(audsrv_adpcm_t *adpcm) {
    sound_rpc_lock();
    int r = audsrv_free_adpcm(adpcm);
    sound_rpc_unlock();
    return r;
}

static int sfx_audsrv_load(audsrv_adpcm_t *adpcm, void *buffer, int size) {
    sound_rpc_lock();
    int r = audsrv_load_adpcm(adpcm, buffer, size);
    sound_rpc_unlock();
    return r;
}

static int sfx_audsrv_play(int channel, audsrv_adpcm_t *adpcm) {
    sound_rpc_lock();
    int r = audsrv_ch_play_adpcm(channel, adpcm);
    sound_rpc_unlock();
    return r;
}

static void sfx_audsrv_set_vol_pan(int channel, int vol, int pan) {
    sound_rpc_lock();
    audsrv_adpcm_set_volume_and_pan(channel, vol, pan);
    sound_rpc_unlock();
}

static void sfx_send_spu_levels(int channel, int spu_left, int spu_right) {
    if (spu_left < 0) spu_left = 0;
    if (spu_left > ATHENA_SOUND_SPU_MAX_VOLUME) spu_left = ATHENA_SOUND_SPU_MAX_VOLUME;
    if (spu_right < 0) spu_right = 0;
    if (spu_right > ATHENA_SOUND_SPU_MAX_VOLUME) spu_right = ATHENA_SOUND_SPU_MAX_VOLUME;

    if (channel_spu_left[channel] == spu_left && channel_spu_right[channel] == spu_right)
        return;

    sound_rpc_lock();
    if (sfx_rpc_ensure_bound()) {
        sfx_rpc_buf[0] = channel;
        sfx_rpc_buf[1] = spu_left;
        sfx_rpc_buf[2] = spu_right;
        if (SifCallRpc(&sfx_rpc_cd, AUDSRV_RPC_SET_ADPCM_VOL, 0,
                sfx_rpc_buf, 12, sfx_rpc_buf, 4, NULL, NULL) >= 0) {
            sound_rpc_unlock();
            channel_spu_left[channel] = spu_left;
            channel_spu_right[channel] = spu_right;
            return;
        }
    }
    sound_rpc_unlock();
    /* Fallback to libaudsrv if RPC bind/call unexpectedly failed. */
    int vol = ((spu_left > spu_right ? spu_left : spu_right) * ATHENA_SOUND_MAX_VOLUME +
        ATHENA_SOUND_SPU_MAX_VOLUME / 2) / ATHENA_SOUND_SPU_MAX_VOLUME;
    sfx_audsrv_set_vol_pan(channel, vol, 0);
    channel_spu_left[channel] = spu_left;
    channel_spu_right[channel] = spu_right;
}

static void sfx_apply_channel_lr(int channel, float left, float right) {
    left = sfx_clamp_gain(left);
    right = sfx_clamp_gain(right);
    channel_left_gain[channel] = left;
    channel_right_gain[channel] = right;
    sfx_send_spu_levels(channel,
        sfx_gain_to_spu(left * master_gain),
        sfx_gain_to_spu(right * master_gain));
}

static uint32_t sfx_next_address(void) {
    return resident_tail ? resident_tail->spu_addr + resident_tail->spu_size : SPU_SAMPLE_BASE;
}

static void sfx_link(AthenaSfx *sfx, uint32_t size) {
    sfx->spu_addr = sfx_next_address();
    sfx->spu_size = size;
    sfx->prev = resident_tail;
    sfx->next = NULL;
    if (resident_tail)
        resident_tail->next = sfx;
    else
        resident_head = sfx;
    resident_tail = sfx;
    sfx->resident = true;
    resident_bytes += size;
    resident_count++;
}

static void sfx_unlink(AthenaSfx *sfx) {
    if (!sfx->resident)
        return;
    if (sfx->prev)
        sfx->prev->next = sfx->next;
    else
        resident_head = sfx->next;
    if (sfx->next)
        sfx->next->prev = sfx->prev;
    else
        resident_tail = sfx->prev;
    sfx->prev = sfx->next = NULL;
    sfx->resident = false;
    resident_bytes -= sfx->spu_size;
    resident_count--;
}

void sound_sfx_forget_session(void) {
    /* The new audsrv session starts with empty SPU2 sample memory. */
    while (resident_head)
        sfx_unlink(resident_head);
    memset(channel_owner, 0, sizeof(channel_owner));
    memset(channel_stopped, 0, sizeof(channel_stopped));
    sfx_forget_channel_levels();
}

static bool sfx_is_current(const AthenaSfx *sfx) {
    return athena_sound_ready() && sfx->resident && sfx->generation == sound_iop_generation();
}

/*
 * Reads an .adp file into a DMA-ready buffer. Touches no shared state, so
 * it also runs on the loadSfxAsync() worker; `detail` explains failures.
 */
static int sfx_read_file(const char *path, int fd, uint32_t start, uint32_t length,
    uint8_t **out, int *out_size, char *detail,
    size_t detail_size) {
    bool optical = athena_disc_io_path(path);
    bool owned = fd < 0;
    unsigned session = iopman_reset_count();
    if (owned) {
        bool locked = athena_disc_io_begin(optical);
        fd = open(path, O_RDONLY);
        athena_disc_io_end(locked);
    }
    if (fd < 0)
        return ATHENA_SOUND_ERR_OPEN;

    int result = ATHENA_SOUND_ERR_READ;
    uint8_t *buffer = NULL;
    bool locked = athena_disc_io_begin(optical);
    off_t size = lseek(fd, 0, SEEK_END);
    bool seek_ok = size >= 0 && start <= (uint64_t)size && length <= (uint64_t)size - start &&
        lseek(fd, (off_t)start, SEEK_SET) == (off_t)start;
    athena_disc_io_end(locked);
    if (!seek_ok)
        goto done;
    if (length)
        size = length;
    if (size <= ADPCM_HEADER_SIZE) {
        result = ATHENA_SOUND_ERR_FORMAT;
        goto done;
    }
    if ((unsigned long)size > ADPCM_MAX_SIZE) {
        snprintf(detail, detail_size, "%ld bytes, SPU2 sample memory holds %u",
            (long)size - ADPCM_HEADER_SIZE, SPU_SAMPLE_END - SPU_SAMPLE_BASE);
        result = ATHENA_SOUND_ERR_SPU_MEMORY;
        goto done;
    }
    /* SIF DMA moves 16-byte blocks from a cache-line aligned buffer. */
    size_t padded = ((size_t)size + 63) & ~(size_t)63;
    buffer = memalign(64, padded);
    if (!buffer) {
        result = ATHENA_SOUND_ERR_MEMORY;
        goto done;
    }
    for (size_t offset = 0; offset < (size_t)size; ) {
        size_t chunk = (size_t)size - offset;
        if (optical && chunk > ATHENA_DISC_READ_CHUNK)
            chunk = ATHENA_DISC_READ_CHUNK;
        locked = athena_disc_io_begin(optical);
        ssize_t got = session == iopman_reset_count() ? read(fd, buffer + offset, chunk) : -1;
        athena_disc_io_end(locked);
        if (got <= 0)
            goto done;
        offset += (size_t)got;
    }
    memset(buffer + size, 0, padded - (size_t)size);
    SyncDCache(buffer, buffer + padded);
    *out = buffer;
    *out_size = (int)size;
    result = ATHENA_SOUND_OK;

done:
    if (owned && session == iopman_reset_count())
        close(fd);
    if (result != ATHENA_SOUND_OK)
        free(buffer);
    return result;
}

/*
 * Checks what the SPU2 relies on before the data leaves the EE: a voice
 * plays blocks until one has the end flag, so a truncated file would run on
 * into the samples placed after it.
 */
static int sfx_validate(const uint8_t *buffer, int size, AdpcmHeader *header, char *detail,
    size_t detail_size) {
    uint32_t data_size = (uint32_t)size - ADPCM_HEADER_SIZE;
    uint32_t blocks;

    memcpy(header, buffer, sizeof(*header));
    if (memcmp(header->magic, "APCM", 4) != 0)
        return ATHENA_SOUND_ERR_FORMAT;
    if (header->pitch == 0 || header->pitch > ADPCM_MAX_PITCH) {
        snprintf(detail, detail_size, "pitch 0x%x out of range", (unsigned)header->pitch);
        return ATHENA_SOUND_ERR_FORMAT;
    }
    if (data_size % ADPCM_BLOCK_SIZE != 0) {
        snprintf(detail, detail_size, "%u data bytes are not whole 16-byte blocks; truncated?",
            (unsigned)data_size);
        return ATHENA_SOUND_ERR_CORRUPT;
    }
    blocks = data_size / ADPCM_BLOCK_SIZE;
    if (!(buffer[ADPCM_HEADER_SIZE + (blocks - 1) * ADPCM_BLOCK_SIZE + 1] & ADPCM_FLAG_END)) {
        snprintf(detail, detail_size, "last block has no end flag; truncated?");
        return ATHENA_SOUND_ERR_CORRUPT;
    }
    if (header->samples > blocks * ADPCM_BLOCK_SAMPLES) {
        snprintf(detail, detail_size, "header says %u samples, data holds %u",
            (unsigned)header->samples, (unsigned)(blocks * ADPCM_BLOCK_SAMPLES));
        return ATHENA_SOUND_ERR_CORRUPT;
    }
    return ATHENA_SOUND_OK;
}

/* Reads and checks `path`; the buffer is the caller's on success. Any thread. */
static int sfx_read_checked(const char *path, int fd, uint32_t offset, uint32_t length,
    uint8_t **buffer, int *size, AdpcmHeader *header,
    char *detail, size_t detail_size) {
    int status;

    detail[0] = '\0';
    status = sfx_read_file(path, fd, offset, length, buffer, size, detail, detail_size);
    if (status < 0)
        return status;
    status = sfx_validate(*buffer, *size, header, detail, detail_size);
    if (status < 0) {
        free(*buffer);
        *buffer = NULL;
    }
    return status;
}

/* audsrv can only reclaim a suffix. Skip file-backed samples and any
 * owner of a live voice, including muted loops whose key is still on. */
static bool sfx_evict_tail(void) {
    AthenaSfx *tail = resident_tail;
    if (!tail || !tail->memory)
        return false;
    for (int channel = 0; channel < ATHENA_SOUND_CHANNELS; channel++) {
        if (channel_owner[channel] == tail &&
            (tail->loop || sfx_audsrv_is_playing(channel, &tail->adpcm) != 0))
            return false;
    }
    if (sfx_audsrv_free(&tail->adpcm) != AUDSRV_ERR_NOERROR)
        return false;
    for (int channel = 0; channel < ATHENA_SOUND_CHANNELS; channel++) {
        if (channel_owner[channel] == tail) {
            channel_owner[channel] = NULL;
            channel_stopped[channel] = false;
        }
    }
    sfx_unlink(tail);
    ee_evictions++;
    return true;
}

static void sfx_metadata(AthenaSfx *sfx, const AdpcmHeader *header) {
    sfx->samples = header->samples;
    sfx->rate = (int)(((uint64_t)header->pitch * 48000) / 4096);
    sfx->loop = header->loop != 0;
}

/*
 * Uploads a checked buffer into the current audsrv session. Transient
 * file buffers are freed; EE-backed samples keep their copy. Script thread only: it updates the sample and channel tables.
 */
static int sfx_upload_buffer(AthenaSfx *sfx, uint8_t *buffer, int size, const AdpcmHeader *header) {
    uint32_t data_size = (uint32_t)size - ADPCM_HEADER_SIZE;
    uint32_t next_address;
    int status;

    status = athena_sound_ensure();
    if (status < 0) {
        if (!sfx->memory) free(buffer);
        return status;
    }
    while (sfx->memory && sfx_next_address() + data_size > SPU_SAMPLE_END && sfx_evict_tail()) {
    }
    next_address = sfx_next_address();
    if (next_address + data_size > SPU_SAMPLE_END) {
        uint32_t free_bytes = SPU_SAMPLE_END - next_address;
        uint32_t wasted = next_address - SPU_SAMPLE_BASE - resident_bytes;

        if (wasted > 0)
            sound_set_detail("needs %u bytes, %u free; %u more are held by freed samples "
                "until the ones loaded after them are freed",
                (unsigned)data_size, (unsigned)free_bytes, (unsigned)wasted);
        else
            sound_set_detail("needs %u bytes, %u free", (unsigned)data_size, (unsigned)free_bytes);
        if (!sfx->memory) free(buffer);
        return ATHENA_SOUND_ERR_SPU_MEMORY;
    }

    status = sfx_audsrv_load(&sfx->adpcm, buffer, size);
    /* The IOP keeps its own copy in SPU2 RAM; the EE buffer is not needed. */
    if (!sfx->memory) free(buffer);
    sfx->adpcm.buffer = NULL;
    if (status != AUDSRV_ERR_NOERROR) {
        dbgprintf("[Sound] audsrv_load_adpcm(%s) failed: %d\n", sfx->path ? sfx->path : "EE memory", status);
        if (status == -AUDSRV_ERR_OUT_OF_MEMORY) {
            /* The EE side also stages the file in IOP heap memory. */
            sound_set_detail("the IOP heap has no room for %d bytes", size);
            return ATHENA_SOUND_ERR_SPU_MEMORY;
        }
        return ATHENA_SOUND_ERR_IOP;
    }

    sfx_link(sfx, data_size);
    sfx->generation = sound_iop_generation();
    sfx_metadata(sfx, header);
    /* Once per session: games load the same sample many times. */
    if (header->channels > 1 && !stereo_warned) {
        dbgprintf("[Sound] %s: audsrv plays only the first channel of a stereo .adp "
            "(tools/wav2adp.js mixes stereo down to mono)\n", sfx->path ? sfx->path : "EE memory");
        stereo_warned = true;
    }
    return ATHENA_SOUND_OK;
}

/* Reads, checks and uploads sfx->path into the current audsrv session. */
static int sfx_upload(AthenaSfx *sfx, int fd) {
    char detail[160];
    AdpcmHeader header;
    uint8_t *buffer = NULL;
    int size = 0;
    int status;

    if (sfx->memory)
        return sfx_upload_buffer(sfx, sfx->memory, sfx->memory_size, &sfx->header);

    status = sfx_read_checked(sfx->path, fd, sfx->file_offset, sfx->file_size,
        &buffer, &size, &header, detail, sizeof(detail));
    if (status < 0) {
        if (detail[0])
            sound_set_detail("%s", detail);
        return status;
    }
    return sfx_upload_buffer(sfx, buffer, size, &header);
}

static AthenaSfx *sfx_new(const char *path) {
    AthenaSfx *sfx = calloc(1, sizeof(*sfx));

    if (!sfx)
        return NULL;
    sfx->path = path ? sound_absolute_path(path) : NULL;
    if (path && !sfx->path) {
        free(sfx);
        return NULL;
    }
    sfx->gain = 1.0f;
    sfx->pan_f = 0.0f;
    return sfx;
}

static void sfx_delete(AthenaSfx *sfx) {
    ee_bytes -= sfx->memory_capacity;
    free(sfx->memory);
    free(sfx->path);
    free(sfx);
}

static AthenaSfx *sfx_load_file(const char *path, int fd, uint32_t offset, uint32_t size, int *result) {
    AthenaSfx *sfx;
    int status;

    sound_set_detail(NULL);
    if (!path || !path[0]) {
        status = ATHENA_SOUND_ERR_ARGS;
        goto fail;
    }
    sfx = sfx_new(path);
    if (!sfx) {
        status = ATHENA_SOUND_ERR_MEMORY;
        goto fail;
    }
    sfx->file_offset = offset;
    sfx->file_size = size;
    status = sfx_upload(sfx, fd);
    if (status < 0) {
        sfx_delete(sfx);
        goto fail;
    }
    if (result)
        *result = ATHENA_SOUND_OK;
    return sfx;

fail:
    if (result)
        *result = status;
    return NULL;
}

AthenaSfx *athena_sfx_load(const char *path, int *result) {
    return sfx_load_file(path, -1, 0, 0, result);
}

AthenaSfx *athena_sfx_load_file_range(const char *path, int fd, uint32_t offset, uint32_t size, int *result) {
    if (fd < -1 || !size) {
        sound_set_detail(NULL);
        if (result)
            *result = ATHENA_SOUND_ERR_ARGS;
        return NULL;
    }
    return sfx_load_file(path, fd, offset, size, result);
}

bool athena_sfx_set_ee_budget(size_t bytes) {
    if (bytes < ee_bytes)
        return false;
    ee_budget = bytes;
    return true;
}

AthenaSfx *athena_sfx_cache_memory(const void *data, size_t size, int *result) {
    AthenaSfx *sfx = NULL;
    AdpcmHeader header;
    char detail[160] = "";
    int status = ATHENA_SOUND_ERR_FORMAT;

    sound_set_detail(NULL);
    if (!data || size <= ADPCM_HEADER_SIZE)
        goto done;
    if (size > ADPCM_MAX_SIZE) {
        status = ATHENA_SOUND_ERR_SPU_MEMORY;
        goto done;
    }
    status = sfx_validate(data, size, &header, detail, sizeof(detail));
    if (status < 0)
        goto done;
    status = ATHENA_SOUND_ERR_MEMORY;
    size_t capacity = (size + 63) & ~(size_t)63;
    if (capacity > ee_budget - ee_bytes) {
        sound_set_detail("EE SFX budget exhausted");
        goto done;
    }
    sfx = sfx_new(NULL);
    if (!sfx)
        goto done;
    sfx->memory = memalign(64, capacity);
    if (!sfx->memory) {
        sfx_delete(sfx);
        sfx = NULL;
        goto done;
    }
    memcpy(sfx->memory, data, size);
    memset(sfx->memory + size, 0, capacity - size);
    SyncDCache(sfx->memory, sfx->memory + capacity);
    sfx->memory_capacity = capacity;
    sfx->memory_size = size;
    sfx->header = header;
    sfx_metadata(sfx, &header);
    ee_bytes += capacity;
    status = ATHENA_SOUND_OK;

done:
    if (detail[0])
        sound_set_detail("%s", detail);
    if (result)
        *result = status;
    return sfx;
}

AthenaSfx *athena_sfx_load_memory(const void *data, size_t size, int *result) {
    AthenaSfx *sfx = athena_sfx_cache_memory(data, size, result);
    if (!sfx)
        return NULL;
    int status = sfx_upload(sfx, -1);
    if (result)
        *result = status;
    if (status < 0) {
        sfx_delete(sfx);
        return NULL;
    }
    return sfx;
}

/* --- Loading on a worker thread ------------------------------------------ */

/*
 * The read runs on the shared job pool (athena/job.h), below the script
 * thread: it reads while the frame loop waits for vsync. The upload stays on
 * the script thread (athena_sfx_job_poll).
 */
typedef struct {
    /* Immutable while the read runs. */
    char *path;
    /* Written by the read, under athena_job_lock(). */
    uint8_t *buffer;
    int size;
    AdpcmHeader header;
    char detail[160];
} SfxRead;

struct AthenaSfxJob {
    AthenaJob *read;
    char *path;
    /* Script thread only. */
    bool cancel;
    AthenaSfxJobState state;
    int result;
    char detail[160];
};

static int sfx_read_run(AthenaJob *job, void *data) {
    SfxRead *read = data;
    char detail[160] = "";
    AdpcmHeader header;
    uint8_t *buffer = NULL;
    int size = 0;
    int status;

    status = sfx_read_checked(read->path, -1, 0, 0, &buffer, &size, &header, detail, sizeof(detail));
    /* A read cannot be interrupted, but a cancelled one is not kept. */
    if (athena_job_should_stop(job)) {
        free(buffer);
        return ATHENA_SOUND_ERR_CANCELLED;
    }
    athena_job_lock(job);
    read->header = header;
    memcpy(read->detail, detail, sizeof(read->detail));
    read->buffer = buffer;
    read->size = size;
    athena_job_unlock(job);
    return status;
}

static void sfx_read_free(void *data) {
    SfxRead *read = data;

    free(read->buffer);
    free(read->path);
    free(read);
}

static const AthenaJobType sfx_read_type = {
    "Sound effect", sfx_read_run, sfx_read_free, ATHENA_SOUND_ERR_CANCELLED, ATHENA_JOB_PRIORITY_CPU,
};

AthenaSfxJob *athena_sfx_load_async(const char *path, int *result) {
    AthenaSfxJob *job = NULL;
    SfxRead *read = NULL;
    int status = ATHENA_SOUND_ERR_MEMORY;

    if (!path || !path[0]) {
        status = ATHENA_SOUND_ERR_ARGS;
        goto fail;
    }
    job = calloc(1, sizeof(*job));
    read = calloc(1, sizeof(*read));
    if (!job || !read)
        goto fail;
    job->state = ATHENA_SFX_JOB_RUNNING;
    job->path = sound_absolute_path(path);
    read->path = job->path ? strdup(job->path) : NULL;
    if (!read->path)
        goto fail;
    job->read = athena_job_submit(&sfx_read_type, read);
    read = NULL;    /* owned by the pool, even when the submission failed */
    if (!job->read) {
        status = ATHENA_SOUND_ERR_THREAD;
        goto fail;
    }
    if (result)
        *result = ATHENA_SOUND_OK;
    return job;

fail:
    if (read)
        free(read->path);
    free(read);
    if (job)
        free(job->path);
    free(job);
    if (result)
        *result = status;
    return NULL;
}

AthenaJob *athena_sfx_job_core(AthenaSfxJob *job) {
    return job->read;
}

AthenaSfxJobState athena_sfx_job_poll(AthenaSfxJob *job, AthenaSfx **out, int *result) {
    AthenaJobState read_state;
    int read_result = 0;

    *out = NULL;
    if (job->state == ATHENA_SFX_JOB_RUNNING) {
        read_state = athena_job_state(job->read, &read_result);
        if (job->cancel || read_state == ATHENA_JOB_CANCELLED) {
            job->state = ATHENA_SFX_JOB_CANCELLED;
        } else if (read_state == ATHENA_JOB_FAILED) {
            SfxRead *read = athena_job_data(job->read);
            job->state = ATHENA_SFX_JOB_FAILED;
            job->result = read_result;
            memcpy(job->detail, read->detail, sizeof(job->detail));
        } else if (read_state == ATHENA_JOB_DONE) {
            SfxRead *read = athena_job_data(job->read);
            uint8_t *buffer = read->buffer;
            AthenaSfx *sfx;

            read->buffer = NULL;
            /* The upload goes through the script thread's tables. */
            sound_set_detail(NULL);
            sfx = sfx_new(job->path);
            if (!sfx) {
                free(buffer);
                job->result = ATHENA_SOUND_ERR_MEMORY;
            } else {
                job->result = sfx_upload_buffer(sfx, buffer, read->size, &read->header);
                if (job->result < 0) {
                    snprintf(job->detail, sizeof(job->detail), "%s", athena_sound_error_detail());
                    sfx_delete(sfx);
                } else {
                    *out = sfx;
                }
            }
            job->state = job->result < 0 ? ATHENA_SFX_JOB_FAILED : ATHENA_SFX_JOB_DONE;
        }
    }
    if (job->state == ATHENA_SFX_JOB_FAILED)
        sound_set_detail("%s", job->detail);
    if (result)
        *result = job->state == ATHENA_SFX_JOB_FAILED ? job->result : ATHENA_SOUND_OK;
    return job->state;
}

bool athena_sfx_job_wait(AthenaSfxJob *job, int timeout_ms) {
    if (job->cancel || job->state != ATHENA_SFX_JOB_RUNNING)
        return true;
    return athena_job_wait(job->read, timeout_ms);
}

void athena_sfx_job_cancel(AthenaSfxJob *job) {
    job->cancel = true;
    athena_job_cancel(job->read);
}

/* Never blocks: a read still running is freed by the pool once it ends. */
void athena_sfx_job_destroy(AthenaSfxJob *job) {
    if (!job)
        return;
    athena_job_release(job->read);
    free(job->path);
    free(job);
}

static void sfx_release_channel(int channel) {
    channel_owner[channel] = NULL;
    channel_stopped[channel] = false;
}

/*
 * Whether the channel's owner still sounds. The SPU2 sets ENDX when a voice
 * reaches an end flag, also the one that sends a looping sample back to its
 * loop start, so audsrv reports a loop as finished after its first pass: a
 * looping owner counts as playing until stop(), free() or another play()
 * on the channel (which audsrv then allows) replaces it.
 */
static bool sfx_channel_sounding(int channel) {
    AthenaSfx *owner = channel_owner[channel];

    if (!owner || channel_stopped[channel])
        return false;
    if (owner->loop)
        return true;
    return sfx_audsrv_is_playing(channel, &owner->adpcm) == 1;
}

/*
 * audsrv cannot key a voice off: muting is all that is possible. A muted
 * one-shot voice ends by itself; a muted loop runs until the channel plays
 * something else.
 */
static void sfx_silence_channel(int channel) {
    channel_left_gain[channel] = 0.0f;
    channel_right_gain[channel] = 0.0f;
    sfx_send_spu_levels(channel, 0, 0);
}

void athena_sfx_destroy(AthenaSfx *sfx) {
    bool current;

    if (!sfx)
        return;
    current = sfx_is_current(sfx);
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        if (channel_owner[i] != sfx)
            continue;
        /* It would go on reading freed memory, which the next upload overwrites. */
        if (current && sfx_channel_sounding(i))
            sfx_silence_channel(i);
        sfx_release_channel(i);
    }
    /* The IOP matches samples by address: a later allocation may reuse it. */
    if (current)
        sfx_audsrv_free(&sfx->adpcm);
    sfx_unlink(sfx);
    sfx_delete(sfx);
}

/* Uploads the sample again if an IOP reset dropped it. */
static int sfx_ensure_resident(AthenaSfx *sfx) {
    int status;

    if (sfx_is_current(sfx))
        return ATHENA_SOUND_OK;
    sound_set_detail(NULL);
    /* Its old list entry belonged to the previous session. */
    sfx_unlink(sfx);
    status = sfx_upload(sfx, -1);
    if (status < 0)
        dbgprintf("[Sound] reloading %s failed: %s\n", sfx->path ? sfx->path : "EE memory",
            athena_sound_result_string(status));
    return status;
}

static bool sfx_channel_idle(int channel) {
    AthenaSfx *owner = channel_owner[channel];

    if (!owner)
        return true;
    if (owner->loop)
        return channel_stopped[channel];
    if (sfx_audsrv_is_playing(channel, &owner->adpcm) == 1)
        return false;
    sfx_release_channel(channel);
    return true;
}

int athena_sfx_find_channel(void) {
    if (athena_sound_ensure() < 0)
        return -1;
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        if (sfx_channel_idle(i))
            return i;
    }
    return -1;
}

/* Returns the channel, -1 when it is busy, or an AthenaSoundResult. */
static int sfx_start_lr(AthenaSfx *sfx, int channel, float left, float right) {
    int result;

    sfx_apply_channel_lr(channel, left, right);
    result = sfx_audsrv_play(channel, &sfx->adpcm);
    if (result == channel) {
        channel_owner[channel] = sfx;
        channel_stopped[channel] = false;
        if (++channel_generation[channel] == 0)
            channel_generation[channel] = 1;
        return channel;
    }
    if (result == -AUDSRV_ERR_NO_MORE_CHANNELS)
        return -1;
    dbgprintf("[Sound] audsrv_ch_play_adpcm(%d) failed: %d\n", channel, result);
    return ATHENA_SOUND_ERR_IOP;
}

int athena_sfx_play_ex(AthenaSfx *sfx, int channel, float gain, float pan) {
    float left, right;
    int result;

    if (!sfx || channel >= ATHENA_SOUND_CHANNELS)
        return ATHENA_SOUND_ERR_ARGS;
    result = sfx_ensure_resident(sfx);
    if (result < 0)
        return result;
    sfx_gain_pan_to_lr(gain, pan, &left, &right);
    /* audsrv would re-key a loop past its first pass: for us it is busy. */
    if (channel >= 0)
        return sfx_channel_idle(channel) ? sfx_start_lr(sfx, channel, left, right) : -1;

    /*
     * A channel may still be busy with a sample that was freed while it
     * played, so a refused channel is not the end of the search.
     */
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        if (!sfx_channel_idle(i))
            continue;
        result = sfx_start_lr(sfx, i, left, right);
        if (result != -1)
            return result;
    }
    return -1;
}

int athena_sfx_play(AthenaSfx *sfx, int channel) {
    if (!sfx)
        return ATHENA_SOUND_ERR_ARGS;
    return athena_sfx_play_ex(sfx, channel, sfx->gain, sfx->pan_f);
}

int athena_sfx_is_playing(AthenaSfx *sfx, int channel) {
    if (!sfx || channel < 0 || channel >= ATHENA_SOUND_CHANNELS)
        return ATHENA_SOUND_ERR_ARGS;
    /* Dropped by an IOP reset: nothing of it can be playing. */
    if (!sfx_is_current(sfx))
        return 0;
    if (channel_owner[channel] == sfx)
        return sfx_channel_sounding(channel);
    /* Loops are only known through their owner; one-shots by the IOP. */
    return !sfx->loop && sfx_audsrv_is_playing(channel, &sfx->adpcm) == 1;
}

int athena_sfx_stop(AthenaSfx *sfx, int channel) {
    if (!sfx || channel >= ATHENA_SOUND_CHANNELS)
        return ATHENA_SOUND_ERR_ARGS;
    if (!sfx_is_current(sfx))
        return ATHENA_SOUND_OK;
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        if ((channel >= 0 && i != channel) || channel_owner[i] != sfx || channel_stopped[i])
            continue;
        sfx_silence_channel(i);
        channel_stopped[i] = true;
    }
    return ATHENA_SOUND_OK;
}

uint32_t athena_sfx_get_length(const AthenaSfx *sfx) {
    if (!sfx || sfx->rate <= 0)
        return 0;
    return (uint32_t)(((uint64_t)sfx->samples * 1000) / (uint64_t)sfx->rate);
}

int athena_sfx_get_rate(const AthenaSfx *sfx) {
    return sfx ? sfx->rate : 0;
}

bool athena_sfx_get_loop(const AthenaSfx *sfx) {
    return sfx && sfx->loop;
}

int athena_sfx_get_volume(const AthenaSfx *sfx) {
    if (!sfx)
        return 0;
    return (int)(sfx->gain * (float)ATHENA_SOUND_MAX_VOLUME + 0.5f);
}

int athena_sfx_set_volume(AthenaSfx *sfx, int volume) {
    if (!sfx || volume < 0 || volume > ATHENA_SOUND_MAX_VOLUME)
        return ATHENA_SOUND_ERR_ARGS;
    sfx->gain = (float)volume / (float)ATHENA_SOUND_MAX_VOLUME;
    return ATHENA_SOUND_OK;
}

void athena_sfx_set_volume_f(AthenaSfx *sfx, float gain) {
    if (!sfx)
        return;
    sfx->gain = sfx_clamp_gain(gain);
}

float athena_sfx_get_volume_f(const AthenaSfx *sfx) {
    return sfx ? sfx->gain : 0.0f;
}

int athena_sfx_set_channel_levels(AthenaSfx *sfx, int channel, int volume, int pan) {
    float left, right;

    if (!sfx || channel < 0 || channel >= ATHENA_SOUND_CHANNELS || volume < 0 ||
        volume > ATHENA_SOUND_MAX_VOLUME || pan < ATHENA_SOUND_MIN_PAN || pan > ATHENA_SOUND_MAX_PAN)
        return ATHENA_SOUND_ERR_ARGS;
    if (channel_owner[channel] != sfx || !sfx_channel_sounding(channel))
        return 0;
    sfx_gain_pan_to_lr((float)volume / (float)ATHENA_SOUND_MAX_VOLUME,
        (float)pan / (float)ATHENA_SOUND_MAX_PAN, &left, &right);
    sfx_apply_channel_lr(channel, left, right);
    return 1;
}

void athena_sfx_set_channel_levels_f(int channel, float left, float right) {
    if (channel < 0 || channel >= ATHENA_SOUND_CHANNELS || !athena_sound_ready())
        return;
    sfx_apply_channel_lr(channel, left, right);
}

int athena_sfx_get_channel_spu_levels(int channel, int *left, int *right) {
    if (channel < 0 || channel >= ATHENA_SOUND_CHANNELS)
        return ATHENA_SOUND_ERR_ARGS;
    if (channel_spu_left[channel] == CHANNEL_LEVEL_UNKNOWN ||
        channel_spu_right[channel] == CHANNEL_LEVEL_UNKNOWN)
        return 0;
    if (left)
        *left = channel_spu_left[channel];
    if (right)
        *right = channel_spu_right[channel];
    return 1;
}

uint32_t athena_sfx_voice_token(const AthenaSfx *sfx, int channel) {
    if (!sfx || channel < 0 || channel >= ATHENA_SOUND_CHANNELS || !sfx_is_current(sfx))
        return 0;
    if (channel_owner[channel] != sfx || !sfx_channel_sounding(channel))
        return 0;
    return channel_generation[channel];
}

int athena_sfx_get_pan(const AthenaSfx *sfx) {
    if (!sfx)
        return 0;
    return (int)lroundf(sfx->pan_f * (float)ATHENA_SOUND_MAX_PAN);
}

int athena_sfx_set_pan(AthenaSfx *sfx, int pan) {
    if (!sfx || pan < ATHENA_SOUND_MIN_PAN || pan > ATHENA_SOUND_MAX_PAN)
        return ATHENA_SOUND_ERR_ARGS;
    sfx->pan_f = (float)pan / (float)ATHENA_SOUND_MAX_PAN;
    return ATHENA_SOUND_OK;
}

void athena_sfx_set_pan_f(AthenaSfx *sfx, float pan) {
    if (!sfx)
        return;
    sfx->pan_f = sfx_clamp_pan_f(pan);
}

float athena_sfx_get_pan_f(const AthenaSfx *sfx) {
    return sfx ? sfx->pan_f : 0.0f;
}

int athena_sfx_set_master_volume(int volume) {
    if (volume < 0 || volume > ATHENA_SOUND_MAX_VOLUME)
        return ATHENA_SOUND_ERR_ARGS;
    master_volume = volume;
    master_gain = (float)volume / (float)ATHENA_SOUND_MAX_VOLUME;
    if (!athena_sound_ready())
        return ATHENA_SOUND_OK;
    /* Voices still sounding follow at once while preserving independent per-channel levels. */
    for (int i = 0; i < ATHENA_SOUND_CHANNELS; i++) {
        if (sfx_channel_sounding(i))
            sfx_apply_channel_lr(i, channel_left_gain[i], channel_right_gain[i]);
    }
    return ATHENA_SOUND_OK;
}

int athena_sfx_get_master_volume(void) {
    return master_volume;
}

void athena_sfx_get_memory_stats(AthenaSoundMemoryStats *stats) {
    uint32_t used;

    if (!stats)
        return;
    used = sfx_next_address() - SPU_SAMPLE_BASE;
    stats->total = SPU_SAMPLE_END - SPU_SAMPLE_BASE;
    stats->used = used;
    stats->free = stats->total - used;
    stats->wasted = used - resident_bytes;
    stats->samples = resident_count;
    stats->ee_bytes = ee_bytes;
    stats->ee_budget = ee_budget;
    stats->ee_evictions = ee_evictions;
}
