#include <libpad.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <athena/disc_io.h>
#include <athena/gamepad.h>
#include <athena/ee_fpu.h>
#include <athena/font.h>
#include <athena/graphics/sync.h>
#include <athena/graphics/texture_manager.h>
#include <athena/image.h>
#include <athena/iop_manager.h>
#include <athena/memory.h>
#include <athena/profiler.h>
#include <athena/screen.h>
#include <athena/sound.h>

#define PAGE_BYTES (256 * 1024)
#define TEST_LOG "improvements.log"
#define TICK() athena_profiler_ticks()

static unsigned failures;
static unsigned case_count;
static struct {
    const char *name;
    bool pass;
} cases[32];
static FILE *log_file;
static char log_path[256] = TEST_LOG;
static int disc_lock, test_reset, pad_parallel, pad_expected;

static void evidence(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    if (log_file) {
        va_start(args, format);
        vfprintf(log_file, format, args);
        va_end(args);
        fflush(log_file);
    }
}

static void report(const char *name, bool pass)
{
    evidence("ATHENA_IMPROVEMENTS %s %s\n", pass ? "PASS" : "FAIL", name);
    if (case_count < sizeof(cases) / sizeof(cases[0])) {
        cases[case_count].name = name;
        cases[case_count].pass = pass;
        case_count++;
    }
    failures += !pass;
}

static void pages(void)
{
    AthenaPageArchive *archive = athena_page_archive_open("pages.pak", NULL);
    AthenaImagePool *pool = athena_image_pool_create(12, PAGE_BYTES);
    if (!archive || !pool) {
        report("page-setup", false);
        goto done;
    }

    void *data = NULL;
    size_t size = 0;
    AthenaImage *image = NULL;
    uint32_t start = TICK();
    AthenaPageResult status = athena_page_archive_read(archive, 0, &data, &size);
    if (status == ATHENA_PAGE_OK)
        status = athena_image_pool_decode_page(pool, data, size, &image);
    uint32_t packed_ticks = athena_profiler_elapsed(start, TICK());
    report("pack-t8", status == ATHENA_PAGE_OK && image &&
        ((uint8_t *)image->surface->Mem)[64] == 1);
    uint32_t load_start = TICK();
    AthenaImage *png = athena_image_create("page8.png", true);
    evidence("ATHENA_IMPROVEMENTS PAGE_TIMING packedBytes=%u packedMs=%.3f pngMs=%.3f\n",
        (unsigned)size, athena_profiler_ticks_to_ms(packed_ticks),
        athena_profiler_ticks_to_ms(athena_profiler_elapsed(load_start, TICK())));
    report("png-equivalence", png && image &&
        !memcmp(png->surface->Mem, image->surface->Mem, PAGE_BYTES) &&
        !memcmp(png->surface->Clut, image->surface->Clut, 1024));
    athena_image_destroy(png);
    athena_image_destroy(image);
    image = NULL;

    report("pack-truncated", data && size &&
        athena_image_pool_decode_page(pool, data, size - 1, &image) == ATHENA_PAGE_FORMAT);
    free(data);
    data = NULL;
    report("pack-out-of-range", athena_page_archive_read(archive, 2, &data, &size) == ATHENA_PAGE_RANGE);
    status = athena_page_archive_read(archive, 1, &data, &size);
    if (status == ATHENA_PAGE_OK)
        status = athena_image_pool_decode_page(pool, data, size, &image);
    report("pack-t4", status == ATHENA_PAGE_OK && image &&
        ((uint8_t *)image->surface->Mem)[32] == 0x11);
    if (image) {
        athena_image_draw(image, 0, 0, 256, 256, 0, 0, 512, 512, 0, 0x80808080);
        athena_image_destroy(image);
    }
    free(data);
    data = NULL;

    /* Heap pages beside the pool: same pixels as the pool decode, block returned on destroy. */
    bool heap_pass = true;
    size_t heap_before = mallinfo().uordblks;
    for (unsigned entry = 0; entry < 2; entry++) {
        AthenaImage *heap = NULL, *reference = NULL;
        status = athena_page_archive_read(archive, entry, &data, &size);
        if (status == ATHENA_PAGE_OK)
            status = athena_image_decode_page(data, size, &heap);
        if (status == ATHENA_PAGE_OK)
            status = athena_image_pool_decode_page(pool, data, size, &reference);
        size_t bytes = entry ? PAGE_BYTES / 2 : PAGE_BYTES, clut = entry ? 64 : 1024;
        heap_pass &= status == ATHENA_PAGE_OK && heap && reference &&
            ((uintptr_t)heap->surface->Mem & 127) == 0 &&
            !memcmp(reference->surface->Mem, heap->surface->Mem, bytes) &&
            !memcmp(reference->surface->Clut, heap->surface->Clut, clut);
        if (heap)
            athena_image_draw(heap, 256, 0, 128, 128, 0, 0, 512, 512, 0, 0x80808080);
        flipScreen();
        athena_image_destroy(reference);
        athena_image_destroy(heap);
        free(data);
        data = NULL;
    }
    AthenaImage *rejected = (AthenaImage *)1;
    heap_pass &= athena_image_decode_page("ATPG", 4, &rejected) == ATHENA_PAGE_FORMAT && !rejected;
    size_t heap_after = mallinfo().uordblks;
    evidence("ATHENA_IMPROVEMENTS HEAP_PAGE before=%u after=%u\n", (unsigned)heap_before, (unsigned)heap_after);
    report("pack-heap", heap_pass && heap_after <= heap_before + 4096);

    AthenaImage *pressure[12] = {0};
    bool pass = true;
    for (unsigned i = 0; i < 12; i++) {
        pressure[i] = athena_image_pool_acquire(pool, 512, 512, 8);
        if (!pressure[i]) {
            pass = false;
            break;
        }
        memset(pressure[i]->surface->Mem, i, PAGE_BYTES);
        memset(pressure[i]->surface->Clut, 0, 1024);
        athena_image_draw(pressure[i], 0, 0, 128, 128, 0, 0, 512, 512, 0, 0x80808080);
    }
    AthenaImage *exhausted = athena_image_pool_acquire(pool, 512, 512, 8);
    pass &= !exhausted;
    athena_image_destroy(exhausted);
    flipScreen();
    AthenaVramStats vram;
    texture_manager_stats_read(&vram);
    unsigned uploaded = vram.uploaded_bytes_last_frame;
    pass &= vram.resident_textures > 0 && vram.resident_textures < 12 &&
        uploaded >= 12 * PAGE_BYTES && (vram.diagnostics_enabled
            ? vram.evictions_last_frame > 0 : vram.evictions_last_frame == 0);

    if (pressure[0])
        athena_image_draw(pressure[0], 0, 0, 128, 128, 0, 0, 512, 512, 0, 0x80808080);
    flipScreen();
    texture_manager_stats_read(&vram);
    pass &= vram.uploaded_bytes_last_frame >= PAGE_BYTES;
    evidence("ATHENA_IMPROVEMENTS VRAM residents=%u bytes=%u reupload=%u\n",
        vram.resident_textures, uploaded, vram.uploaded_bytes_last_frame);
    report("pool-pressure-reupload", pass);

    bool busy = !athena_image_pool_destroy(pool);
    for (unsigned i = 0; i < 12; i++)
        athena_image_destroy(pressure[i]);
    AthenaImagePoolStats stats;
    athena_image_pool_stats(pool, &stats);
    report("pool-retirement", busy && !stats.used && stats.peak == 12 && stats.failures);

    pass = true;
    for (unsigned i = 0; i < 7; i++) {
        pressure[i] = athena_image_pool_acquire(pool, 512, 512, 8);
        pass &= pressure[i] && athena_image_upload(pressure[i], true) == 0;
    }
    AthenaImage *overflow = athena_image_pool_acquire(pool, 512, 512, 8);
    pass &= overflow && athena_image_upload(overflow, false) < 0;
    athena_image_destroy(overflow);
    for (unsigned i = 0; i < 7; i++)
        athena_image_destroy(pressure[i]);
    overflow = athena_image_pool_acquire(pool, 512, 512, 8);
    pass &= overflow && athena_image_upload(overflow, false) == 0;
    athena_image_destroy(overflow);
    report("pool-upload-failure", pass);

    /*
     * Partial upload (pool images have it on). 512 rows in 32 bands of 16:
     * rows [32, 64) plus the filter margin send bands 1-4 in one run, the
     * same rows again send nothing, rows [0, 8) and [300, 310) send band 0
     * and bands 18-19, and a lock sends the 25 bands left in 2 runs. On
     * screen, each partial sprite (left) must match the same rows of a whole
     * upload (right): the pattern alternates every 16 columns, so a band
     * read from the wrong place shows.
     */
    AthenaImage *partial = athena_image_pool_acquire(pool, 512, 512, 8);
    AthenaImage *whole = athena_image_pool_acquire(pool, 512, 512, 8);
    pass = partial && whole && athena_image_set_partial_upload(whole, false);
    if (pass) {
        uint8_t *px = (uint8_t *)partial->surface->Mem;
        uint32_t *clut = partial->surface->Clut;
        for (unsigned y = 0; y < 512; y++)
            for (unsigned x = 0; x < 512; x++)
                px[y * 512 + x] = (uint8_t)((y / 16) * 8 + x / 64 + ((x / 16) & 1) * 128);
        for (unsigned i = 0; i < 256; i++)
            clut[i] = 0x80000000u | ((i * 29) & 0xff) << 16 | ((i * 97) & 0xff) << 8 | ((i * 53) & 0xff);
        memcpy(whole->surface->Mem, px, PAGE_BYTES);
        memcpy(whole->surface->Clut, clut, 1024);
        AthenaVramStats vram;
        clearScreen(0x80101010);
        flipScreen();
        texture_manager_stats_read(&vram);
        uint64_t runs = vram.partial_runs, reused = vram.partial_bands_reused;

        athena_image_draw(partial, 40, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
        athena_image_draw(whole, 340, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
        flipScreen();
        texture_manager_stats_read(&vram);
        unsigned first = vram.uploaded_bytes_last_frame;
        unsigned first_runs = (unsigned)(vram.partial_runs - runs);
        runs = vram.partial_runs;

        athena_image_draw(partial, 40, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
        athena_image_draw(whole, 340, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
        athena_image_draw(partial, 40, 120, 256, 40, 0, 300, 512, 310, 0, 0x80808080);
        athena_image_draw(whole, 340, 120, 256, 40, 0, 300, 512, 310, 0, 0x80808080);
        athena_image_draw(partial, 40, 20, 256, 16, 0, 0, 512, 8, 0, 0x80808080);
        athena_image_draw(whole, 340, 20, 256, 16, 0, 0, 512, 8, 0, 0x80808080);
        flipScreen();
        texture_manager_stats_read(&vram);
        unsigned second = vram.uploaded_bytes_last_frame;
        unsigned second_runs = (unsigned)(vram.partial_runs - runs);
        unsigned second_reused = (unsigned)(vram.partial_bands_reused - reused);
        runs = vram.partial_runs;

        pass &= athena_image_lock(partial);
        texture_manager_stats_read(&vram);
        unsigned lock_runs = (unsigned)(vram.partial_runs - runs);
        evidence("ATHENA_IMPROVEMENTS PARTIAL first=%u runs=%u second=%u runs=%u reused=%u lockRuns=%u\n",
            first, first_runs, second, second_runs, second_reused, lock_runs);
        pass &= first == PAGE_BYTES + 1024 + 4 * 8192 + 1024 && first_runs == 1;
        pass &= second == 3 * 8192 && second_runs == 2 && second_reused == 4;
        pass &= lock_runs == 2;

        evidence("ATHENA_IMPROVEMENTS PARTIAL_SCREEN\n");
        for (int frame = 0; frame < 60; frame++) {
            clearScreen(0x80101010);
            athena_image_draw(partial, 40, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
            athena_image_draw(whole, 340, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
            athena_image_draw(partial, 40, 120, 256, 40, 0, 300, 512, 310, 0, 0x80808080);
            athena_image_draw(whole, 340, 120, 256, 40, 0, 300, 512, 310, 0, 0x80808080);
            athena_image_draw(partial, 40, 20, 256, 16, 0, 0, 512, 8, 0, 0x80808080);
            athena_image_draw(whole, 340, 20, 256, 16, 0, 0, 512, 8, 0, 0x80808080);
            athena_image_draw(partial, 40, 180, 256, 256, 0, 0, 512, 512, 0, 0x80808080);
            athena_image_draw(whole, 340, 180, 256, 256, 0, 0, 512, 512, 0, 0x80808080);
            flipScreen();
        }
        athena_image_unlock(partial);
    }
    athena_image_destroy(partial);
    athena_image_destroy(whole);
    report("partial-upload", pass);

    /*
     * A VRAM copy whose source holds only some bands: the copy must first
     * send the rows it reads (one run, bands 15-20 for rows [256, 320)), so
     * the copied block (right) matches the same rows drawn from the source
     * (left), and a destination with partial upload ends up whole.
     */
    AthenaImage *source = athena_image_pool_acquire(pool, 512, 512, 8);
    AthenaImage *target = athena_image_pool_acquire(pool, 512, 64, 8);
    pass = source && target;
    if (pass) {
        uint8_t *px = (uint8_t *)source->surface->Mem;
        uint32_t *clut = source->surface->Clut;
        for (unsigned y = 0; y < 512; y++)
            for (unsigned x = 0; x < 512; x++)
                px[y * 512 + x] = (uint8_t)((y / 16) * 8 + x / 64 + ((x / 16) & 1) * 128);
        for (unsigned i = 0; i < 256; i++)
            clut[i] = 0x80000000u | ((i * 29) & 0xff) << 16 | ((i * 97) & 0xff) << 8 | ((i * 53) & 0xff);
        memset(target->surface->Mem, 0, 512 * 64);
        memcpy(target->surface->Clut, clut, 1024);
        athena_image_draw(source, 40, 60, 256, 32, 0, 32, 512, 64, 0, 0x80808080);
        athena_image_draw(target, 340, 60, 256, 16, 0, 0, 512, 32, 0, 0x80808080);
        flipScreen();
        AthenaVramStats vram;
        texture_manager_stats_read(&vram);
        uint64_t runs = vram.partial_runs;
        pass &= athena_image_copy_vram_block(source, 0, 256, target, 0, 0);
        texture_manager_stats_read(&vram);
        unsigned copy_runs = (unsigned)(vram.partial_runs - runs);
        evidence("ATHENA_IMPROVEMENTS PARTIAL_COPY runs=%u\n", copy_runs);
        pass &= copy_runs == 2;
        evidence("ATHENA_IMPROVEMENTS PARTIAL_COPY_SCREEN\n");
        for (int frame = 0; frame < 60; frame++) {
            clearScreen(0x80101010);
            athena_image_draw(source, 40, 60, 256, 64, 0, 256, 512, 320, 0, 0x80808080);
            athena_image_draw(target, 340, 60, 256, 64, 0, 0, 512, 64, 0, 0x80808080);
            flipScreen();
        }
    }
    athena_image_destroy(source);
    athena_image_destroy(target);
    report("partial-copy", pass);
done:
    if (pool && !athena_image_pool_destroy(pool))
        report("pool-destroy", false);
    athena_page_archive_close(archive);
}

static void fragmentation(void)
{
    static void *large[256], *small[256], *tail[4096];
    unsigned pairs = 0, count = 0;
    for (; pairs < 256; pairs++) {
        large[pairs] = memalign(128, 128 * 1024);
        if (!large[pairs])
            break;
        small[pairs] = malloc(8192);
        if (!small[pairs])
            break;
    }
    for (; count < 4096; count++) {
        tail[count] = malloc(256);
        if (!tail[count])
            break;
    }
    /* Allow diagnostics and printf to allocate again after the probe. */
    for (unsigned i = 0; i < pairs; i++)
        free(large[i]);
    AthenaMemoryStats memory;
    get_memory_stats(&memory);
    void *probe = memalign(128, PAGE_BYTES);
    bool failed = !probe;
    free(probe);
    for (unsigned i = 0; i < count; i++)
        free(tail[i]);
    if (pairs < 256)
        free(large[pairs]);
    for (unsigned i = 0; i < pairs; i++)
        free(small[i]);

    evidence("ATHENA_IMPROVEMENTS HEAP probeFailed=%d heapFree=%u topSpan=%u largestKnown=%u\n",
        failed, (unsigned)memory.heap_free, (unsigned)memory.heap_top_span, memory.heap_largest_free_known);
    report("fragmented-heap", failed && memory.heap_free > PAGE_BYTES &&
        (!memory.heap_largest_free_known || memory.heap_largest_free < PAGE_BYTES));
}

static void gradient(void)
{
    clearScreen(0x80101010);
    for (unsigned shade = 0; shade < 256; shade++) {
        Color color = 0x80000000u | shade * 0x010101u;
        draw_rect_f(64 + shade * 2, 80, 2, 180, color);
    }
}

static void video(void)
{
    AthenaScreenMode mode;
    athena_screen_get_mode(&mode);
    const int formats[] = {GS_PSM_CT16, GS_PSM_CT24, GS_PSM_CT16S, GS_PSM_CT32};
    bool pass = true;
    for (unsigned i = 0; i < sizeof(formats) / sizeof(*formats); i++) {
        mode.psm = formats[i];
        if (athena_screen_set_mode(&mode, NULL)) {
            pass = false;
            break;
        }
        pass &= get_register(GS_CACHE_DTHE) == (i % 2 == 0);
        evidence("ATHENA_IMPROVEMENTS VIDEO %u\n", i);
        for (int frame = 0; frame < 105; frame++) {
            gradient();
            flipScreen();
        }
    }
    report("dither-transitions", pass);

    AthenaImage *image = athena_image_create("page8.png", true);
    static prim_tex_gouraud_triangle batch[320];
    const Color color = 0x80404040;
    for (unsigned i = 0; i < 320; i++) {
        float x = 340 + 12 * (i % 20), y = 120 + 12 * (i / 20);
        batch[i] = (prim_tex_gouraud_triangle){
            x, y, 100, 100, color, x + 11, y, 120, 100, color,
            x, y + 11, 100, 120, color};
    }
    evidence("ATHENA_IMPROVEMENTS TRIANGLES\n");
    for (int frame = 0; frame < 105; frame++) {
        clearScreen(0x80101010);
        for (unsigned i = 0; i < 320; i++) {
            batch[i].x -= 280;
            batch[i].x2 -= 280;
            batch[i].x3 -= 280;
        }
        athena_image_draw_triangles(image, batch, 320);
        for (unsigned i = 0; i < 320; i++) {
            batch[i].x += 280;
            batch[i].x2 += 280;
            batch[i].x3 += 280;
        }
        athena_image_draw_triangles_ex(image, batch, 320, COLOR_HIGHLIGHT2);
        flipScreen();
    }
    report("triangle-modes", image != NULL);
    athena_image_destroy(image);

    uint32_t t0 = TICK();
    athena_screen_set_flip_mode(ATHENA_SCREEN_FLIP_VBLANK_ASYNC);
    unsigned stamp = graphics_finished_frames();
    for (int i = 0; i < 48; i++) {
        clearScreen(i % 2 ? 0x80203080 : 0x80803020);
        draw_rect_f(i * 10, 120, 72, 72, 0x80ffffff);
        flipScreen();
        if (i == 16)
            graphicWaitVblankStart();
    }
    athena_screen_wait_present();
    pass = graphics_finished_frames() - stamp == 48;
    setVSync(false);
    gradient();
    flipScreen();
    setVSync(true);
    gradient();
    flipScreen();
    mode.psm = GS_PSM_CT24;
    pass &= athena_screen_set_mode(&mode, NULL) == ATHENA_SCREEN_OK;
    athena_screen_set_flip_mode(ATHENA_SCREEN_FLIP_SYNC);
    evidence("ATHENA_IMPROVEMENTS FLIP elapsedMs=%.3f\n", athena_profiler_ticks_to_ms(athena_profiler_elapsed(t0, TICK())));
    report("async-flip", pass);
}

static void audio(void)
{
    int result;
    uint32_t start = TICK();
    AthenaSoundPreparation *intro = athena_sound_prepare_begin("tone.wav", &result);
    int a = intro ? 0 : result;
    AthenaSoundPreparation *loop = athena_sound_prepare_begin("loop.ogg", &result);
    int b = loop ? 0 : result;
    while (intro && loop && (a == 0 || b == 0)) {
        if (!a) a = athena_sound_prepare_step(intro, 8192);
        if (!b) b = athena_sound_prepare_step(loop, 8192);
    }
    uint32_t prepared = athena_profiler_elapsed(start, TICK());
    evidence("ATHENA_IMPROVEMENTS AUDIO_PREPARE intro=%d loop=%d detail=%s\n",
        a, b, athena_sound_error_detail());
    AthenaSoundStream *first = athena_sound_prepare_take(intro);
    AthenaSoundStream *second = athena_sound_prepare_take(loop);
    athena_sound_prepare_destroy(intro);
    athena_sound_prepare_destroy(loop);
    bool pass = first && second && !athena_sound_stream_play(first, 0);
    for (int i = 0; i < 18; i++) flipScreen();
    uint32_t heard_intro = first ? athena_sound_stream_get_position(first) : 0;
    pass &= heard_intro > 50;
    uint32_t swap = TICK();
    pass &= second && !athena_sound_stream_play(second, 0);
    uint32_t swap_ticks = athena_profiler_elapsed(swap, TICK());
    for (int i = 0; i < 36; i++) flipScreen();
    uint32_t heard_loop = second ? athena_sound_stream_get_position(second) : 0;
    pass &= heard_loop > 50;
    evidence("ATHENA_IMPROVEMENTS AUDIO prepareMs=%.3f switchMs=%.3f heardIntro=%u heardLoop=%u underruns=%u\n",
        athena_profiler_ticks_to_ms(prepared), athena_profiler_ticks_to_ms(swap_ticks),
        (unsigned)heard_intro, (unsigned)heard_loop, (unsigned)athena_sound_stream_underruns());
    athena_sound_stream_destroy(first);
    athena_sound_stream_destroy(second);
    report("prepared-stream-switch", pass && !athena_sound_stream_preload_used());

    uint8_t apcm[32] = {'A', 'P', 'C', 'M', 1, 1, 0, 0, 0, 16, 0, 0, 28};
    apcm[17] = 1;
    AthenaSfx *sfx = athena_sfx_cache_memory(apcm, sizeof(apcm), &result);
    AthenaSoundMemoryStats memory;
    athena_sfx_get_memory_stats(&memory);
    pass = sfx && memory.ee_bytes == 64 && !memory.samples;
    start = TICK();
    pass &= sfx && athena_sfx_play(sfx, -1) >= 0;
    evidence("ATHENA_IMPROVEMENTS FIRST_PLAY ms=%.3f\n",
        athena_profiler_ticks_to_ms(athena_profiler_elapsed(start, TICK())));
    athena_sfx_destroy(sfx);
    athena_sfx_get_memory_stats(&memory);
    report("sfx-resident-ee", pass && !memory.ee_bytes);

    int pack = open("sound.pak", O_RDONLY);
    AthenaSfx *packed = pack >= 0 ? athena_sfx_load_file_range("sound.pak", pack, 4, 32, &result) : NULL;
    bool packed_plays = packed && athena_sfx_play(packed, -1) >= 0;
    if (pack >= 0)
        packed_plays &= close(pack) == 0;
    athena_sfx_get_memory_stats(&memory);
    athena_sfx_destroy(packed);
    AthenaSfx *truncated = athena_sfx_load_file_range("sound.pak", -1, 4, 64, &result);
    report("sfx-file-range", packed_plays && !memory.ee_bytes &&
        !truncated && result == ATHENA_SOUND_ERR_READ);
    athena_sfx_destroy(truncated);
}

/* Pad-absent run: on a console the pad that launched the ELF is still in
 * the port, so give 10 s to unplug it before padman starts. */
static void unplug_prompt(void)
{
    AthenaFont *font = athena_font_load_ex(NULL, 16, NULL);
    evidence("ATHENA_IMPROVEMENTS UNPLUG_WAIT\n");
    for (int frame = 0; frame < 600; frame++) {
        clearScreen(0x80803020);
        if (font) {
            char line[64];
            snprintf(line, sizeof(line), "DESCONECTE O CONTROLE: %d s", (600 - frame + 59) / 60);
            athena_font_print(font, 32, 200, line);
        }
        flipScreen();
    }
    athena_font_destroy(font);
}

static void readiness(void)
{
    uint32_t start = TICK();
    bool ready = false;
    int result = athena_gamepad_core_init();
    evidence("ATHENA_IMPROVEMENTS RPC padInit=%d iopSession=%u\n",
        result, (unsigned)iopman_reset_count());
    int job_result = ATHENA_SOUND_OK;
    AthenaSfxJob *job = NULL;
    AthenaSfx *sample = NULL;
    AthenaSfxJobState state = ATHENA_SFX_JOB_RUNNING;
    if (pad_parallel) {
        job = athena_sfx_load_async("pad.adp", &job_result);
        evidence("ATHENA_IMPROVEMENTS RPC sfxQueuedDuringPad=%d\n", job != NULL);
    }
    for (int i = 0; i < 120 && !ready && result == ATHENA_GAMEPAD_OK; i++) {
        result = athena_gamepad_core_update();
        ready = athena_gamepad_core_port_ready(0);
        if (job && state == ATHENA_SFX_JOB_RUNNING) {
            state = athena_sfx_job_poll(job, &sample, &job_result);
            if (state != ATHENA_SFX_JOB_RUNNING)
                evidence("ATHENA_IMPROVEMENTS RPC sfxPollState=%d padReady=%d frame=%d\n", state, ready, i);
        }
        flipScreen();
    }
    evidence("ATHENA_IMPROVEMENTS RPC padReady=%u waitMs=%.3f\n",
        ready, athena_profiler_ticks_to_ms(athena_profiler_elapsed(start, TICK())));
    evidence("ATHENA_IMPROVEMENTS RPC padState=%d modeId=%d\n",
        padGetState(0, 0), padInfoMode(0, 0, PAD_MODECURID, 0));

    if (!pad_parallel) {
        job = athena_sfx_load_async("pad.adp", &job_result);
        evidence("ATHENA_IMPROVEMENTS RPC sfxQueuedAfterPad=%d\n", job != NULL);
    }
    if (job && state == ATHENA_SFX_JOB_RUNNING && athena_sfx_job_wait(job, 1000))
        state = athena_sfx_job_poll(job, &sample, &job_result);
    athena_sfx_job_destroy(job);
    athena_sfx_destroy(sample);
    evidence("ATHENA_IMPROVEMENTS RPC sfxResult=%d finalState=%d\n", job_result, state);
    report("pad-negotiation", result == ATHENA_GAMEPAD_OK && state == ATHENA_SFX_JOB_DONE &&
        (pad_expected == 0 || ready == (pad_expected == 1)));
}

static void disc_contention(void)
{
    AthenaDiscIoStats before, after;
    athena_disc_io_stats(&before);
    uint32_t underruns = athena_sound_stream_underruns();
    AthenaSoundStream *stream = athena_sound_stream_open("tone.wav", NULL);
    AthenaPageArchive *archive = athena_page_archive_open("pages.pak", NULL);
    if (stream) athena_sound_stream_set_loop(stream, true);
    bool pass = stream && archive && athena_sound_stream_play(stream, 0) == ATHENA_SOUND_OK;
    uint32_t start = TICK();
    for (unsigned i = 0; pass && i < 72; i++) {
        void *data;
        size_t size;
        pass = athena_page_archive_read(archive, i % 2, &data, &size) == ATHENA_PAGE_OK;
        if (pass)
            free(data);
        flipScreen();
    }
    athena_disc_io_stats(&after);
    unsigned operations = after.acquisitions - before.acquisitions;
    evidence("ATHENA_IMPROVEMENTS DISC enabled=%d ops=%u waitTicks=%llu ms=%.3f underruns=%u\n",
        disc_lock, operations, (unsigned long long)(after.wait_ticks - before.wait_ticks),
        athena_profiler_ticks_to_ms(athena_profiler_elapsed(start, TICK())),
        (unsigned)(athena_sound_stream_underruns() - underruns));
    athena_page_archive_close(archive);
    athena_sound_stream_destroy(stream);
    report("disc-contention", pass && (operations != 0) ==
        (disc_lock && athena_disc_io_path("pages.pak")));
}

static void audio_pressure(void)
{
    size_t size = 384 * 1024 + 16;
    uint8_t *data = calloc(1, size);
    AthenaSfx *samples[6] = {0};
    bool pass = data != NULL;
    if (data) {
        memcpy(data, "APCM", 4);
        data[4] = data[5] = 1;
        data[9] = 16;
        data[12] = 28;
        data[17] = data[size - 15] = 1;
        athena_sfx_set_ee_budget(size * 7);
        for (unsigned i = 0; i < 6; i++) {
            samples[i] = athena_sfx_load_memory(data, size, NULL);
            pass &= samples[i] != NULL;
        }
    }
    AthenaSoundMemoryStats stats;
    athena_sfx_get_memory_stats(&stats);
    pass &= stats.ee_evictions > 0 && stats.ee_bytes > 0;
    for (unsigned i = 0; i < 6; i++)
        athena_sfx_destroy(samples[i]);
    free(data);
    athena_sfx_get_memory_stats(&stats);
    report("sfx-spu-pressure", pass && !stats.ee_bytes);
}

static void reset_audio(const char *path)
{
    uint8_t apcm[32] = {'A','P','C','M',1,1,0,0,0,16,0,0,28};
    apcm[17] = 1;
    AthenaSfx *sample = athena_sfx_load_memory(apcm, sizeof(apcm), NULL);
    AthenaSfx *packed = athena_sfx_load_file_range("sound.pak", -1, 4, 32, NULL);
    AthenaSoundPreparation *pending = athena_sound_prepare_begin("tone.wav", NULL);
    bool pass = sample && packed && pending && athena_sound_prepare_step(pending, 1024) == 0;
    char cwd[256] = "";
    getcwd(cwd, sizeof(cwd));
    if (log_file) {
        fclose(log_file);
        log_file = NULL;
    }
    iopman_reset();
    const char *driver = !strncmp(cwd, "mass", 4) ? "usbmass_bd" :
        athena_disc_io_path(cwd) ? "cdfs" : "fileXio";
    module_entry *module = iopman_search_module((char *)driver);
    if (module)
        iopman_load_module(module, 0, NULL);
    if (!strncmp(path, "mass", 4) && strcmp(driver, "usbmass_bd")) {
        module = iopman_search_module("usbmass_bd");
        if (module)
            iopman_load_module(module, 0, NULL);
    }
    for (int frame = 0; frame < 180; frame++) {
        log_file = fopen(path, "a");
        if (log_file || (strcmp(driver, "usbmass_bd") && strncmp(path, "mass", 4)))
            break;
        flipScreen();
    }
    pass &= pending && athena_sound_prepare_step(pending, 1024) == ATHENA_SOUND_ERR_CANCELLED;
    pass &= sample && athena_sfx_play(sample, -1) >= 0;
    pass &= packed && athena_sfx_play(packed, -1) >= 0;
    athena_sound_prepare_destroy(pending);
    athena_sfx_destroy(sample);
    athena_sfx_destroy(packed);
    report("iop-reset", pass);
}

static __attribute__((noinline)) void busy_loop(uint32_t iterations)
{
    uint32_t value = 1;
    for (uint32_t i = 0; i < iterations; i++) {
        value = value * 1664525u + 1013904223u;
        __asm__ volatile("" : "+r"(value));
    }
}

static uint32_t sampled_frames(void)
{
    uint32_t start = TICK();
    for (int i = 0; i < 24; i++) {
        clearScreen(0x801c2028);
        draw_rect_f(32 + i * 10, 120, 72, 72, 0x80ffffff);
        flipScreen();
    }
    return athena_profiler_elapsed(start, TICK());
}

static void runtime(void)
{
    report("ticks-wrap", athena_profiler_elapsed(UINT32_MAX - 7, 4) == 12);
    uint32_t start = TICK();
    busy_loop(3000000);
    uint32_t off = athena_profiler_elapsed(start, TICK());
    bool started = athena_profiler_sampler_start(16);
    start = TICK();
    busy_loop(3000000);
    uint32_t on = athena_profiler_elapsed(start, TICK());
    athena_profiler_sampler_stop();
    AthenaProfilerSampleStats stats;
    const AthenaProfilerSample *samples = athena_profiler_sampler_read(&stats);
    evidence("ATHENA_IMPROVEMENTS SAMPLER off=%u on=%u captures=%u lost=%u overhead=%u workload=%08lx\n",
        (unsigned)off, (unsigned)on, (unsigned)stats.captured, (unsigned)stats.dropped,
        (unsigned)stats.handler_ticks, (unsigned long)busy_loop);
    unsigned attributed = 0;
    if (samples) {
        for (unsigned i = 0; i < stats.captured; i++) {
            uintptr_t distance = samples[i].pc - (uintptr_t)busy_loop;
            attributed += distance < 128;
            evidence("ATHENA_IMPROVEMENTS PC %08lx %u\n",
                (unsigned long)samples[i].pc, (unsigned)samples[i].tick);
        }
    }
    report("sampler-attribution", started && stats.captured >= 8 && attributed >= stats.captured / 2);
    uint32_t frames_off = sampled_frames();
    bool frames_started = athena_profiler_sampler_start(128);
    uint32_t frames_on = sampled_frames();
    athena_profiler_sampler_stop();
    athena_profiler_sampler_read(&stats);
    evidence("ATHENA_IMPROVEMENTS SAMPLER_FRAME offTicks=%u onTicks=%u captures=%u lost=%u\n",
        (unsigned)frames_off, (unsigned)frames_on, (unsigned)stats.captured, (unsigned)stats.dropped);
    report("sampler-frame-cadence", frames_started && frames_on > 0 && stats.captured > 0);

    uint32_t ordinary = athena_ee_float_bits(ATHENA_EE_MUL, 0x7f7fffff, 0x3f800000);
    uint32_t divide = athena_ee_float_bits(ATHENA_EE_DIV, 0x3f800000, 0);
    uint32_t denormal = athena_ee_float_bits(ATHENA_EE_MUL, 0x00800000, 0x3f000000);
    uint32_t add = athena_ee_float_bits(ATHENA_EE_ADD, 0x3f800000, 0x33c00000);
    evidence("ATHENA_IMPROVEMENTS FPU max=%08x divByZero=%08x underflow=%08x truncation=%08x\n",
        (unsigned)ordinary, (unsigned)divide, (unsigned)denormal, (unsigned)add);
    report("ee-division-saturates", ordinary == 0x7f7fffffu &&
        (divide & 0x7fffffff) >= 0x7f7fffffu && !denormal);

}

int athena_main(int argc, char **argv)
{
    const char *path = log_path;
    FILE *flags = fopen("flags.txt", "r");
    if (flags) {
        char options[32];
        if (fgets(options, sizeof(options), flags))
            sscanf(options, "%d %d %d %d", &disc_lock, &test_reset, &pad_parallel, &pad_expected);
        if (fgets(log_path, sizeof(log_path), flags))
            log_path[strcspn(log_path, "\r\n")] = 0;
        fclose(flags);
    }
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--validation-log=", 17))
            path = argv[i] + 17;
    }
    log_file = fopen(path, "w");
    graphics_service_init();
    athena_disc_io_set_enabled(disc_lock != 0);
    if (pad_expected == 2)
        unplug_prompt();
    readiness();
    fragmentation();
    pages();
    video();
    audio();
    audio_pressure();
    disc_contention();
    runtime();
    if (test_reset) reset_audio(path);

    const char *marker = failures ? "ATHENA_IMPROVEMENTS COMPLETE_FAIL" : "ATHENA_IMPROVEMENTS COMPLETE_PASS";
    bool saved = false;
    if (log_file) {
        bool wrote = fprintf(log_file, "%s\n", marker) > 0 && !ferror(log_file);
        saved = fclose(log_file) == 0 && wrote;
    }
    AthenaFont *font = athena_font_load_ex(NULL, 16, NULL);
    char title[64], log_status[300];
    snprintf(title, sizeof(title), "ATHENAENV / %s / %u de %u", failures ? "FAIL" : "PASS",
        case_count - failures, case_count);
    snprintf(log_status, sizeof(log_status), "%s%s", saved ? "Relatorio salvo em " : "Relatorio indisponivel em ", path);
    puts(marker);
    for (;;) {
        clearScreen(failures ? 0x801820b0 : 0x80208018);
        if (font) {
            athena_font_print(font, 32, 32, title);
            for (unsigned index = 0; index < case_count; index++) {
                char line[96];
                snprintf(line, sizeof(line), "%s  %s", cases[index].pass ? "PASS" : "FAIL", cases[index].name);
                athena_font_print(font, index < 12 ? 32 : 320, 68 + 22 * (index % 12), line);
            }
            athena_font_print(font, 32, 350, log_status);
        }
        flipScreen();
    }
}
