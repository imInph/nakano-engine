#include <stdio.h>
#include <string.h>

#include "board/movegen.h"
#include "eval/eval.h"
#include "util/misc.h"

static int checks, failures;

static void expect(bool ok, const char *what) {
    checks++;
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static char swap_case(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + ('a' - 'A'));
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

/* Mirrors the ranks, swaps the colours and the side to move, including castling and en passant. */
static void rotate_fen(const char *fen, char out[MMI_FEN_MAX]) {
    char board[8][8];
    for (int r = 0; r < 8; r++)
        for (int f = 0; f < 8; f++) board[r][f] = ' ';

    const char *p = fen;
    while (*p == ' ') p++;
    int rank = 7, file = 0;
    for (; *p && *p != ' '; p++) {
        if (*p == '/') {
            rank--;
            file = 0;
        } else if (*p >= '1' && *p <= '8') {
            file += *p - '0';
        } else if (rank >= 0 && rank < 8 && file >= 0 && file < 8) {
            board[rank][file++] = *p;
        }
    }

    char placement[80];
    int n = 0;
    for (int r = 7; r >= 0; r--) {
        int empty = 0;
        for (int f = 0; f < 8; f++) {
            char pc = board[7 - r][f];
            if (pc == ' ') {
                empty++;
                continue;
            }
            if (empty) placement[n++] = (char)('0' + empty);
            empty = 0;
            placement[n++] = swap_case(pc);
        }
        if (empty) placement[n++] = (char)('0' + empty);
        if (r) placement[n++] = '/';
    }
    placement[n] = '\0';

    while (*p == ' ') p++;
    char side = *p == 'w' ? 'b' : 'w';
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    char castling[5];
    int ci = 0;
    while (*p && *p != ' ') {
        if (ci < 4) castling[ci++] = swap_case(*p);
        p++;
    }
    castling[ci] = '\0';

    while (*p == ' ') p++;
    char ep[3] = "-";
    int ei = 0;
    if (*p >= 'a' && *p <= 'h' && (p[1] == '3' || p[1] == '6')) {
        ep[ei++] = *p;
        ep[ei++] = (char)('1' + (7 - (p[1] - '1')));
        ep[ei] = '\0';
        p += 2;
    } else if (*p == '-') {
        p++;
    }
    while (*p == ' ') p++;
    snprintf(out, MMI_FEN_MAX, "%s %c %s %s %s", placement, side, castling, ep, p);
}

static void test_position(const char *fen) {
    MmiPosition pos, rotated;
    expect(mmi_position_set_fen(&pos, fen), "valid test fen");
    char mirrored[MMI_FEN_MAX];
    rotate_fen(fen, mirrored);
    expect(mmi_position_set_fen(&rotated, mirrored), "valid rotated fen");

    MmiValue value = mmi_evaluate(&pos);
    expect(value == mmi_evaluate(&pos), "evaluation is deterministic");
    expect(value > -30000 && value < 30000, "evaluation stays below mate scores");
    /* Swapping both the colours and the side to move leaves the mover's view unchanged. */
    expect(mmi_evaluate(&rotated) == value, "evaluation is colour symmetric");

    MmiMoveList list;
    mmi_generate(&pos, &list, MMI_GEN_ALL);
    for (int i = 0; i < list.count; i++) {
        mmi_position_make(&pos, list.moves[i]);
        MmiValue child = mmi_evaluate(&pos);
        expect(child > -30000 && child < 30000, "child evaluation stays below mate scores");
        mmi_position_unmake(&pos, list.moves[i]);
        expect(mmi_evaluate(&pos) == value, "unmake restores the evaluation");
    }
}

static void test_known(const char *fen, int expected) {
    MmiPosition pos;
    expect(mmi_position_set_fen(&pos, fen), "valid known-position fen");
    expect(mmi_evaluate(&pos) == expected, "known evaluation");
}

static void test_random_games(void) {
    static const char *const fens[] = {MMI_START_FEN,
                                       "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
                                       "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
                                       "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1"};
    MmiRng rng = {0x6D6D694576616CULL};
    for (unsigned i = 0; i < sizeof(fens) / sizeof(fens[0]); i++) {
        MmiPosition pos;
        expect(mmi_position_set_fen(&pos, fens[i]), "valid random-game fen");
        for (int ply = 0; ply < 30; ply++) {
            MmiMoveList list;
            if (!mmi_generate(&pos, &list, MMI_GEN_ALL)) break;
            MmiValue before = mmi_evaluate(&pos);
            MmiMove m = list.moves[mmi_rng_next(&rng) % (uint64_t)list.count];
            mmi_position_make(&pos, m);
            expect(mmi_evaluate(&pos) > -30000 && mmi_evaluate(&pos) < 30000, "random score in range");
            mmi_position_unmake(&pos, m);
            expect(mmi_evaluate(&pos) == before, "random make/unmake restores the evaluation");
        }
    }
}

int main(void) {
    mmi_board_init();

    static const char *const fens[] = {
        MMI_START_FEN,
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
        "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
        "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1",
        "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8",
        "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10",
        "8/8/4k3/3p4/3P4/4K3/8/8 w - - 0 50",
        "6k1/5ppp/8/8/8/8/5PPP/3R2K1 w - - 0 40",
        "4k3/8/8/8/8/8/8/4K1N1 w - - 0 1",
        "4k3/8/8/8/8/8/8/2B1K1B1 w - - 0 1",
        "4k3/8/8/8/8/8/8/3QK3 w - - 0 1",
    };
    for (unsigned i = 0; i < sizeof(fens) / sizeof(fens[0]); i++) test_position(fens[i]);

    test_known("4k3/8/8/8/8/8/8/4K3 w - - 0 1", 0);
    test_known("4k3/8/8/8/8/8/8/4K1N1 w - - 0 1", 0);
    test_known("4k3/8/8/8/8/8/8/4K1B1 b - - 0 1", 0);
    test_known("4k3/8/8/8/8/4b3/8/2B1K3 w - - 0 1", 0);
    test_known("4k3/8/8/8/8/4b3/8/2B1K3 b - - 0 1", 0);

    MmiPosition pos;
    expect(mmi_position_set_fen(&pos, MMI_START_FEN), "valid start fen");
    MmiValue start = mmi_evaluate(&pos);
    expect(start > 0 && start < 100, "start position stays near zero");
    expect(mmi_position_set_fen(&pos, "4k3/8/8/8/8/8/8/3QK3 w - - 0 1"), "valid queen fen");
    expect(mmi_evaluate(&pos) > 700, "queen advantage is counted");
    expect(mmi_position_set_fen(&pos, "4k3/8/8/8/8/8/8/3QK3 b - - 0 1"), "valid queen fen, black to move");
    expect(mmi_evaluate(&pos) < -700, "queen advantage follows the side to move");

    test_random_games();

    printf("mmi eval test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
