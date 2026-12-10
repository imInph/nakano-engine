#include "uci/uci.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board/movegen.h"
#include "book/book.h"
#include "search/search.h"
#include "search/tt.h"
#include "util/misc.h"

#define MMI_HASH_DEFAULT 16
#define MMI_HASH_MAX 65536
#define MMI_OVERHEAD_DEFAULT 30
#define MMI_OVERHEAD_MAX 5000
#define MMI_BOOK_DEPTH_DEFAULT 30
#define MMI_BOOK_DEPTH_MAX 255
#define MMI_BOOK_FILE_DEFAULT "book/inphish.bin"
#define MMI_BOOK_FILE_MAX 1024

static MmiPosition position;
static MmiBook book;
static char book_file[MMI_BOOK_FILE_MAX] = MMI_BOOK_FILE_DEFAULT;
static int book_depth = MMI_BOOK_DEPTH_DEFAULT;
static bool book_random = true;
static MmiRng book_rng;
/* The running search, if any, ends only on "stop" (or, while pondering, "ponderhit"). */
static bool search_infinite, search_pondering;

static void reply(const char *text) {
    fputs(text, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

static void cmd_uci(void) {
    printf("id name %s %s (mmi-%s)\n", MMI_NAME, MMI_VERSION, MMI_GIT_HASH);
    printf("id author %s\n", MMI_AUTHORS);
    printf("option name Hash type spin default %d min 1 max %d\n", MMI_HASH_DEFAULT, MMI_HASH_MAX);
    printf("option name Clear Hash type button\n");
    printf("option name Move Overhead type spin default %d min 0 max %d\n", MMI_OVERHEAD_DEFAULT, MMI_OVERHEAD_MAX);
    /* Tells the GUI it may send "go ponder"; the engine needs no setting for it. */
    printf("option name Ponder type check default false\n");
    printf("option name Book File type string default %s\n", MMI_BOOK_FILE_DEFAULT);
    printf("option name Book Depth type spin default %d min 0 max %d\n", MMI_BOOK_DEPTH_DEFAULT, MMI_BOOK_DEPTH_MAX);
    printf("option name Book Random type check default true\n");
    reply("uciok");
}

static void trim_spaces(char *s) {
    char *start = s;
    while (*start == ' ' || *start == '\t') start++;
    if (start != s) memmove(s, start, strlen(start) + 1);
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
}

/* args: "name <id> [value <x>]"; option names may contain spaces. */
static void cmd_setoption(char *args) {
    char *name = strstr(args, "name ");
    if (!name) return;
    name += 5;
    char *value = strstr(name, " value ");
    if (value) {
        *value = '\0';
        value += 7;
    }

    if (strcmp(name, "Hash") == 0 && value) {
        int mb = atoi(value);
        if (mb < 1) mb = 1;
        if (mb > MMI_HASH_MAX) mb = MMI_HASH_MAX;
        if (!mmi_tt_resize((size_t)mb)) reply("info string mmi: hash allocation failed, keeping the old table");
    } else if (strcmp(name, "Ponder") == 0) {
        /* Pondering is driven by "go ponder" alone. */
    } else if (strcmp(name, "Clear Hash") == 0) {
        mmi_tt_clear();
        mmi_search_clear();
    } else if (strcmp(name, "Move Overhead") == 0 && value) {
        int ms = atoi(value);
        mmi_search_set_move_overhead(ms < 0 ? 0 : ms > MMI_OVERHEAD_MAX ? MMI_OVERHEAD_MAX : ms);
    } else if (strcmp(name, "Book File") == 0 && value) {
        trim_spaces(value);
        snprintf(book_file, sizeof(book_file), "%s", value);
        if (!*book_file || !mmi_book_load(&book, book_file)) reply("info string mmi: opening book not loaded");
    } else if (strcmp(name, "Book Depth") == 0 && value) {
        int depth = atoi(value);
        book_depth = depth < 0 ? 0 : depth > MMI_BOOK_DEPTH_MAX ? MMI_BOOK_DEPTH_MAX : depth;
    } else if (strcmp(name, "Book Random") == 0 && value) {
        trim_spaces(value);
        book_random = strcmp(value, "true") == 0;
    } else {
        printf("info string mmi: unknown option '%s'\n", name);
        fflush(stdout);
    }
}

/* args: "startpos|fen <fen> [moves m1 m2 ...]". A bad FEN keeps the previous position. */
static void cmd_position(char *args) {
    static MmiPosition parsed;
    char *moves = strstr(args, "moves");
    if (moves) *moves = '\0';

    bool ok;
    if (strncmp(args, "startpos", 8) == 0)
        ok = mmi_position_set_fen(&parsed, MMI_START_FEN);
    else if (strncmp(args, "fen ", 4) == 0)
        ok = mmi_position_set_fen(&parsed, args + 4);
    else
        ok = false;
    if (!ok) {
        reply("info string mmi: invalid position, keeping the previous one");
        return;
    }
    position = parsed;

    if (!moves) return;
    for (char *tok = strtok(moves + 5, " \t"); tok; tok = strtok(NULL, " \t")) {
        if (position.state_index >= MMI_MAX_GAME_PLY - MMI_MAX_PLY - 2) {
            reply("info string mmi: game too long, ignoring further moves");
            return;
        }
        MmiMove m = mmi_move_from_uci(&position, tok);
        if (m == MMI_MOVE_NONE) {
            printf("info string mmi: illegal move '%s', ignoring the rest\n", tok);
            fflush(stdout);
            return;
        }
        mmi_position_make(&position, m);
    }
}

/* Parses a go parameter, clamped to [lo, hi]. Garbage reads as lo; strtoll saturates instead of overflowing. */
static long long parse_clamped(const char *s, long long lo, long long hi) {
    long long v = s ? strtoll(s, NULL, 10) : lo;
    return v < lo ? lo : v > hi ? hi : v;
}

static bool is_go_keyword(const char *tok) {
    static const char *const keywords[] = {"searchmoves", "ponder", "wtime", "btime", "winc",     "binc",
                                           "movestogo",   "depth",  "nodes", "mate",  "movetime", "infinite"};
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++)
        if (strcmp(tok, keywords[i]) == 0) return true;
    return false;
}

static void cmd_go(char *args) {
    /* About 31 years: small enough that the time manager's arithmetic on clock values cannot overflow. */
    const long long max_ms = 1000000000000LL;
    static MmiLimits limits;
    mmi_limits_clear(&limits);

    char *toks[1024];
    int n = 0;
    for (char *tok = strtok(args, " \t"); tok && n < 1024; tok = strtok(NULL, " \t")) toks[n++] = tok;

    for (int i = 0; i < n; i++) {
        const char *tok = toks[i];
        if (strcmp(tok, "infinite") == 0) {
            limits.infinite = true;
        } else if (strcmp(tok, "ponder") == 0) {
            limits.ponder = true;
        } else if (strcmp(tok, "searchmoves") == 0) {
            /* Takes every following move up to the next keyword; illegal and repeated moves are dropped. */
            limits.searchmoves_given = true;
            while (i + 1 < n && !is_go_keyword(toks[i + 1])) {
                MmiMove m = mmi_move_from_uci(&position, toks[++i]);
                bool seen = m == MMI_MOVE_NONE;
                for (int j = 0; j < limits.searchmoves_count && !seen; j++) seen = limits.searchmoves[j] == m;
                if (!seen) limits.searchmoves[limits.searchmoves_count++] = m;
            }
        } else if (is_go_keyword(tok)) {
            /* A keyword missing its value reads as the lowest allowed value. */
            const char *value = i + 1 < n && !is_go_keyword(toks[i + 1]) ? toks[++i] : NULL;
            /* A clock below zero (some GUIs report overtime this way) means no time left, not no clock. */
            if (strcmp(tok, "wtime") == 0)
                limits.time[MMI_WHITE] = parse_clamped(value, 0, max_ms);
            else if (strcmp(tok, "btime") == 0)
                limits.time[MMI_BLACK] = parse_clamped(value, 0, max_ms);
            else if (strcmp(tok, "winc") == 0)
                limits.inc[MMI_WHITE] = parse_clamped(value, 0, max_ms);
            else if (strcmp(tok, "binc") == 0)
                limits.inc[MMI_BLACK] = parse_clamped(value, 0, max_ms);
            else if (strcmp(tok, "movetime") == 0)
                limits.movetime = parse_clamped(value, 1, max_ms);
            else if (strcmp(tok, "movestogo") == 0)
                limits.movestogo = (int)parse_clamped(value, 1, 1000);
            else if (strcmp(tok, "depth") == 0)
                limits.depth = (int)parse_clamped(value, 1, MMI_MAX_PLY - 1);
            else if (strcmp(tok, "mate") == 0)
                limits.mate = (int)parse_clamped(value, 1, MMI_MAX_PLY / 2);
            else
                limits.nodes = (uint64_t)parse_clamped(value, 1, LLONG_MAX);
        }
        /* Unknown words are skipped on their own. */
    }
    MmiMove book_move = MMI_MOVE_NONE;
    if (book.entries && book_depth > 0 && position.game_ply < book_depth &&
        mmi_book_probe(&book, &position, book_random ? &book_rng : NULL, &book_move)) {
        bool allowed = !limits.searchmoves_given;
        for (int i = 0; i < limits.searchmoves_count && !allowed; i++) allowed = limits.searchmoves[i] == book_move;
        if (allowed) {
            char uci[6];
            mmi_move_to_uci(book_move, uci);
            printf("info string mmi: book move %s\n", uci);
            printf("bestmove %s\n", uci);
            fflush(stdout);
            search_infinite = false;
            search_pondering = false;
            return;
        }
    }

    search_infinite = limits.infinite || (limits.time[position.side] < 0 && limits.movetime == 0 && limits.depth == 0 &&
                                          limits.mate == 0 && limits.nodes == 0);
    search_pondering = limits.ponder;
    mmi_search_start(&position, &limits);
}

/*
 * Commands that change engine state wait for the running search, as before. A
 * search that only "stop" can end is stopped first, or waiting would hang.
 */
static void finish_search(void) {
    if (search_infinite || search_pondering) mmi_search_stop();
    mmi_search_wait();
}

static void stop_search(void) {
    mmi_search_stop();
    mmi_search_wait();
}

void mmi_uci_loop(void) {
    static char line[65536];
    mmi_position_set_fen(&position, MMI_START_FEN);
    book_rng.state = (uint64_t)mmi_now_ms() ^ 0x9E3779B97F4A7C15ULL;
    if (!mmi_book_load(&book, book_file)) reply("info string mmi: opening book not loaded");

    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *cmd = line;
        while (*cmd == ' ' || *cmd == '\t') cmd++;
        char *args = strchr(cmd, ' ');
        if (args) {
            *args++ = '\0';
            while (*args == ' ' || *args == '\t') args++;
        } else {
            args = cmd + strlen(cmd);
        }

        if (strcmp(cmd, "uci") == 0) {
            cmd_uci();
        } else if (strcmp(cmd, "isready") == 0) {
            reply("readyok");
        } else if (strcmp(cmd, "ucinewgame") == 0) {
            finish_search();
            mmi_tt_clear();
            mmi_search_clear();
        } else if (strcmp(cmd, "setoption") == 0) {
            finish_search();
            cmd_setoption(args);
        } else if (strcmp(cmd, "position") == 0) {
            finish_search();
            cmd_position(args);
        } else if (strcmp(cmd, "go") == 0) {
            finish_search();
            cmd_go(args);
        } else if (strcmp(cmd, "ponderhit") == 0) {
            search_pondering = false;
            mmi_search_ponderhit();
        } else if (strcmp(cmd, "stop") == 0) {
            stop_search();
        } else if (strcmp(cmd, "quit") == 0) {
            break;
        } else if (strcmp(cmd, "d") == 0) {
            finish_search();
            mmi_position_print(&position, stdout);
            fflush(stdout);
        } else if (*cmd) {
            printf("info string mmi: unknown command '%s'\n", cmd);
            fflush(stdout);
        }
    }
    stop_search();
    mmi_book_close(&book);
}
