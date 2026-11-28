#include "eval/eval.h"

const MmiValue mmi_piece_value[7] = {0, 100, 320, 330, 500, 900, 0};

typedef struct {
    int mg;
    int eg;
} Score;

static inline void add_score(Score *s, int mg, int eg) {
    s->mg += mg;
    s->eg += eg;
}

/* Positive entries are always from c's point of view. */
static inline void add_for(Score *s, MmiColor c, int mg, int eg) {
    if (c == MMI_WHITE)
        add_score(s, mg, eg);
    else
        add_score(s, -mg, -eg);
}

static const int center[8] = {0, 1, 2, 3, 3, 2, 1, 0};
static const int phase_value[7] = {0, 0, 1, 1, 2, 4, 0};
static const int passed_mg[8] = {0, 0, 10, 20, 35, 60, 100, 0};
static const int passed_eg[8] = {0, 0, 20, 35, 60, 100, 160, 0};
static const int mobility_weight_mg[7] = {0, 4, 4, 2, 1, 1, 0};
static const int mobility_weight_eg[7] = {0, 4, 5, 3, 2, 1, 0};
static const int mobility_base[7] = {0, 4, 5, 7, 14, 0, 0};

static Score square_score(MmiPieceType pt, MmiColor c, int sq) {
    int f = mmi_file_of(sq), r = mmi_relative_rank(c, sq);
    int fc = center[f], rc = center[r];
    switch (pt) {
    case MMI_PAWN:
        return (Score){6 * r + 6 * fc, 10 * r + 4 * fc};
    case MMI_KNIGHT:
        return (Score){4 * (fc + rc) - 8, 4 * (fc + rc) - 4};
    case MMI_BISHOP:
        return (Score){3 * (fc + rc), 4 * (fc + rc)};
    case MMI_ROOK:
        return (Score){4 * (r == 0) + 8 * (r == 6) + 2 * fc, 4 * (r == 0) + 8 * (r == 6) + 2 * fc};
    case MMI_QUEEN:
        return (Score){2 * (fc + rc), 3 * (fc + rc)};
    case MMI_KING:
        if (r == 0) {
            int mg = (f == 2 || f == 6) ? 20 : (f == 3 || f == 5) ? 10 : -10;
            return (Score){mg, 10 * (fc + rc)};
        }
        return (Score){-10 - 2 * r, 10 * (fc + rc)};
    default:
        return (Score){0, 0};
    }
}

/* Squares from which a pawn of c could stop a passer on sq. */
static MmiBitboard passed_mask(MmiColor c, int sq) {
    int f = mmi_file_of(sq), r = mmi_relative_rank(c, sq);
    MmiBitboard mask = 0;
    for (int ff = f - 1; ff <= f + 1; ff++) {
        if (ff < 0 || ff > 7) continue;
        for (int rr = r + 1; rr < 8; rr++) mask |= mmi_square_bb(mmi_make_square(ff, rr ^ (c * 7)));
    }
    return mask;
}

static void evaluate_pawns(const MmiPosition *pos, MmiColor c, Score *s) {
    MmiBitboard mine = mmi_pieces(pos, c, MMI_PAWN), theirs = mmi_pieces(pos, !c, MMI_PAWN);

    for (int f = 0; f < 8; f++) {
        int extra = mmi_popcount(mine & mmi_file_bb(f));
        if (extra > 1) add_for(s, c, -12 * (extra - 1), -20 * (extra - 1));
    }

    MmiBitboard b = mine;
    while (b) {
        int sq = mmi_pop_lsb(&b);
        int f = mmi_file_of(sq), r = mmi_relative_rank(c, sq);
        MmiBitboard adjacent = (f > 0 ? mmi_file_bb(f - 1) : 0) | (f < 7 ? mmi_file_bb(f + 1) : 0);
        if (!(mine & adjacent)) add_for(s, c, -12, -15);
        if (!(theirs & passed_mask(c, sq))) add_for(s, c, passed_mg[r], passed_eg[r]);

        /* A pawn with no pawn behind it on a neighbouring file is backward if an enemy pawn attacks its front. */
        if (r < 7) {
            int front = sq + (c == MMI_WHITE ? 8 : -8);
            if (mmi_pawn_attacks[c][front] & theirs) {
                MmiBitboard behind = mine & adjacent;
                bool supported = false;
                while (behind)
                    if (mmi_relative_rank(c, mmi_pop_lsb(&behind)) < r) {
                        supported = true;
                        break;
                    }
                if (!supported) add_for(s, c, -8, -12);
            }
        }
    }
}

static void evaluate_pieces(const MmiPosition *pos, MmiColor c, MmiBitboard occ, Score *s) {
    MmiBitboard ours = pos->by_color[c];
    for (MmiPieceType pt = MMI_KNIGHT; pt <= MMI_QUEEN; pt++) {
        MmiBitboard b = mmi_pieces(pos, c, pt);
        while (b) {
            int sq = mmi_pop_lsb(&b);
            int moves = mmi_popcount(mmi_piece_attacks(pt, sq, occ) & ~ours) - mobility_base[pt];
            add_for(s, c, mobility_weight_mg[pt] * moves, mobility_weight_eg[pt] * moves);
        }
    }
    if (mmi_popcount(mmi_pieces(pos, c, MMI_BISHOP)) >= 2) add_for(s, c, 30, 45);
}

static void evaluate_king(const MmiPosition *pos, MmiColor c, MmiBitboard occ, Score *s) {
    MmiColor them = (MmiColor)!c;
    int ksq = mmi_king_square(pos, c);
    MmiBitboard ring = mmi_king_attacks[ksq] | mmi_square_bb(ksq);
    int units = 0, shield = 0;

    /* Only count enemy pieces that actually hit the king's ring; a distant rook is not an attacker. */
    MmiBitboard b = mmi_pieces(pos, them, MMI_PAWN);
    while (b) units += (mmi_pawn_attacks[them][mmi_pop_lsb(&b)] & ring) != 0;
    b = mmi_pieces(pos, them, MMI_KNIGHT);
    while (b) units += 2 * ((mmi_knight_attacks[mmi_pop_lsb(&b)] & ring) != 0);
    b = mmi_pieces(pos, them, MMI_BISHOP);
    while (b) units += 2 * ((mmi_bishop_attacks(mmi_pop_lsb(&b), occ) & ring) != 0);
    b = mmi_pieces(pos, them, MMI_ROOK);
    while (b) units += 3 * ((mmi_rook_attacks(mmi_pop_lsb(&b), occ) & ring) != 0);
    b = mmi_pieces(pos, them, MMI_QUEEN);
    while (b) units += 5 * ((mmi_queen_attacks(mmi_pop_lsb(&b), occ) & ring) != 0);

    int kf = mmi_file_of(ksq), kr = mmi_rank_of(ksq);
    for (int f = kf - 1; f <= kf + 1; f++) {
        if (f < 0 || f > 7) continue;
        for (int dr = 1; dr <= 2; dr++) {
            int r = kr + (c == MMI_WHITE ? dr : -dr);
            if (r < 0 || r > 7) continue;
            if (mmi_piece_on(pos, mmi_make_square(f, r)) == mmi_make_piece(c, MMI_PAWN)) {
                shield++;
                break;
            }
        }
    }

    int danger = units - 12;
    int penalty = (danger > 0 ? 3 * danger : units / 2) - 8 * shield;
    if (penalty > 0) add_for(s, c, -penalty, 0);
}

static bool insufficient_material(const MmiPosition *pos) {
    if (pos->by_type[MMI_PAWN] | pos->by_type[MMI_ROOK] | pos->by_type[MMI_QUEEN]) return false;
    int minors = mmi_popcount(pos->by_type[MMI_KNIGHT]) + mmi_popcount(pos->by_type[MMI_BISHOP]);
    if (minors <= 1) return true;

    MmiBitboard wb = mmi_pieces(pos, MMI_WHITE, MMI_BISHOP), bb = mmi_pieces(pos, MMI_BLACK, MMI_BISHOP);
    if (!pos->by_type[MMI_KNIGHT] && wb && bb && !mmi_more_than_one(wb) && !mmi_more_than_one(bb)) {
        int w = mmi_lsb(wb), b = mmi_lsb(bb);
        if (((mmi_file_of(w) ^ mmi_rank_of(w)) & 1) == ((mmi_file_of(b) ^ mmi_rank_of(b)) & 1)) return true;
    }
    return false;
}

MmiValue mmi_evaluate(const MmiPosition *pos) {
    if (insufficient_material(pos)) return MMI_VALUE_DRAW;

    int phase = 0;
    for (MmiPieceType pt = MMI_KNIGHT; pt <= MMI_QUEEN; pt++) phase += phase_value[pt] * mmi_popcount(pos->by_type[pt]);
    if (phase > 24) phase = 24;

    Score s = {0, 0};
    MmiBitboard occ = mmi_occupied(pos);
    for (MmiColor c = MMI_WHITE; c <= MMI_BLACK; c++) {
        for (MmiPieceType pt = MMI_PAWN; pt <= MMI_QUEEN; pt++) {
            int count = mmi_popcount(mmi_pieces(pos, c, pt));
            add_for(&s, c, mmi_piece_value[pt] * count, mmi_piece_value[pt] * count);
        }
        for (MmiPieceType pt = MMI_PAWN; pt <= MMI_KING; pt++) {
            MmiBitboard b = mmi_pieces(pos, c, pt);
            while (b) {
                Score psq = square_score(pt, c, mmi_pop_lsb(&b));
                add_for(&s, c, psq.mg, psq.eg);
            }
        }
        evaluate_pawns(pos, c, &s);
        evaluate_pieces(pos, c, occ, &s);
        evaluate_king(pos, c, occ, &s);
    }

    int score = (s.mg * phase + s.eg * (24 - phase)) / 24;
    if (pos->side == MMI_BLACK) score = -score;
    /* The tempo belongs to the side to move, not to white. */
    score += 12;
    if (score > 30000) score = 30000;
    if (score < -30000) score = -30000;
    return score;
}
