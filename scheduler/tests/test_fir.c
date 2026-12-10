#include "fir.h"

#include <assert.h>
#include <stdio.h>

static uint32_t g_seed = 15418U;

static uint32_t RandomWord(void) {
  g_seed ^= g_seed << 13;
  g_seed ^= g_seed >> 17;
  g_seed ^= g_seed << 5;
  return g_seed;
}

static void RunFullOutputTests(unsigned* cases_out) {
  FirPlan plan;
  const int16_t kRejected[] = {-32768, -32768};
  const int16_t kAccepted[] = {-32768, 32767};
  assert(!FirPlanInit(NULL, kAccepted, 2U));
  assert(!FirPlanInit(&plan, NULL, 2U));
  assert(!FirPlanInit(&plan, kAccepted, 0U));
  assert(!FirPlanInit(&plan, kAccepted, FIR_MAX_TAPS + 1U));
  assert(!FirPlanInit(&plan, kRejected, 2U));
  assert(plan.tap_count == 0U);
  assert(FirPlanInit(&plan, kAccepted, 2U));

  unsigned cases = 0U;
  for (size_t taps = 1U; taps <= FIR_MAX_TAPS; ++taps) {
    for (size_t size = 0U; size <= 103U; ++size) {
      for (unsigned pattern = 0U; pattern < 5U; ++pattern) {
        int16_t coefficients[FIR_MAX_TAPS];
        int16_t storage[106];
        int16_t* input = storage + 1;  // Exercise halfword alignment.
        int32_t scalar[106];
        int32_t dsp[106];
        for (size_t k = 0U; k < taps; ++k) {
          coefficients[k] = (int16_t)((int32_t)(RandomWord() % 2047U) - 1023);
        }
        if (pattern == 4U) {
          for (size_t k = 0U; k < taps; ++k) {
            coefficients[k] = 0;
          }
          coefficients[0] = -32768;
          if (taps > 1U) {
            coefficients[taps - 1U] = 32767;
          }
        }
        for (size_t n = 0U; n < size; ++n) {
          if (pattern == 0U) {
            input[n] = INT16_MIN;
          } else if (pattern == 1U) {
            input[n] = INT16_MAX;
          } else if (pattern == 2U) {
            input[n] = (n % 2U) ? INT16_MAX : INT16_MIN;
          } else {
            input[n] = (int16_t)((int32_t)(RandomWord() & 65535U) - 32768);
          }
        }
        assert(FirPlanInit(&plan, coefficients, taps));
        scalar[0] = dsp[0] = 1234567;
        scalar[size + 1U] = dsp[size + 1U] = 7654321;
        FirFilterScalar(&plan, input, scalar + 1U, size);
        FirFilterDsp(&plan, input, dsp + 1U, size);
        for (size_t n = 0U; n < size; ++n) {
          int64_t expected = 0;
          for (size_t k = 0U; k < taps && k <= n; ++k) {
            expected += (int64_t)input[n - k] * coefficients[k];
          }
          assert(scalar[n + 1U] == expected);
          assert(dsp[n + 1U] == expected);
        }
        assert(scalar[0] == 1234567 && dsp[0] == 1234567);
        assert(scalar[size + 1U] == 7654321 && dsp[size + 1U] == 7654321);
        ++cases;
      }
    }
  }

  assert(FirPlanInit(&plan, kAccepted, 2U));
  FirFilterScalar(&plan, NULL, NULL, 0U);
  FirFilterDsp(&plan, NULL, NULL, 0U);
  FirFilterHaloScalar(&plan, NULL, 0U, NULL, 0U);
  FirFilterHaloDsp(&plan, NULL, 3U, NULL, 0U);
  *cases_out = cases;
}

static void RunHaloTests(unsigned* halo_cases_out) {
  FirPlan plan;
  unsigned halo_cases = 0U;
  for (size_t taps = 1U; taps <= FIR_MAX_TAPS; ++taps) {
    int16_t coefficients[FIR_MAX_TAPS];
    int16_t full_in[193];
    int32_t full_expected[192];
    for (size_t k = 0U; k < taps; ++k) {
      coefficients[k] = (int16_t)((int32_t)(RandomWord() % 2047U) - 1023);
    }
    assert(FirPlanInit(&plan, coefficients, taps));
    for (size_t n = 0U; n < 192U; ++n) {
      full_in[n + 1U] = (int16_t)((int32_t)(RandomWord() & 65535U) - 32768);
    }
    const int16_t* sig = full_in + 1U;
    for (size_t n = 0U; n < 192U; ++n) {
      int64_t acc = 0;
      for (size_t k = 0U; k < taps && k <= n; ++k) {
        acc += (int64_t)sig[n - k] * coefficients[k];
      }
      full_expected[n] = (int32_t)acc;
    }

    int32_t out_s[66];
    int32_t out_d[66];
    const size_t chunk_len = 64U;
    for (size_t c = 0U; c < 3U; ++c) {
      const size_t off = c * chunk_len;
      const size_t hist = (c == 0U) ? 0U : (taps - 1U);
      out_s[0] = out_d[0] = 1234567;
      out_s[chunk_len + 1U] = out_d[chunk_len + 1U] = 7654321;
      FirFilterHaloScalar(&plan, sig + off, hist, out_s + 1U, chunk_len);
      FirFilterHaloDsp(&plan, sig + off, hist, out_d + 1U, chunk_len);
      for (size_t n = 0U; n < chunk_len; ++n) {
        assert(out_s[n + 1U] == full_expected[off + n]);
        assert(out_d[n + 1U] == full_expected[off + n]);
      }
      assert(out_s[0] == 1234567 && out_d[0] == 1234567);
      assert(out_s[chunk_len + 1U] == 7654321 &&
             out_d[chunk_len + 1U] == 7654321);
      ++halo_cases;
    }

    const size_t part_off = 37U;
    const size_t part_hist = taps / 2U;
    const size_t part_len = 63U;
    out_s[0] = out_d[0] = 1234567;
    out_s[part_len + 1U] = out_d[part_len + 1U] = 7654321;
    FirFilterHaloScalar(&plan, sig + part_off, part_hist, out_s + 1U, part_len);
    FirFilterHaloDsp(&plan, sig + part_off, part_hist, out_d + 1U, part_len);
    for (size_t n = 0U; n < part_len; ++n) {
      int64_t exp = 0;
      for (size_t k = 0U; k < taps && k <= n + part_hist; ++k) {
        const ptrdiff_t idx =
            (ptrdiff_t)part_off + (ptrdiff_t)n - (ptrdiff_t)k;
        exp += (int64_t)sig[idx] * coefficients[k];
      }
      assert(out_s[n + 1U] == (int32_t)exp);
      assert(out_d[n + 1U] == (int32_t)exp);
    }
    assert(out_s[0] == 1234567 && out_d[0] == 1234567);
    assert(out_s[part_len + 1U] == 7654321 &&
           out_d[part_len + 1U] == 7654321);
    ++halo_cases;
  }
  *halo_cases_out = halo_cases;
}

int main(void) {
  unsigned cases = 0U;
  unsigned halo_cases = 0U;
  RunFullOutputTests(&cases);
  RunHaloTests(&halo_cases);
  printf(
      "PASS: %u full-output cases + %u halo cases, coeff bounds, and guards\n",
      cases, halo_cases);
  return 0;
}
