#!/bin/bash
# 12_reflow_quickstart.sh -- the most pieces with no breaks, several boards per input.
#
#   bash examples/12_reflow_quickstart.sh
#   bash examples/12_reflow_quickstart.sh BOARDS=beam_out/beam_completions_random_11.csv
#   bash examples/12_reflow_quickstart.sh BOARDS=best.csv TIME_LIMIT=600 THREADS=20
#   bash examples/12_reflow_quickstart.sh BOARDS=best.csv HOLES=top:6 CORE=3   # another deep core
#   bash examples/12_reflow_quickstart.sh BOARDS=best.csv SLIDE=1      # empty cells that touch
#
# The reflow tool takes partial boards (some 40-60 empty cells in one region) and
# places as many pieces as it can without a break. It also looks for twins: the
# same board with whole columns or rows of its core tiled by other pieces. TIES
# fills per board are written, plus the best fill of every twin; <OUT>_top.csv
# holds the best TOP boards of the run. What to use when: PROJECT_E555.md 9.6.
set -euo pipefail

# ---- settings: edit here, or pass NAME=value on the command line ------------
REPO=$(cd "$(dirname "$0")/.." && pwd)  # E555 checkout. Set this if you copied
                                        # this script somewhere else.
SEED=data/seed_Edge5.txt                # paths below are relative to REPO
BOARDS=data/board_partial_row12.csv     # any partial boards, e.g. a beamer output
OUT=reflowed.csv
TIME_LIMIT=30           # seconds per board on one thread; auto = share WALL_TIME
WALL_TIME=0             # seconds for the whole run; 0 = no limit
TIES=4                  # different fills written per board
MAX_EMPTY=              # write only boards with at most this many empty cells; empty = all
TOP=20                  # best boards of the run, in <OUT>_top.csv; 0 = off
HOLES=                  # pieces to free as well: mask files (data/holes_*.csv), top:K,
                        # bottom:K, left:K, right:K, box:R0-R1,C0-C1; spaces between them
HOLES_ONLY=0            # 1 = no other placed piece moves
CORE=1                  # twins change a cell at least so far from every empty cell; 3 with HOLES
SLIDE=0                 # 1 = fill with sliding windows of whole columns (--columns):
                        # more empty cells, but touching
JOIN_HOLES=             # 0.25 to 0.4: accept more empty cells when they touch; empty = off
TWIN_COLUMNS=           # widths of the groups re-tiled, e.g. 6,7,8; empty = 4 to 12
SIDES=auto              # sides the groups (and the sliding columns) start from: b,l,t,r
CLUE_CENTER=0           # 1 = the centre clue piece stays on its cell
NUM_ROWS=0              # boards read; 0 = all
THREADS=8
RNG_SEED=1
# -----------------------------------------------------------------------------
for arg in "$@"; do
    case "$arg" in
        [A-Za-z_]*=*) declare "$arg" ;;
        *) echo "expected NAME=value, got: $arg" >&2; exit 1 ;;
    esac
done
cd "$REPO"
[ -d bin ] && [ -d tools ] ||
    { echo "REPO=$REPO is not an E555 checkout -- set REPO at the top" >&2; exit 1; }
[ -x bin/E555_reflow ] || make reflow

OPT=()
[ -n "$MAX_EMPTY" ]       && OPT+=(--max_empty "$MAX_EMPTY")
for h in $HOLES; do OPT+=(--holes "$h"); done
[ "$HOLES_ONLY" = 1 ]     && OPT+=(--holes_only)
[ "$SLIDE" = 1 ]          && OPT+=(--columns)
[ -n "$JOIN_HOLES" ]      && OPT+=(--join_holes "$JOIN_HOLES")
[ -n "$TWIN_COLUMNS" ]    && OPT+=(--twin_columns "$TWIN_COLUMNS")
[ "$CLUE_CENTER" = 1 ]    && OPT+=(--clue_center)

bin/E555_reflow "$SEED" "$BOARDS" "$OUT" --time_limit "$TIME_LIMIT" --wall_time "$WALL_TIME" \
    --ties "$TIES" --top "$TOP" --sides "$SIDES" --core "$CORE" --num_rows "$NUM_ROWS" "${OPT[@]}" \
    --threads "$THREADS" --rng_seed "$RNG_SEED" --print_cmd
