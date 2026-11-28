#ifndef MMI_BOOK_H
#define MMI_BOOK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board/position.h"
#include "util/misc.h"

typedef struct {
    uint64_t key;
    uint16_t move;
    uint16_t weight;
    uint32_t learn;
} MmiBookEntry;

typedef struct {
    MmiBookEntry *entries;
    size_t count;
} MmiBook;

/* Loads a sorted big-endian Polyglot book. Frees any previous contents on success or failure. */
bool mmi_book_load(MmiBook *book, const char *path);
void mmi_book_close(MmiBook *book);

/* Polyglot hashes use their own fixed random table, not the engine's Zobrist keys. */
uint64_t mmi_book_key(const MmiPosition *pos);
uint16_t mmi_book_encode_move(MmiMove m);
bool mmi_book_decode_move(const MmiPosition *pos, uint16_t encoded, MmiMove *out);

/* Returns a legal book move. A null rng picks the highest-weight move. */
bool mmi_book_probe(const MmiBook *book, const MmiPosition *pos, MmiRng *rng, MmiMove *out);

#endif
