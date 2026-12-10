#include "search/search.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "board/movegen.h"
#include "eval/eval.h"
#include "search/moveorder.h"
#include "search/see.h"
#include "search/tt.h"
#include "util/misc.h"
#include "util/thread.h"

#define CORRECTION_SIZE 16384
#define CORRECTION_GRAIN 256
#define CORRECTION_MAX (64 * CORRECTION_GRAIN)

typedef struct {
    MmiPosition pos;
    MmiLimits limits;
    MmiTimeManager tm;
    uint64_t nodes;
    int seldepth;
    bool silent;
    MmiMove iteration_best;
    MmiValue iteration_score;
    MmiMove ponder_move;
    MmiMove pv[MMI_MAX_PLY + 1][MMI_MAX_PLY + 1];
    /* Quiet moves that recently caused a beta cutoff at each ply, newest first. */
    MmiMove killers[MMI_MAX_PLY + 1][2];
    /* Butterfly history by side, from and to: how often a quiet move caused a cutoff, minus how often it failed to. */
    MmiButterflyHistory history[2];
    /* Continuation history by an earlier move's piece and destination, then the current quiet move's. */
    MmiPieceToHistory continuation[MMI_PIECE_NB][64];
    /*
     * The continuation table of the move made at each ply, shifted by two so plies -1 and -2 exist. Plies
     * without a real move (before the root, null moves) share the unused no-piece table.
     */
    MmiPieceToHistory *cont_stack[MMI_MAX_PLY + 3];
    int pv_length[MMI_MAX_PLY + 1];
    /*
     * Pawn correction history by side to move and pawn structure: a running average of how far search
     * results landed from the static evaluation, in 1/CORRECTION_GRAIN centipawns.
     */
    int pawn_correction[2][CORRECTION_SIZE];
    /* The move a singular search at each ply leaves out, or none. */
    MmiMove excluded[MMI_MAX_PLY + 1];
} MmiSearchWorker;

static MmiSearchWorker worker;
static MmiThread search_thread;
static bool thread_running;
static atomic_bool stop_requested;
/* While pondering the clock does not count, so no time limit applies. */
static atomic_bool pondering;
static int64_t move_overhead = 30;

void mmi_search_set_move_overhead(int ms) { move_overhead = ms; }

static bool stopped(void) { return atomic_load_explicit(&stop_requested, memory_order_relaxed); }
static bool is_pondering(void) { return atomic_load_explicit(&pondering, memory_order_relaxed); }

static void check_limits(MmiSearchWorker *w) {
    if (w->limits.nodes && w->nodes >= w->limits.nodes) atomic_store(&stop_requested, true);
    if (w->tm.maximum >= 0 && !is_pondering() && mmi_time_elapsed(&w->tm) >= w->tm.maximum)
        atomic_store(&stop_requested, true);
}

static void count_node(MmiSearchWorker *w, int ply) {
    if ((++w->nodes & 1023) == 0) check_limits(w);
    if (ply > w->seldepth) w->seldepth = ply;
}

static void update_pv(MmiSearchWorker *w, int ply, MmiMove m) {
    w->pv[ply][ply] = m;
    for (int i = ply + 1; i < w->pv_length[ply + 1]; i++) w->pv[ply][i] = w->pv[ply + 1][i];
    w->pv_length[ply] = w->pv_length[ply + 1];
}

#define HISTORY_MAX 16384

/* Late move reduction by depth and move number. */
static int reductions[64][64];

/* Called before every search starts, on the thread that starts it, so the table is ready before any reader. */
static void init_reductions(void) {
    static bool done;
    if (done) return;
    for (int d = 1; d < 64; d++)
        for (int m = 1; m < 64; m++) reductions[d][m] = (int)(0.75 + log(d) * log(m) / 2.25);
    done = true;
}

static bool has_non_pawn_material(const MmiPosition *pos) {
    MmiColor us = pos->side;
    return (pos->by_color[us] & ~pos->by_type[MMI_PAWN] & ~pos->by_type[MMI_KING]) != 0;
}

/* Neither a capture nor a promotion: the moves killers and history are about. */
static bool is_quiet(const MmiPosition *pos, MmiMove m) {
    return !mmi_is_capture(pos, m) && mmi_move_type(m) != MMI_MOVE_PROMOTION;
}

/* Gravity keeps entries within +-HISTORY_MAX: the closer an entry is to the bound, the less a bonus moves it. */
static void update_history(int *entry, int bonus) {
    *entry += bonus - *entry * (bonus < 0 ? -bonus : bonus) / HISTORY_MAX;
}

/* Finalizer from splitmix64: spreads every input bit over the whole result. */
static uint64_t mix64(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* Hashed from the pawn bitboards on the spot, so the board needs no incremental pawn key. */
static int pawn_index(const MmiPosition *pos) {
    MmiBitboard pawns = pos->by_type[MMI_PAWN];
    uint64_t h = mix64(pawns & pos->by_color[MMI_WHITE]) ^ mix64((pawns & pos->by_color[MMI_BLACK]) + 1);
    return (int)(h & (CORRECTION_SIZE - 1));
}

/*
 * The static evaluation corrected by what earlier searches found for this pawn structure. Kept clear of mate
 * scores so a correction never turns into one. A pawnless position evaluated at exactly a draw is left alone:
 * the evaluation returns that for dead draws by insufficient material, which share the pawnless entry with won
 * endings such as K+R vs K.
 */
static MmiValue corrected_eval(const MmiSearchWorker *w, MmiValue raw) {
    if (raw == MMI_VALUE_DRAW && !w->pos.by_type[MMI_PAWN]) return raw;
    int v = raw + w->pawn_correction[w->pos.side][pawn_index(&w->pos)] / CORRECTION_GRAIN;
    int limit = MMI_VALUE_MATE_IN_MAX_PLY - 1;
    return (MmiValue)(v > limit ? limit : v < -limit ? -limit : v);
}

/* Moves this pawn structure's entry towards diff (search result minus raw evaluation); deeper results weigh more. */
static void update_correction(MmiSearchWorker *w, int depth, int diff) {
    int *entry = &w->pawn_correction[w->pos.side][pawn_index(&w->pos)];
    int weight = depth + 1 < 16 ? depth + 1 : 16;
    int v = (*entry * (256 - weight) + diff * CORRECTION_GRAIN * weight) / 256;
    *entry = v > CORRECTION_MAX ? CORRECTION_MAX : v < -CORRECTION_MAX ? -CORRECTION_MAX : v;
}

/* Applies bonus to every history table that scores quiet move m at this node. */
static void update_quiet_histories(MmiSearchWorker *w, MmiPieceToHistory *const *stack, MmiMove m, int bonus) {
    int from = mmi_move_from(m), to = mmi_move_to(m);
    MmiPiece pc = mmi_piece_on(&w->pos, from);
    update_history(&w->history[w->pos.side].score[from][to], bonus);
    update_history(&stack[-1]->score[pc][to], bonus);
    update_history(&stack[-2]->score[pc][to], bonus);
}

static MmiValue qsearch(MmiSearchWorker *w, MmiValue alpha, MmiValue beta, int ply) {
    MmiPosition *pos = &w->pos;
    w->pv_length[ply] = ply;
    count_node(w, ply);
    if (stopped()) return 0;

    /*
     * search() hands depth 0 nodes over before its own draw check, and the TT key knows nothing of repetitions or
     * the 50-move count, so a drawn node must be caught here before a stored score from another history cuts it.
     */
    if (mmi_position_is_draw(pos)) return MMI_VALUE_DRAW;

    bool in_check = mmi_in_check(pos);
    if (ply >= MMI_MAX_PLY - 1) return in_check ? MMI_VALUE_DRAW : mmi_evaluate(pos);

    /*
     * Any stored result is at least as deep as quiescence, so its bound can cut a null-window node, and its move
     * goes first. PV nodes only take the move, so the PV is not cut short.
     */
    MmiKey key = mmi_position_key(pos);
    MmiTTData tt;
    bool tt_hit = mmi_tt_probe(key, &tt);
    MmiMove tt_move = tt_hit ? tt.move : MMI_MOVE_NONE;
    if (tt_hit && beta - alpha == 1) {
        MmiValue v = mmi_value_from_tt(tt.value, ply);
        if (tt.bound == MMI_BOUND_EXACT || (tt.bound == MMI_BOUND_LOWER && v >= beta) ||
            (tt.bound == MMI_BOUND_UPPER && v <= alpha))
            return v;
    }

    MmiValue best = -MMI_VALUE_INFINITE, old_alpha = alpha;
    MmiMove best_move = MMI_MOVE_NONE;
    if (!in_check) {
        best = corrected_eval(w, mmi_evaluate(pos));
        if (best >= beta) return best;
        if (best > alpha) alpha = best;
    }

    MmiMoveList list;
    int scores[MMI_MAX_MOVES];
    mmi_generate(pos, &list, in_check ? MMI_GEN_ALL : MMI_GEN_CAPTURES);
    if (in_check && list.count == 0) return -MMI_VALUE_MATE + ply;
    mmi_order_score(pos, &list, scores, tt_move, NULL, NULL, NULL);

    for (int i = 0; i < list.count; i++) {
        MmiMove m = mmi_order_pick(&list, scores, i);
        /*
         * A capture that loses more than a pawn in the exchange almost never raises alpha here. Out of check
         * only, where every evasion must be searched.
         */
        if (!in_check && !mmi_see_ge(pos, m, -100)) continue;
        mmi_position_make(pos, m);
        MmiValue v = -qsearch(w, -beta, -alpha, ply + 1);
        mmi_position_unmake(pos, m);
        if (stopped()) return 0;
        if (v > best) {
            best = v;
            if (v > alpha) {
                alpha = v;
                best_move = m;
                if (v >= beta) break;
            }
        }
    }
    MmiBound bound = best >= beta ? MMI_BOUND_LOWER : best > old_alpha ? MMI_BOUND_EXACT : MMI_BOUND_UPPER;
    /*
     * Stored at depth 0, below every main search entry. The table lets an exact result replace a deeper one for
     * the same position, which is wrong for a quiescence result, so a deeper entry found on entry is kept.
     */
    if (!tt_hit || tt.depth <= 0) mmi_tt_store(key, mmi_value_to_tt(best, ply), best_move, 0, bound);
    return best;
}

/* Keeps only the root moves "go searchmoves" allows. */
static void restrict_root(const MmiSearchWorker *w, MmiMoveList *list) {
    if (!w->limits.searchmoves_given) return;
    int kept = 0;
    for (int i = 0; i < list->count; i++)
        for (int j = 0; j < w->limits.searchmoves_count; j++)
            if (list->moves[i] == w->limits.searchmoves[j]) {
                list->moves[kept++] = list->moves[i];
                break;
            }
    list->count = kept;
}

static MmiValue search(MmiSearchWorker *w, MmiValue alpha, MmiValue beta, int depth, int ply) {
    MmiPosition *pos = &w->pos;
    bool root = ply == 0, pv_node = beta - alpha > 1;
    bool in_check = mmi_in_check(pos);
    w->pv_length[ply] = ply;

    if (in_check) depth++;
    if (depth <= 0) return qsearch(w, alpha, beta, ply);

    count_node(w, ply);
    if (stopped()) return 0;

    if (!root) {
        if (mmi_position_is_draw(pos)) return MMI_VALUE_DRAW;
        if (ply >= MMI_MAX_PLY - 1) return in_check ? MMI_VALUE_DRAW : mmi_evaluate(pos);
        /* Mate distance pruning: no line from here can beat a mate already found closer to the root. */
        if (alpha < -MMI_VALUE_MATE + ply) alpha = -MMI_VALUE_MATE + ply;
        if (beta > MMI_VALUE_MATE - ply - 1) beta = MMI_VALUE_MATE - ply - 1;
        if (alpha >= beta) return alpha;
    }

    MmiPieceToHistory **stack = w->cont_stack + ply + 2;
    MmiKey key = mmi_position_key(pos);
    MmiTTData tt;
    bool tt_hit = mmi_tt_probe(key, &tt);
    MmiMove tt_move = tt_hit ? tt.move : MMI_MOVE_NONE;
    /* A singular search shares this node's TT entry, which describes the full move list: never cut on it. */
    MmiMove excluded = w->excluded[ply];
    bool singular_search = excluded != MMI_MOVE_NONE;
    if (tt_hit && !pv_node && !singular_search && tt.depth >= depth) {
        MmiValue v = mmi_value_from_tt(tt.value, ply);
        if (tt.bound == MMI_BOUND_EXACT || (tt.bound == MMI_BOUND_LOWER && v >= beta) ||
            (tt.bound == MMI_BOUND_UPPER && v <= alpha))
            return v;
    }

    /* Generated before any pruning: with no legal move the result is mate or stalemate, whatever the evaluation. */
    MmiMoveList list;
    int scores[MMI_MAX_MOVES];
    mmi_generate(pos, &list, MMI_GEN_ALL);
    if (list.count == 0) return in_check ? -MMI_VALUE_MATE + ply : MMI_VALUE_DRAW;

    /* Static pruning is only for null-window nodes outside check and away from mate scores. */
    bool prunable = !pv_node && !in_check && beta > -MMI_VALUE_MATE_IN_MAX_PLY && beta < MMI_VALUE_MATE_IN_MAX_PLY;
    /* Evaluated at every node out of check, not only prunable ones, so the correction history can learn from it. */
    MmiValue raw_eval = in_check ? MMI_VALUE_NONE : mmi_evaluate(pos);
    MmiValue eval = in_check ? MMI_VALUE_NONE : corrected_eval(w, raw_eval);

    /* Reverse futility: this far above beta near the leaves, no reasonable reply brings the score back down. */
    if (prunable && !singular_search && depth <= 6 && eval - 80 * depth >= beta) return eval;

    /*
     * Null move: if passing still leaves the opponent at or below beta after a reduced search, a real move
     * almost certainly would too. Unsafe right after another null move, and in pawn endings where passing
     * is often the best move (zugzwang).
     */
    if (prunable && !singular_search && depth >= 3 && eval >= beta && mmi_state(pos)->plies_from_null > 0 &&
        has_non_pawn_material(pos)) {
        int r = 3 + depth / 3 + ((eval - beta) / 200 < 3 ? (eval - beta) / 200 : 3);
        stack[0] = &w->continuation[MMI_NO_PIECE][0];
        mmi_position_make_null(pos);
        MmiValue v = -search(w, -beta, -beta + 1, depth - 1 - r, ply + 1);
        mmi_position_unmake_null(pos);
        if (stopped()) return 0;
        /* A mate found after passing proves nothing about the real moves. */
        if (v >= beta) return v >= MMI_VALUE_MATE_IN_MAX_PLY ? beta : v;
    }

    /*
     * Internal iterative reduction: with no TT move this node was never searched deep enough to know its best
     * move, so ordering is poor and a full-depth search is costly. Search it a ply shallower; a later iteration
     * revisits it with a TT move. Idea from Stockfish.
     */
    if (!root && !singular_search && depth >= 4 && tt_move == MMI_MOVE_NONE) depth--;

    /*
     * ProbCut: if a capture that wins material clears a margin above beta in a reduced search, the full
     * search would almost certainly fail high too. Skipped when the TT already says the margin is out of reach.
     */
    MmiValue probcut_beta = beta + 200;
    if (prunable && !singular_search && depth >= 5 && probcut_beta < MMI_VALUE_MATE_IN_MAX_PLY &&
        !(tt_hit && tt.depth >= depth - 3 && mmi_value_from_tt(tt.value, ply) < probcut_beta)) {
        for (int i = 0; i < list.count; i++) {
            MmiMove m = list.moves[i];
            if (!mmi_is_capture(pos, m) || !mmi_see_ge(pos, m, probcut_beta - eval)) continue;
            stack[0] = &w->continuation[mmi_piece_on(pos, mmi_move_from(m))][mmi_move_to(m)];
            mmi_position_make(pos, m);
            MmiValue v = -qsearch(w, -probcut_beta, -probcut_beta + 1, ply + 1);
            if (v >= probcut_beta) v = -search(w, -probcut_beta, -probcut_beta + 1, depth - 4, ply + 1);
            mmi_position_unmake(pos, m);
            if (stopped()) return 0;
            if (v >= probcut_beta) {
                mmi_tt_store(key, mmi_value_to_tt(v, ply), m, depth - 3, MMI_BOUND_LOWER);
                return v;
            }
        }
    }

    if (root) restrict_root(w, &list);
    const MmiPieceToHistory *continuation[2] = {stack[-1], stack[-2]};
    mmi_order_score(pos, &list, scores, tt_move, w->killers[ply], &w->history[pos->side], continuation);

    MmiValue best = -MMI_VALUE_INFINITE;
    MmiMove best_move = MMI_MOVE_NONE;
    MmiMove quiets_tried[64];
    int quiet_count = 0;
    for (int i = 0; i < list.count; i++) {
        MmiMove m = mmi_order_pick(&list, scores, i);
        if (m == excluded) continue;
        bool quiet = is_quiet(pos, m);
        /*
         * Late move pruning: near the leaves of a null-window node, once enough quiet moves have failed, the
         * rest (ordered worse) almost never succeed. Not while looking for a mate (prunable excludes mate-score
         * windows), where a late quiet move may be the mating one, and only after some move has kept us out of
         * a mated score.
         */
        if (prunable && quiet && depth <= 4 && best > -MMI_VALUE_MATE_IN_MAX_PLY && quiet_count >= 3 + depth * depth)
            continue;
        /*
         * Futility pruning: near the leaves, a quiet move rarely gains more than a margin that grows with depth,
         * so when even that margin leaves the static score at or below alpha, skip it. Same guards as above. The
         * skipped move is only estimated to stay below that margin, so best may not claim less.
         */
        MmiValue futility = eval + 100 + 100 * depth;
        if (prunable && quiet && depth <= 5 && best > -MMI_VALUE_MATE_IN_MAX_PLY && futility <= alpha) {
            if (best < futility) best = futility;
            continue;
        }
        /*
         * SEE pruning: near the leaves, a move that loses material in the exchange on its square is unlikely to
         * be worth searching. The allowed loss grows with depth, so deeper nodes still try sacrifices.
         */
        if (prunable && depth <= 7 && best > -MMI_VALUE_MATE_IN_MAX_PLY &&
            !mmi_see_ge(pos, m, quiet ? -30 * depth * depth : -90 * depth))
            continue;
        /*
         * Singular extension: if every other move fails well below the TT move's lower bound in a reduced
         * search that leaves it out, the TT move is the only good one here; search it one ply deeper.
         */
        int extension = 0;
        if (!root && !singular_search && depth >= 8 && m == tt_move &&
            (tt.bound == MMI_BOUND_LOWER || tt.bound == MMI_BOUND_EXACT) && tt.depth >= depth - 3) {
            MmiValue tt_value = mmi_value_from_tt(tt.value, ply);
            if (tt_value > -MMI_VALUE_MATE_IN_MAX_PLY && tt_value < MMI_VALUE_MATE_IN_MAX_PLY) {
                MmiValue singular_beta = tt_value - 2 * depth;
                w->excluded[ply] = m;
                MmiValue sv = search(w, singular_beta - 1, singular_beta, (depth - 1) / 2, ply);
                w->excluded[ply] = MMI_MOVE_NONE;
                if (stopped()) return 0;
                if (sv < singular_beta) extension = 1;
            }
        }
        int new_depth = depth - 1 + extension;
        int from = mmi_move_from(m), to = mmi_move_to(m);
        MmiPiece pc = mmi_piece_on(pos, from);
        MmiValue v;
        stack[0] = &w->continuation[pc][to];
        mmi_position_make(pos, m);
        if (i == 0) {
            v = -search(w, -beta, -alpha, new_depth, ply + 1);
        } else {
            /*
             * Late move reductions: well-ordered quiet moves this late rarely matter, so search them shallower
             * first and only at full depth if they beat alpha. Never for moves that check or escape check.
             */
            int r = 0;
            if (depth >= 3 && i >= 2 && quiet && !in_check && !mmi_in_check(pos)) {
                r = reductions[depth < 63 ? depth : 63][i < 63 ? i : 63];
                if (pv_node) r--;
                if (m == w->killers[ply][0] || m == w->killers[ply][1]) r--;
                r -= w->history[!pos->side].score[from][to] / 8192;
                if (r < 0) r = 0;
                if (r > depth - 2) r = depth - 2;
            }
            v = -search(w, -alpha - 1, -alpha, new_depth - r, ply + 1);
            if (v > alpha && r > 0) v = -search(w, -alpha - 1, -alpha, new_depth, ply + 1);
            if (v > alpha && v < beta) v = -search(w, -beta, -alpha, new_depth, ply + 1);
        }
        mmi_position_unmake(pos, m);
        if (stopped()) return 0;

        if (v > best) {
            best = v;
            if (v > alpha) {
                alpha = v;
                best_move = m;
                update_pv(w, ply, m);
                if (root) {
                    w->iteration_best = m;
                    w->iteration_score = v;
                }
                if (v >= beta) {
                    if (quiet) {
                        if (w->killers[ply][0] != m) {
                            w->killers[ply][1] = w->killers[ply][0];
                            w->killers[ply][0] = m;
                        }
                        /* Reward the cutoff move and penalise the quiets searched before it, which failed. */
                        int bonus = depth * depth * 16 < 1600 ? depth * depth * 16 : 1600;
                        update_quiet_histories(w, stack, m, bonus);
                        for (int j = 0; j < quiet_count; j++) update_quiet_histories(w, stack, quiets_tried[j], -bonus);
                    }
                    break;
                }
            }
        }
        if (quiet && quiet_count < 64) quiets_tried[quiet_count++] = m;
    }

    MmiBound bound = best >= beta ? MMI_BOUND_LOWER : best_move != MMI_MOVE_NONE ? MMI_BOUND_EXACT : MMI_BOUND_UPPER;
    if (singular_search) return best;
    /*
     * Learn how far the search landed from the static evaluation, when the result says something about it: not
     * after a capture (material, not structure, decided the score), not for mate scores, and not when the bound
     * points the wrong way (a lower bound below the evaluation or an upper bound above it). Idea from Stockfish.
     */
    if (!in_check && (best_move == MMI_MOVE_NONE || !mmi_is_capture(pos, best_move)) &&
        best > -MMI_VALUE_MATE_IN_MAX_PLY && best < MMI_VALUE_MATE_IN_MAX_PLY &&
        !(bound == MMI_BOUND_LOWER && best <= eval) && !(bound == MMI_BOUND_UPPER && best >= eval))
        update_correction(w, depth, best - raw_eval);
    mmi_tt_store(key, mmi_value_to_tt(best, ply), best_move, depth, bound);
    return best;
}

static void print_info(const MmiSearchWorker *w, int depth, MmiValue score) {
    int64_t ms = mmi_time_elapsed(&w->tm);
    char move[6];
    if (score >= MMI_VALUE_MATE_IN_MAX_PLY)
        printf("info depth %d seldepth %d score mate %d", depth, w->seldepth, (MMI_VALUE_MATE - score + 1) / 2);
    else if (score <= -MMI_VALUE_MATE_IN_MAX_PLY)
        printf("info depth %d seldepth %d score mate %d", depth, w->seldepth, -(MMI_VALUE_MATE + score) / 2);
    else
        printf("info depth %d seldepth %d score cp %d", depth, w->seldepth, score);
    printf(" nodes %" PRIu64 " nps %" PRIu64 " hashfull %d time %" PRId64 " pv", w->nodes,
           w->nodes * 1000 / (uint64_t)(ms > 0 ? ms : 1), mmi_tt_hashfull(), ms);
    for (int i = 0; i < w->pv_length[0]; i++) {
        mmi_move_to_uci(w->pv[0][i], move);
        printf(" %s", move);
    }
    printf("\n");
    fflush(stdout);
}

/* The second move of the PV, if the PV starts with best: the reply to ponder on. */
static MmiMove pv_reply(const MmiSearchWorker *w, MmiMove best) {
    return w->pv_length[0] > 1 && w->pv[0][0] == best ? w->pv[0][1] : MMI_MOVE_NONE;
}

static void iterate(MmiSearchWorker *w) {
    MmiMoveList root_moves;
    mmi_generate(&w->pos, &root_moves, MMI_GEN_ALL);
    restrict_root(w, &root_moves);
    MmiMove best = root_moves.count ? root_moves.moves[0] : MMI_MOVE_NONE;
    int max_depth = w->limits.depth > 0 && w->limits.depth < MMI_MAX_PLY - 1 ? w->limits.depth : MMI_MAX_PLY - 1;
    if (w->limits.mate > 0 && 2 * w->limits.mate < max_depth) max_depth = 2 * w->limits.mate;
    w->ponder_move = MMI_MOVE_NONE;

    MmiValue previous = 0;
    for (int depth = 1; depth <= max_depth && root_moves.count; depth++) {
        w->iteration_best = MMI_MOVE_NONE;
        w->seldepth = 0;

        /*
         * Aspiration: from depth 5 the score rarely moves far between iterations, so search a narrow window
         * around the last one and widen it on a fail. Mate scores move in steps too large for a window.
         */
        MmiValue alpha = -MMI_VALUE_INFINITE, beta = MMI_VALUE_INFINITE, delta = 25;
        if (depth >= 5 && previous > -MMI_VALUE_MATE_IN_MAX_PLY && previous < MMI_VALUE_MATE_IN_MAX_PLY) {
            alpha = previous - delta;
            beta = previous + delta;
        }
        MmiValue score;
        for (;;) {
            score = search(w, alpha, beta, depth, 0);
            if (stopped()) break;
            if (score <= alpha) {
                beta = (alpha + beta) / 2;
                alpha = score - delta;
            } else if (score >= beta) {
                beta = score + delta;
            } else {
                break;
            }
            delta += delta / 2;
            if (delta > 400) {
                alpha = -MMI_VALUE_INFINITE;
                beta = MMI_VALUE_INFINITE;
            }
            if (alpha < -MMI_VALUE_INFINITE) alpha = -MMI_VALUE_INFINITE;
            if (beta > MMI_VALUE_INFINITE) beta = MMI_VALUE_INFINITE;
        }
        previous = score;
        /* A root move that raised alpha was searched in full, so it is safe to use even after a stop. */
        if (w->iteration_best != MMI_MOVE_NONE) {
            best = w->iteration_best;
            w->ponder_move = pv_reply(w, best);
        }
        if (stopped()) {
            /* Report the partial result so the last PV starts with the move we play. */
            if (!w->silent && w->iteration_best != MMI_MOVE_NONE) print_info(w, depth, w->iteration_score);
            break;
        }
        if (!w->silent) print_info(w, depth, score);
        if (root_moves.count == 1 && w->tm.maximum >= 0) break;
        /* Full-width search: a mate in n plies found at depth >= n cannot get shorter. */
        int mate_plies = MMI_VALUE_MATE - (score < 0 ? -score : score);
        if (mate_plies <= MMI_MAX_PLY && depth >= mate_plies) break;
        if (w->limits.mate > 0 && score >= MMI_VALUE_MATE_IN_MAX_PLY && (mate_plies + 1) / 2 <= w->limits.mate) break;
        /* The next iteration takes several times as long as this one, so past half the target it would not finish. */
        if (w->tm.optimum >= 0 && !is_pondering() && mmi_time_elapsed(&w->tm) >= w->tm.optimum / 2) break;
    }

    /* "go infinite" and "go ponder" must not answer before "stop" (or, for ponder, "ponderhit"). */
    while ((w->limits.infinite || is_pondering()) && !stopped()) mmi_sleep_ms(1);

    if (!w->silent) {
        char move[6], reply[6];
        mmi_move_to_uci(best, move);
        if (w->ponder_move != MMI_MOVE_NONE) {
            mmi_move_to_uci(w->ponder_move, reply);
            printf("bestmove %s ponder %s\n", move, reply);
        } else {
            printf("bestmove %s\n", move);
        }
        fflush(stdout);
    }
}

/* State that only describes the current search: killers are tied to plies of this search's tree. */
static void clear_search_state(MmiSearchWorker *w) {
    memset(w->killers, 0, sizeof(w->killers));
    memset(w->excluded, 0, sizeof(w->excluded));
    w->cont_stack[0] = w->cont_stack[1] = &w->continuation[MMI_NO_PIECE][0];
}

/*
 * Histories and the pawn correction learn about the game, not about one search, so they carry over from move to
 * move and are cleared only for a new game. Gravity keeps every entry bounded however long they are kept.
 */
static void clear_histories(MmiSearchWorker *w) {
    memset(w->history, 0, sizeof(w->history));
    memset(w->continuation, 0, sizeof(w->continuation));
    memset(w->pawn_correction, 0, sizeof(w->pawn_correction));
    clear_search_state(w);
}

static void thread_main(void *arg) { iterate(arg); }

void mmi_search_start(const MmiPosition *pos, const MmiLimits *limits) {
    mmi_search_wait();
    init_reductions();
    memcpy(&worker.pos, pos, sizeof(*pos));
    worker.limits = *limits;
    worker.nodes = 0;
    clear_search_state(&worker);
    worker.silent = false;
    mmi_time_init(&worker.tm, limits, pos->side, move_overhead);
    mmi_tt_new_search();
    atomic_store(&pondering, limits->ponder);
    atomic_store(&stop_requested, false);
    thread_running = mmi_thread_start(&search_thread, thread_main, &worker);
}

void mmi_search_clear(void) {
    mmi_search_wait();
    clear_histories(&worker);
}

void mmi_search_ponderhit(void) { atomic_store(&pondering, false); }

void mmi_search_stop(void) { atomic_store(&stop_requested, true); }

void mmi_search_wait(void) {
    if (!thread_running) return;
    mmi_thread_join(&search_thread);
    thread_running = false;
}

uint64_t mmi_search_fixed_depth(const MmiPosition *pos, int depth) {
    mmi_search_wait();
    init_reductions();
    memcpy(&worker.pos, pos, sizeof(*pos));
    mmi_limits_clear(&worker.limits);
    worker.limits.depth = depth;
    worker.nodes = 0;
    clear_histories(&worker);
    worker.silent = true;
    mmi_time_init(&worker.tm, &worker.limits, pos->side, 0);
    mmi_tt_new_search();
    atomic_store(&pondering, false);
    atomic_store(&stop_requested, false);
    iterate(&worker);
    return worker.nodes;
}
