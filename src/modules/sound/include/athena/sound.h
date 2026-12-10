#ifndef ATH_NATIVE_SOUND_H
#define ATH_NATIVE_SOUND_H

/*
 * Sound: ADPCM sound effects on the SPU2 voices and one streamed WAV/OGG
 * track, both through audsrv.
 *
 * audsrv (and libsd) are loaded on the IOP the first time any function below
 * needs them; `audsrv = true` in athena.ini still loads them at boot. An IOP
 * reset unloads them: streams keep working after the next call, and sound
 * effects are uploaded again from their file the next time they play.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define ATHENA_SOUND_CHANNELS 24
#define ATHENA_SOUND_MAX_VOLUME 100
#define ATHENA_SOUND_SPU_MAX_VOLUME 0x3FFF
#define ATHENA_SOUND_MIN_PAN (-100)
#define ATHENA_SOUND_MAX_PAN 100
/* Longest fade accepted by play/pause/stop, in milliseconds. */
#define ATHENA_SOUND_MAX_FADE_MS 60000

typedef enum {
    ATHENA_SOUND_OK = 0,
    /* Arguments out of range. */
    ATHENA_SOUND_ERR_ARGS = -1,
    /* audsrv could not be loaded or initialized on the IOP. */
    ATHENA_SOUND_ERR_IOP = -2,
    ATHENA_SOUND_ERR_OPEN = -3,
    ATHENA_SOUND_ERR_READ = -4,
    /* Not a WAV/OGG/ADPCM file, or an encoding that cannot be played. */
    ATHENA_SOUND_ERR_FORMAT = -5,
    ATHENA_SOUND_ERR_MEMORY = -6,
    /* Not enough SPU2 or IOP memory for the sample. */
    ATHENA_SOUND_ERR_SPU_MEMORY = -7,
    /* ADPCM data the SPU2 would play past its end (truncated, no end flag). */
    ATHENA_SOUND_ERR_CORRUPT = -8,
    /* The streaming thread could not be started. */
    ATHENA_SOUND_ERR_THREAD = -9,
    /* A loadSfxAsync() job was cancelled. */
    ATHENA_SOUND_ERR_CANCELLED = -10,
} AthenaSoundResult;

const char *athena_sound_result_string(int result);
/* Stable identifier for scripts: "BAD_FORMAT", "SPU_MEMORY"... */
const char *athena_sound_result_code(int result);
/*
 * Detail of the last failed open/load on the calling thread's side (script
 * thread), e.g. "needs 40000 bytes, 12000 free"; "" when there is none.
 */
const char *athena_sound_error_detail(void);

/* Loads audsrv on the IOP if needed. */
int athena_sound_ensure(void);
bool athena_sound_ready(void);

/* Stream volume, 0..100. Applied when audsrv is (re)loaded. */
int athena_sound_set_volume(int volume);
int athena_sound_get_volume(void);

/* --- Streams: one plays at a time --------------------------------------- */

typedef struct AthenaSoundStream AthenaSoundStream;

typedef enum {
    ATHENA_SOUND_STREAM_WAV,
    ATHENA_SOUND_STREAM_OGG,
} AthenaSoundStreamType;

/*
 * Opens a WAV (PCM 8/16/24/32-bit or 32-bit float) or an Ogg Vorbis file,
 * mono or stereo. Formats audsrv cannot play directly (e.g. 16 kHz, 8-bit
 * stereo, float) are converted on the EE while they play.
 */
AthenaSoundStream *athena_sound_stream_open(const char *path, int *result);
typedef struct AthenaSoundPreparation AthenaSoundPreparation;

/* Main/script thread. Reserve bounded EE memory for the file on begin.
 * Step reads at most bytes (and at most 16 KiB). Returns 0 while loading,
 * 1 when ready, or a negative AthenaSoundResult. An IOP reset cancels an
 * incomplete load. Destroy cancels and releases any unclaimed resources. */
AthenaSoundPreparation *athena_sound_prepare_begin(const char *path, int *result);
int athena_sound_prepare_step(AthenaSoundPreparation *preparation, size_t bytes);
AthenaSoundStream *athena_sound_prepare_take(AthenaSoundPreparation *preparation);
void athena_sound_prepare_destroy(AthenaSoundPreparation *preparation);
/* Convenience function for a loading screen. The result plays from EE RAM. */
AthenaSoundStream *athena_sound_stream_preload(const char *path, int *result);
bool athena_sound_stream_set_preload_budget(size_t bytes);
size_t athena_sound_stream_preload_used(void);
/* Number of feed operations that inserted silence while waiting for the reader. */
uint32_t athena_sound_stream_underruns(void);

/* Stops the stream if it is the one playing. */
void athena_sound_stream_destroy(AthenaSoundStream *stream);

/*
 * Starts or resumes; replaces the stream that was playing. With fade_ms > 0
 * the stream starts silent and reaches its volume after fade_ms.
 */
int athena_sound_stream_play(AthenaSoundStream *stream, uint32_t fade_ms);
/* Pauses at the position heard (after fading out for fade_ms). */
void athena_sound_stream_pause(AthenaSoundStream *stream, uint32_t fade_ms);
/* Pauses and rewinds (after fading out for fade_ms). */
void athena_sound_stream_stop(AthenaSoundStream *stream, uint32_t fade_ms);
/* True from play() until paused, stopped or finished (fades included). */
bool athena_sound_stream_is_playing(AthenaSoundStream *stream);
void athena_sound_stream_rewind(AthenaSoundStream *stream);

/* Milliseconds. set_position clamps to the stream length. */
uint32_t athena_sound_stream_get_length(const AthenaSoundStream *stream);
uint32_t athena_sound_stream_get_position(AthenaSoundStream *stream);
int athena_sound_stream_set_position(AthenaSoundStream *stream, uint32_t ms);

void athena_sound_stream_set_loop(AthenaSoundStream *stream, bool loop);
bool athena_sound_stream_get_loop(AthenaSoundStream *stream);

/*
 * Event counters, updated by the streaming thread: `ends` when a stream
 * without loop reaches its end, `loops` when a looping stream wraps. Both
 * are counted when the decoder gets there, up to ~0.1 s before it is heard.
 */
void athena_sound_stream_get_events(AthenaSoundStream *stream, uint32_t *ends, uint32_t *loops);
/* Reached its end; cleared by play(), a seek or rewind(). */
bool athena_sound_stream_ended(AthenaSoundStream *stream);

AthenaSoundStreamType athena_sound_stream_get_type(const AthenaSoundStream *stream);
/* Format of the file, not the one sent to audsrv. */
int athena_sound_stream_get_rate(const AthenaSoundStream *stream);
int athena_sound_stream_get_channels(const AthenaSoundStream *stream);
int athena_sound_stream_get_bits(const AthenaSoundStream *stream);
/* Converted on the EE because audsrv cannot play the file's format. */
bool athena_sound_stream_is_converted(const AthenaSoundStream *stream);

/* --- Sound effects: ADPCM samples resident in SPU2 memory --------------- */

typedef struct AthenaSfx AthenaSfx;

/*
 * Uploads an .adp file (APCM header, as written by adpenc or
 * tools/wav2adp.js). The file is checked first: data that does not end with
 * an end flag is refused, since the SPU2 would play into other samples.
 */
AthenaSfx *athena_sfx_load(const char *path, int *result);
/* Uploads an APCM entry from a file range, with no persistent EE copy.
 * Pass -1 to open the path, or lend an open descriptor for the same file.
 * The caller retains the descriptor and must give this call exclusive access.
 * The file and range must remain available for re-upload after an IOP reset. */
AthenaSfx *athena_sfx_load_file_range(const char *path, int fd, uint32_t offset, uint32_t size, int *result);
/* Main/script thread. Copies a checked APCM buffer into bounded EE RAM
 * and uploads it now. The caller may release its buffer after return. */
AthenaSfx *athena_sfx_load_memory(const void *data, size_t size, int *result);
/* Same copy and validation; defers SPU2 upload until first play. */
AthenaSfx *athena_sfx_cache_memory(const void *data, size_t size, int *result);
/* Cannot reduce the budget below outstanding EE allocations. */
bool athena_sfx_set_ee_budget(size_t bytes);
void athena_sfx_destroy(AthenaSfx *sfx);

/*
 * athena_sfx_load() in two steps: a worker thread reads and checks the file,
 * then athena_sfx_job_poll() on the calling (script) thread uploads it. The
 * upload stays on that thread since it updates the sample and channel tables.
 */
typedef struct AthenaSfxJob AthenaSfxJob;

typedef enum {
    ATHENA_SFX_JOB_RUNNING,
    ATHENA_SFX_JOB_DONE,
    ATHENA_SFX_JOB_FAILED,
    ATHENA_SFX_JOB_CANCELLED,
} AthenaSfxJobState;

AthenaSfxJob *athena_sfx_load_async(const char *path, int *result);
/*
 * Once the file was read, uploads it: returns DONE and hands the sample to
 * the caller in *out (on that call only), or FAILED with *result and
 * athena_sound_error_detail(). Every later call returns the same state.
 */
AthenaSfxJobState athena_sfx_job_poll(AthenaSfxJob *job, AthenaSfx **out, int *result);
/* Waits until poll() would not return RUNNING, or timeout_ms (< 0: no limit). */
bool athena_sfx_job_wait(AthenaSfxJob *job, int timeout_ms);
/* The job ends as CANCELLED unless it already finished. */
void athena_sfx_job_cancel(AthenaSfxJob *job);
/* Cancels and frees; a read still running is freed when it ends. Never blocks. */
void athena_sfx_job_destroy(AthenaSfxJob *job);
/* The read job on the shared pool (athena/job.h), for the JavaScript Job layer. */
struct AthenaJob;
struct AthenaJob *athena_sfx_job_core(AthenaSfxJob *job);

/*
 * Plays on `channel` (0..23), or on a free channel when `channel` is < 0.
 * Returns the channel, -1 when it (or every channel) is busy, or a negative
 * AthenaSoundResult below -1. A sample unloaded by an IOP reset is uploaded
 * again from its file first.
 */
int athena_sfx_play(AthenaSfx *sfx, int channel);
/*
 * Plays on `channel` (0..23), or on a free channel when `channel` is < 0,
 * applying an independent per-voice `gain` (0.0f..1.0f, clamped) and `pan`
 * (-1.0f..1.0f, clamped) directly at native 14-bit SPU2 resolution (0..0x3FFF)
 * without mutating `sfx`'s own default volume/pan. Multiple simultaneous voices
 * playing the same AthenaSfx keep independent levels per channel.
 */
int athena_sfx_play_ex(AthenaSfx *sfx, int channel, float gain, float pan);
/*
 * 1 playing, 0 not playing, < 0 AthenaSoundResult. A looping sample plays
 * until stopped, freed or replaced (the SPU2 flags a loop as ended after
 * its first pass, so this is tracked on the EE).
 */
int athena_sfx_is_playing(AthenaSfx *sfx, int channel);
/*
 * Silences `sfx` on `channel`, or on every channel when `channel` is < 0.
 * audsrv cannot key a voice off, so the voice is muted: a one-shot ends by
 * itself, a loop keeps its channel until another sample plays there.
 */
int athena_sfx_stop(AthenaSfx *sfx, int channel);
/* A channel no sound effect is playing on, or -1. */
int athena_sfx_find_channel(void);

uint32_t athena_sfx_get_length(const AthenaSfx *sfx);
int athena_sfx_get_rate(const AthenaSfx *sfx);
bool athena_sfx_get_loop(const AthenaSfx *sfx);
int athena_sfx_get_volume(const AthenaSfx *sfx);
int athena_sfx_set_volume(AthenaSfx *sfx, int volume);
/*
 * High-precision float gain (0.0f..1.0f, safely clamped) mapped directly to
 * native 14-bit SPU2 voice volume (0..0x3FFF) without intermediate 0..100
 * rounding.
 */
void athena_sfx_set_volume_f(AthenaSfx *sfx, float gain);
float athena_sfx_get_volume_f(const AthenaSfx *sfx);
int athena_sfx_get_pan(const AthenaSfx *sfx);
int athena_sfx_set_pan(AthenaSfx *sfx, int pan);
/* High-precision float pan (-1.0f left .. 0.0f center .. 1.0f right, clamped). */
void athena_sfx_set_pan_f(AthenaSfx *sfx, float pan);
float athena_sfx_get_pan_f(const AthenaSfx *sfx);

/*
 * Volume (0..100, scaled by the master volume) and pan (-100..100) of the
 * voice playing `sfx` on `channel`, changed while it plays (positional
 * audio). Returns 1 when applied, 0 when sfx is not playing there, or
 * ATHENA_SOUND_ERR_ARGS. The sample's own volume/pan for the next play()
 * are not changed.
 */
int athena_sfx_set_channel_levels(AthenaSfx *sfx, int channel, int volume, int pan);
/*
 * Sets independent left and right gains (0.0f..1.0f, safely clamped, scaled by
 * the SFX master volume) directly on SPU2 voice `channel` (0..23) at native
 * 14-bit SPU2 resolution (0..0x3FFF). Safe no-op if `channel` is out of range
 * or audsrv is not ready.
 */
void athena_sfx_set_channel_levels_f(int channel, float left, float right);
/*
 * Queries the last native 14-bit SPU2 levels (0..0x3FFF) applied to `channel`.
 * Returns 1 when known, 0 when not yet applied, or ATHENA_SOUND_ERR_ARGS.
 */
int athena_sfx_get_channel_spu_levels(int channel, int *left, int *right);
/*
 * Identity of the voice `sfx` is sounding on `channel`: a nonzero token that changes every time the
 * channel starts a sample, or 0 when `sfx` does not own a sounding voice there (ended, stopped,
 * replaced by another sample or by a later play of the same sample, dropped by an IOP reset).
 * Callers that remember a channel compare the token before touching the voice, so a channel
 * reused by someone else is never controlled by mistake.
 */
uint32_t athena_sfx_voice_token(const AthenaSfx *sfx, int channel);
/* Scales every sound effect's volume, 0..100; also updates playing voices. */
int athena_sfx_set_master_volume(int volume);
int athena_sfx_get_master_volume(void);

/*
 * SPU2 sample memory, in bytes. audsrv places each sample after the last
 * one and only reclaims memory freed at the end, so a sample freed before
 * later ones leaves a hole (`wasted`) until those are freed too.
 */
typedef struct {
    uint32_t total;
    /* From the start of sample memory to the end of the last sample. */
    uint32_t used;
    /* Free after the last sample: the largest sample that still fits. */
    uint32_t free;
    /* Freed but not reusable yet. */
    uint32_t wasted;
    uint32_t samples;
    size_t ee_bytes, ee_budget;
    uint32_t ee_evictions;
} AthenaSoundMemoryStats;

void athena_sfx_get_memory_stats(AthenaSoundMemoryStats *stats);

#endif /* ATH_NATIVE_SOUND_H */
