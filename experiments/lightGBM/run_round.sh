#!/bin/bash
# run_round.sh -- one round of the LightGBM experiment, unattended:
#
#   learn    a beamer run with --learn_dir: the teacher (the exhaustive search plus
#            fast dives) labels sampled children of every pool. Round 0 uses the
#            hand beam; round k uses model k-1's beam (MODEL=), so the teacher sees
#            the states the guided beam actually visits (DAgger).
#   train    lgb_train.py on every round's labels so far (LEARN_DIRS); writes the
#            bundle, the board model and report.md (read its Gate A table first)
#   parity   the C predictor against LightGBM on this round's records
#   arms     paired runs on fresh borders, each for ARM_TIME: by default today's
#            route (hybrid: the hand beam to HYBRID_ROW, then the exhaustive search)
#            and the same with the model choosing the search's roots (roots)
#   compare  lgb_compare.py over the arms -> runs/<ROUND>/compare.txt
#
#   bash run_round.sh DB_FILE=/data/E555_center.db ROUND=r0 LEARN_SEED=1000
#   bash run_round.sh DB_FILE=/data/E555_center.db ROUND=s12 STOP_ROW=12 HYBRID_ROW=7 LEARN_SEED=1200
#   bash run_round.sh DB_FILE=... ROUND=r0 STEPS="arms compare" ARMS="hand model board"
#
# The default learns what worked in the first container rounds (README, "Results
# so far"): the labels of the backtrack row's candidates, with the search above
# it, and the model then choosing that row's roots. LEARN_EXTRA="" and
# ARMS="hand model" give the pure beam instead.
#
# Settings are NAME=value arguments (pipeline/ and examples/ convention). Every
# beamer command is logged with --print_cmd at the top of its log.
set -euo pipefail

# -- Settings ---------------------------------------------------------------------
ROUND=r0                 # names runs/<ROUND>/
DB_FILE=""               # chain DB cache built WITH --clue_center (required; built on first use)
THREADS=$(nproc)
ARCH=native              # make ARCH= when the binary is missing (generic in containers)
STEPS="learn train parity arms compare"
SEED_FILE=../../data/seed_Edge5.txt
STOP_ROW=11              # S: the row the beam must reach
WIDTH=10000              # --beam_width
END_DIVE=200             # fast dives per stop-row board (the quality signal; no polish)
EMIT_SCORE=450           # boards written at or above this dive score
EXTRA=""                 # more beamer flags for every run (e.g. "--bc_window_accept 0.5")
# learn
LEARN_SEED=1000          # --rng_seed of the learn run: give every round its own
LEARN_TIME=120m          # --wall_time of the learn run
LEARN_PER_ROW=2048       # children labelled per labelled row and configuration (L1,L2,..: per row)
LEARN_NODES=100000000    # teacher node budget per child (beyond it the label is censored)
LEARN_DIVES=4            # stop-row boards fast-dived per labelled child
MODEL=""                 # the learn run's beam model (rounds >= 1); empty = hand beam
LEARN_TEMP=0             # --model_temp of the learn run: Gumbel noise widens what it visits
LEARN_EXTRA="--backtrack_row HYBRID --learn_rows HYBRID-HYBRID"
                         # learn-run flags; HYBRID stands for HYBRID_ROW: label the roots' row only.
                         # "" = the pure beam (then LEARN_PER_ROW=128,512 labels rows 5..S-1)
# train
LEARN_DIRS=""            # label directories to train on; default runs/<ROUND>/learn
TRAIN_ARGS=""            # more lgb_train.py options (e.g. "--monotone --trees 1500")
# arms
ARM_SEED=5000            # --rng_seed of every arm: the same borders in every arm, never a learn seed
ARM_TIME=60m             # --wall_time of each arm
ARMS="hybrid roots"      # any of: hand model board hybrid roots model_hybrid
MODEL_ROWS=""            # --model_rows for the model arms (default: the bundle's rows)
BOARD_KEEP=0.5           # --board_keep for the board arm
HYBRID_ROW=6             # --backtrack_row for the hybrid arm (today's record route)
MODEL_HYBRID_ROW=8       # --backtrack_row for model_hybrid: the model beam higher, then the search
# ---------------------------------------------------------------------------------

KNOWN=" ROUND DB_FILE THREADS ARCH STEPS SEED_FILE STOP_ROW WIDTH END_DIVE EMIT_SCORE EXTRA LEARN_SEED LEARN_TIME \
LEARN_PER_ROW LEARN_NODES LEARN_DIVES MODEL LEARN_TEMP LEARN_EXTRA LEARN_DIRS TRAIN_ARGS ARM_SEED ARM_TIME ARMS MODEL_ROWS \
BOARD_KEEP HYBRID_ROW MODEL_HYBRID_ROW "
for a in "$@"; do
    name=${a%%=*}
    if [[ "$a" != *=* || "$KNOWN" != *" $name "* ]]; then
        echo "run_round.sh: unknown argument '$a' (settings are NAME=value; see the top of the script)" >&2
        exit 2
    fi
    declare "$a"
done
[ -n "$DB_FILE" ] || { echo "run_round.sh: DB_FILE=path is required (the --clue_center chain DB cache)" >&2; exit 2; }

HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"
BIN=bin/E555_beamer_lightGBM
R=runs/$ROUND
MODEL_DIR=$R/model
LEARN_DIRS=${LEARN_DIRS:-$R/learn}
mkdir -p "$R"
say() { echo "[round $ROUND $(date -u +%H:%M:%S)] $*" | tee -a "$R/round.log"; }
has() { [[ " $STEPS " == *" $1 "* ]]; }

[ -x "$BIN" ] || make ARCH="$ARCH" all

BASE=("$SEED_FILE" --random_edges --samples 0 --top_columns 2 --clue_center
      --beam_width "$WIDTH" --stop_row "$STOP_ROW" --end_dive "$END_DIVE" --emit_score "$EMIT_SCORE"
      --threads "$THREADS" --db_file "$DB_FILE" --print_cmd)
# shellcheck disable=SC2206
BASE+=($EXTRA)

if has learn; then
    args=("${BASE[@]}" --rng_seed "$LEARN_SEED" --wall_time "$LEARN_TIME" --out_dir "$R/learn_out"
          --learn_dir "$R/learn" --learn_per_row "$LEARN_PER_ROW" --learn_nodes "$LEARN_NODES"
          --learn_dives "$LEARN_DIVES")
    # shellcheck disable=SC2206
    args+=(${LEARN_EXTRA//HYBRID/$HYBRID_ROW})
    if [ -n "$MODEL" ]; then
        args+=(--model "$MODEL" --model_temp "$LEARN_TEMP")
        [ -n "$MODEL_ROWS" ] && args+=(--model_rows "$MODEL_ROWS")
    fi
    say "learn: $LEARN_TIME, seed $LEARN_SEED${MODEL:+, beam model $MODEL} -> $R/learn"
    "$BIN" "${args[@]}" > "$R/learn.log" 2>&1
    grep '^\[sum\] lgbm learn' "$R/learn.log" | tee -a "$R/round.log"
    python3 train/lgb_data.py "$R/learn" | tee -a "$R/round.log"
fi

if has train; then
    say "train on: $LEARN_DIRS"
    # shellcheck disable=SC2086
    python3 train/lgb_train.py $LEARN_DIRS --out "$MODEL_DIR" --threads "$THREADS" $TRAIN_ARGS \
        > "$R/train.log" 2>&1
    grep -E '^\[(data|blend|board|done)\]' "$R/train.log" | tee -a "$R/round.log"
fi

if has parity; then
    say "parity: C predictor vs LightGBM"
    first_dir=${LEARN_DIRS%% *}
    python3 train/lgb_parity.py "$MODEL_DIR/bundle.txt" "$first_dir" | tee -a "$R/round.log"
    if [ -f "$MODEL_DIR/board_bundle.txt" ]; then
        python3 train/lgb_parity.py "$MODEL_DIR/board_bundle.txt" "$first_dir" --kind boards | tee -a "$R/round.log"
    fi
fi

if has arms; then
    ARM_DIRS=()
    for arm in $ARMS; do
        args=("${BASE[@]}" --rng_seed "$ARM_SEED" --wall_time "$ARM_TIME" --out_dir "$R/arm_$arm/out")
        model=(--model "$MODEL_DIR/bundle.txt")
        [ -n "$MODEL_ROWS" ] && model+=(--model_rows "$MODEL_ROWS")
        case "$arm" in
            hand)         ;;
            model)        args+=("${model[@]}") ;;
            board)        args+=("${model[@]}" --model_board "$MODEL_DIR/board_bundle.txt" --board_keep "$BOARD_KEEP") ;;
            hybrid)       args+=(--backtrack_row "$HYBRID_ROW") ;;
            roots)        args+=(--backtrack_row "$HYBRID_ROW" --model "$MODEL_DIR/bundle.txt"
                                 --model_rows "$HYBRID_ROW-$HYBRID_ROW") ;;
            model_hybrid) args+=("${model[@]}" --backtrack_row "$MODEL_HYBRID_ROW") ;;
            *) echo "run_round.sh: unknown arm '$arm' (hand model board hybrid roots model_hybrid)" >&2; exit 2 ;;
        esac
        mkdir -p "$R/arm_$arm"
        say "arm $arm: $ARM_TIME, seed $ARM_SEED"
        "$BIN" "${args[@]}" > "$R/arm_$arm/log.txt" 2>&1
        grep -E '^\[sum\] (configs|boards|scores|lgbm model):' "$R/arm_$arm/log.txt" | tee -a "$R/round.log"
        ARM_DIRS+=("$R/arm_$arm")
    done
fi

if has compare; then
    dirs=()
    for arm in $ARMS; do [ -f "$R/arm_$arm/log.txt" ] && dirs+=("$R/arm_$arm"); done
    if [ "${#dirs[@]}" -ge 2 ]; then
        labels=$(printf '%s\n' "${dirs[@]}" | sed 's|.*/arm_||' | paste -sd, -)
        python3 train/lgb_compare.py --labels "$labels" "${dirs[@]}" | tee "$R/compare.txt" | tee -a "$R/round.log"
    else
        say "compare: fewer than two arms ran"
    fi
fi
say "done"
