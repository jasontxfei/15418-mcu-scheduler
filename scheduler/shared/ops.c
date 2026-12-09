#include "ops.h"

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
