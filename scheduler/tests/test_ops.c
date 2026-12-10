#include "ops.h"

#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t RngNext(uint32_t* state) {
  uint32_t x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static void CheckThresholdCase(const int32_t* in, size_t count,
                               int32_t thresh) {
  uint8_t buf_scalar[1040];
  uint8_t buf_fast[1040];
  assert(count <= 1024U);

  memset(buf_scalar, 0xA5U, sizeof(buf_scalar));
  memset(buf_fast, 0x5AU, sizeof(buf_fast));

  const size_t base = 8U + (count & 3U);
  ThresholdScalar(in, buf_scalar + base, count, thresh);
  ThresholdFast(in, buf_fast + base, count, thresh);

  for (size_t i = 0U; i < base; ++i) {
    assert(buf_scalar[i] == 0xA5U);
    assert(buf_fast[i] == 0x5AU);
  }
  for (size_t i = 0U; i < count; ++i) {
    const uint8_t expected = (in[i] >= thresh) ? 1U : 0U;
    assert(buf_scalar[base + i] == expected);
    assert(buf_fast[base + i] == expected);
  }
  for (size_t i = base + count; i < sizeof(buf_scalar); ++i) {
    assert(buf_scalar[i] == 0xA5U);
    assert(buf_fast[i] == 0x5AU);
  }
}

static void RunThresholdAndReduceTests(uint32_t* seed, size_t* cases) {
  ThresholdScalar(NULL, NULL, 0U, 0);
  ThresholdFast(NULL, NULL, 0U, 42);
  assert(MaskReduceCount(NULL, 0U) == 0U);

  const int32_t kExtremes[] = {INT32_MIN, INT32_MIN + 1, -1000, -1, 0,
                               1,         1000,          INT32_MAX - 1,
                               INT32_MAX};
  const size_t n_ext = sizeof(kExtremes) / sizeof(kExtremes[0]);
  const int32_t kThresholds[] = {INT32_MIN, INT32_MIN + 1, -1, 0,
                                 1,         INT32_MAX - 1, INT32_MAX};
  for (size_t t = 0U; t < sizeof(kThresholds) / sizeof(kThresholds[0]); ++t) {
    CheckThresholdCase(kExtremes, n_ext, kThresholds[t]);
  }

  int32_t inputs[1024];
  for (size_t i = 0U; i < 1024U; ++i) {
    inputs[i] = (int32_t)RngNext(seed);
  }
  for (size_t len = 1U; len <= 35U; ++len) {
    CheckThresholdCase(inputs, len, 0);
    CheckThresholdCase(inputs, len, inputs[len / 2U]);
    *cases += 2U;
  }
  const size_t kPow2Lens[] = {64U, 128U, 256U, 512U, 1024U};
  for (size_t idx = 0U; idx < sizeof(kPow2Lens) / sizeof(kPow2Lens[0]); ++idx) {
    CheckThresholdCase(inputs, kPow2Lens[idx], (int32_t)RngNext(seed));
    *cases += 1U;
  }

  uint8_t mask[1024];
  memset(mask, 0U, sizeof(mask));
  assert(MaskReduceCount(mask, 1024U) == 0U);
  memset(mask, 1U, sizeof(mask));
  assert(MaskReduceCount(mask, 1024U) == 1024U);

  const uint8_t kPattern[] = {0U, 1U, 2U, 255U, 0U, 128U, 0U};
  for (size_t len = 0U; len <= 1024U; ++len) {
    uint32_t expected_sum = 0U;
    for (size_t i = 0U; i < len; ++i) {
      const uint8_t v =
          (len == 0U) ? 0U : kPattern[(i + len) % sizeof(kPattern)];
      mask[i] = v;
      if (v != 0U) {
        ++expected_sum;
      }
    }
    assert(MaskReduceCount(mask, len) == expected_sum);
    ++(*cases);
  }
}

static void CheckBiquadReference(const int16_t* in, size_t len) {
  int32_t out_biquad[260];
  out_biquad[0] = 0x13572468;
  out_biquad[len + 1U] = 0x13572468;
  Fp32BiquadI16ToBits(in, out_biquad + 1U, len);

  const float b0 = 0.06745527f;
  const float b1 = 0.13491055f;
  const float b2 = 0.06745527f;
  const float a1 = -1.1429805f;
  const float a2 = 0.4128016f;
  const float inv = 1.0f / 32768.0f;
  float rx1 = 0.0f;
  float rx2 = 0.0f;
  float ry1 = 0.0f;
  float ry2 = 0.0f;
  for (size_t n = 0U; n < len; ++n) {
    const float x = (float)in[n] * inv;
    const float y = ((b0 * x + b1 * rx1) + b2 * rx2) - (a1 * ry1 + a2 * ry2);
    rx2 = rx1;
    rx1 = x;
    ry2 = ry1;
    ry1 = y;
    int32_t exp_bits = 0;
    memcpy(&exp_bits, &y, sizeof(exp_bits));
    assert(out_biquad[n + 1U] == exp_bits);
  }
  assert(out_biquad[0] == 0x13572468 && out_biquad[len + 1U] == 0x13572468);
}

static void RunBiquadAndSortTests(uint32_t* seed, size_t* cases) {
  Fp32BiquadI16ToBits(NULL, NULL, 0U);
  const int16_t kExt16[6] = {INT16_MIN, INT16_MAX, 0, -1, 1, INT16_MIN};
  CheckBiquadReference(kExt16, 6U);
  ++(*cases);

  int16_t in16[256];
  const size_t kFpLens[] = {1U, 7U, 64U, 127U, 256U};
  for (size_t li = 0U; li < sizeof(kFpLens) / sizeof(kFpLens[0]); ++li) {
    const size_t len = kFpLens[li];
    for (size_t n = 0U; n < len; ++n) {
      in16[n] = (int16_t)((int32_t)(RngNext(seed) & 65535U) - 32768);
    }
    CheckBiquadReference(in16, len);
    ++(*cases);
  }

  SortI16ToI32(NULL, NULL, 0U);
  int32_t out_sort[260];
  const size_t kSortLens[] = {1U, 2U, 7U, 64U, 127U, 256U};
  for (size_t li = 0U; li < sizeof(kSortLens) / sizeof(kSortLens[0]); ++li) {
    const size_t len = kSortLens[li];
    for (unsigned mode = 0U; mode < 4U; ++mode) {
      int64_t sum_in = 0;
      for (size_t n = 0U; n < len; ++n) {
        if (mode == 0U) {
          in16[n] = (int16_t)(-10000 + (int32_t)n * 50);
        } else if (mode == 1U) {
          in16[n] = (int16_t)(10000 - (int32_t)n * 50);
        } else if (mode == 2U) {
          in16[n] = (n & 1U) ? -7 : 7;
        } else {
          in16[n] = (int16_t)((int32_t)(RngNext(seed) & 65535U) - 32768);
        }
        sum_in += in16[n];
      }
      out_sort[0] = 0x13572468;
      out_sort[len + 1U] = 0x13572468;
      SortI16ToI32(in16, out_sort + 1U, len);
      int64_t sum_out = 0;
      for (size_t n = 0U; n < len; ++n) {
        sum_out += out_sort[n + 1U];
        if (n > 0U) {
          assert(out_sort[n] <= out_sort[n + 1U]);
        }
      }
      assert(sum_in == sum_out);
      assert(out_sort[0] == 0x13572468 && out_sort[len + 1U] == 0x13572468);
      ++(*cases);
    }
  }
}

int main(void) {
  uint32_t seed = 0x15418CA7U;
  size_t cases = 0U;
  RunThresholdAndReduceTests(&seed, &cases);
  RunBiquadAndSortTests(&seed, &cases);
  printf("PASS: ops host tests (%zu cases verified)\n", cases);
  return 0;
}
