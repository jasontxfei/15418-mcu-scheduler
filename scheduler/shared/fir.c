#include "fir.h"

#include <string.h>

#if defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
#include "cmsis_compiler.h"
#endif

static int32_t DotScalar(const int16_t* input, const int16_t* coefficients,
                         size_t n, size_t taps) {
  int32_t sum = 0;
  for (size_t k = 0U; k < taps; ++k) {
    sum += (int32_t)input[n - k] * coefficients[k];
  }
  return sum;
}

// signed indices let halo jobs read samples just before the current chunk
static int32_t DotScalarSigned(const int16_t* input,
                               const int16_t* coefficients, ptrdiff_t n,
                               size_t count) {
  int32_t sum = 0;
  for (size_t k = 0U; k < count; ++k) {
    sum += (int32_t)input[n - (ptrdiff_t)k] * coefficients[k];
  }
  return sum;
}

// memcpy avoids unaligned aliasing issues while compiling to LDR on M4.
// __SMLADX multiplies crossed lanes, matching reversed input vs. coeff order.
static int32_t MacPair(const int16_t* input, const int16_t* coefficients,
                       int32_t sum) {
#if defined(__ARM_FEATURE_DSP) && (__ARM_FEATURE_DSP == 1)
  uint32_t x = 0U;
  uint32_t c = 0U;
  memcpy(&x, input, sizeof(x));
  memcpy(&c, coefficients, sizeof(c));
  return (int32_t)__SMLADX(x, c, (uint32_t)sum);
#else
  // M0+ uses the same paired calculation in ordinary integer arithmetic
  return sum + (int32_t)input[1] * coefficients[0] +
         (int32_t)input[0] * coefficients[1];
#endif
}

bool FirPlanInit(FirPlan* plan, const int16_t* coefficients, size_t taps) {
  if (plan == NULL) {
    return false;
  }
  plan->tap_count = 0U;
  if (coefficients == NULL || taps == 0U || taps > FIR_MAX_TAPS) {
    return false;
  }
  // bound the sum of coefficient magnitudes to prevent int32 overflow
  uint32_t magnitude = 0U;
  for (size_t k = 0U; k < taps; ++k) {
    const int32_t c = coefficients[k];
    magnitude += (uint32_t)(c < 0 ? -c : c);
  }
  if (magnitude > FIR_MAX_COEFFICIENT_L1) {
    return false;
  }
  memcpy(plan->coefficients, coefficients, taps * sizeof(*coefficients));
  plan->tap_count = (uint32_t)taps;
  return true;
}

void FirFilterScalar(const FirPlan* plan, const int16_t* restrict input,
                     int32_t* restrict output, size_t sample_count) {
  const size_t taps = plan->tap_count;
  const size_t startup =
      (sample_count < taps - 1U) ? sample_count : (taps - 1U);
  size_t n = 0U;
  // use the available history at the start; earlier samples count as zero
  for (; n < startup; ++n) {
    output[n] = DotScalar(input, plan->coefficients, n, n + 1U);
  }
  for (; n < sample_count; ++n) {
    output[n] = DotScalar(input, plan->coefficients, n, taps);
  }
}

void FirFilterDsp(const FirPlan* plan, const int16_t* restrict input,
                  int32_t* restrict output, size_t sample_count) {
  const size_t taps = plan->tap_count;
  const size_t startup =
      (sample_count < taps - 1U) ? sample_count : (taps - 1U);
  const int16_t* c = plan->coefficients;
  size_t n = 0U;
  // handle the short startup windows before using full tap pairs
  for (; n < startup; ++n) {
    output[n] = DotScalar(input, c, n, n + 1U);
  }
  // process four outputs per pass using the same coefficient pairs
  for (; sample_count - n >= 4U; n += 4U) {
    int32_t a = 0;
    int32_t b = 0;
    int32_t d = 0;
    int32_t e = 0;
    size_t k = 0U;
    for (; k + 1U < taps; k += 2U) {
      a = MacPair(input + n - k - 1U, c + k, a);
      b = MacPair(input + n - k, c + k, b);
      d = MacPair(input + n - k + 1U, c + k, d);
      e = MacPair(input + n - k + 2U, c + k, e);
    }
    // an odd tap count leaves one coefficient outside the paired loop
    if (k < taps) {
      a += (int32_t)input[n - k] * c[k];
      b += (int32_t)input[n - k + 1U] * c[k];
      d += (int32_t)input[n - k + 2U] * c[k];
      e += (int32_t)input[n - k + 3U] * c[k];
    }
    output[n] = a;
    output[n + 1U] = b;
    output[n + 2U] = d;
    output[n + 3U] = e;
  }
  // finish any outputs left after the groups of four
  for (; n < sample_count; ++n) {
    int32_t sum = 0;
    size_t k = 0U;
    for (; k + 1U < taps; k += 2U) {
      sum = MacPair(input + n - k - 1U, c + k, sum);
    }
    if (k < taps) {
      sum += (int32_t)input[n - k] * c[k];
    }
    output[n] = sum;
  }
}

void FirFilterHaloScalar(const FirPlan* plan, const int16_t* restrict input,
                         size_t history_len, int32_t* restrict output,
                         size_t sample_count) {
  if (sample_count == 0U) {
    return;
  }
  const size_t taps = plan->tap_count;
  // the preceding halo supplies history without waiting on another job
  const size_t hist = (history_len < taps - 1U) ? history_len : (taps - 1U);
  const size_t need = (taps - 1U) - hist;
  const size_t startup = (sample_count < need) ? sample_count : need;
  size_t n = 0U;
  for (; n < startup; ++n) {
    output[n] =
        DotScalarSigned(input, plan->coefficients, (ptrdiff_t)n, n + hist + 1U);
  }
  for (; n < sample_count; ++n) {
    output[n] = DotScalarSigned(input, plan->coefficients, (ptrdiff_t)n, taps);
  }
}

void FirFilterHaloDsp(const FirPlan* plan, const int16_t* restrict input,
                      size_t history_len, int32_t* restrict output,
                      size_t sample_count) {
  if (sample_count == 0U) {
    return;
  }
  const size_t taps = plan->tap_count;
  // the preceding halo supplies history without waiting on another job
  const size_t hist = (history_len < taps - 1U) ? history_len : (taps - 1U);
  const size_t need = (taps - 1U) - hist;
  const size_t startup = (sample_count < need) ? sample_count : need;
  const int16_t* c = plan->coefficients;
  size_t n = 0U;
  for (; n < startup; ++n) {
    output[n] = DotScalarSigned(input, c, (ptrdiff_t)n, n + hist + 1U);
  }
  // process four outputs per pass using the same coefficient pairs
  for (; sample_count - n >= 4U; n += 4U) {
    int32_t a = 0;
    int32_t b = 0;
    int32_t d = 0;
    int32_t e = 0;
    size_t k = 0U;
    for (; k + 1U < taps; k += 2U) {
      // negative offsets stay within the valid halo before input[0]
      const ptrdiff_t base = (ptrdiff_t)n - (ptrdiff_t)k;
      a = MacPair(input + base - 1, c + k, a);
      b = MacPair(input + base, c + k, b);
      d = MacPair(input + base + 1, c + k, d);
      e = MacPair(input + base + 2, c + k, e);
    }
    if (k < taps) {
      const ptrdiff_t base = (ptrdiff_t)n - (ptrdiff_t)k;
      a += (int32_t)input[base] * c[k];
      b += (int32_t)input[base + 1] * c[k];
      d += (int32_t)input[base + 2] * c[k];
      e += (int32_t)input[base + 3] * c[k];
    }
    output[n] = a;
    output[n + 1U] = b;
    output[n + 2U] = d;
    output[n + 3U] = e;
  }
  // finish any outputs left after the groups of four
  for (; n < sample_count; ++n) {
    int32_t sum = 0;
    size_t k = 0U;
    for (; k + 1U < taps; k += 2U) {
      sum = MacPair(input + (ptrdiff_t)n - (ptrdiff_t)k - 1, c + k, sum);
    }
    if (k < taps) {
      sum += (int32_t)input[(ptrdiff_t)n - (ptrdiff_t)k] * c[k];
    }
    output[n] = sum;
  }
}
