// SPDX-License-Identifier: Apache-2.0

#include <bit>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>

namespace NGIN::SIMD::detail
{
    // Keep ISA-specific values local to this translation unit. In particular,
    // no over-aligned Vec storage crosses a baseline/AVX-512 ABI boundary.
    template<class... Needles>
    static auto ScanBytes(const std::uint8_t* data, std::size_t length, Needles... needles) noexcept -> std::size_t
    {
        if (!data)
            return length;
        std::size_t offset = 0;
        for (; length - offset >= 64; offset += 64)
        {
            const auto bytes = _mm512_loadu_si512(data + offset);
            const auto mask  = (_mm512_cmpeq_epi8_mask(bytes, _mm512_set1_epi8(static_cast<char>(needles))) | ...);
            if (mask)
                return offset + static_cast<std::size_t>(std::countr_zero(mask));
        }
        for (; offset < length; ++offset)
            if (((data[offset] == needles) || ...))
                return offset;
        return length;
    }

    auto RuntimeFindEqByteAVX512(const std::uint8_t* data, std::size_t length, std::uint8_t value) noexcept -> std::size_t
    {
        return ScanBytes(data, length, value);
    }

    auto RuntimeFindAny2ByteAVX512(const std::uint8_t* data,
                                   std::size_t         length,
                                   std::uint8_t        a,
                                   std::uint8_t        b) noexcept -> std::size_t
    {
        return ScanBytes(data, length, a, b);
    }

    auto RuntimeFindAny3ByteAVX512(const std::uint8_t* data,
                                   std::size_t         length,
                                   std::uint8_t        a,
                                   std::uint8_t        b,
                                   std::uint8_t        c) noexcept -> std::size_t
    {
        return ScanBytes(data, length, a, b, c);
    }

    auto RuntimeFindAny4ByteAVX512(const std::uint8_t* data,
                                   std::size_t         length,
                                   std::uint8_t        a,
                                   std::uint8_t        b,
                                   std::uint8_t        c,
                                   std::uint8_t        d) noexcept -> std::size_t
    {
        return ScanBytes(data, length, a, b, c, d);
    }
}// namespace NGIN::SIMD::detail
