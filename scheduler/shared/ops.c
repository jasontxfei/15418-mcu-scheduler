#include "ops.h"
#include <string.h>

void threshold_scalar(const int32_t *input, uint8_t *output,
                      size_t sample_count, int32_t threshold)
{
    for (size_t i = 0U; i < sample_count; ++i)
    {
        output[i] = (input[i] >= threshold) ? 1U : 0U;
    }
}

void threshold_fast(const int32_t *input, uint8_t *output,
                    size_t sample_count, int32_t threshold)
{
    size_t i = 0U;
    for (; i + 4U <= sample_count; i += 4U)
    {
        const int32_t x0 = input[i];
        const int32_t x1 = input[i + 1U];
        const int32_t x2 = input[i + 2U];
        const int32_t x3 = input[i + 3U];
        output[i] = (x0 >= threshold) ? 1U : 0U;
        output[i + 1U] = (x1 >= threshold) ? 1U : 0U;
        output[i + 2U] = (x2 >= threshold) ? 1U : 0U;
        output[i + 3U] = (x3 >= threshold) ? 1U : 0U;
    }
    for (; i < sample_count; ++i)
    {
        output[i] = (input[i] >= threshold) ? 1U : 0U;
    }
}

uint32_t mask_reduce_count(const uint8_t *mask, size_t sample_count)
{
    uint32_t count = 0U;
    size_t i = 0U;
    for (; i + 4U <= sample_count; i += 4U)
    {
        count += (mask[i] != 0U) ? 1U : 0U;
        count += (mask[i + 1U] != 0U) ? 1U : 0U;
        count += (mask[i + 2U] != 0U) ? 1U : 0U;
        count += (mask[i + 3U] != 0U) ? 1U : 0U;
    }
    for (; i < sample_count; ++i)
    {
        count += (mask[i] != 0U) ? 1U : 0U;
    }
    return count;
}

void fp32_biquad_i16_to_bits(const int16_t *input, int32_t *output_bits,
                             size_t sample_count)
{
    if (sample_count == 0U)
    {
        return;
    }
    const float b0 = 0.06745527f;
    const float b1 = 0.13491055f;
    const float b2 = 0.06745527f;
    const float a1 = -1.1429805f;
    const float a2 = 0.4128016f;
    const float inv_scale = 1.0f / 32768.0f;

    float x1 = 0.0f;
    float x2 = 0.0f;
    float y1 = 0.0f;
    float y2 = 0.0f;
    for (size_t n = 0U; n < sample_count; ++n)
    {
        const float x = (float)input[n] * inv_scale;
        const float y = ((b0 * x + b1 * x1) + b2 * x2) - (a1 * y1 + a2 * y2);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        int32_t bits = 0;
        memcpy(&bits, &y, sizeof(bits));
        output_bits[n] = bits;
    }
}

void sort_i16_to_i32(const int16_t *input, int32_t *output, size_t sample_count)
{
    if (sample_count == 0U)
    {
        return;
    }
    output[0] = (int32_t)input[0];
    for (size_t i = 1U; i < sample_count; ++i)
    {
        const int32_t key = (int32_t)input[i];
        size_t j = i;
        while (j > 0U && output[j - 1U] > key)
        {
            output[j] = output[j - 1U];
            --j;
        }
        output[j] = key;
    }
}
