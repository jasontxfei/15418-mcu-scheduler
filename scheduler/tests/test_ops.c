#include "ops.h"
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t rng_next(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void check_threshold_case(const int32_t *in, size_t count, int32_t thresh)
{
    uint8_t buf_scalar[1040];
    uint8_t buf_fast[1040];
    assert(count <= 1024U);

    memset(buf_scalar, 0xA5U, sizeof(buf_scalar));
    memset(buf_fast, 0x5AU, sizeof(buf_fast));

    /* Offset by +8 so both pre- and post-guard bytes are checked, and also
     * exercise non-4-byte-aligned output base pointers at offset +9..+11. */
    const size_t base = 8U + (count & 3U);
    threshold_scalar(in, buf_scalar + base, count, thresh);
    threshold_fast(in, buf_fast + base, count, thresh);

    for (size_t i = 0U; i < base; ++i)
    {
        assert(buf_scalar[i] == 0xA5U);
        assert(buf_fast[i] == 0x5AU);
    }
    for (size_t i = 0U; i < count; ++i)
    {
        const uint8_t expected = (in[i] >= thresh) ? 1U : 0U;
        assert(buf_scalar[base + i] == expected);
        assert(buf_fast[base + i] == expected);
    }
    for (size_t i = base + count; i < sizeof(buf_scalar); ++i)
    {
        assert(buf_scalar[i] == 0xA5U);
        assert(buf_fast[i] == 0x5AU);
    }
}

int main(void)
{
    /* Zero-length safety with NULL pointers. */
    threshold_scalar(NULL, NULL, 0U, 0);
    threshold_fast(NULL, NULL, 0U, 42);
    assert(mask_reduce_count(NULL, 0U) == 0U);

    /* Boundary and extreme threshold values. */
    const int32_t extremes[] = {
        INT32_MIN, INT32_MIN + 1, -1000, -1, 0, 1, 1000, INT32_MAX - 1, INT32_MAX
    };
    const size_t n_ext = sizeof(extremes) / sizeof(extremes[0]);
    const int32_t thresholds[] = {
        INT32_MIN, INT32_MIN + 1, -1, 0, 1, INT32_MAX - 1, INT32_MAX
    };
    for (size_t t = 0U; t < sizeof(thresholds) / sizeof(thresholds[0]); ++t)
    {
        check_threshold_case(extremes, n_ext, thresholds[t]);
    }

    /* Random inputs across lengths 1..35 plus power-of-two blocks. */
    uint32_t seed = 0x15418CA7U;
    int32_t inputs[1024];
    for (size_t i = 0U; i < 1024U; ++i)
    {
        inputs[i] = (int32_t)rng_next(&seed);
    }

    size_t cases = 0U;
    for (size_t len = 1U; len <= 35U; ++len)
    {
        check_threshold_case(inputs, len, 0);
        check_threshold_case(inputs, len, inputs[len / 2U]);
        cases += 2U;
    }
    const size_t pow2_lens[] = {64U, 128U, 256U, 512U, 1024U};
    for (size_t idx = 0U; idx < sizeof(pow2_lens) / sizeof(pow2_lens[0]); ++idx)
    {
        const size_t len = pow2_lens[idx];
        check_threshold_case(inputs, len, (int32_t)rng_next(&seed));
        cases += 1U;
    }

    /* Reduce count checks: all-0, all-1, mixed non-zero byte values, lengths 0..1024. */
    uint8_t mask[1024];
    memset(mask, 0U, sizeof(mask));
    assert(mask_reduce_count(mask, 1024U) == 0U);
    memset(mask, 1U, sizeof(mask));
    assert(mask_reduce_count(mask, 1024U) == 1024U);

    const uint8_t pattern[] = {0U, 1U, 2U, 255U, 0U, 128U, 0U};
    for (size_t len = 0U; len <= 1024U; ++len)
    {
        uint32_t expected_sum = 0U;
        for (size_t i = 0U; i < len; ++i)
        {
            const uint8_t v = (len == 0U) ? 0U : pattern[(i + len) % sizeof(pattern)];
            mask[i] = v;
            if (v != 0U)
            {
                ++expected_sum;
            }
        }
        assert(mask_reduce_count(mask, len) == expected_sum);
        ++cases;
    }

    printf("PASS: ops host tests (%zu cases verified)\n", cases);
    return 0;
}
