/* Language-neutral UTF-8 speech boundaries. No locale is forced on ASR/TTS. */
#pragma once
#include <stddef.h>
#include <stdbool.h>

static inline size_t muse_speech_chunk(const char *text, size_t len, bool final, size_t cap)
{
    size_t limit = len < cap ? len : cap, last_space = 0, whole = 0;
    for (size_t i = 0; i < limit;) {
        unsigned char c = (unsigned char)text[i];
        size_t width = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + width > limit) break;
        bool end = c == '\n' || c == '!' || c == '?';
        if (c == '.' && (i + 1 < len ? text[i + 1] == ' ' || text[i + 1] == '\n' : final)) end = true;
        if (width == 3 && c == 0xe3 && (unsigned char)text[i+1] == 0x80 && (unsigned char)text[i+2] == 0x82) end = true;
        if (width == 3 && c == 0xef && (unsigned char)text[i+1] == 0xbc &&
            ((unsigned char)text[i+2] == 0x81 || (unsigned char)text[i+2] == 0x9f)) end = true;
        /* Arabic question mark and Indic danda, for future language providers. */
        if (width == 2 && c == 0xd8 && (unsigned char)text[i+1] == 0x9f) end = true;
        if (width == 3 && c == 0xe0 && (unsigned char)text[i+1] == 0xa5 && (unsigned char)text[i+2] == 0xa4) end = true;
        i += width;
        whole = i;
        if (c == ' ' || c == '\t') last_space = i;
        if (end) return i;
    }
    if (len >= cap) return last_space > cap / 2 ? last_space : whole;
    return final ? whole : 0;
}
