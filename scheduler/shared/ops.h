#ifndef MCU_SCHEDULER_OPS_H
#define MCU_SCHEDULER_OPS_H

#include <stddef.h>
#include <stdint.h>

/* Threshold kernels implement:
 *   output[n] = (input[n] >= threshold) ? 1U : 0U;
 * for 0 <= n < sample_count.
 * sample_count == 0 touches neither input nor output.
 * threshold_fast uses 4x unrolled scalar uint8_t stores (ARMv6-M safe, no
 * unaligned 32-bit writes) and is bit-exact with threshold_scalar. */
void threshold_scalar(const int32_t *input, uint8_t *output,
                      size_t sample_count, int32_t threshold);
void threshold_fast(const int32_t *input, uint8_t *output,
                    size_t sample_count, int32_t threshold);

/* Returns exact count of non-zero elements in mask[0 .. sample_count - 1].
 * sample_count == 0 returns 0 without dereferencing mask. */
uint32_t mask_reduce_count(const uint8_t *mask, size_t sample_count);

#endif
