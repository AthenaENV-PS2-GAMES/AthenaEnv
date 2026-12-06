#ifndef ATHENA_EE_FPU_H
#define ATHENA_EE_FPU_H

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    ATHENA_EE_ADD, ATHENA_EE_SUB, ATHENA_EE_MUL, ATHENA_EE_DIV,
} AthenaEeFloatOp;

/* IEEE FLT_MAX (0x7f7fffff) is a normal finite operand on both platforms.
 * The EE uses exponent 255 for additional finite values. */
static inline int athena_ee_float_is_saturated(uint32_t bits)
{
    return (bits & UINT32_C(0x7fffffff)) == UINT32_C(0x7fffffff);
}

#if !defined(__mips__)
static inline double athena_ee_float_decode(uint32_t bits)
{
    int exponent = (bits >> 23) & 255;
    double value = exponent
        ? ldexp((double)((bits & 0x7fffff) | 0x800000), exponent - 150)
        : 0.0;
    return bits >> 31 ? -value : value;
}
#endif

/* Opt-in host model for individual EE instructions. Input and output use
 * raw bits so exponent-255 values can round-trip through an IEEE host.
 * Models flushing, finite saturation and truncation; does not model FCR31,
 * accumulator instructions or implementation-specific intermediate precision. */
static inline uint32_t athena_ee_float_bits(AthenaEeFloatOp op, uint32_t a, uint32_t b)
{
#if defined(__mips__)
    float left, right, value;
    memcpy(&left, &a, sizeof(a));
    memcpy(&right, &b, sizeof(b));
    switch (op) {
        case ATHENA_EE_ADD: __asm__ volatile("add.s %0,%1,%2" : "=f"(value) : "f"(left), "f"(right)); break;
        case ATHENA_EE_SUB: __asm__ volatile("sub.s %0,%1,%2" : "=f"(value) : "f"(left), "f"(right)); break;
        case ATHENA_EE_MUL: __asm__ volatile("mul.s %0,%1,%2" : "=f"(value) : "f"(left), "f"(right)); break;
        case ATHENA_EE_DIV: __asm__ volatile("div.s %0,%1,%2" : "=f"(value) : "f"(left), "f"(right)); break;
        default: return 0;
    }
    uint32_t result;
    memcpy(&result, &value, sizeof(result));
    return result;
#else
    double left = athena_ee_float_decode(a), right = athena_ee_float_decode(b), value;
    switch (op) {
        case ATHENA_EE_ADD: value = left + right; break;
        case ATHENA_EE_SUB: value = left - right; break;
        case ATHENA_EE_MUL: value = left * right; break;
        case ATHENA_EE_DIV:
            if (right == 0)
                return UINT32_C(0x7fffffff) | ((a ^ b) & UINT32_C(0x80000000));
            value = left / right;
            break;
        default: return 0;
    }
    uint32_t sign = signbit(value) ? UINT32_C(0x80000000) : 0;
    int exponent;
    double fraction = frexp(fabs(value), &exponent);
    if (!fraction || exponent < -125)
        return sign;
    if (exponent > 129)
        return sign | UINT32_C(0x7fffffff);
    uint32_t mantissa = (uint32_t)ldexp(fraction, 24) & 0x7fffff;
    return sign | ((uint32_t)(exponent + 126) << 23) | mantissa;
#endif
}

#endif
