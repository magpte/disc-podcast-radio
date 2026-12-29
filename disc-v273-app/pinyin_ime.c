#include "pinyin_ime.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    const char *py;
    const char *chars; /* concatenated UTF-8 Hanzi (3 bytes each) */
} py_syl_entry_t;

typedef struct {
    const char *py;
    const char *text; /* UTF-8 phrase */
} py_phrase_entry_t;

#include "pinyin_dict_data.h"

#define PY_SYL_COUNT    ((unsigned int)(sizeof(k_py_syls) / sizeof(k_py_syls[0])))
#define PY_PHRASE_COUNT ((unsigned int)(sizeof(k_py_phrases) / sizeof(k_py_phrases[0])))

static bool is_valid_py_input(const char *py, size_t len)
{
    if (!py || len == 0 || len > 32)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (py[i] < 'a' || py[i] > 'z')
            return false;
    }
    return true;
}

static bool cand_exists(const pinyin_cand_t *out, unsigned int count, const char *text)
{
    for (unsigned int i = 0; i < count; ++i) {
        if (strcmp(out[i].text, text) == 0)
            return true;
    }
    return false;
}

static bool add_cand(pinyin_cand_t *out, unsigned int *count, unsigned int max_cands,
                     const char *text, size_t text_len, uint8_t consumed)
{
    if (*count >= max_cands || !text || text_len == 0 || text_len >= sizeof(out[0].text))
        return false;
    char tmp[sizeof(out[0].text)];
    memcpy(tmp, text, text_len);
    tmp[text_len] = '\0';
    if (cand_exists(out, *count, tmp))
        return false;
    memcpy(out[*count].text, tmp, text_len + 1);
    out[*count].consumed = consumed;
    ++(*count);
    return true;
}

static int find_exact_syl(const char *py, size_t len)
{
    int lo = 0;
    int hi = (int)PY_SYL_COUNT - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const char *k = k_py_syls[mid].py;
        int cmp = strncmp(k, py, len);
        if (cmp == 0 && k[len] == '\0')
            return mid;
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static unsigned int lower_bound_syl(const char *prefix, size_t len)
{
    unsigned int lo = 0;
    unsigned int hi = PY_SYL_COUNT;
    while (lo < hi) {
        unsigned int mid = lo + (hi - lo) / 2;
        if (strncmp(k_py_syls[mid].py, prefix, len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static unsigned int lower_bound_phrase(const char *prefix, size_t len)
{
    unsigned int lo = 0;
    unsigned int hi = PY_PHRASE_COUNT;
    while (lo < hi) {
        unsigned int mid = lo + (hi - lo) / 2;
        if (strncmp(k_py_phrases[mid].py, prefix, len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static size_t utf8_char_len(unsigned char lead)
{
    if ((lead & 0x80) == 0x00) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

static void add_chars_from_syl(const char *chars, uint8_t consumed,
                               pinyin_cand_t *out, unsigned int *count,
                               unsigned int max_cands, unsigned int limit)
{
    if (!chars)
        return;
    const char *p = chars;
    unsigned int added = 0;
    while (*p && *count < max_cands && (limit == 0 || added < limit)) {
        size_t cl = utf8_char_len((unsigned char)*p);
        if (cl == 0 || strlen(p) < cl)
            break;
        if (add_cand(out, count, max_cands, p, cl, consumed))
            ++added;
        p += cl;
    }
}

unsigned int pinyin_ime_lookup(const char *py, pinyin_cand_t *out, unsigned int max_cands)
{
    if (!out || max_cands == 0 || !py)
        return 0;
    size_t len = strlen(py);
    if (!is_valid_py_input(py, len))
        return 0;

    unsigned int count = 0;
    unsigned int pstart = lower_bound_phrase(py, len);

    /* 1. Exact multi-syllable phrase matches */
    for (unsigned int i = pstart; i < PY_PHRASE_COUNT && count < max_cands; ++i) {
        if (strncmp(k_py_phrases[i].py, py, len) != 0)
            break;
        if (k_py_phrases[i].py[len] == '\0')
            add_cand(out, &count, max_cands, k_py_phrases[i].text,
                     strlen(k_py_phrases[i].text), (uint8_t)len);
    }

    /* 2. Prefix multi-syllable phrase matches (when len >= 2) */
    if (len >= 2) {
        for (unsigned int i = pstart; i < PY_PHRASE_COUNT && count < max_cands; ++i) {
            if (strncmp(k_py_phrases[i].py, py, len) != 0)
                break;
            if (k_py_phrases[i].py[len] != '\0')
                add_cand(out, &count, max_cands, k_py_phrases[i].text,
                         strlen(k_py_phrases[i].text), (uint8_t)len);
        }
    }

    /* 3. Exact single-syllable Hanzi */
    int exact_idx = find_exact_syl(py, len);
    if (exact_idx >= 0) {
        add_chars_from_syl(k_py_syls[exact_idx].chars, (uint8_t)len,
                           out, &count, max_cands, 0);
    }

    /* 4. Longest valid prefix single-syllable Hanzi (for multi-syllable entry like "gush") */
    if (count < max_cands && len >= 2) {
        size_t max_pref = (len - 1 < 6) ? (len - 1) : 6;
        bool got_pref_syl = false;
        for (size_t pl = max_pref; pl >= 1 && count < max_cands; --pl) {
            int pidx = find_exact_syl(py, pl);
            if (pidx >= 0) {
                unsigned int cap = got_pref_syl ? 4U : 12U;
                add_chars_from_syl(k_py_syls[pidx].chars, (uint8_t)pl,
                                   out, &count, max_cands, cap);
                got_pref_syl = true;
                if (exact_idx < 0 && pl >= 2)
                    break;
            }
        }
    }

    /* 5. Syllable prefix completion (e.g. "sh" -> top chars of "sha/shan/shi/...") */
    if (count < max_cands) {
        unsigned int sstart = lower_bound_syl(py, len);
        for (unsigned int i = sstart; i < PY_SYL_COUNT && count < max_cands; ++i) {
            if (strncmp(k_py_syls[i].py, py, len) != 0)
                break;
            if ((int)i == exact_idx)
                continue;
            add_chars_from_syl(k_py_syls[i].chars, (uint8_t)len,
                               out, &count, max_cands, 4U);
        }
    }

    return count;
}
