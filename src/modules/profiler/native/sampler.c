#include <athena/profiler.h>

#if defined(__mips__)
#include <ee_regs.h>
#include <kernel.h>

#define MAX_SAMPLES 2048u
#define TIMER_HSYNC 3u
#define TIMER_AUTO_RESET (1u << 6)
#define TIMER_ENABLE (1u << 7)
#define TIMER_COMPARE_IRQ (1u << 8)
#define TIMER_COMPARE (1u << 10)
#define TIMER_OVERFLOW (1u << 11)
#define TIMER_CONFIG (TIMER_HSYNC | TIMER_AUTO_RESET | TIMER_ENABLE | TIMER_COMPARE_IRQ)
#define TIMER_ACK (TIMER_COMPARE | TIMER_OVERFLOW)

static AthenaProfilerSample samples[MAX_SAMPLES];
static volatile AthenaProfilerSampleStats counters;
static int handler_id = -1;
static uint32_t saved_count, saved_compare, saved_mode;

static int sample_interrupt(int cause, void *argument, void *address)
{
    (void)cause;
    (void)argument;
    /* The kernel supplies the interrupted PC; COP0 EPC here can point into
     * the kernel dispatch trampoline. */
    uintptr_t pc = (uintptr_t)address;
    uint32_t tick = athena_profiler_ticks();
    WR_EE_T1_MODE(TIMER_CONFIG | TIMER_ACK);

    uint32_t index = counters.captured;
    if (index < MAX_SAMPLES) {
        samples[index] = (AthenaProfilerSample){pc, tick};
        counters.captured = index + 1;
    } else {
        counters.dropped++;
    }
    counters.handler_ticks += athena_profiler_elapsed(tick, athena_profiler_ticks());
    ExitHandler();
    return 0;
}

bool athena_profiler_sampler_start(uint16_t hsyncs)
{
    if (handler_id >= 0 || hsyncs < 4 || (*R_EE_T1_MODE & TIMER_ENABLE))
        return false;
    handler_id = AddIntcHandler2(INTC_TIM1, sample_interrupt, 0, NULL);
    if (handler_id < 0)
        return false;

    int interrupts = DIntr();
    saved_count = *R_EE_T1_COUNT;
    saved_compare = *R_EE_T1_COMP;
    saved_mode = *R_EE_T1_MODE & ~TIMER_ACK;
    counters = (AthenaProfilerSampleStats){0};
    WR_EE_T1_COUNT(0);
    WR_EE_T1_COMP(hsyncs);
    WR_EE_T1_MODE(TIMER_CONFIG | TIMER_ACK);
    if (interrupts) EIntr();
    EnableIntc(INTC_TIM1);
    return true;
}

void athena_profiler_sampler_stop(void)
{
    if (handler_id < 0)
        return;
    DisableIntc(INTC_TIM1);
    WR_EE_T1_MODE(saved_mode | TIMER_ACK);
    WR_EE_T1_COUNT(saved_count);
    WR_EE_T1_COMP(saved_compare);
    RemoveIntcHandler(INTC_TIM1, handler_id);
    handler_id = -1;
}

const AthenaProfilerSample *athena_profiler_sampler_read(AthenaProfilerSampleStats *stats)
{
    if (handler_id >= 0)
        return NULL;
    if (stats)
        *stats = counters;
    return samples;
}

#else
bool athena_profiler_sampler_start(uint16_t hsyncs) { (void)hsyncs; return false; }
void athena_profiler_sampler_stop(void) {}
const AthenaProfilerSample *athena_profiler_sampler_read(AthenaProfilerSampleStats *stats)
{
    if (stats)
        *stats = (AthenaProfilerSampleStats){0};
    return NULL;
}
#endif
