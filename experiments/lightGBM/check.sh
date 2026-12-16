#!/bin/bash
# check.sh -- the LightGBM fork's guarantees, on small --random_edges runs.
#
#   bash experiments/lightGBM/check.sh DB_FILE=/path/E555_center.db [THREADS=4] [ARCH=generic]
#
# Settings are NAME=value arguments, as in pipeline/ and examples/:
#   DB_FILE   the chain database cache, built WITH --clue_center (every run of this
#             experiment uses the centre clue). Built there on first use if missing
#             (~1 min on 16 cores, 6.4 GB of disk). Needs ~8 GB of RAM.
#   THREADS   threads for every run (default 4). The beam repeats only at the same
#             thread count, so both sides of each comparison use this one.
#   ARCH      passed to make (default generic).
#   KEEP      1 keeps runs/check afterwards (default 0).
#
# Checks, in order; the first failure stops the script:
#   1 build        the fork and the upstream reference compile without a warning
#   2 identity     the fork with every new flag off writes exactly the upstream
#                  beamer's CSV (src/B_beam/E555_beamer.c at the Makefile's BASE)
#   3 learn        --learn_dir leaves the CSV identical, and its logs read back
#   4 train        lgb_train.py --smoke trains a bundle and a board model on them
#   5 parity       the C predictor matches LightGBM's raw scores (nodes, boards)
#   6 lambda 0     --model with --lambda_model 0 is byte-identical too
#   7 guided       --model (with a per-row line) and --model_board runs finish, with
#                  their [lgbm] lines and every upstream summary line in place
#   8 refusal      a bundle with the wrong feature hash is refused
# Steps 4-8 need numpy and lightgbm (pip install -r train/requirements.txt); without
# them they print SKIPPED and pass, so read the output before trusting a green run.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
DB_FILE=""
THREADS=4
ARCH=generic
KEEP=0
for a in "$@"; do
    case "$a" in
        DB_FILE=*|THREADS=*|ARCH=*|KEEP=*) declare "$a" ;;
        *) echo "check.sh: unknown argument '$a' (settings are NAME=value: DB_FILE THREADS ARCH KEEP)" >&2; exit 2 ;;
    esac
done
[ -n "$DB_FILE" ] || { echo "check.sh: DB_FILE=path is required (see the header)" >&2; exit 2; }

OUT="$HERE/runs/check"
rm -rf "$OUT"
mkdir -p "$OUT"
cd "$HERE"
BIN="$HERE/bin/E555_beamer_lightGBM"
UP="$HERE/bin/E555_beamer_upstream"
SEED="$HERE/../../data/seed_Edge5.txt"
S=9
CSV="beam_completions_random_$S.csv"
RUN=(--random_edges --samples 2 --top_columns 2 --clue_center --beam_width 2000 --stop_row $S
     --end_dive 100 --emit_score 440 --threads "$THREADS" --rng_seed 7 --db_file "$DB_FILE")
step() { printf '\n== %s\n' "$*"; }
fail() { echo "FAILED: $*" >&2; exit 1; }
same() { cmp -s "$1" "$2" || fail "$3: $1 and $2 differ"; echo "ok: $3 (byte-identical, $(wc -l < "$1") lines)"; }

step "1 build"
make -s ARCH="$ARCH" all upstream > "$OUT/build.log" 2>&1 || { cat "$OUT/build.log"; fail "build"; }
if grep -qi "warning" "$OUT/build.log"; then cat "$OUT/build.log"; fail "compiler warnings"; fi
echo "ok: bin/E555_beamer_lightGBM and bin/E555_beamer_upstream, no warnings"

step "2 identity"
"$UP"  "$SEED" "${RUN[@]}" --out_dir "$OUT/up"   > "$OUT/up.log"   2>&1 || fail "upstream run"
"$BIN" "$SEED" "${RUN[@]}" --out_dir "$OUT/fork" > "$OUT/fork.log" 2>&1 || fail "fork run"
[ -s "$OUT/up/$CSV" ] || fail "the upstream run wrote no boards: nothing to compare"
same "$OUT/up/$CSV" "$OUT/fork/$CSV" "fork with the new flags off"

step "3 learn"
"$BIN" "$SEED" "${RUN[@]}" --out_dir "$OUT/learn" --learn_dir "$OUT/logs" --learn_per_row 32,64 \
    > "$OUT/learn.log" 2>&1 || fail "learn run"
same "$OUT/up/$CSV" "$OUT/learn/$CSV" "--learn_dir"
for f in meta.json nodes.f32 boards.f32 rows.csv configs.tsv; do
    [ -s "$OUT/logs/$f" ] || fail "--learn_dir wrote no $f"
done
grep -q '^\[sum\] lgbm learn:' "$OUT/learn.log" || fail "no [sum] lgbm learn line"
echo "ok: logs written"

if ! python3 -c "import numpy, lightgbm" 2>/dev/null; then
    echo; echo "SKIPPED 4-8: numpy and lightgbm are not installed (pip install -r train/requirements.txt)"
    exit 0
fi
python3 train/lgb_data.py "$OUT/logs" > "$OUT/data.txt" || fail "lgb_data.py cannot read the logs"
echo "ok: lgb_data.py reads them ($(head -1 "$OUT/data.txt" | cut -d: -f2 | cut -d, -f1 | xargs))"

step "4 train"
python3 train/lgb_train.py "$OUT/logs" --out "$OUT/model" --smoke --threads "$THREADS" \
    > "$OUT/train.log" 2>&1 || { tail -20 "$OUT/train.log"; fail "lgb_train.py"; }
[ -s "$OUT/model/bundle.txt" ] || fail "no bundle.txt"
[ -s "$OUT/model/report.md" ] || fail "no report.md"
echo "ok: $(grep -c '^term' "$OUT/model/bundle.txt") term(s) in bundle.txt, report.md"

step "5 parity"
# Every booster the trainer wrote, at once, so a term the blend left out is still checked.
{ grep -v '^term\|^hand_coef\|^row ' "$OUT/model/bundle.txt"; echo "hand_coef 1"
  for m in node_F node_D node_Q node_R; do [ -s "$OUT/model/$m.txt" ] && echo "term 1 $m.txt"; done; } > "$OUT/model/all.txt"
python3 train/lgb_parity.py "$OUT/model/all.txt" "$OUT/logs" > "$OUT/parity.log" 2>&1 \
    || { cat "$OUT/parity.log"; fail "node parity"; }
tail -1 "$OUT/parity.log"
if [ -s "$OUT/model/board_bundle.txt" ]; then
    python3 train/lgb_parity.py "$OUT/model/board_bundle.txt" "$OUT/logs" --kind boards > "$OUT/parity_b.log" 2>&1 \
        || { cat "$OUT/parity_b.log"; fail "board parity"; }
    tail -1 "$OUT/parity_b.log"
fi

step "6 lambda 0"
"$BIN" "$SEED" "${RUN[@]}" --out_dir "$OUT/w0" --model "$OUT/model/all.txt" --lambda_model 0 \
    > "$OUT/w0.log" 2>&1 || fail "--lambda_model 0 run"
same "$OUT/up/$CSV" "$OUT/w0/$CSV" "--model with --lambda_model 0"

step "7 guided"
# Per-row coefficients: row 6 ranks by the hand score alone (hand 1, every term 0).
nt=$(grep -c '^term' "$OUT/model/all.txt")
{ cat "$OUT/model/all.txt"; printf 'row 6 1'; printf ' 0%.0s' $(seq "$nt"); echo; } > "$OUT/model/rows.txt"
BOARD=()
[ -s "$OUT/model/board_bundle.txt" ] && BOARD=(--model_board "$OUT/model/board_bundle.txt" --board_keep 0.5)
"$BIN" "$SEED" "${RUN[@]}" --out_dir "$OUT/guided" --model "$OUT/model/rows.txt" --model_rows 5-8 "${BOARD[@]}" \
    > "$OUT/guided.log" 2>&1 || fail "guided run"
for pat in '^\[lgbm\] model' '^\[lgbm\]   row 6: the hand score alone' '^\[sum\] lgbm model:' '^\[sweep\]' \
           '^\[sum\] configs:' '^\[sum\] time:'; do
    grep -q "$pat" "$OUT/guided.log" || fail "guided run: no line matching $pat"
done
grep '^\[sum\] lgbm model:' "$OUT/guided.log"

step "8 refusal"
sed 's/^feature_hash .*/feature_hash 0123456789abcdef/' "$OUT/model/all.txt" > "$OUT/model/bad.txt"
if "$BIN" "$SEED" --random_edges --model "$OUT/model/bad.txt" --model_selftest /dev/null > "$OUT/bad.log" 2>&1; then
    fail "a bundle with the wrong feature hash was accepted"
fi
grep -q "feature" "$OUT/bad.log" || fail "the refusal does not say why"
echo "ok: refused ($(grep -o 'trained on features.*' "$OUT/bad.log" | head -1 | cut -c1-60)...)"

echo; echo "check.sh: all checks passed"
[ "$KEEP" = 1 ] || rm -rf "$OUT"
