#!/bin/bash
# run_anneal_finalize.sh -- anneal double-decker frames, grow each with the
# finalizer from every one of its four sides, finish every board with diver
# dives and polish the best. Repeat for ITERATIONS iterations or until
# TOTAL_TIME is spent.
#
#   bash pipeline/run_anneal_finalize.sh
#   bash pipeline/run_anneal_finalize.sh ITERATIONS=10 TOTAL_TIME=4h
#   bash pipeline/run_anneal_finalize.sh FRAMES=2 FIN_WIDTH=200000
#
# One iteration:
#   A  Only when the frame pool holds fewer than FRAMES witnesses: Stage A,
#      E555_edge_annealer.py --double_decker ALL, ANNEAL_RESTARTS restarts.
#      Each restart writes a border and a WITNESS board: the frame plus the
#      second ring (rows 0,1,14,15 and columns 0,1,14,15), every edge matched.
#   S  Then the KEEP best of them by Score_dd are dived by E555_diver
#      (SEL_DIVES, SEL_POLISH) and queued in the pool, best dive first (ties:
#      the higher Score_dd). The dive only orders: the witness itself is queued.
#   F  E555_finalizer on the FRAMES witnesses at the head of the pool, each
#      turned 0, 90, 180 and 270 degrees, so each of its two-tall sides is the
#      bottom once: rows 0..FIN_FROM locked, everything above freed (--free_top:
#      a locked top row 14 starves the search), a beam FIN_WIDTH wide to
#      FIN_BACKTRACK, then the exhaustive search over every root to FIN_STOP.
#      The centre clue is held in the frames CLUE_ORIENT. The reduced database
#      is rebuilt per turn, unsorted (NO_SORT): ~11 s instead of ~45 s.
#   D  E555_diver finishes every stop-row board: the top LIFT rows are lifted
#      first (the frame cells the finalizer placed above the stop row, and the
#      stop row itself), so the dives also choose those frame pieces, then
#      DIVES dives and DIVE_POLISH polish rounds.
#   P  The POLISH_TOP best boards of the iteration are re-dived POLISH_TIME
#      seconds each (E555_diver --reopen auto, never worse).
#   R  Every finished board joins best.csv (BEST_KEEP best, repeats dropped);
#      one above RECORD is announced.
#
# Ids: <witness id>_t<degrees>_<n>: the witness turned that many degrees
# clockwise before the finalizer grew it, its n-th stop-row board.
#
# What RUN_DIR holds afterwards:
#   best.csv            the BEST_KEEP best finished boards
#   finished.csv.gz     every finished board (KEEP_ALL=1); zcat it for the tools
#   stop.csv.gz         every stop-row board, unfinished (KEEP_ALL=1)
#   pool.csv            the witnesses queued for the next iterations
#   witnesses.csv       every witness grown, as annealed
#   borders.csv         every annealed border (Stage A rows)
#   run.log             one line per iteration
#   logs/               each iteration's tool logs, gzipped (KEEP_LOGS=1)
# A rerun with the same RUN_DIR carries on with its iteration count and files.
# Ctrl-C is safe: the running tool stops cleanly and the run ends.
# NEEDS a few GB of RAM for the finalizer's reduced database (no chain
# database file), bash 4.4+.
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
ANNEAL_RESTARTS=12      # borders (and witnesses) per iteration
ANNEAL_STEPS=40000      # steps per restart: half classic, then the double decker

# S. selection
KEEP=                   # the best KEEP by Score_dd are dived and queued in the frame pool,
                        # best dive first; empty = half the restarts
SEL_DIVES=20000         # E555_diver --end_dive   } per witness
SEL_POLISH=20000        #            --end_polish }
FRAMES=3                # witnesses grown per iteration, taken from the head of the pool;
                        # Stage A runs again only when the pool holds fewer

# F. growth (E555_finalizer)
FIN_FROM=1              # --finalize_from: rows 0..FIN_FROM locked
FIN_STOP=11             # --stop_row
FIN_WIDTH=100000        # --beam_width
FIN_BACKTRACK=5         # --backtrack_row: exhaustive from this row to FIN_STOP
FIN_FACTOR=0            # --backtrack_row_factor: 0 = every row-FIN_BACKTRACK board a root
FIN_TIME=60             # --time_limit: seconds per turn and clue orientation
CLUE_ORIENT=0,3         # --clue_orient: the centre clue's frames searched (0..3, or auto =
                        # all four); 0 and 3, the clue in column 7, give ~6x the boards
                        # per second of 1 and 2
NO_SORT=1               # 1 = --no_fanout_sort
FIN_EXTRA=              # more finalizer flags

# D. finish (E555_diver --holes top:LIFT)
LIFT=5                  # rows lifted from the top before the dives: the frame cells the
                        # finalizer placed above the stop row, and the stop row itself
DIVES=10000             # --end_dive   } per stop-row board
DIVE_POLISH=20000       # --end_polish }

# P. polish (E555_diver --reopen auto)
POLISH_TOP=4            # boards polished per iteration, the best first; 0 = none
POLISH_TIME=15          # seconds per board

# R. results
RECORD=465              # a board above this is announced
BEST_KEEP=200           # boards in best.csv
KEEP_ALL=1              # 1 = append every board to RUN_DIR/finished.csv.gz and stop.csv.gz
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
: "${KEEP:=$(( (ANNEAL_RESTARTS + 1) / 2 ))}"
TOTAL_S=$(secs TOTAL_TIME) || exit 1
for v in THREADS ITERATIONS RNG_SEED ANNEAL_RESTARTS ANNEAL_STEPS KEEP SEL_DIVES SEL_POLISH FRAMES FIN_FROM \
         FIN_STOP FIN_WIDTH FIN_BACKTRACK FIN_FACTOR FIN_TIME NO_SORT LIFT DIVES DIVE_POLISH POLISH_TOP POLISH_TIME \
         RECORD BEST_KEEP KEEP_ALL KEEP_LOGS; do
    [[ ${!v} =~ ^[0-9]+$ ]] || die "$v must be a whole number (got: ${!v})"
done
for v in THREADS ANNEAL_RESTARTS KEEP SEL_DIVES FRAMES FIN_WIDTH FIN_TIME DIVES BEST_KEEP; do
    [ "${!v}" -ge 1 ] || die "$v must be at least 1"
done
[ "$KEEP" -le "$ANNEAL_RESTARTS" ] || die "KEEP=$KEEP is more than ANNEAL_RESTARTS=$ANNEAL_RESTARTS"
[ "$FRAMES" -le "$KEEP" ] || die "FRAMES=$FRAMES is more than KEEP=$KEEP"
[ "$FIN_FROM" -le "$FIN_BACKTRACK" ] && [ "$FIN_BACKTRACK" -lt "$FIN_STOP" ] && [ "$FIN_STOP" -le 13 ] ||
    die "need FIN_FROM <= FIN_BACKTRACK < FIN_STOP <= 13 (got $FIN_FROM, $FIN_BACKTRACK, $FIN_STOP)"
for v in NO_SORT KEEP_ALL KEEP_LOGS; do [ "${!v}" -le 1 ] || die "$v must be 0 or 1"; done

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
STOP_GZ=$RUN_DIR/stop.csv.gz
POOL=$RUN_DIR/pool.csv
touch "$BEST" "$LOG" "$POOL" "$RUN_DIR/witnesses.csv" "$RUN_DIR/borders.csv"
# The iteration count goes on from the last run in this RUN_DIR.
ITER=$(sed -n 's/^iteration \([0-9][0-9]*\) .*/\1/p' "$LOG" | tail -1)
ITER=${ITER:-0}
rm -rf "$RUN_DIR"/iter_*        # an iteration a previous run was killed in

hms()   { local s=$1; if [ "$s" -ge 3600 ]; then printf '%dh%02dm' $((s/3600)) $((s%3600/60))
          elif [ "$s" -ge 60 ]; then printf '%dm%02ds' $((s/60)) $((s%60)); else printf '%ds' "$s"; fi; }
count() { if [ -s "$1" ]; then python3 tools/E555_rank.py "$1" --count; else echo 0; fi; }
# best FILE -- the best score in FILE; - for none
best()  { local v=; [ "$(count "$1")" -eq 0 ] ||
              v=$(python3 tools/E555_rank.py "$1" --seed_file "$SEED" --sort score --field score); echo "${v:--}"; }
# mean FILE -- the mean score of FILE's boards, one decimal; - for none
mean()  { local v=; [ "$(count "$1")" -eq 0 ] ||
              v=$(python3 tools/E555_rank.py "$1" --seed_file "$SEED" --csv 2>/dev/null |
                  awk -F, 'NR > 1 { s += $4; n++ } END { if (n) printf "%.1f", s / n }'); echo "${v:--}"; }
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
# pick IDS FILE -- the rows of board FILE whose ids are listed in IDS, in IDS's order
pick()  { awk -F, 'NR == FNR { want[$1] = NR; n = NR; next } /^[[:space:]]*[#%]/ { next }
                   { k = $1; gsub(/[[:space:]]/, "", k) } (k in want) { row[want[k]] = $0 }
                   END { for (i = 1; i <= n; i++) if (i in row) print row[i] }' "$1" "$2"; }
# data FILE -- FILE's board lines, comments and blank lines dropped
data()  { sed -E '/^[[:space:]]*([#%]|$)/d' "$1"; }

STOP=0
trap 'STOP=1' INT TERM
DEADLINE=$(( SECONDS + TOTAL_S ))
left() { echo $(( DEADLINE - SECONDS )); }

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

read -r -a FIN_MORE <<< "$FIN_EXTRA"
SORT_ARG=(); [ "$NO_SORT" = 0 ] || SORT_ARG=(--no_fanout_sort)
ANNEAL=(--double_decker ALL --restarts "$ANNEAL_RESTARTS" --steps "$ANNEAL_STEPS" --threads "$THREADS")
SELECT=(--end_dive "$SEL_DIVES" --end_polish "$SEL_POLISH" --emit_score 0 --threads "$THREADS" --print_cmd)
FIN=(--finalize_from "$FIN_FROM" --stop_row "$FIN_STOP" --free_top --clue_center --beam_width "$FIN_WIDTH"
     --backtrack_row "$FIN_BACKTRACK" --backtrack_row_factor "$FIN_FACTOR" --time_limit "$FIN_TIME"
     --clue_orient "$CLUE_ORIENT"
     "${SORT_ARG[@]}" --threads "$THREADS" --print_cmd "${FIN_MORE[@]}")
FINISH=(--holes "top:$LIFT" --end_dive "$DIVES" --end_polish "$DIVE_POLISH" --emit_score 0
        --threads "$THREADS" --print_cmd)
POLISH=(--reopen auto --copies 4 --end_dive 1000 --end_polish 10000 --rounds 1000000
        --emit_score 0 --threads "$THREADS" --print_cmd)

LIMIT="$(hms "$TOTAL_S")"; [ "$ITERATIONS" = 0 ] || LIMIT="$ITERATIONS iterations or $LIMIT"
echo "[af] $RUN_DIR: $THREADS threads, $LIMIT"
echo "[af] A+S: when the pool runs low, $ANNEAL_RESTARTS double-decker borders x $ANNEAL_STEPS steps; the best" \
     "$KEEP by Score_dd dived and queued; $FRAMES frame(s) an iteration"
echo "[af] F: each frame at 0/90/180/270 degrees, rows 0..$FIN_FROM locked, width $FIN_WIDTH, exhaustive from" \
     "row $FIN_BACKTRACK to $FIN_STOP, $FIN_TIME s per turn and orientation, centre clue in frames" \
     "$CLUE_ORIENT${FIN_EXTRA:+, $FIN_EXTRA}"
echo "[af] D: every board's top $LIFT rows lifted and dived ($DIVES + $DIVE_POLISH); P: the best $POLISH_TOP re-dived" \
     "$POLISH_TIME s each"
[ "$ITER" -eq 0 ] || echo "[af] going on from iteration $ITER: best.csv best $(best "$BEST")"
echo "[af] $(date '+%F %T') start, $LIMIT" >> "$LOG"

DONE=0; FAILS=0
while [ "$STOP" = 0 ] && [ "$(left)" -ge 60 ] && { [ "$ITERATIONS" = 0 ] || [ "$DONE" -lt "$ITERATIONS" ]; }; do
    ITER=$(( ITER + 1 ))
    D=$RUN_DIR/iter_$ITER
    rm -rf "$D"; mkdir -p "$D"
    if [ "$RNG_SEED" = 0 ]; then RS=$(( ((RANDOM << 15) | RANDOM) + 1 ))
    else RS=$(( RNG_SEED + ITER - 1 )); fi
    TAG="iteration $ITER seed $RS"
    fail() {    # fail WHY -- end this iteration
        FAILS=$(( FAILS + 1 ))
        echo "[af] $TAG: $1"
        echo "iteration $ITER seed $RS failed: $1" >> "$LOG"
        for f in "$D"/*.log; do [ -s "$f" ] && gzip -c "$f" > "$RUN_DIR/logs/iter_${ITER}_FAILED_$(basename "$f").gz"; done
        rm -rf "$D"
    }

    # -- A + S: refill the frame pool when it holds fewer than FRAMES witnesses:
    #    anneal, keep the KEEP best by Score_dd, dive them, queue them best dive
    #    first (the rank's sort is stable, so ties keep the Score_dd order)
    T0=$SECONDS; TA=0; SEL=
    if [ "$(count "$POOL")" -lt "$FRAMES" ]; then
        run_tool 0 python3 src/A_border/E555_edge_annealer.py "$SEED" --out "$D/borders.csv" \
            --decker_out "$D/witnesses_all.csv" "${ANNEAL[@]}" --rng_seed "$RS" > "$D/anneal.log" 2>&1
        RC=$?
        [ "$STOP" = 0 ] || { rm -rf "$D"; break; }
        if [ "$RC" != 0 ] || [ ! -s "$D/witnesses_all.csv" ]; then
            fail "the annealer wrote no witness (exit $RC)"
            [ "$FAILS" -lt 3 ] || { echo "[af] three iterations failed in a row: stopping"; break; }
            continue
        fi
        cat "$D/borders.csv" >> "$RUN_DIR/borders.csv"
        TA=$(( SECONDS - T0 )); T0=$SECONDS
        python3 tools/E555_sort_rotations.py "$D/borders.csv" --sort score_dd --top "$KEEP" \
            -o "$D/sorted.csv" >> "$D/anneal.log" 2>&1
        grep -o 'Board=[^ ]*' "$D/sorted.csv" | cut -d= -f2 > "$D/names.txt"
        pick "$D/names.txt" "$D/witnesses_all.csv" > "$D/witnesses.csv"
        [ "$(count "$D/witnesses.csv")" -gt 0 ] || { fail "no witness of the kept borders found"; continue; }
        run_tool 0 bin/E555_diver "$SEED" "$D/witnesses.csv" "$D/dived.csv" "${SELECT[@]}" --rng_seed "$RS" \
            > "$D/select.log" 2>&1
        rm -f "$D/dived.csv.outputs.txt"
        [ "$STOP" = 0 ] || { rm -rf "$D"; break; }
        [ "$(count "$D/dived.csv")" -gt 0 ] || { fail "the selection dives wrote nothing"; continue; }
        python3 tools/E555_rank.py "$D/dived.csv" --seed_file "$SEED" --sort score --quiet --out "$D/ranked.csv" > /dev/null
        data "$D/ranked.csv" | cut -d, -f1 | tr -d ' \t\r' > "$D/order.txt"
        pick "$D/order.txt" "$D/witnesses.csv" >> "$POOL"
        SEL="refill $(data "$D/ranked.csv" | cut -d, -f1,2 | tr -d ' ' | tr '\n' ' ')| "
    fi
    TS=$(( SECONDS - T0 ))
    # the FRAMES at the head of the pool, each turned four ways
    data "$POOL" | head -n "$FRAMES" > "$D/chosen.csv"
    data "$POOL" | tail -n +$(( FRAMES + 1 )) > "$D/pool.tmp"; mv "$D/pool.tmp" "$POOL"
    cat "$D/chosen.csv" >> "$RUN_DIR/witnesses.csv"
    : > "$D/fin_in.csv"; : > "$D/lines.txt"
    while IFS= read -r row; do
        echo "$row" > "$D/w.csv"
        w=$(echo "$row" | cut -d, -f1 | tr -d ' \t\r')
        for t in 0 1 2 3; do
            python3 tools/E555_rotate.py "$D/w.csv" "$t" --out "$D/turn.csv" --seed_file "$SEED" >> "$D/rotate.log" 2>&1 &&
                data "$D/turn.csv" >> "$D/fin_in.csv" && echo "${w}_t$(( t * 90 ))" >> "$D/lines.txt"
        done
    done < "$D/chosen.csv"
    NL=$(count "$D/fin_in.csv")
    [ "$NL" -gt 0 ] || { fail "turning the witnesses failed (rotate.log)"; continue; }

    # -- F: every turn of every chosen frame, one line each
    T0=$SECONDS
    run_tool $(( $(left) > 60 ? $(left) - 30 : 30 )) bin/E555_finalizer "$SEED" "$D/fin_in.csv" "${FIN[@]}" \
        --wall_time $(( $(left) > 90 ? $(left) - 60 : 30 )) --rng_seed "$RS" --out_dir "$D/fin" \
        > "$D/finalize.log" 2>&1
    # stop.csv: the stop-row boards, named <witness>_t<degrees>_<n>; the
    # finalizer's id p<line>... gives the input line, hence frame and turn
    : > "$D/stop.csv"
    if [ -s "$D/fin/outputs.txt" ]; then
        while read -r f; do
            case "$f" in *.csv) ;; *) continue ;; esac
            [ -s "$f" ] && data "$f" | awk -F, -v OFS=, 'NR == FNR { name[NR - 1] = $0; next }
                { id = $1; gsub(/[[:space:]]/, "", id); line = id; sub(/^p/, "", line); sub(/[^0-9].*/, "", line)
                  $1 = name[line] "_" (++n[line]); print }' "$D/lines.txt" - >> "$D/stop.csv"
        done < "$D/fin/outputs.txt"
    fi
    rm -rf "$D/fin"
    NS=$(count "$D/stop.csv")
    PER=$(cut -d, -f1 "$D/stop.csv" | sed 's/_[0-9]*$//' | sort | uniq -c | awk '{ printf " %s:%s", $2, $1 }')
    TF=$(( SECONDS - T0 ))
    [ "$STOP" = 0 ] || { rm -rf "$D"; break; }

    # -- D: extend and dive every stop-row board
    T0=$SECONDS; NF=0
    if [ "$NS" -gt 0 ]; then
        run_tool $(( $(left) > 60 ? $(left) - 30 : 30 )) bin/E555_diver "$SEED" "$D/stop.csv" "$D/finished.csv" \
            "${FINISH[@]}" --rng_seed "$RS" > "$D/finish.log" 2>&1
        rm -f "$D/finished.csv.outputs.txt"
        NF=$(count "$D/finished.csv")
    fi
    TD=$(( SECONDS - T0 ))

    # -- P: polish the best few, each on its own clock; never worse
    T0=$SECONDS; : > "$D/polished.csv"; NP=0
    if [ "$NF" -gt 0 ]; then
        python3 tools/E555_rank.py "$D/finished.csv" --seed_file "$SEED" --sort score --unique --quiet \
            --out "$D/ranked_f.csv" > /dev/null
        NP=$(( $(count "$D/ranked_f.csv") < POLISH_TOP ? $(count "$D/ranked_f.csv") : POLISH_TOP ))
        for (( i = 0; i < NP; i++ )); do
            rm -f "$D/one.csv"
            if [ "$STOP" = 0 ] && [ "$(left)" -gt $(( POLISH_TIME + 30 )) ]; then
                run_tool $(( POLISH_TIME + 60 )) bin/E555_diver "$SEED" "$D/ranked_f.csv" "$D/one.csv" \
                    --start_row "$i" --num_rows 1 "${POLISH[@]}" --wall_time "$POLISH_TIME" --rng_seed "$RS" \
                    >> "$D/polish.log" 2>&1
            fi
            if [ "$(count "$D/one.csv")" -gt 0 ]; then data "$D/one.csv" >> "$D/polished.csv"
            else data "$D/ranked_f.csv" | sed -n "$(( i + 1 ))p" >> "$D/polished.csv"; fi
        done
    fi
    TP=$(( SECONDS - T0 ))

    # -- R: best.csv
    [ "$KEEP_ALL" = 0 ] || [ "$NF" -eq 0 ] || data "$D/finished.csv" | gzip -c >> "$ALL_GZ"
    [ "$KEEP_ALL" = 0 ] || [ "$NS" -eq 0 ] || gzip -c "$D/stop.csv" >> "$STOP_GZ"
    FB=$(best "$D/finished.csv"); PB=$(best "$D/polished.csv"); FM=$(mean "$D/finished.csv")
    merge "$BEST" "$D/finished.csv" "$D/polished.csv"
    IB=$FB; [ "$PB" = - ] || { [ "$IB" != - ] && [ "$IB" -ge "$PB" ]; } || IB=$PB
    [ "$IB" = - ] || [ "$IB" -le "$RECORD" ] ||
        echo "[af] *** $TAG: a board scores $IB, above RECORD=$RECORD ($BEST) ***"
    FAILS=0; DONE=$(( DONE + 1 ))
    echo "[af] $TAG | A ${TA}s S ${TS}s F ${TF}s D ${TD}s P ${TP}s | ${SEL}" \
         "$NS stop-row boards ($NL turns:${PER:- none}) | dived mean $FM best $FB | polished $PB |" \
         "best.csv $(best "$BEST") | $(hms $(( $(left) > 0 ? $(left) : 0 ))) left"
    echo "iteration $ITER seed $RS turns=$NL stop=$NS mean=$FM best=$FB polished=$PB time=$TA/$TS/$TF/$TD/$TP" \
         "per=${PER# } best_all=$(best "$BEST") $(date '+%F %T')" >> "$LOG"
    if [ "$KEEP_LOGS" = 1 ]; then
        for f in "$D"/anneal.log "$D"/select.log "$D"/finalize.log "$D"/finish.log "$D"/polish.log; do
            [ -s "$f" ] && gzip -c "$f" > "$RUN_DIR/logs/iter_${ITER}_$(basename "$f").gz"
        done
    fi
    rm -rf "$D"
done

echo
[ "$STOP" = 1 ] && echo "[af] interrupted."
echo "[af] $DONE iteration(s); best.csv $(count "$BEST") board(s), best $(best "$BEST")"
echo "[af] $(date '+%F %T') end, $DONE iterations, best $(best "$BEST")" >> "$LOG"
if [ "$(count "$BEST")" -gt 0 ]; then
    echo "[af] the best boards ($BEST):"
    python3 tools/E555_rank.py "$BEST" --seed_file "$SEED" --sort score --top 5
fi
