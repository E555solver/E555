#!/bin/bash
# 06_roundhouse_both_ways.sh -- re-search the border both ways round with --passes.
#
#   bash examples/06_roundhouse_both_ways.sh
#   bash examples/06_roundhouse_both_ways.sh BOARDS=beam_out/beam_completions_random_11.csv N_LINES=20
#   bash examples/06_roundhouse_both_ways.sh OUT_DIR=bw1 PASSES=3 TIES=8
#
# With --passes N the roundhouse runs a large-neighbourhood search over the
# border: pass 1 re-searches ROUNDS sides and keeps up to TIES boards at its
# deepest reach (the most different ones); each later pass searches again from
# every one of them, turns the spiral the other way round and ends on the same
# side (4 rounds when that shape is complete, else the same rounds with
# --hold_band, which keeps what the pass before left in the far half of that
# side). So up to TIES^PASSES boards per input; the summary's "ties per search"
# line says how many there were to choose from.
#
# The script runs it twice, once starting CCW (chain a) and once CW (chain b),
# from the same boards, and says per board which start reached further.
set -euo pipefail

# ---- settings: edit here, or pass NAME=value on the command line ------------
REPO=$(cd "$(dirname "$0")/.." && pwd)  # E555 checkout. Set this if you copied
                                        # this script somewhere else.
SEED=data/seed_Edge5.txt                # paths below are relative to REPO
BOARDS=data/board_partial_row12.csv
OUT_DIR=bothways_out
THREADS=8
ROUNDS=3                # 3 reaches the top band at ROTATE=-1
WIDTH=4                 # 2..5 chain length
ROTATE=-1               # pass 1 starts on the input's bottom
PASSES=2                # a branch stops after 2 passes without gain
TIES=4                  # boards kept per search at its deepest reach
TIE_DEPTH=3             # ties must differ this many chain levels back
FIRST_LINE=0
N_LINES=1
TIME_LIMIT=120          # seconds per search, 0 = unlimited
CLUES=0                 # 1 = hold the published Eternity II clue pieces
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
[ -x bin/E555_roundhouse ] || make roundhouse

CLUE_ARG=(); [ "$CLUES" = 1 ] && CLUE_ARG=(--clue_center --clue_corners)
mkdir -p "$OUT_DIR"

# One chain: $1 = a or b, $2 = --ccw or --cw. Writes $OUT_DIR/<chain>.csv and .log.
chain() {
    bin/E555_roundhouse "$SEED" "$BOARDS" "$OUT_DIR/$1.csv" "$2" "${CLUE_ARG[@]}" \
        --start_row "$FIRST_LINE" --num_rows "$N_LINES" \
        --rounds "$ROUNDS" --strip_width "$WIDTH" --rotate "$ROTATE" \
        --passes "$PASSES" --ties "$TIES" --tie_depth "$TIE_DEPTH" \
        --time_limit "$TIME_LIMIT" --threads "$THREADS" --print_cmd \
        > "$OUT_DIR/$1.log" 2>&1
}
chain a --ccw
chain b --cw

# Best score per input line. Ids end in _<line>p<pass><tag><k>[-<k>...] (the tie
# of each pass), field 2 is the score.
best() {
    [ -s "$1" ] || return 0
    awk -F, '!/^ *[#%]/ {
        if (match($1, /_[0-9]+p[0-9]+[dsjf][0-9]+(-[0-9]+)*$/)) {
            s = substr($1, RSTART + 1); sub(/p.*/, "", s)
            if (!(s in b) || $2 + 0 > b[s]) b[s] = $2 + 0
        } }
        END { for (s in b) print s, b[s] }' "$1"
}
best "$OUT_DIR/a.csv" > "$OUT_DIR/a.best"
best "$OUT_DIR/b.csv" > "$OUT_DIR/b.best"

echo "=== both ways: rounds=$ROUNDS width=$WIDTH rotate=$ROTATE passes=$PASSES ==="
echo "    $BOARDS, lines $FIRST_LINE..$((FIRST_LINE + N_LINES - 1))"
echo
wins_a=0; wins_b=0; ties=0
for ((i = FIRST_LINE; i < FIRST_LINE + N_LINES; i++)); do
    A=$(awk -v l="$i" '$1 == l { print $2 }' "$OUT_DIR/a.best"); A=${A:--}
    B=$(awk -v l="$i" '$1 == l { print $2 }' "$OUT_DIR/b.best"); B=${B:--}
    na=$A; [ "$na" = - ] && na=0
    nb=$B; [ "$nb" = - ] && nb=0
    if   [ "$na" -gt "$nb" ]; then verdict="CCW first"; wins_a=$((wins_a + 1))
    elif [ "$nb" -gt "$na" ]; then verdict="CW first";  wins_b=$((wins_b + 1))
    else                          verdict="tie";        ties=$((ties + 1)); fi
    printf "line %-3d  a=%-4s b=%-4s  -> %s\n" "$i" "$A" "$B" "$verdict" \
        | tee -a "$OUT_DIR/summary.txt"
done
echo
echo "does the first direction matter?  CCW $wins_a   CW $wins_b   tie $ties"
echo "boards in $OUT_DIR/a.csv and $OUT_DIR/b.csv, logs beside them"
echo "  cat $OUT_DIR/a.csv $OUT_DIR/b.csv > all.csv"
echo "  python3 tools/E555_rank.py all.csv --seed_file $SEED --top 10"
