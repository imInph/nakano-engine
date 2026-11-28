#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "board/movegen.h"
#include "book/book.h"

static int checks, failures;

static void expect(bool ok, const char *what) {
    checks++;
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void test_keys(void) {
    static const struct {
        const char *fen;
        uint64_t key;
    } vectors[] = {
        {MMI_START_FEN, 0x463B96181691FC9CULL},
        {"rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq e3 0 1", 0x823C9B50FD114196ULL},
        {"rnbqkbnr/ppp1pppp/8/3p4/4P3/8/PPPP1PPP/RNBQKBNR w KQkq d6 0 2", 0x0756B94461C50FB0ULL},
        {"rnbqkbnr/ppp1pppp/8/3pP3/8/8/PPPP1PPP/RNBQKBNR b KQkq - 0 2", 0x662FAFB965DB29D4ULL},
        {"rnbqkbnr/ppp1p1pp/8/3pPp2/8/8/PPPP1PPP/RNBQKBNR w KQkq f6 0 3", 0x22A48B5A8E47FF78ULL},
        {"rnbqkbnr/ppp1p1pp/8/3pPp2/8/8/PPPPKPPP/RNBQ1BNR b kq - 0 3", 0x652A607CA3F242C1ULL},
        {"rnbq1bnr/ppp1pkpp/8/3pPp2/8/8/PPPPKPPP/RNBQ1BNR w - - 0 4", 0x00FDD303C946BDD9ULL},
        {"rnbqkbnr/p1pppppp/8/8/PpP4P/8/1P1PPPP1/RNBQKBNR b KQkq c3 0 3", 0x3C8123EA7B067637ULL},
        {"rnbqkbnr/p1pppppp/8/8/P6P/R1p5/1P1PPPP1/1NBQKBNR b Kkq - 0 4", 0x5C3F9B829B279560ULL},
    };

    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        MmiPosition pos;
        expect(mmi_position_set_fen(&pos, vectors[i].fen), "valid hash test fen");
        uint64_t key = mmi_book_key(&pos);
        if (key != vectors[i].key) printf("key: got %016" PRIx64 ", expected %016" PRIx64 "\n", key, vectors[i].key);
        expect(key == vectors[i].key, "published Polyglot hash vector");
    }
}

static void test_move_roundtrip(void) {
    static const char *const fens[] = {MMI_START_FEN, "r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1",
                                       "r3k2r/8/8/8/8/8/8/R3K2R b KQkq - 0 1", "4k3/P7/8/8/8/8/7p/4K3 w - - 0 1",
                                       "4k3/P7/8/8/8/8/7p/4K3 b - - 0 1"};
    for (size_t i = 0; i < sizeof(fens) / sizeof(fens[0]); i++) {
        MmiPosition pos;
        expect(mmi_position_set_fen(&pos, fens[i]), "valid move test fen");
        MmiMoveList list;
        mmi_generate(&pos, &list, MMI_GEN_ALL);
        for (int j = 0; j < list.count; j++) {
            MmiMove decoded = MMI_MOVE_NONE;
            uint16_t encoded = mmi_book_encode_move(list.moves[j]);
            expect(encoded != MMI_MOVE_NONE, "encoded move is not null");
            expect(mmi_book_decode_move(&pos, encoded, &decoded), "book move decodes");
            expect(decoded == list.moves[j], "book move round trip");
        }
    }

    MmiPosition pos;
    expect(mmi_position_set_fen(&pos, "r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1"), "valid castling fen");
    expect(mmi_book_encode_move(mmi_move_from_uci(&pos, "e1g1")) == ((MMI_E1 << 6) | MMI_H1),
           "white short castling is king takes rook");
    expect(mmi_position_set_fen(&pos, "r3k2r/8/8/8/8/8/8/R3K2R b KQkq - 0 1"), "valid castling fen");
    expect(mmi_book_encode_move(mmi_move_from_uci(&pos, "e8c8")) == ((MMI_E8 << 6) | MMI_A8),
           "black long castling is king takes rook");
}

static MmiMove find_move(const MmiPosition *pos, const char *uci) {
    MmiMove m = mmi_move_from_uci(pos, uci);
    expect(m != MMI_MOVE_NONE, "synthetic book move is legal");
    return m;
}

static void write_entry(FILE *f, uint64_t key, uint16_t move, uint16_t weight) {
    unsigned char bytes[16];
    for (int i = 7; i >= 0; i--) {
        bytes[7 - i] = (unsigned char)(key >> (8 * i));
    }
    bytes[8] = (unsigned char)(move >> 8);
    bytes[9] = (unsigned char)move;
    bytes[10] = (unsigned char)(weight >> 8);
    bytes[11] = (unsigned char)weight;
    memset(bytes + 12, 0, 4);
    expect(fwrite(bytes, 1, sizeof(bytes), f) == sizeof(bytes), "write synthetic entry");
}

/* Native Windows binaries cannot use an MSYS-style TMPDIR, so keep test files in the working tree. */
static char *temporary_path(char *buf, size_t size, const char *suffix) {
    static unsigned counter;
    snprintf(buf, size, "mmi-book-test-%ld-%u-%s.bin", (long)time(NULL), counter++, suffix);
    return buf;
}

static void test_synthetic_book(void) {
    char path[256];
    temporary_path(path, sizeof(path), "good");
    MmiPosition pos;
    expect(mmi_position_set_fen(&pos, MMI_START_FEN), "valid synthetic book fen");
    uint64_t start_key = mmi_book_key(&pos);
    MmiMove e4 = find_move(&pos, "e2e4"), d4 = find_move(&pos, "d2d4"), nf3 = find_move(&pos, "g1f3");
    mmi_position_make(&pos, e4);
    uint64_t e4_key = mmi_book_key(&pos);
    MmiMove e5 = find_move(&pos, "e7e5");

    FILE *f = fopen(path, "wb");
    expect(f != NULL, "create synthetic book");
    if (f) {
        write_entry(f, start_key, mmi_book_encode_move(e4), 2);
        write_entry(f, start_key, mmi_book_encode_move(d4), 1);
        write_entry(f, start_key, mmi_book_encode_move(nf3), 1);
        write_entry(f, e4_key, mmi_book_encode_move(e5), 1);
        fclose(f);
    }

    MmiBook book = {0};
    expect(mmi_book_load(&book, path), "load synthetic book");
    expect(book.count == 4, "synthetic book entry count");

    MmiMove picked = MMI_MOVE_NONE;
    expect(mmi_book_probe(&book, &pos, NULL, &picked) && picked == e5, "probe the second key");

    expect(mmi_position_set_fen(&pos, MMI_START_FEN), "restore start position");
    expect(mmi_book_probe(&book, &pos, NULL, &picked) && picked == e4, "highest weight without rng");

    MmiRng first = {12345}, second = first;
    MmiMove a = MMI_MOVE_NONE, b = MMI_MOVE_NONE;
    expect(mmi_book_probe(&book, &pos, &first, &a), "weighted probe with rng");
    expect(mmi_book_probe(&book, &pos, &second, &b) && a == b, "rng probe is reproducible");
    expect(a == e4 || a == d4 || a == nf3, "rng probe picks a book move");

    MmiRng varied = {0};
    bool saw_all = a == e4, saw_other = a != e4;
    for (int i = 0; i < 64 && !(saw_all && saw_other); i++) {
        varied.state = (uint64_t)i + 1;
        MmiMove m = MMI_MOVE_NONE;
        expect(mmi_book_probe(&book, &pos, &varied, &m), "weighted probe over many seeds");
        if (m == e4) saw_all = true;
        if (m == d4 || m == nf3) saw_other = true;
    }
    expect(saw_all && saw_other, "weighted probe uses the weights");
    mmi_book_close(&book);
    expect(book.count == 0 && book.entries == NULL, "closing clears the book");
    remove(path);

    temporary_path(path, sizeof(path), "short");
    f = fopen(path, "wb");
    expect(f != NULL, "create malformed book");
    if (f) {
        expect(fwrite("12345678901234567", 1, 17, f) == 17, "write malformed entry");
        fclose(f);
    }
    expect(!mmi_book_load(&book, path) && book.count == 0, "reject a partial entry");
    remove(path);

    temporary_path(path, sizeof(path), "unsorted");
    f = fopen(path, "wb");
    expect(f != NULL, "create unsorted book");
    if (f) {
        write_entry(f, start_key + 1, mmi_book_encode_move(e4), 1);
        write_entry(f, start_key, mmi_book_encode_move(d4), 1);
        fclose(f);
    }
    expect(!mmi_book_load(&book, path) && book.count == 0, "reject unsorted entries");
    remove(path);
}

static void test_real_book(void) {
    MmiBook book = {0};
    expect(mmi_book_load(&book, "book/inphish.bin"), "load book/inphish.bin");
    expect(book.count == 6378170, "inphish entry count");

    MmiPosition pos;
    expect(mmi_position_set_fen(&pos, MMI_START_FEN), "valid real book fen");
    MmiMove picked = MMI_MOVE_NONE;
    expect(mmi_book_probe(&book, &pos, NULL, &picked), "probe the real book");
    expect(picked == find_move(&pos, "e2e4"), "real book prefers e2e4");

    mmi_position_make(&pos, picked);
    expect(mmi_book_probe(&book, &pos, NULL, &picked), "probe a real book reply");
    MmiMoveList list;
    mmi_generate(&pos, &list, MMI_GEN_ALL);
    bool legal = false;
    for (int i = 0; i < list.count; i++) legal |= list.moves[i] == picked;
    expect(legal, "real book reply is legal");

    expect(mmi_position_set_fen(&pos, "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"),
           "valid unbooked fen");
    expect(!mmi_book_probe(&book, &pos, NULL, &picked), "unbooked position has no move");
    mmi_book_close(&book);
}

int main(void) {
    mmi_board_init();
    test_keys();
    test_move_roundtrip();
    test_synthetic_book();
    test_real_book();
    printf("mmi book test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
