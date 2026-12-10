#ifndef SCHEDULER_SHARED_FIR_H_
#define SCHEDULER_SHARED_FIR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIR_MAX_TAPS 32U
#define FIR_MAX_COEFFICIENT_L1 65535U

// Immutable FIR filter specification shared safely across cores.
typedef struct {
  uint32_t tap_count;
  int16_t coefficients[FIR_MAX_TAPS];
} FirPlan;

// Initializes |plan| with |taps| signed coefficients (|coefficients[0]| weights
// the current sample). Rejects invalid pointers, out-of-range tap counts, or
// sum(|c|) > FIR_MAX_COEFFICIENT_L1 so all int16_t inputs fit in int32_t.
// Sets plan->tap_count to 0 on failure.
bool FirPlanInit(FirPlan* plan, const int16_t* coefficients, size_t taps);

// Computes unscaled integer convolution:
//   output[n] = sum_{k=0..taps-1} coefficients[k] * input[n - k]
// with zero-padded history for n < 0. Buffers must not overlap.
void FirFilterScalar(const FirPlan* plan, const int16_t* input, int32_t* output,
                     size_t sample_count);
void FirFilterDsp(const FirPlan* plan, const int16_t* input, int32_t* output,
                  size_t sample_count);

// Overlap-save variants expecting |history_len| valid samples directly before
// |input| (input[-history_len .. -1]). Missing leading history beyond
// |history_len| is zero-padded at startup.
void FirFilterHaloScalar(const FirPlan* plan, const int16_t* input,
                         size_t history_len, int32_t* output,
                         size_t sample_count);
void FirFilterHaloDsp(const FirPlan* plan, const int16_t* input,
                      size_t history_len, int32_t* output, size_t sample_count);

#endif  // SCHEDULER_SHARED_FIR_H_
