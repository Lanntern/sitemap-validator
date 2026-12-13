#pragma once

#include <cstring>
#include <string>
#include <string_view>

#if !defined(SITE_AUDIT_SCALAR) && (defined(__SSE2__) || defined(_M_X64))
#include <emmintrin.h>
#elif !defined(SITE_AUDIT_SCALAR) && defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace text_ops {
// Operate on ASCII syntax only. Leave UTF-8 bytes intact. Loads never
// cross the end of the input, even for an unaligned string_view.
inline void lowercase(std::string& text) {
    size_t i = 0;
#if !defined(SITE_AUDIT_SCALAR) && (defined(__SSE2__) || defined(_M_X64))
    for (; text.size() - i >= 16; i += 16) {
        auto* p = reinterpret_cast<__m128i*>(text.data() + i);
        const auto v = _mm_loadu_si128(p);
        const auto upper = _mm_and_si128(_mm_cmpgt_epi8(v, _mm_set1_epi8('A' - 1)),
                                         _mm_cmpgt_epi8(_mm_set1_epi8('Z' + 1), v));
        _mm_storeu_si128(p, _mm_or_si128(v, _mm_and_si128(upper, _mm_set1_epi8(32))));
    }
#elif !defined(SITE_AUDIT_SCALAR) && defined(__aarch64__) && defined(__ARM_NEON)
    for (; text.size() - i >= 16; i += 16) {
        auto* p = reinterpret_cast<unsigned char*>(text.data() + i);
        const auto v = vld1q_u8(p);
        const auto upper = vcleq_u8(vsubq_u8(v, vdupq_n_u8('A')), vdupq_n_u8('Z' - 'A'));
        vst1q_u8(p, vorrq_u8(v, vandq_u8(upper, vdupq_n_u8(32))));
    }
#endif
    for (; i < text.size(); ++i)
        if (text[i] >= 'A' && text[i] <= 'Z') text[i] += 'a' - 'A';
}

// Return the length of the initial span containing none of the delimiters.
template<char... bytes>
inline size_t span(std::string_view input) {
    size_t i = 0;
#if !defined(SITE_AUDIT_SCALAR) && (defined(__SSE2__) || defined(_M_X64))
    for (; input.size() - i >= 16; i += 16) {
        const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(input.data() + i));
        auto hits = _mm_setzero_si128();
        ((hits = _mm_or_si128(hits, _mm_cmpeq_epi8(v, _mm_set1_epi8(bytes)))), ...);
        if (_mm_movemask_epi8(hits)) break;
    }
#elif !defined(SITE_AUDIT_SCALAR) && defined(__aarch64__) && defined(__ARM_NEON)
    for (; input.size() - i >= 16; i += 16) {
        const auto v = vld1q_u8(reinterpret_cast<const unsigned char*>(input.data() + i));
        auto hits = vdupq_n_u8(0);
        ((hits = vorrq_u8(hits, vceqq_u8(v, vdupq_n_u8(bytes)))), ...);
        if (vmaxvq_u8(hits)) break;
    }
#endif
    while (i < input.size() && ((input[i] != bytes) && ...)) ++i;
    return i;
}

inline bool valid_url_bytes(std::string_view input) {
    return !input.empty() && span<'\r', '\n', '\t', ' ', '\\', '\0'>(input) == input.size();
}

inline std::string escape_html(std::string_view input) {
    const auto n = span<'&', '<', '>', '"', '\''>(input);
    if (n == input.size()) return std::string(input);
    // Copy the safe prefix in bulk, then avoid repeated vector probes
    // when markup contains tightly packed delimiters.
    std::string output;
    output.reserve(input.size() + 8);
    output.append(input.data(), n);
    input.remove_prefix(n);
    // Batch short writes without repeatedly resizing the result.
    char block[1024];
    size_t used = 0;
    auto put = [&]<size_t N>(const char (&entity)[N]) {
        static_assert(N - 1 <= 6);
        std::memcpy(block + used, entity, N - 1);
        used += N - 1;
    };
    for (char c : input) {
        if (used > sizeof(block) - 6) {
            output.append(block, used);
            used = 0;
        }
        switch (c) {
            case '&': put("&amp;"); break;
            case '<': put("&lt;"); break;
            case '>': put("&gt;"); break;
            case '"': put("&quot;"); break;
            case '\'': put("&#39;"); break;
            default: block[used++] = c;
        }
    }
    output.append(block, used);
    return output;
}
}
