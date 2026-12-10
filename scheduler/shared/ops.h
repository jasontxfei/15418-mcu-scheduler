#ifndef SCHEDULER_SHARED_OPS_H_
#define SCHEDULER_SHARED_OPS_H_

#include <stddef.h>
#include <stdint.h>

// Writes output[n] = (input[n] >= threshold) ? 1 : 0 for sample_count items.
// ThresholdFast unrolls 4x using byte stores to remain ARMv6-M safe.
void ThresholdScalar(const int32_t* input, uint8_t* output, size_t sample_count,
                     int32_t threshold);
void ThresholdFast(const int32_t* input, uint8_t* output, size_t sample_count,
                   int32_t threshold);

// Returns the number of non-zero entries in mask[0 .. sample_count - 1].
uint32_t MaskReduceCount(const uint8_t* mask, size_t sample_count);

// Applies a 2nd-order Butterworth low-pass IIR biquad in single-precision
// IEEE-754 float and stores raw float bits in |output_bits|. Built with
// -ffp-contract=off so M4 hardware FPU and M0+ soft-float stay bit-exact.
void Fp32BiquadI16ToBits(const int16_t* input, int32_t* output_bits,
                         size_t sample_count);

// Copies |input| into |output| and sorts ascending via insertion sort.
void SortI16ToI32(const int16_t* input, int32_t* output, size_t sample_count);

#endif  // SCHEDULER_SHARED_OPS_H_
