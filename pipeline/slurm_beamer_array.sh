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
#   1. beamer: random borders with one frame colour used up, rows 0..STOP_ROW, the
#      first and last SIDEBURNS columns completed, the centre filled without breaks
#      (--solid SOLID_DIVES), on the boards that look most fillable only
#      (KEEP_FILLABLE); writes the fills with >= SOLID_MIN pieces;
#   2. short reflow: RAISE_TIME s on each fill one piece short of RICH_FROM; the
#      few it raises join the rich fills;
#   3. diver: dives and polishes every fill (5x harder for those with >= RICH_FROM
#      pieces), then a local search on those with >= WALK_FROM edges;
#   4. reflow: the fills with >= REFLOW_FROM pieces, and the boards step 3 kept;
#   5. diver again: the heavy dive and the local search on what step 4 kept.
# Steps 2-5 process every fill (about 75 min per hour of beam); only the job end
# stops them. The chain database (~8 GB, ~1 min) is rebuilt in memory each round;
# round files stay in node-local scratch.
#
# To stop early and keep the round in progress (scancel loses it):
#   touch slurm_<job>/STOP              every task
#   touch slurm_<job>/task<NN>/STOP     one task
# The beam ends within 10 s and keeps every fill written so far; only the border in
# progress (a few minutes at most) is dropped. Steps 2-5 run, and the task ends.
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
ROUND_MIN=120       # beam time of a round; steps 2-5 then take all its fills
TIME_LIMIT=auto     # beamer --time_limit per configuration: seconds, or auto (10 x the median)
SIDEBURNS=3         # --sideburns K: columns 0..K-1 and 16-K..15 completed to row 15
STOP_ROW=10         # beam rows 0..STOP_ROW
KEEP_FILLABLE=50,30 # beamer --keep_fillable B,T: % of the stop-row boards, then of the tickets, kept; 100 = no filter
SOLID_DIVES=500     # beamer --solid M, dives per board
SOLID_MIN=246       # fills written: pieces with no break
RICH_FROM=247       # fills given the heavy dive: pieces
RAISE_TIME=0.2      # short reflow of the fills one piece short of that: seconds a board (0 = off)
WALK_FROM=461       # dived boards given the local search: edges
SCORE_KEEP=463      # complete boards kept: edges after the local search
REFLOW_FROM=247     # fills reflowed: pieces
SOLID_KEEP=248      # boards with no break kept: pieces after the reflow
MODULES=            # e.g. "gcc/12 python/3.11", loaded with `module load` first
# To try: add `--BL 3 --BR 2` to the beamer call in step 1. Pinning corner 3 at the
# bottom left and corner 2 at the bottom right gave 14.2 boards >= 464 per 100 border
# configurations, against 10.4 with random corners (32,400 configurations). These also
# take longer, so the gain per hour is smaller and not settled yet.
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
left() { local t=$(( END - $(date +%s) - $1 )); echo $(( t < 60 ? 60 : t )); }  # seconds to END minus a reserve
R=$WORK/round                                       # this round's files

ROUND=0
while :; do
    if stop_asked; then echo "STOP file found"; break; fi
    # the beam gets 2/5 of the time left (at most ROUND_MIN): steps 2-5 need
    # about 5/4 of the beam time, so the last round still ends before END
    BEAM_SEC=$(( (END - $(date +%s)) * 2 / 5 ))
    if [ "$BEAM_SEC" -gt $(( ROUND_MIN * 60 )) ]; then BEAM_SEC=$(( ROUND_MIN * 60 )); fi
    if [ "$BEAM_SEC" -lt 600 ]; then break; fi      # no beam shorter than 10 minutes
    ROUND=$(( ROUND + 1 ))
    SEED=$(( RUN * 100000000 + TASK * 10000 + ROUND ))     # unique below 10,000 tasks and rounds
    if [ ! -x "$WORK/bin/E555_reflow" ]; then
        mkdir -p "$WORK"; cp -r "$REPO/Makefile" "$REPO/src" "$WORK"
        make -C "$WORK" beamer diver reflow ARCH=native > "$WORK/make.log" 2>&1 \
            || { cat "$WORK/make.log"; exit 1; }
    fi
    rm -rf "$R"; mkdir -p "$R"

    # 1. beam: fills of the open centre with SOLID_MIN+ pieces and no break; a STOP
    #    file sends it SIGTERM, which ends it like --wall_time (fills written)
    "$WORK/bin/E555_beamer" "$SEED_FILE" --random_edges --exhaust_border_color --samples 0 \
        --stop_row "$STOP_ROW" --sideburns "$SIDEBURNS" --keep_fillable "$KEEP_FILLABLE" \
        --solid "$SOLID_DIVES" --solid_min "$SOLID_MIN" \
        --time_limit "$TIME_LIMIT" --wall_time "$BEAM_SEC" --threads "$THREADS" --rng_seed "$SEED" \
        --prefix "j${RUN}t${TASK}r$ROUND" --out_dir "$R/beam" > "$R/beamer.log" 2>&1 &
    PID=$! B0=$(date +%s)
    while kill -0 "$PID" 2>/dev/null; do
        if stop_asked; then kill -TERM "$PID" 2>/dev/null || true; break; fi   # once: a second kills
        sleep 10
    done
    wait "$PID" || { tail -n 30 "$R/beamer.log"; exit 1; }
    PID= BEAM_SEC=$(( $(date +%s) - B0 ))
    P0=$(date +%s)
    FILLS=$R/beam/beam_completions_random_$STOP_ROW.csv

    # 2. short reflow of the fills one piece short of RICH_FROM (field 2 = pieces; the
    #    reflow writes edges there, so the raised boards are counted again)
    : > "$R/raised.csv"
    if [ "$RAISE_TIME" != 0 ]; then
        awk -F, -v k="$RICH_FROM" '$2 + 0 == k - 1' "$FILLS" > "$R/short.csv"
        "$WORK/bin/E555_reflow" "$SEED_FILE" "$R/short.csv" "$R/raised_edges.csv" \
            --clue_center --no_twins --ties 1 --max_empty $(( 256 - RICH_FROM )) \
            --time_limit "$RAISE_TIME" --wall_time $(( $(left 0) / 3 )) \
            --threads "$THREADS" --rng_seed "$SEED" --print_cmd > "$R/raise.log" 2>&1 \
            || { tail -n 30 "$R/raise.log"; exit 1; }
        sed -i '/^\[board\]/d' "$R/raise.log"              # one line per fill: too long to keep
        awk -F, -v OFS=, '{ n = 0; for (i = NF - 511; i <= NF - 256; i++) n += ($i + 0 != 999); $2 = n; print }' \
            "$R/raised_edges.csv" > "$R/raised.csv"
    fi

    # 3. dive and polish every fill (the beamer's --solid --end_dive chain), the
    #    RICH_FROM+ and the raised ones first and 5x harder, then a local search on
    #    the WALK_FROM+; keep SCORE_KEEP+ edges. The wall times only guard the job
    #    end (a few minutes kept for the steps after)
    awk -F, -v k="$RICH_FROM" '$2 + 0 >= k' "$FILLS" "$R/raised.csv" > "$R/rich.csv"
    awk -F, -v k="$RICH_FROM" '$2 + 0 < k' "$FILLS" > "$R/plain.csv"
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/rich.csv" "$R/dived_rich.csv" \
        --solid 2000 --end_dive 10000 --end_polish 50000 --polish_top 8 --emit_score "$WALK_FROM" \
        --threads "$THREADS" --print_cmd --wall_time "$(left 300)" > "$R/dive_rich.log" 2>&1 \
        || { tail -n 30 "$R/dive_rich.log"; exit 1; }
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/plain.csv" "$R/dived.csv" \
        --solid 500 --end_dive 2000 --end_polish 10000 --polish_top 8 --emit_score "$WALK_FROM" \
        --threads "$THREADS" --print_cmd --wall_time "$(left 300)" > "$R/dive.log" 2>&1 \
        || { tail -n 30 "$R/dive.log"; exit 1; }
    cat "$R/dived_rich.csv" >> "$R/dived.csv"
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/dived.csv" "$R/walked.csv" \
        --local_search all --end_polish 20000 --emit_score "$SCORE_KEEP" \
        --threads "$THREADS" --print_cmd --wall_time "$(left 120)" > "$R/walk.log" 2>&1 \
        || { tail -n 30 "$R/walk.log"; exit 1; }

    # 4. reflow the fills with >= REFLOW_FROM pieces, the raised ones too, and the
    #    boards kept in step 3; keep SOLID_KEEP+ pieces
    awk -F, -v k="$REFLOW_FROM" '$2 + 0 >= k' "$FILLS" "$R/raised.csv" > "$R/near.csv"
    cat "$R/walked.csv" >> "$R/near.csv"
    "$WORK/bin/E555_reflow" "$SEED_FILE" "$R/near.csv" "$R/reflowed.csv" \
        --clue_center --no_twins --ties 1 --max_empty $(( 256 - SOLID_KEEP )) \
        --time_limit 2 --wall_time "$(left 0)" \
        --threads "$THREADS" --rng_seed "$SEED" --print_cmd > "$R/reflow.log" 2>&1 \
        || { tail -n 30 "$R/reflow.log"; exit 1; }

    # 5. dive and walk the boards step 4 kept, as step 3 does the rich fills; keep
    #    SCORE_KEEP+ edges, without the boards step 3 has already found
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/reflowed.csv" "$R/dived_solid.csv" \
        --solid 2000 --end_dive 10000 --end_polish 50000 --polish_top 8 --emit_score "$WALK_FROM" \
        --threads "$THREADS" --print_cmd --wall_time "$(left 0)" > "$R/dive_solid.log" 2>&1 \
        || { tail -n 30 "$R/dive_solid.log"; exit 1; }
    "$WORK/bin/E555_diver" "$SEED_FILE" "$R/dived_solid.csv" "$R/walked_solid.csv" \
        --local_search all --end_polish 20000 --emit_score "$SCORE_KEEP" \
        --threads "$THREADS" --print_cmd --wall_time "$(left 0)" > "$R/walk_solid.log" 2>&1 \
        || { tail -n 30 "$R/walk_solid.log"; exit 1; }
    awk -F, '{ k = $0; sub(/^[^,]*,[^,]*,/, "", k) } !(k in seen) { seen[k]; if (FILENAME != ARGV[1]) print }' \
        "$R/walked.csv" "$R/walked_solid.csv" > "$R/walked_new.csv"

    # 6. append what was kept to the task's two files
    cat "$R/walked.csv" "$R/walked_new.csv" >> "$OUT/best_dived.csv"
    cat "$R/reflowed.csv" >> "$OUT/best_solid.csv"
    for STEP in beamer raise dive_rich dive walk reflow dive_solid walk_solid; do
        if [ -e "$R/$STEP.log" ]; then grep '^\[cmd\]\|^\[sum\]' "$R/$STEP.log" >> "$OUT/log.txt" || true; fi
    done
    echo "round $ROUND ($BEAM_SEC s of beam, $(( $(date +%s) - P0 )) s of steps 2-5, ended" \
         "$(date '+%F %T')): $(wc -l < "$FILLS") fills ($(wc -l < "$R/rich.csv") rich, $(wc -l < "$R/raised.csv") of them raised)," \
         "$(cat "$R/walked.csv" "$R/walked_new.csv" | wc -l) boards >= $SCORE_KEEP ($(wc -l < "$R/walked_new.csv") from step 5)," \
         "$(wc -l < "$R/reflowed.csv") solid >= $SOLID_KEEP"

    # 7. keep the round's logs, gzipped
    RD=$OUT/round$(printf %02d "$ROUND")
    mkdir -p "$RD"
    gzip "$R"/*.log
    mv "$R"/*.log.gz "$RD/"
done

touch "$OUT/best_dived.csv" "$OUT/best_solid.csv"
echo "done after $ROUND round(s): $(wc -l < "$OUT/best_dived.csv") boards in best_dived.csv," \
     "$(wc -l < "$OUT/best_solid.csv") in best_solid.csv; $(du -sh "$OUT" | cut -f1) in $OUT"
