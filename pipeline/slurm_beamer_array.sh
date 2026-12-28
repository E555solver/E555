#!/bin/bash
#SBATCH --job-name=E555
#SBATCH --array=0-24
#SBATCH --ntasks=1 --cpus-per-task=4 --hint=nomultithread
#SBATCH --mem=16G
#SBATCH --time=48:00:00
#SBATCH --output=logs/%x_%A_%a.out
##SBATCH --partition=...  --account=...
##SBATCH --exclude=...  or  --constraint=...   (not --nodelist: it requests every listed node)
#
# slurm_beamer_array.sh: a Slurm array of beamer loops, one per task.
#
# From a folder inside the E555 checkout, with a logs/ folder (Slurm writes the .out
# files there and does not create it):
#   mkdir -p logs
#   sbatch ../pipeline/slurm_beamer_array.sh [NAME=value ...]
#   sbatch --array=0-1 --time=40 ../pipeline/slurm_beamer_array.sh ROUND_MIN=10    # trial
#   bash ../pipeline/slurm_beamer_array.sh TOTAL_TIME=1:00:00 THREADS=8          # one task, here
# sbatch options override the #SBATCH lines; NAME=value overrides the settings below.
#
# Each task compiles the tools for its node (-march=native), then runs rounds until
# 10 min before the job ends:
#   1. beamer: random borders with one frame colour used up, rows 0-10, columns 0-2
#      and 13-15 completed (--sideburns 3), the centre filled without breaks
#      (--solid 1000); writes the fills with >= 246 pieces;
#   2. diver: dives and polishes every fill, then a local search on those >= 461;
#   3. reflow: the fills with >= SOLID_KEEP-1 pieces.
# Steps 2-3 take at most 1/4 of the beam time. The chain database (~8 GB, ~1 min)
# is rebuilt in memory each round; round files stay in node-local scratch.
#
# To stop early and keep the round in progress (scancel loses it):
#   touch slurm_<job>/STOP              every task
#   touch slurm_<job>/task<NN>/STOP     one task
# The beam ends after its configuration in progress (checked every 10 s), steps
# 2-3 run on its fills, and the task ends.
#
# Output in slurm_<job>/task<NN>/:
#   best_dived.csv   complete boards with >= SCORE_KEEP edges
#   best_solid.csv   break-free boards with >= SOLID_KEEP pieces
#   log.txt          [cmd] and [sum] lines of every step
#   round<NN>/       full logs, gzipped
#
# Best boards of a run:
#   python3 ../tools/E555_rank.py slurm_<job>/task*/best_dived.csv --unique --sort score,solid,clean --top 20
#   python3 ../tools/E555_rank.py slurm_<job>/task*/best_solid.csv --unique --sort solid,score,clean --top 20
set -euo pipefail

# ---- settings: edit here, or pass NAME=value -----------------------------------
REPO=..             # the E555 checkout, relative to the submit folder
THREADS=${SLURM_CPUS_PER_TASK:-4}   # threads per task; under sbatch set --cpus-per-task
TOTAL_TIME=48:00:00 # run length (H:MM:SS) when not an sbatch array task; under sbatch: --time
ROUND_MIN=120       # beam time of a round; the dives, walks and reflow get at most 1/4 of it
SIDEBURNS=3
SCORE_KEEP=463      # complete boards kept: edges after the local search
SOLID_KEEP=248      # boards with no break kept: pieces after the reflow
MODULES=            # e.g. "gcc/12 python/3.11", loaded with `module load` first
# --------------------------------------------------------------------------------
for arg in "$@"; do
    case "$arg" in
        [A-Za-z_]*=*) declare "$arg" ;;
        *) echo "expected NAME=value, got: $arg" >&2; exit 1 ;;
    esac
done

cd "${SLURM_SUBMIT_DIR:-.}"
REPO=$(cd "$REPO" && pwd)
[ -f "$REPO/src/B_beam/E555_beamer.c" ] || { echo "REPO=$REPO is not the E555 checkout" >&2; exit 1; }
SEED_FILE=$REPO/data/seed_Edge5.txt
TASK=${SLURM_ARRAY_TASK_ID:-0}
RUN=${SLURM_ARRAY_JOB_ID:-${SLURM_JOB_ID:-0}}
OUT=$PWD/slurm_$RUN/task$(printf %02d "$TASK")
mkdir -p "$OUT"
# End time: an array task asks Slurm; anything else (or if Slurm can't tell) runs
# TOTAL_TIME from now. Rounds stop 10 minutes before it.
JOB_END=0
if [ -n "${SLURM_ARRAY_TASK_ID:-}" ]; then
    JOB_END=${SLURM_JOB_END_TIME:-$(date -d "$(squeue -h -j "$SLURM_JOB_ID" -o %e 2>/dev/null)" +%s 2>/dev/null || echo 0)}
fi
if [ "$JOB_END" -le "$(date +%s)" ]; then
    IFS=: read -r H M S <<< "$TOTAL_TIME"
    JOB_END=$(( $(date +%s) + 10#$H * 3600 + 10#${M:-0} * 60 + 10#${S:-0} ))
fi
END=$(( JOB_END - 600 ))
echo "task $TASK of job $RUN on $(hostname):$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2), $THREADS threads"
echo "output: $OUT; the job ends $(date -d "@$JOB_END" '+%F %T')"

# Work folder in node-local scratch, one per task; the tools are compiled there for
# this node's CPU at the start of the first round (again if the folder was deleted).
if [ -n "$MODULES" ]; then module load $MODULES; fi
WORK=$(mktemp -d "${TMPDIR:-/tmp}/e555_${RUN}_${TASK}.XXXXXX")
PID=                                                # the beamer, run in the background
trap '[ -z "$PID" ] || kill -9 "$PID" 2>/dev/null || true; rm -rf "$WORK"' EXIT
stop_asked() { [ -e "$OUT/STOP" ] || [ -e "$OUT/../STOP" ]; }
R=$WORK/round                                       # this round's files

ROUND=0
while :; do
    if stop_asked; then echo "STOP file found"; break; fi
    # the beam gets 4/5 of the time left (at most ROUND_MIN), steps 2-3 the rest
    BEAM_SEC=$(( (END - $(date +%s)) * 4 / 5 ))
    if [ "$BEAM_SEC" -gt $(( ROUND_MIN * 60 )) ]; then BEAM_SEC=$(( ROUND_MIN * 60 )); fi
    if [ "$BEAM_SEC" -lt 600 ]; then break; fi      # no beam shorter than 10 minutes
    POST_SEC=$(( BEAM_SEC / 4 ))
    ROUND=$(( ROUND + 1 ))
    SEED=$(( RUN * 100000000 + TASK * 10000 + ROUND ))     # unique below 10,000 tasks and rounds
    if [ ! -x "$WORK/bin/E555_reflow" ]; then
        mkdir -p "$WORK"; cp -r "$REPO/Makefile" "$REPO/src" "$WORK"
        make -C "$WORK" beamer diver reflow ARCH=native > "$WORK/make.log" 2>&1 \
            || { cat "$WORK/make.log"; exit 1; }
    fi
    rm -rf "$R"; mkdir -p "$R"

    # 1. beam: fills of the open centre with 246+ pieces and no break; a STOP file
    #    sends it SIGTERM, which ends it like --wall_time (fills written)
    "$WORK/bin/E555_beamer" "$SEED_FILE" --random_edges --exhaust_border_color --samples 0 \
        --stop_row 10 --sideburns "$SIDEBURNS" --solid 1000 \
        --wall_time "$BEAM_SEC" --threads "$THREADS" --rng_seed "$SEED" \
        --prefix "j${RUN}t${TASK}r$ROUND" --out_dir "$R/beam" > "$R/beamer.log" 2>&1 &
    PID=$! B0=$(date +%s)
    while kill -0 "$PID" 2>/dev/null; do
        if stop_asked; then kill -TERM "$PID" 2>/dev/null || true; break; fi   # once: a second kills
        sleep 10
    done
    wait "$PID" || { tail -n 30 "$R/beamer.log"; exit 1; }
    PID= BEAM_SEC=$(( $(date +%s) - B0 ))
    FILLS=$R/beam/beam_completions_random_10.csv

    # 2. dive and polish the fills (the beamer's --solid --end_dive chain), then a
    #    local search on the 461+; keep SCORE_KEEP+ edges
    "$WORK/bin/E555_diver" "$SEED_FILE" "$FILLS" "$R/dived.csv" \
        --solid 500 --end_dive 2000 --end_polish 10000 --polish_top 32 --emit_score 461 \
        --threads "$THREADS" --wall_time $(( POST_SEC * 2 / 3 )) > "$R/dive.log" 2>&1 \
        || { tail -n 30 "$R/dive.log"; exit 1; }
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/dived.csv" "$R/walked.csv" \
        --local_search all --end_polish 20000 --emit_score "$SCORE_KEEP" \
        --threads "$THREADS" --wall_time $(( POST_SEC / 6 )) > "$R/walk.log" 2>&1 \
        || { tail -n 30 "$R/walk.log"; exit 1; }

    # 3. reflow the fills with >= SOLID_KEEP-1 pieces (field 2 = pieces); keep
    #    SOLID_KEEP+ pieces
    awk -F, -v k=$(( SOLID_KEEP - 1 )) '$2 + 0 >= k' "$FILLS" > "$R/near.csv"
    "$WORK/bin/E555_reflow" "$SEED_FILE" "$R/near.csv" "$R/reflowed.csv" \
        --clue_center --no_twins --ties 1 --max_empty $(( 256 - SOLID_KEEP )) \
        --time_limit auto --wall_time $(( POST_SEC / 6 )) \
        --threads "$THREADS" --rng_seed "$SEED" > "$R/reflow.log" 2>&1 \
        || { tail -n 30 "$R/reflow.log"; exit 1; }

    # 4. rank what was kept and append it to the task's two files
    if [ -s "$R/walked.csv" ]; then
        python3 "$REPO/tools/E555_rank.py" "$R/walked.csv" --unique --sort score,solid,clean \
            --out "$R/kept.csv" --quiet
        cat "$R/kept.csv" >> "$OUT/best_dived.csv"
    fi
    if [ -s "$R/reflowed.csv" ]; then
        python3 "$REPO/tools/E555_rank.py" "$R/reflowed.csv" --unique --sort solid,score,clean \
            --out "$R/kept.csv" --quiet
        cat "$R/kept.csv" >> "$OUT/best_solid.csv"
    fi
    grep -h '^\[cmd\]\|^\[sum\]' "$R"/beamer.log "$R"/dive.log "$R"/walk.log "$R"/reflow.log \
        >> "$OUT/log.txt" || true
    echo "round $ROUND ($BEAM_SEC s of beam, ended $(date '+%F %T')): $(wc -l < "$FILLS") fills," \
         "$(wc -l < "$R/walked.csv") boards >= $SCORE_KEEP, $(wc -l < "$R/reflowed.csv") solid >= $SOLID_KEEP"

    # 5. keep the round's logs, gzipped
    mkdir -p "$OUT/round$(printf %02d "$ROUND")"
    gzip "$R"/*.log
    mv "$R"/*.log.gz "$OUT/round$(printf %02d "$ROUND")/"
done

touch "$OUT/best_dived.csv" "$OUT/best_solid.csv"
echo "done after $ROUND round(s): $(wc -l < "$OUT/best_dived.csv") boards in best_dived.csv," \
     "$(wc -l < "$OUT/best_solid.csv") in best_solid.csv; $(du -sh "$OUT" | cut -f1) in $OUT"
