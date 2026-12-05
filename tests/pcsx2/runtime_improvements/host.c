#include <assert.h>
#include <stdint.h>
#include <string.h>

#include <athena/ee_fpu.h>
#include <athena/page_archive.h>
#include <athena/profiler.h>

int main(void)
{
    static const uint8_t block[] = {0x15, 'A', 1, 0, 0x50, '1', '2', '3', '4', '5'};
    uint8_t output[15];
    assert(athena_lz4_decode(block, sizeof(block), output, sizeof(output)) == ATHENA_PAGE_OK);
    assert(!memcmp(output, "AAAAAAAAAA12345", sizeof(output)));
    assert(athena_lz4_decode(block, sizeof(block) - 1, output, sizeof(output)) == ATHENA_PAGE_FORMAT);
    assert(athena_lz4_decode(block, sizeof(block), output, sizeof(output) - 1) == ATHENA_PAGE_FORMAT);
    const uint8_t invalid_distance[] = {0, 0, 0, 0};
    assert(athena_lz4_decode(invalid_distance, sizeof(invalid_distance), output, sizeof(output)) ==
        ATHENA_PAGE_FORMAT);

    assert(athena_profiler_elapsed(UINT32_MAX - 7, 4) == 12);
    assert(athena_ee_float_bits(ATHENA_EE_MUL, 0x7f7fffff, 0x3f800000) == 0x7f7fffff);
    assert(athena_ee_float_bits(ATHENA_EE_ADD, 0x3f800000, 0x33c00000) == 0x3f800000);
    assert(athena_ee_float_bits(ATHENA_EE_DIV, 0xbf800000, 0) == 0xffffffff);
    assert(athena_ee_float_bits(ATHENA_EE_MUL, 0x00800000, 0x3f000000) == 0);
    assert(athena_ee_float_is_saturated(0x7fffffff));
    assert(!athena_ee_float_is_saturated(0x7f7fffff));
    return 0;
}
