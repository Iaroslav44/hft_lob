#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace nexus::quant {

// Return floor(sum(price * volume) / sum(volume)), or zero for zero total volume.
// Both arrays contain count elements; null pointers are permitted when count is zero.
inline std::uint64_t calculate_vwap_int_avx2(const std::uint32_t* prices,
                                           const std::uint32_t* volumes,
                                           std::size_t count) noexcept {
    using Wide = __uint128_t;
    static_assert(std::numeric_limits<std::size_t>::digits <= 64,
                  "VWAP accumulation requires a count of at most 64 bits");

    // With 32-bit inputs and a 64-bit count, the numerator is strictly below
    // 2^128 and the denominator below 2^96.
    Wide total_value = 0;
    Wide total_volume = 0;
#if defined(__AVX2__)
    const std::size_t vector_end = count - count % 8;
#else
    constexpr std::size_t vector_end = 0;
#endif
    for (auto tail = vector_end; tail < count; ++tail) {
        total_value += static_cast<std::uint64_t>(prices[tail]) * volumes[tail];
        total_volume += volumes[tail];
    }

#if defined(__AVX2__)
    const auto reduce = [](__m256i lanes) noexcept {
        const __m128i pairs = _mm_add_epi64(_mm256_castsi256_si128(lanes),
                                            _mm256_extracti128_si256(lanes, 1));
        return static_cast<std::uint64_t>(
            _mm_cvtsi128_si64(_mm_add_epi64(pairs, _mm_srli_si128(pairs, 8))));
    };
    // Sum the two words of each product separately. Even after horizontal
    // reduction each sum is bounded by 2^16 * (2^32 - 1), including volume.
    constexpr std::size_t kBlockSize = 1U << 16;
    const __m256i low_word_mask = _mm256_set1_epi64x(0xffffffffLL);
    std::size_t i = 0;
    while (i < vector_end) {
        const auto end = i + std::min(kBlockSize, vector_end - i);
        __m256i low = _mm256_setzero_si256();
        __m256i high = _mm256_setzero_si256();
        __m256i volume = _mm256_setzero_si256();
        do {
            const __m256i p = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(prices + i));
            const __m256i v = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(volumes + i));
            const __m256i odd_v = _mm256_srli_epi64(v, 32);
            const __m256i even = _mm256_mul_epu32(p, v);
            const __m256i odd = _mm256_mul_epu32(_mm256_srli_epi64(p, 32), odd_v);
            low = _mm256_add_epi64(low, _mm256_add_epi64(
                _mm256_and_si256(even, low_word_mask), _mm256_and_si256(odd, low_word_mask)));
            high = _mm256_add_epi64(high, _mm256_add_epi64(
                _mm256_srli_epi64(even, 32), _mm256_srli_epi64(odd, 32)));
            volume = _mm256_add_epi64(volume, _mm256_add_epi64(
                _mm256_and_si256(v, low_word_mask), odd_v));
            i += 8;
        } while (i < end);
        total_value += (static_cast<Wide>(reduce(high)) << 32) + reduce(low);
        total_volume += reduce(volume);
    }
#endif

    return total_volume == 0 ? 0 :
        static_cast<std::uint64_t>(total_value / total_volume);
}

} // namespace nexus::quant
