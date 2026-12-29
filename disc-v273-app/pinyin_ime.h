#ifndef DISC_PR_PINYIN_IME_H
#define DISC_PR_PINYIN_IME_H

#include <stdint.h>

typedef struct {
    char text[24];    /* UTF-8 candidate phrase or single Hanzi */
    uint8_t consumed; /* number of ASCII pinyin bytes consumed from input */
} pinyin_cand_t;

/* Look up Simplified Chinese candidates for lowercase ASCII pinyin input `py`.
 * Priority:
 *  1. Exact multi-syllable phrase matches (consumed = len)
 *  2. Prefix multi-syllable phrase matches (when len >= 2, consumed = len)
 *  3. Exact single-syllable Hanzi (consumed = len)
 *  4. Longest valid prefix single-syllable Hanzi (e.g. "gush" -> "gu" chars with consumed = 2)
 *  5. Syllable prefix completions (e.g. "sh" -> top chars of "sha/shan/shi/...", consumed = len)
 * Returns number of unique candidates written to `out` (<= max_cands). */
unsigned int pinyin_ime_lookup(const char *py, pinyin_cand_t *out, unsigned int max_cands);

#endif /* DISC_PR_PINYIN_IME_H */
