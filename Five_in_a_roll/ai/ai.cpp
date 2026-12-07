/* ai/ai.cpp —— 五子棋 AI（含迭代加深 / 置换表 / 威胁评估 / 时间预算）
 *
 * 与 UI 的接口只有两个函数，见 ai.h：
 *     move_t ai_best_move(chessboard (*b)[BOARD_N], int ai_side);
 *     void   ai_set_time_limit(double seconds);
 *
 * 内部棋盘约定：AI = 1，PLAYER = -1，空 = 0（与 board.h 的棋子值一致）。
 */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "board.h"
#include "ai/ai.h"

/*--------------常量-------------------------*/
#define AI 1
#define PLAYER (-1)
#define BOARD_SIZE BOARD_N

#undef CAND_MAX
#define CAND_MAX 240

#define MAXDEPTH 6
#define WALL 2
#define SEARCH 240        /* 不截断候选 */
#define WIN_SCORE 100000000
#define TT_BITS 18
#define TT_SIZE (1 << TT_BITS)

#define S_FIVE         10000000
#define S_LIVE_FOUR     1000000
#define S_LIVE_THREE      200000
#define S_RUSH_FOUR       30000
#define S_SLEEP_THREE      8000
#define S_LIVE_TWO         4000
#define S_SLEEP_TWO         400
#define S_ONE                40

/*----------------------棋盘-------------------*/
static int board[BOARD_SIZE][BOARD_SIZE];

typedef struct VAL_STRUCT {
    int row;
    int col;
    int value;
} valstruct;

/*------------------棋型索引-------------------*/
typedef enum {
    P_NONE = 0, P_ONE, P_SLEEP_TWO, P_LIVE_TWO,
    P_SLEEP_THREE, P_RUSH_FOUR, P_LIVE_THREE, P_LIVE_FOUR, P_FIVE
} Pat;

static const int PAT_SCORE[] = {
    0,              S_ONE,       S_SLEEP_TWO, S_LIVE_TWO,
    S_SLEEP_THREE, S_RUSH_FOUR, S_LIVE_THREE, S_LIVE_FOUR, S_FIVE
};

typedef struct {
    const char *pat;
    Pat type;
    int len;
} PatEntry;

static const PatEntry PAT[] = {
    {"11111",  P_FIVE,5},

    {"011110", P_LIVE_FOUR,6},

    {"211110", P_RUSH_FOUR,6}, {"011112", P_RUSH_FOUR,6},
    {"11011",  P_RUSH_FOUR,5}, {"10111",  P_RUSH_FOUR,5},
    {"11101",  P_RUSH_FOUR,5},

    {"011100", P_LIVE_THREE,6}, {"001110", P_LIVE_THREE,6},
    {"010110", P_LIVE_THREE,6}, {"011010", P_LIVE_THREE,6},

    {"211100", P_SLEEP_THREE,6}, {"001112", P_SLEEP_THREE,6},
    {"211010", P_SLEEP_THREE,6}, {"010112", P_SLEEP_THREE,6},
    {"210110", P_SLEEP_THREE,6}, {"011012", P_SLEEP_THREE,6},
    {"10011",  P_SLEEP_THREE,5}, {"11001",  P_SLEEP_THREE,5},
    {"10101",  P_SLEEP_THREE,5},

    {"0110",   P_LIVE_TWO,4},

    {"2110", P_SLEEP_TWO,4}, {"0112", P_SLEEP_TWO,4},
    {"1010", P_SLEEP_TWO,4},
};

/*-----------------时间预算-------------------*/
static clock_t g_deadline = 0;
static int     g_abort    = 0;
static double  g_timeLimit = 3600.0;

/*--------------------------置换表----------*/
struct Zk { unsigned long long ai, player; };
static struct Zk g_zk[BOARD_SIZE][BOARD_SIZE];
static unsigned long long g_hash;

typedef struct {
    unsigned long long key;
    int depth;
    int flag;
    int value;
} TTEntry;

static TTEntry g_tt[TT_SIZE];
static int g_zkReady = 0;

void ai_set_time_limit(double seconds)
{
    if (seconds > 0.1) g_timeLimit = seconds;
}

/*----------------------------工具--------*/
static int getval(int r, int c)
{
    if (r < 0 || r >= BOARD_SIZE || c < 0 || c >= BOARD_SIZE) return WALL;
    return board[r][c];
}

static void lineToStr(const int *L, int who, char *s)
{
    for (int i = 0; i < 9; ++i)
        s[i] = (L[i] == who) ? '1' : (L[i] == EMPTY ? '0' : '2');
    s[9] = '\0';
}

static void zk_init(void)
{
    unsigned long long s = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < BOARD_SIZE; i++) {
        for (int j = 0; j < BOARD_SIZE; j++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            g_zk[i][j].ai = s;
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            g_zk[i][j].player = s;
        }
    }
    g_zkReady = 1;
}

static int tt_lookup(int remain, int alpha, int beta, int *out)
{
    TTEntry *e = &g_tt[g_hash & (TT_SIZE - 1)];

    if (e->key != g_hash)  return 0;
    if (e->depth < remain) return 0;

    if (e->flag == 0) { *out = e->value; return 1; }
    if (e->flag == 1 && e->value <= alpha) { *out = e->value; return 1; }
    if (e->flag == 2 && e->value >= beta)  { *out = e->value; return 1; }
    return 0;
}

static void tt_store(int remain, int alpha0, int beta0, int value)
{
    TTEntry *e = &g_tt[g_hash & (TT_SIZE - 1)];

    e->key   = g_hash;
    e->depth = remain;
    e->value = value;
    e->flag  = (value <= alpha0) ? 1 : ((value >= beta0) ? 2 : 0);
}

static void hash_rebuild(void)
{
    g_hash = 0x243F6A8885A308D3ULL;
    for (int i = 0; i < BOARD_SIZE; i++)
        for (int j = 0; j < BOARD_SIZE; j++) {
            if (board[i][j] == AI)     g_hash ^= g_zk[i][j].ai;
            if (board[i][j] == PLAYER) g_hash ^= g_zk[i][j].player;
        }
}

static void hash_place(int row, int col, int side)
{
    board[row][col] = side;
    if (side == AI) g_hash ^= g_zk[row][col].ai;
    else            g_hash ^= g_zk[row][col].player;
}

static void hash_remove(int row, int col, int side)
{
    if (side == AI) g_hash ^= g_zk[row][col].ai;
    else            g_hash ^= g_zk[row][col].player;
    board[row][col] = EMPTY;
}

static Pat matchBest(const char *s)
{
    const int patN = (int)(sizeof PAT / sizeof PAT[0]);
    for (int i = 0; i < patN; ++i) {
        const int len = PAT[i].len;
        for (int st = 0; st + len <= 9; ++st) {
            if (st > 4 || st + len - 1 < 4) continue;
            if (strncmp(s + st, PAT[i].pat, len) == 0)
                return PAT[i].type;
        }
    }
    return P_ONE;
}

static int has_neighbour(int row, int col)
{
    for (int dr = -2; dr <= 2; dr++)
        for (int dc = -2; dc <= 2; dc++) {
            if (dr == 0 && dc == 0) continue;
            const int nr = row + dr, nc = col + dc;
            if (nr >= 0 && nr < BOARD_SIZE && nc >= 0 && nc < BOARD_SIZE)
                if (board[nr][nc] != EMPTY) return 1;
        }
    return 0;
}

static int evaluatepoint(int row, int col, int who)
{
    static const int dr[4] = { 0, 1, 1,  1 };
    static const int dc[4] = { 1, 0, 1, -1 };
    int L[9], total = 0, nThree = 0, nFour = 0, placed = 0;
    char s[10];

    if (row < 0 || row >= BOARD_SIZE || col < 0 || col >= BOARD_SIZE) return 0;

    if (board[row][col] == EMPTY) {
        board[row][col] = who;
        placed = 1;
    }

    for (int d = 0; d < 4; ++d) {
        for (int i = -4; i <= 4; ++i)
            L[i + 4] = getval(row + dr[d] * i, col + dc[d] * i);

        lineToStr(L, who, s);
        const Pat p = matchBest(s);
        total += PAT_SCORE[p];

        if (p == P_LIVE_THREE || p == P_SLEEP_THREE) ++nThree;
        else if (p == P_RUSH_FOUR)                   ++nFour;
    }

    if (nThree >= 2 || (nThree >= 1 && nFour >= 1) || nFour >= 2)
        total += S_LIVE_FOUR;

    if (placed) board[row][col] = EMPTY;
    return total;
}

static int check_winner(int who, int row, int col)
{
    if (row < 0 || row >= BOARD_SIZE || col < 0 || col >= BOARD_SIZE) return EMPTY;
    static const int dr[] = {0, 1, 1, 1};
    static const int dc[] = {1, 0, 1, -1};

    for (int d = 0; d < 4; d++) {
        int count = 1;
        for (int i = 1; i <= 4; i++) {
            const int r = row + dr[d] * i, c = col + dc[d] * i;
            if (r >= 0 && r < BOARD_SIZE && c >= 0 && c < BOARD_SIZE && board[r][c] == who) count++;
            else break;
        }
        for (int i = 1; i <= 4; i++) {
            const int r = row - dr[d] * i, c = col - dc[d] * i;
            if (r >= 0 && r < BOARD_SIZE && c >= 0 && c < BOARD_SIZE && board[r][c] == who) count++;
            else break;
        }
        if (count >= 5) return who;
    }
    return EMPTY;
}

static int makes_five(int r, int c, int side)
{
    board[r][c] = side;
    const int win = (check_winner(side, r, c) == side);
    board[r][c] = EMPTY;
    return win;
}

static int side_val(int side)
{
    int sidevalue = 0;
    for (int r = 0; r < BOARD_SIZE; r++)
        for (int c = 0; c < BOARD_SIZE; c++)
            if (board[r][c] == side)
                sidevalue += evaluatepoint(r, c, side);
    return sidevalue;
}

/*-----------------------威胁评估-------------------*/
static long long threat_eval(int who)
{
    long long s = 0;
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c) {
            if (board[r][c] != EMPTY)        continue;
            if (!has_neighbour(r, c))        continue;

            /* ① 能直接成五（便宜） */
            board[r][c] = who;
            const int win = (check_winner(who, r, c) == who);
            board[r][c] = EMPTY;
            if (win) { s += 50000000LL; continue; }

            /* ② 附近同色子 < 2 → 不可能成四，跳过 */
            int near = 0;
            for (int dr = -2; dr <= 2; ++dr)
                for (int dc = -2; dc <= 2; ++dc) {
                    if (!dr && !dc) continue;
                    const int rr = r + dr, cc = c + dc;
                    if (rr < 0 || rr >= BOARD_SIZE || cc < 0 || cc >= BOARD_SIZE) continue;
                    if (board[rr][cc] == who) ++near;
                }
            if (near < 2) continue;

            /* ③ 精算棋型 */
            const int v = evaluatepoint(r, c, who);
            if      (v >= S_LIVE_FOUR)  s += 10000000LL;
            else if (v >= S_RUSH_FOUR)  s +=  1000000LL;
            else if (v >= S_LIVE_THREE) s +=   100000LL;
        }
    return s;
}

static int eval_board(void)
{
    long long v = (long long)side_val(AI) - (long long)side_val(PLAYER) * 11 / 10;

    v += threat_eval(AI);
    v -= threat_eval(PLAYER) * 12 / 10;

    if (v >  50000000LL) v =  50000000LL;
    if (v < -50000000LL) v = -50000000LL;

    return (int)v;
}

/*------------------------------候选生成----------------------*/
static int gen_cand(valstruct *out)
{
    int cnt = 0;
    for (int r = 0; r < BOARD_SIZE; ++r) {
        for (int c = 0; c < BOARD_SIZE; ++c) {
            if (board[r][c] != EMPTY) continue;
            if (!has_neighbour(r, c)) continue;
            if (cnt >= CAND_MAX) break;

            out[cnt].row = r;
            out[cnt].col = c;
            const int atk = evaluatepoint(r, c, AI);
            const int def = evaluatepoint(r, c, PLAYER);
            out[cnt].value = atk + def * 8 / 10;
            ++cnt;
        }
        if (cnt >= CAND_MAX) break;
    }

    if (cnt == 0) return 0;

    for (int i = 1; i < cnt; ++i) {
        valstruct t = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].value < t.value) { out[j + 1] = out[j]; --j; }
        out[j + 1] = t;
    }
    if (cnt > 16) cnt = 16;
    return cnt;
}

/* ================= VCF：连续冲四取胜 ================= */
static int five_points(int side, int *fr, int *fc, int max)
{
    int cnt = 0;
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c) {
            if (board[r][c] != EMPTY) continue;
            if (!has_neighbour(r, c)) continue;
            if (makes_five(r, c, side)) {
                if (fr) fr[cnt] = r;
                if (fc) fc[cnt] = c;
                if (++cnt >= max) return cnt;
            }
        }
    return cnt;
}


/* 只认"做成活四/双四"——这一步必胜，不需要递归证明 */
static int vcf_root(int *pr, int *pc, int limit)
{
    (void)limit;
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c) {
            if (board[r][c] != EMPTY) continue;
            if (!has_neighbour(r, c)) continue;

            board[r][c] = AI;
            const int nf = five_points(AI, NULL, NULL, 8);
            board[r][c] = EMPTY;

            if (nf >= 2) { *pr = r; *pc = c; return 1; }
        }
    return 0;
}
/*------------------------ 搜索------------------------------*/
static int g_limit = MAXDEPTH;
static long g_nodesCount = 0;

static int maxmin(int depth, int side, int alpha, int beta)
{
    if (g_abort) return eval_board();

    ++g_nodesCount;
    if ((g_nodesCount & 1023) == 0 && (clock() - g_deadline) >= 0) g_abort = 1;
    if (g_abort) return eval_board();

    if (depth >= g_limit) return eval_board();

    const int alpha0 = alpha;
    const int beta0  = beta;
    const int remain = g_limit - depth;

    int cached;
    if (tt_lookup(remain, alpha, beta, &cached)) return cached;

    valstruct cnd[CAND_MAX];
    const int cnt = gen_cand(cnd);
    if (cnt == 0) return 0;

    int best = (side == AI) ? INT_MIN : INT_MAX;

    for (int k = 0; k < cnt; ++k) {
        const int r = cnd[k].row;
        const int c = cnd[k].col;
        hash_place(r, c, side);
        int val;
        if (check_winner(side, r, c) == side)
            val = (side == AI) ? (WIN_SCORE - depth) : -(WIN_SCORE - depth);
        else
            val = maxmin(depth + 1, -side, alpha, beta);
        hash_remove(r, c, side);

        if (side == AI) {
            if (val > best)   best  = val;
            if (best > alpha) alpha = best;
        } else {
            if (val < best)   best  = val;
            if (best < beta)  beta  = best;
        }
        if (alpha >= beta) break;
    }

    if (!g_abort) tt_store(remain, alpha0, beta0, best);
    return best;
}

static void best_move(int *col, int *row)
{
    *col = -1;
    *row = -1;

    int stones = 0;
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c)
            if (board[r][c] != EMPTY) ++stones;

    if (stones == 0) {
        *row = BOARD_SIZE / 2;
        *col = BOARD_SIZE / 2;
        return;
    }

    int treedpt;
    if      (stones <= 8)  treedpt = 4;
    else if (stones <= 16) treedpt = 6;
    else                   treedpt = MAXDEPTH;

    /* 1) 自己能成五 */
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c)
            if (board[r][c] == EMPTY && has_neighbour(r, c) && makes_five(r, c, AI)) {
                *row = r; *col = c; return;
            }

    /* 2) 对手能成五 */
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c)
            if (board[r][c] == EMPTY && has_neighbour(r, c) && makes_five(r, c, PLAYER)) {
                *row = r; *col = c; return;
            }

    /* VCF：有没有连续冲四的杀 */
    {
        int vr = -1, vc = -1;
        if (vcf_root(&vr, &vc, 12)) { *row = vr; *col = vc; return; }
    }

    if (!g_zkReady) zk_init();
    hash_rebuild();

    valstruct out[CAND_MAX];
    memset(out, 0, sizeof(out));
    const int cnt_cand = gen_cand(out);

    if (cnt_cand == 0) {
        for (int r = 0; r < BOARD_SIZE && *row < 0; ++r)
            for (int c = 0; c < BOARD_SIZE; ++c)
                if (board[r][c] == EMPTY) { *row = r; *col = c; break; }
        return;
    }

    g_abort      = 0;
    g_nodesCount = 0;
    g_deadline   = clock() + (clock_t)(g_timeLimit * CLOCKS_PER_SEC);

    int prevR = -1, prevC = -1;

    for (int d = 2; d <= treedpt; d += 2) {
        g_limit = d;

        if (prevR >= 0) {
            for (int k = 0; k < cnt_cand; ++k) {
                if (out[k].row == prevR && out[k].col == prevC) {
                    if (k != 0) { valstruct t = out[0]; out[0] = out[k]; out[k] = t; }
                    break;
                }
            }
        }

        int bestmov = INT_MIN, bestr = -1, bestc = -1;
        for (int k = 0; k < cnt_cand; k++) {
            const int i = out[k].row;
            const int j = out[k].col;
            hash_place(i, j, AI);
            const int mov_val = maxmin(1, PLAYER, bestmov, INT_MAX);
            hash_remove(i, j, AI);
            if (mov_val > bestmov) { bestmov = mov_val; bestr = i; bestc = j; }
        }

        if (g_abort) break;          /* 本轮没搜完，保留上一轮结果 */

        if (bestr >= 0) {
            *row = bestr;
            *col = bestc;
            prevR = bestr;
            prevC = bestc;
        }
    }
}

/*------------------------ UI 接口 ------------------------*/
move_t ai_best_move(chessboard (*b)[BOARD_N], int ai_side)
{
    /* 把 UI 棋盘拷进内部棋盘：AI 的子记 1，对手记 -1 */
    for (int r = 0; r < BOARD_SIZE; ++r)
        for (int c = 0; c < BOARD_SIZE; ++c) {
            const int st = b[r][c].state;
            if (st == EMPTY)            board[r][c] = EMPTY;
            else if (st == ai_side)     board[r][c] = AI;
            else                        board[r][c] = PLAYER;
        }

    int col = -1, row = -1;
    best_move(&col, &row);

    move_t m;
    m.r = row;
    m.c = col;
    if (!board_in(m.r, m.c)) { m.r = -1; m.c = -1; }
    else if (b[m.r][m.c].state != EMPTY) { m.r = -1; m.c = -1; }   /* 保险：别落在有子的地方 */
    return m;
}
