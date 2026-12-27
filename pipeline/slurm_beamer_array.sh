#!/bin/bash
#SBATCH --job-name=E555beam
#SBATCH --array=0-24
#SBATCH --ntasks=1 --cpus-per-task=4 --hint=nomultithread
#SBATCH --mem=12G
#SBATCH --time=48:00:00
#SBATCH --output=%x_%A_%a.out
##SBATCH --partition=...  --account=...     (remove one # if your cluster needs them)
##SBATCH --exclude=...  or  --constraint=... (to keep tasks off some nodes; --nodelist
##                                           would ask for every listed node at once)
#
# slurm_beamer_array.sh -- 25 beamer loops of 4 threads for 48 hours, a Slurm array.
#
# Submit with sbatch from a folder right inside the E555 checkout (runs/ is gitignored):
#
#   mkdir -p ~/E555/runs && cd ~/E555/runs
#   sbatch ../pipeline/slurm_beamer_array.sh
#   sbatch --array=0-1 --time=40 ../pipeline/slurm_beamer_array.sh ROUND_MIN=10 POST_MIN=5
#                                                     # a trial: two short rounds
#
# Options given to sbatch override the #SBATCH lines above; NAME=value after the
# script sets the settings below. A copy of this file in that folder works the
# same way. From a deeper folder, pass REPO (REPO=../.. two levels down). Each
# task stops starting rounds 10 minutes before the job's end time (--time).
#
# Each task compiles the beamer, the diver and the reflow on the node it runs on
# (-march=native, so no single build has to suit every node of the cluster), then
# loops until the job's time is up. A round:
#   1. beam: random borders up to row 10 with the current defaults; columns 0-2
#      and 13-15 completed (--sideburns 3); the open centre filled with the most
#      pieces and no break (--solid); fills with 246+ pieces are written;
#   2. dives: the diver completes every fill (breaks allowed) as the beamer's
#      --solid --end_dive would, then walks the 461+ boards longer by local
#      search; those with SCORE_KEEP+ edges are kept;
#   3. reflow: the most pieces with no break on every fill; those with
#      SOLID_KEEP+ pieces are kept;
#   4. the kept boards are ranked and appended to the task's two files:
#      slurm_<job>/task<NN>/best_dived.csv   complete boards, breaks allowed
#      slurm_<job>/task<NN>/best_solid.csv   no break, empty cells allowed
#   5. the round's files (fills, dived, walked and reflowed boards, each tool's
#      full log) are gzipped into slurm_<job>/task<NN>/round<NN>/.
# Each new beam rebuilds the chain database in memory (about 1 min on 4 threads, ~8 GB).
#
# Disk: a round runs in node-local scratch ($TMPDIR or /tmp); its files then move,
# gzipped, to round<NN>/ in the submit folder, beside the two best files and
# log.txt ([cmd] and [sum] lines of every step). A round folder is nearly all
# fills, about 0.5 KB each (a few MB per round on 4 threads); uncomment the rm
# line of step 5 to drop them.
#
# All the boards of a run, best first:
#   python3 ../tools/E555_rank.py slurm_<job>/task*/best_dived.csv --unique --sort score,solid,clean --top 20
#   python3 ../tools/E555_rank.py slurm_<job>/task*/best_solid.csv --unique --sort solid,score,clean --top 20
set -euo pipefail

# ---- settings: edit here, or pass NAME=value -----------------------------------
REPO=..             # the E555 checkout, seen from the folder you submit from
TOTAL_MIN=2880      # the job's minutes, used only if Slurm doesn't give its end time
ROUND_MIN=120       # beam time of a round
POST_MIN=40         # time kept after each beam for the dives, walks and reflow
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
THREADS=${SLURM_CPUS_PER_TASK:-4}
OUT=$PWD/slurm_$RUN/task$(printf %02d "$TASK")
mkdir -p "$OUT"
# The job's end time from Slurm (TOTAL_MIN from now if it can't be read); rounds
# stop 10 minutes before it.
JOB_END=${SLURM_JOB_END_TIME:-$(date -d "$(squeue -h -j "${SLURM_JOB_ID:-0}" -o %e 2>/dev/null)" +%s 2>/dev/null || echo 0)}
if [ "$JOB_END" -le "$(date +%s)" ]; then JOB_END=$(( $(date +%s) + TOTAL_MIN * 60 )); fi
END=$(( JOB_END - 600 ))
echo "task $TASK of job $RUN on $(hostname):$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2), $THREADS threads"
echo "output: $OUT; the job ends $(date -d "@$JOB_END" '+%F %T')"

# Compile for this node's CPU, in node-local scratch, so tasks never share a build.
if [ -n "$MODULES" ]; then module load $MODULES; fi
WORK=$(mktemp -d "${TMPDIR:-/tmp}/e555.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cp -r "$REPO/Makefile" "$REPO/src" "$WORK"
make -C "$WORK" beamer diver reflow ARCH=native > "$WORK/make.log" 2>&1 || { cat "$WORK/make.log"; exit 1; }
R=$WORK/round                                       # this round's files

ROUND=0
while [ $(( END - $(date +%s) )) -gt $(( (POST_MIN + 10) * 60 )) ]; do
    ROUND=$(( ROUND + 1 ))
    SEED=$(( RUN * 100000 + TASK * 1000 + ROUND ))
    BEAM_SEC=$(( END - $(date +%s) - POST_MIN * 60 ))
    if [ "$BEAM_SEC" -gt $(( ROUND_MIN * 60 )) ]; then BEAM_SEC=$(( ROUND_MIN * 60 )); fi
    rm -rf "$R"; mkdir -p "$R"

    # 1. beam: fills of the open centre with 246+ pieces and no break
    "$WORK/bin/E555_beamer" "$SEED_FILE" --random_edges --samples 0 \
        --stop_row 10 --sideburns "$SIDEBURNS" --solid \
        --wall_time "$BEAM_SEC" --threads "$THREADS" --rng_seed "$SEED" \
        --prefix "j${RUN}t${TASK}r$ROUND" --out_dir "$R/beam" > "$R/beamer.log" 2>&1 \
        || { tail -n 30 "$R/beamer.log"; exit 1; }
    FILLS=$R/beam/beam_completions_random_10.csv

    # 2. dives: the beamer's own --solid chain on the fills (dives, then a walk over
    #    the whole board), then a longer walk of the 461+; keep SCORE_KEEP+ edges
    "$WORK/bin/E555_diver" "$SEED_FILE" "$FILLS" "$R/dived.csv" \
        --solid 500 --end_dive 1000 --end_polish 3000 --polish_top 32 --emit_score 461 \
        --threads "$THREADS" --wall_time $(( POST_MIN * 60 / 4 )) > "$R/dive.log" 2>&1 \
        || { tail -n 30 "$R/dive.log"; exit 1; }
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/dived.csv" "$R/walked.csv" \
        --local_search all --end_polish 20000 --emit_score "$SCORE_KEEP" \
        --threads "$THREADS" --wall_time $(( POST_MIN * 60 / 8 )) > "$R/walk.log" 2>&1 \
        || { tail -n 30 "$R/walk.log"; exit 1; }

    # 3. reflow: the most pieces with no break on every fill (its time shared equally
    #    over them); keep SOLID_KEEP+ pieces
    "$WORK/bin/E555_reflow" "$SEED_FILE" "$FILLS" "$R/reflowed.csv" \
        --clue_center --no_twins --ties 1 --max_empty $(( 256 - SOLID_KEEP )) \
        --time_limit auto --wall_time $(( POST_MIN * 60 / 2 )) \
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

    # 5. keep the round's files and full logs, gzipped, beside the two files
    rm -f "$R/kept.csv"
    # rm -f "$FILLS"                               # drop the fills to save disk
    gzip -r "$R"
    mv "$R" "$OUT/round$(printf %02d "$ROUND")"
done

touch "$OUT/best_dived.csv" "$OUT/best_solid.csv"
echo "done after $ROUND round(s): $(wc -l < "$OUT/best_dived.csv") boards in best_dived.csv," \
     "$(wc -l < "$OUT/best_solid.csv") in best_solid.csv; $(du -sh "$OUT" | cut -f1) in $OUT"
