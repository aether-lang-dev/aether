#ifndef AETHER_TEXT_HASH_H
#define AETHER_TEXT_HASH_H

#include <stddef.h>

/* #4269: the hash of a source's text, as the dependency manifest records it.
 * aetherc hashes the text it compiled; ae hashes the file again before it
 * stores the program, and stores it only when the two agree.
 *
 * aetherc reads a source in text mode, which on Windows drops the carriage
 * return of each line end, and ae reads the bytes, so there a carriage
 * return is left out of the hash on both sides. */
static inline unsigned long long aether_text_hash(const char* text, size_t len) {
    unsigned long long h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
#ifdef _WIN32
        if (text[i] == '\r') continue;
#endif
        h = (h ^ (unsigned char)text[i]) * 1099511628211ULL;
    }
    return h;
}

#endif
