#include <kernel.h>
#include <strings.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <athena/disc_io.h>

static int disc_sema = -1;
static bool enabled;
static AthenaDiscIoStats stats;

static bool optical_device(const char *path)
{
    return !strncasecmp(path, "cdfs:", 5) || !strncasecmp(path, "cdrom", 5);
}

bool athena_disc_io_path(const char *path)
{
    if (!path)
        return false;
    if (strchr(path, ':'))
        return optical_device(path);
    char cwd[256];
    return getcwd(cwd, sizeof(cwd)) && optical_device(cwd);
}

bool athena_disc_io_set_enabled(bool value)
{
    if (value && disc_sema < 0) {
        ee_sema_t sema = {.init_count = 1, .max_count = 1};
        disc_sema = CreateSema(&sema);
        if (disc_sema < 0)
            return false;
    }
    int interrupts = DIntr();
    enabled = value;
    if (interrupts) EIntr();
    return true;
}

bool athena_disc_io_begin(bool optical)
{
    if (!optical || !enabled)
        return false;
    clock_t start = clock();
    if (WaitSema(disc_sema) < 0)
        return false;
    clock_t waited = clock() - start;
    int interrupts = DIntr();
    stats.acquisitions++;
    stats.wait_ticks += waited;
    if (interrupts) EIntr();
    return true;
}

void athena_disc_io_end(bool acquired)
{
    if (acquired)
        SignalSema(disc_sema);
}

void athena_disc_io_stats(AthenaDiscIoStats *out)
{
    if (!out)
        return;
    int interrupts = DIntr();
    *out = stats;
    if (interrupts) EIntr();
}
