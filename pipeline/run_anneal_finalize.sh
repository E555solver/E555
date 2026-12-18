#!/bin/bash
# run_anneal_finalize.sh -- hunt for rare high boards: annealed bottom rows, the
# finalizer to row STOP from each of a frame's four sides, a cheap screen of every
# board, the expensive finish for the best few.
# Repeat for ITERATIONS iterations or until TOTAL_TIME is spent. No chain database.
#
# PROBABLY A DEAD END: barely annealed frames finish just as well, and
# run_cycles.sh, the same screen-then-finish idea on the chain database's beam,
# did better on 4 cores (pipeline/README.md, this runner's section). For record
# hunting use run_cycles.sh; this one only helps where the database won't fit.
#
#   bash pipeline/run_anneal_finalize.sh
#   bash pipeline/run_anneal_finalize.sh TOTAL_TIME=2d RUN_DIR=af_run
#   bash pipeline/run_anneal_finalize.sh FRAMES=16 PER_TURN=400 FINISH_PCT=5
#
# One iteration:
#   A  E555_edge_annealer.py --double_decker ALL anneals FRAMES frames. Each
#      witness board holds the frame plus the second ring, every edge matched;
#      turned 0, 90, 180 and 270 degrees, each of its four two-row sides is rows
#      0-1 once.
#   F  E555_finalizer on all 4 x FRAMES turns: rows 0-1 locked, every edge above
#      freed (--free_edges), COLUMNS left columns sampled per turn, each searched
#      COLUMN_TIME s: a beam WIDTH wide to row BACKTRACK, then every one of its
#      boards a root of the exhaustive search to row STOP; at most PER_TURN boards
#      per turn. Most of a turn is the reduced database's build, so many boards
#      per turn cost little.
#   S  E555_diver screens every row-STOP board with SCREEN_DIVES dives.
#   D  The best FINISH_PCT % by screen score are finished: DIVES dives and
#      DIVE_POLISH polish rounds fill rows STOP+1..15. The searched rows stay.
#   Every finished board joins best.csv (BEST_KEEP best, repeats dropped); one
#   above RECORD is announced.
#
# Why this shape (what held more of the frame, the screen, the finish budget):
# the measurements are in pipeline/README.md. A new iteration starts only when
# the time left covers the last one.
#
# Ids: <witness id>_t<degrees>_<n>: the witness turned that many degrees
# clockwise before the finalizer grew it, the turn's n-th row-STOP board.
#
# What RUN_DIR holds afterwards:
#   best.csv            the BEST_KEEP best finished boards
#   finished.csv.gz     every finished board (KEEP_ALL=1); zcat it for the tools
#   witnesses.csv       every witness grown, as annealed
#   run.log             one line per iteration
#   logs/               each iteration's tool logs, gzipped (KEEP_LOGS=1)
# A rerun with the same RUN_DIR carries on with its iteration count and files.
# Ctrl-C is safe: the running tool stops cleanly and the run ends.
# NEEDS a few GB of RAM for the finalizer's reduced database, bash 4.4+.
set -uo pipefail        # not -e: an iteration that fails must not kill the run

# ---- settings: edit here, or pass NAME=value on the command line ------------
REPO=$(cd "$(dirname "$0")/.." && pwd)  # E555 checkout. Set this if you copied
                                        # this script somewhere else.
SEED=data/seed_Edge5.txt                # relative to REPO
RUN_DIR=anneal_finalize_out             # relative to where you START it
THREADS=$(nproc)
ITERATIONS=0            # iterations to run; 0 = until TOTAL_TIME
TOTAL_TIME=1h           # the whole loop: seconds, or 90m, 4h, 2d
RNG_SEED=0              # 0 = a fresh seed every iteration; S = S, S+1, ...

# A. frames (E555_edge_annealer.py --double_decker ALL)
FRAMES=                 # frames annealed per iteration, each giving 4 turns; empty = half the
                        # threads, at least 4 (the annealer runs one frame per thread)
ANNEAL_STEPS=40000      # steps per frame: half classic, then the double decker

# F. growth (E555_finalizer --free_edges)
WIDTH=20000             # --beam_width
BACKTRACK=5             # --backtrack_row: exhaustive from this row to STOP, every board a root
STOP=11                 # --stop_row
COLUMNS=24              # --top_columns: left columns sampled per turn
COLUMN_TIME=2           # --time_limit: seconds per column
PER_TURN=200            # --max_per_line: row-STOP boards per turn at most
CLUE_ORIENT=0           # --clue_orient: the centre clue's frames, searched in turn (0..3);
                        # a turn that fills PER_TURN in the first never reaches the next

# S. screen (E555_diver)
SCREEN_DIVES=2000       # --end_dive per row-STOP board, no polish

# D. finish (E555_diver)
FINISH_PCT=10           # the best FINISH_PCT % by screen score are finished
DIVES=100000            # --end_dive   } per board
DIVE_POLISH=200000      # --end_polish }

# results
RECORD=465              # a board above this is announced
BEST_KEEP=500           # boards in best.csv
KEEP_ALL=1              # 1 = append every finished board to RUN_DIR/finished.csv.gz
KEEP_LOGS=1             # 1 = keep each iteration's logs, gzipped, in RUN_DIR/logs
# -----------------------------------------------------------------------------
for arg in "$@"; do
    case "$arg" in
        [A-Za-z_]*=*) [[ -v ${arg%%=*} ]] ||
                          { echo "unknown setting ${arg%%=*}: the settings are at the top of $0" >&2; exit 1; }
                      declare "$arg" ;;
        *) echo "expected NAME=value, got: $arg" >&2; exit 1 ;;
    esac
done

die() { echo "$*" >&2; exit 1; }
[ "${BASH_VERSINFO[0]}" -gt 4 ] || { [ "${BASH_VERSINFO[0]}" -eq 4 ] && [ "${BASH_VERSINFO[1]}" -ge 4 ]; } ||
    die "bash 4.4 or newer is needed (empty arrays under set -u)"
# secs NAME -- the setting NAME in seconds: a whole number, optionally with s, m, h or d
secs() {
    [[ ${!1} =~ ^([0-9]+)([smhd]?)$ ]] || die "$1 must be seconds, or a whole number with s, m, h or d: ${!1}"
    case "${BASH_REMATCH[2]}" in
        d) echo $(( BASH_REMATCH[1] * 86400 )) ;;
        h) echo $(( BASH_REMATCH[1] * 3600 )) ;;
        m) echo $(( BASH_REMATCH[1] * 60 )) ;;
        *) echo "${BASH_REMATCH[1]}" ;;
    esac
}
TOTAL_S=$(secs TOTAL_TIME) || exit 1
[[ $THREADS =~ ^[0-9]+$ ]] || die "THREADS must be a whole number (got: $THREADS)"
: "${FRAMES:=$(( THREADS / 2 > 4 ? THREADS / 2 : 4 ))}"
for v in THREADS ITERATIONS RNG_SEED FRAMES ANNEAL_STEPS WIDTH BACKTRACK STOP COLUMNS COLUMN_TIME PER_TURN \
         SCREEN_DIVES FINISH_PCT DIVES DIVE_POLISH RECORD BEST_KEEP KEEP_ALL KEEP_LOGS; do
    [[ ${!v} =~ ^[0-9]+$ ]] || die "$v must be a whole number (got: ${!v})"
done
for v in THREADS FRAMES ANNEAL_STEPS WIDTH COLUMNS COLUMN_TIME PER_TURN SCREEN_DIVES FINISH_PCT DIVES \
         BEST_KEEP; do
    [ "${!v}" -ge 1 ] || die "$v must be at least 1"
done
[ "$FINISH_PCT" -le 100 ] || die "FINISH_PCT must be at most 100"
[ "$BACKTRACK" -ge 2 ] && [ "$BACKTRACK" -lt "$STOP" ] && [ "$STOP" -le 13 ] ||
    die "need 2 <= BACKTRACK < STOP <= 13 (got $BACKTRACK, $STOP)"
[[ $CLUE_ORIENT =~ ^[0-3](,[0-3])*$ ]] || die "CLUE_ORIENT must list frames 0..3, e.g. 0 or 0,3 (got: $CLUE_ORIENT)"
for v in KEEP_ALL KEEP_LOGS; do [ "${!v}" -le 1 ] || die "$v must be 0 or 1"; done

case "$RUN_DIR" in /*) ;; *) RUN_DIR="$PWD/$RUN_DIR" ;; esac
cd "$REPO" || die "REPO=$REPO does not exist"
[ -d bin ] && [ -d tools ] || die "REPO=$REPO is not an E555 checkout -- set REPO at the top"
make -s finalizer diver > /dev/null || die "the build failed: run make in $REPO (make ARCH=generic in a container)"
[ -f "$SEED" ] || die "seed file not found: $SEED"
SEED=$(readlink -f -- "$SEED")
mkdir -p "$RUN_DIR/logs" || die "cannot create RUN_DIR=$RUN_DIR"

BEST=$RUN_DIR/best.csv
LOG=$RUN_DIR/run.log
ALL_GZ=$RUN_DIR/finished.csv.gz
touch "$BEST" "$LOG" "$RUN_DIR/witnesses.csv"
# The iteration count goes on from the last run in this RUN_DIR.
ITER=$(sed -n 's/^iteration \([0-9][0-9]*\) .*/\1/p' "$LOG" | tail -1)
ITER=${ITER:-0}
rm -rf "$RUN_DIR"/iter_*        # an iteration a previous run was killed in

hms()   { local s=$1; if [ "$s" -ge 3600 ]; then printf '%dh%02dm' $((s/3600)) $((s%3600/60))
          elif [ "$s" -ge 60 ]; then printf '%dm%02ds' $((s/60)) $((s%60)); else printf '%ds' "$s"; fi; }
# data FILE -- FILE's board lines, comments and blank lines dropped
data()  { [ -s "$1" ] && sed -E '/^[[:space:]]*([#%]|$)/d' "$1"; }
count() { local n; n=$(data "$1" | wc -l); echo "${n:-0}"; }
# scores FILE -- FILE's score column (field 2), one per line
scores() { data "$1" | cut -d, -f2 | tr -d ' \t\r'; }
# best FILE -- the best score in FILE; - for none
best()  { local v; v=$(scores "$1" | sort -n | tail -1); echo "${v:--}"; }
# mean FILE -- the mean score in FILE, one decimal; - for none
mean()  { local v; v=$(scores "$1" | awk '{ s += $1; n++ } END { if (n) printf "%.1f", s / n }'); echo "${v:--}"; }
# tally FILE -- "462:1 461:4 460:20": the counts of FILE's three best scores
tally() { scores "$1" | sort -nr | uniq -c | head -3 | awk '{ printf "%s%s:%s", (NR > 1 ? " " : ""), $2, $1 }'; }
# by_score FILE -- FILE's boards, best screen or dive score first (stable)
by_score() { data "$1" | sort -t, -k2,2nr -s; }
# merge OUT FILE... -- rebuild OUT from itself and the FILEs that hold boards,
# best first, one row per distinct board, at most BEST_KEEP
merge() {
    local out=$1 f in=(); shift
    for f in "$out" "$@"; do [ "$(count "$f")" -eq 0 ] || in+=("$f"); done
    [ "${#in[@]}" -gt 0 ] || return 0
    python3 tools/E555_rank.py "${in[@]}" --seed_file "$SEED" --sort score --unique --top "$BEST_KEEP" \
        --quiet --out "$out.tmp" > /dev/null 2> "$RUN_DIR/rank.log" && mv "$out.tmp" "$out" ||
        echo "[warn] $(basename "$out") not rebuilt: $(tail -1 "$RUN_DIR/rank.log")"
}

STOP_RUN=0
trap 'STOP_RUN=1' INT TERM
DEADLINE=$(( SECONDS + TOTAL_S ))
left() { echo $(( DEADLINE - SECONDS )); }
# budget -- seconds a tool may run: what is left, less a margin to wrap up
budget() { local l; l=$(left); echo $(( l > 120 ? l - 60 : 60 )); }

# run_tool SECS CMD... -- run CMD and return its status; SECS > 0 sends it
# SIGTERM after SECS seconds. CMD runs in the background and is waited for, so
# a Ctrl-C reaches it once (the C tools stop cleanly on a first signal) and
# the trap above ends the run.
run_tool() {
    local secs=$1 pid wd= rc; shift
    "$@" &
    pid=$!
    if [ "$secs" -gt 0 ]; then
        ( end=$(( SECONDS + secs ))
          while [ "$SECONDS" -lt "$end" ] && kill -0 "$pid" 2>/dev/null; do sleep 1; done
          kill -TERM "$pid" 2>/dev/null ) &
        wd=$!
    fi
    while :; do
        wait "$pid"; rc=$?
        kill -0 "$pid" 2>/dev/null || break       # gone: rc is its status
    done
    [ -z "$wd" ] || kill "$wd" 2>/dev/null
    return "$rc"
}

ANNEAL=(--double_decker ALL --restarts "$FRAMES" --steps "$ANNEAL_STEPS" --threads "$THREADS")
FIN=(--finalize_from 1 --free_edges --stop_row "$STOP" --clue_center --clue_orient "$CLUE_ORIENT"
     --beam_width "$WIDTH" --backtrack_row "$BACKTRACK" --backtrack_row_factor 0 --no_fanout_sort
     --top_columns "$COLUMNS" --time_limit "$COLUMN_TIME" --max_per_line "$PER_TURN"
     --threads "$THREADS" --print_cmd)
SCREEN=(--end_dive "$SCREEN_DIVES" --emit_score 0 --threads "$THREADS" --print_cmd)
FINISH=(--end_dive "$DIVES" --end_polish "$DIVE_POLISH" --emit_score 0 --threads "$THREADS" --print_cmd)

LIMIT="$(hms "$TOTAL_S")"; [ "$ITERATIONS" = 0 ] || LIMIT="$ITERATIONS iterations or $LIMIT"
echo "[af] $RUN_DIR: $THREADS threads, $LIMIT"
echo "[af] A: $FRAMES double-decker frames x $ANNEAL_STEPS steps an iteration, each turned four ways"
echo "[af] F: rows 0-1 locked, every edge above free; $COLUMNS columns x $COLUMN_TIME s per turn, width $WIDTH," \
     "exhaustive from row $BACKTRACK to $STOP, at most $PER_TURN boards per turn, centre clue frames $CLUE_ORIENT"
echo "[af] S: $SCREEN_DIVES screening dives per board; D: the best $FINISH_PCT % finished ($DIVES + $DIVE_POLISH)"
[ "$ITER" -eq 0 ] || echo "[af] going on from iteration $ITER: best.csv best $(best "$BEST")"
echo "[af] $(date '+%F %T') start, $LIMIT" >> "$LOG"

DONE=0; FAILS=0; LAST=120     # LAST: the last iteration's length in seconds
while [ "$STOP_RUN" = 0 ] && [ "$(left)" -ge "$LAST" ] &&
      { [ "$ITERATIONS" = 0 ] || [ "$DONE" -lt "$ITERATIONS" ]; }; do
    ITER=$(( ITER + 1 )); T_IT=$SECONDS
    D=$RUN_DIR/iter_$ITER
    rm -rf "$D"; mkdir -p "$D"
    if [ "$RNG_SEED" = 0 ]; then RS=$(( ((RANDOM << 15) | RANDOM) + 1 ))
    else RS=$(( RNG_SEED + ITER - 1 )); fi
    TAG="iteration $ITER seed $RS"
    keep_logs() {   # keep_logs PREFIX -- gzip this iteration's logs into RUN_DIR/logs
        local f
        [ "$KEEP_LOGS" = 1 ] || return 0
        for f in "$D"/*.log; do [ -s "$f" ] && gzip -c "$f" > "$RUN_DIR/logs/iter_${ITER}_$1$(basename "$f").gz"; done
    }
    fail() {        # fail WHY -- end this iteration
        FAILS=$(( FAILS + 1 ))
        echo "[af] $TAG: $1"
        echo "iteration $ITER seed $RS failed: $1" >> "$LOG"
        keep_logs FAILED_
        rm -rf "$D"
    }

    # -- A: anneal the frames, turn each witness four ways
    T0=$SECONDS
    run_tool 0 python3 src/A_border/E555_edge_annealer.py "$SEED" --out "$D/borders.csv" \
        --decker_out "$D/witnesses.csv" "${ANNEAL[@]}" --rng_seed "$RS" > "$D/anneal.log" 2>&1
    RC=$?
    [ "$STOP_RUN" = 0 ] || { rm -rf "$D"; break; }
    NW=$(count "$D/witnesses.csv")
    if [ "$RC" != 0 ] || [ "$NW" -eq 0 ]; then
        fail "the annealer wrote no witness (exit $RC)"
        [ "$FAILS" -lt 3 ] || { echo "[af] three iterations failed in a row: stopping"; break; }
        continue
    fi
    data "$D/witnesses.csv" >> "$RUN_DIR/witnesses.csv"
    : > "$D/fin_in.csv"; : > "$D/lines.txt"
    while IFS= read -r row; do
        echo "$row" > "$D/w.csv"
        w=$(echo "$row" | cut -d, -f1 | tr -d ' \t\r')
        for t in 0 1 2 3; do
            python3 tools/E555_rotate.py "$D/w.csv" "$t" --out "$D/turn.csv" --seed_file "$SEED" >> "$D/rotate.log" 2>&1 &&
                data "$D/turn.csv" >> "$D/fin_in.csv" && echo "${w}_t$(( t * 90 ))" >> "$D/lines.txt"
        done
    done < <(data "$D/witnesses.csv")
    NL=$(count "$D/fin_in.csv")
    [ "$NL" -gt 0 ] || { fail "turning the witnesses failed (rotate.log)"; continue; }
    TA=$(( SECONDS - T0 ))

    # -- F: grow every turn to row STOP. stop.csv: the boards, named
    #    <witness>_t<degrees>_<n>; the finalizer's id p<line>... gives the input line
    T0=$SECONDS
    run_tool "$(budget)" bin/E555_finalizer "$SEED" "$D/fin_in.csv" "${FIN[@]}" --wall_time "$(budget)" \
        --rng_seed "$RS" --out_dir "$D/fin" > "$D/finalize.log" 2>&1
    : > "$D/stop.csv"
    if [ -s "$D/fin/outputs.txt" ]; then
        while read -r f; do
            case "$f" in *.csv) ;; *) continue ;; esac
            data "$f" | awk -F, -v OFS=, 'NR == FNR { name[NR - 1] = $0; next }
                { id = $1; gsub(/[[:space:]]/, "", id); line = id; sub(/^p/, "", line); sub(/[^0-9].*/, "", line)
                  $1 = name[line] "_" (++n[line]); print }' "$D/lines.txt" - >> "$D/stop.csv"
        done < "$D/fin/outputs.txt"
    fi
    rm -rf "$D/fin"
    NS=$(count "$D/stop.csv")
    TF=$(( SECONDS - T0 ))
    [ "$STOP_RUN" = 0 ] || { rm -rf "$D"; break; }
    [ "$NS" -gt 0 ] || { fail "no turn reached row $STOP (finalize.log)"; continue; }

    # -- S: screen every board; D: finish the best FINISH_PCT %
    T0=$SECONDS
    run_tool "$(budget)" bin/E555_diver "$SEED" "$D/stop.csv" "$D/screened.csv" "${SCREEN[@]}" --rng_seed "$RS" \
        > "$D/screen.log" 2>&1
    rm -f "$D/screened.csv.outputs.txt"
    [ "$STOP_RUN" = 0 ] || { rm -rf "$D"; break; }
    NSC=$(count "$D/screened.csv")
    [ "$NSC" -gt 0 ] || { fail "the screen wrote nothing (screen.log)"; continue; }
    NK=$(( (NSC * FINISH_PCT + 99) / 100 ))
    by_score "$D/screened.csv" | head -n "$NK" | cut -d, -f1 | tr -d ' \t\r' > "$D/finish.ids"
    # the screened boards are dived ones: finish the row-STOP boards they came from
    awk -F, 'NR == FNR { want[$1]; next } { k = $1; gsub(/[[:space:]]/, "", k) } (k in want)' \
        "$D/finish.ids" "$D/stop.csv" > "$D/finish_in.csv"
    TS=$(( SECONDS - T0 )); T0=$SECONDS
    run_tool "$(budget)" bin/E555_diver "$SEED" "$D/finish_in.csv" "$D/finished.csv" "${FINISH[@]}" --rng_seed "$RS" \
        > "$D/finish.log" 2>&1
    rm -f "$D/finished.csv.outputs.txt"
    NF=$(count "$D/finished.csv")
    TD=$(( SECONDS - T0 ))
    [ "$STOP_RUN" = 0 ] || { merge "$BEST" "$D/finished.csv"; rm -rf "$D"; break; }
    [ "$NF" -gt 0 ] || { fail "the finish wrote nothing (finish.log)"; continue; }

    # -- results
    [ "$KEEP_ALL" = 0 ] || data "$D/finished.csv" | gzip -c >> "$ALL_GZ"
    merge "$BEST" "$D/finished.csv"
    IB=$(best "$D/finished.csv")
    [ "$IB" = - ] || [ "$IB" -le "$RECORD" ] ||
        echo "[af] *** $TAG: a board scores $IB, above RECORD=$RECORD ($BEST) ***"
    FAILS=0; DONE=$(( DONE + 1 )); LAST=$(( SECONDS - T_IT ))
    echo "[af] $TAG | A ${TA}s F ${TF}s S ${TS}s D ${TD}s | $NL turns, $NS row-$STOP boards, $NF finished:" \
         "mean $(mean "$D/finished.csv"), best $(tally "$D/finished.csv") | best.csv $(best "$BEST") |" \
         "$(hms $(( $(left) > 0 ? $(left) : 0 ))) left"
    echo "iteration $ITER seed $RS turns=$NL stop=$NS finished=$NF mean=$(mean "$D/finished.csv")" \
         "best=$(tally "$D/finished.csv" | tr ' ' ,) time=$TA/$TF/$TS/$TD best_all=$(best "$BEST")" \
         "$(date '+%F %T')" >> "$LOG"
    keep_logs ""
    rm -rf "$D"
done

echo
[ "$STOP_RUN" = 1 ] && echo "[af] interrupted."
echo "[af] $DONE iteration(s); best.csv $(count "$BEST") board(s), best $(best "$BEST")"
echo "[af] $(date '+%F %T') end, $DONE iterations, best $(best "$BEST")" >> "$LOG"
if [ "$(count "$BEST")" -gt 0 ]; then
    echo "[af] the best boards ($BEST):"
    python3 tools/E555_rank.py "$BEST" --seed_file "$SEED" --sort score --top 5
fi
