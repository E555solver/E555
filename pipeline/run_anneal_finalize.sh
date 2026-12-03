#!/bin/bash
# run_anneal_finalize.sh -- anneal double-decker frames, pick the one whose
# interior dives best, and grow it with the finalizer from each of its four
# sides. Repeat for ITERATIONS iterations or until TOTAL_TIME is spent.
#
#   bash pipeline/run_anneal_finalize.sh
#   bash pipeline/run_anneal_finalize.sh ITERATIONS=10 TOTAL_TIME=2h
#   bash pipeline/run_anneal_finalize.sh FIN_WIDTH=50000 FIN_TIME=120
#
# One iteration:
#   A  Stage A: E555_edge_annealer.py --double_decker ALL, ANNEAL_RESTARTS
#      restarts. Each restart writes a border and a WITNESS board: the frame
#      plus the second ring (rows 0,1,14,15 and columns 0,1,14,15), every edge
#      matched.
#   K  The KEEP best borders by Score_dd (default: half of them), and their
#      witnesses.
#   D  E555_diver fills each kept witness's interior (DIVES dives, DIVE_POLISH
#      polish rounds); the witness whose dive scores best is chosen. The dive
#      only selects: the chosen witness itself goes on, not the dived board.
#   F  E555_finalizer on the chosen witness turned 0, 180, 90 and 270 degrees:
#      rows 0..FIN_FROM and the two-tall top rows 14-15 locked, the beam and
#      the exhaustive search (from FIN_BACKTRACK) grow rows up to FIN_STOP, and
#      end dives complete every board. 0 and 180 degrees lock the same pieces,
#      as do 90 and 270, so in that order the finalizer builds its reduced
#      database twice, not four times. The centre clue is held, unpinned:
#      every orientation the lock allows is searched.
#   R  Every finished board joins best.csv (BEST_KEEP best, repeats dropped);
#      one above RECORD is announced.
#
# Ids: a finished board is <witness id>_t<turn>_<finalizer id>, turn the
# degrees clockwise the witness was turned before the finalizer grew it.
#
# What RUN_DIR holds afterwards:
#   best.csv            the BEST_KEEP best finished boards
#   witnesses.csv       every chosen witness, as annealed
#   witness_dives.csv   every kept witness, dived (the selection's scores)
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

# A + K. frames (E555_edge_annealer.py --double_decker ALL)
ANNEAL_RESTARTS=12      # borders (and witnesses) per iteration
ANNEAL_STEPS=40000      # steps per restart: half classic, then the double decker
KEEP=                   # the best KEEP by Score_dd go on; empty = half the restarts

# D. selection (E555_diver)
DIVES=2000              # --end_dive   } per witness
DIVE_POLISH=2000        # --end_polish }

# F. growth (E555_finalizer)
FIN_FROM=1              # --finalize_from: rows 0..FIN_FROM locked
FIN_STOP=11             # --stop_row
FIN_WIDTH=10000         # --beam_width
FIN_BACKTRACK=6         # --backtrack_row: exhaustive from this row to FIN_STOP
FIN_TIME=60             # --time_limit: seconds per configuration
FIN_DIVES=2000          # --end_dive    } per stop-row board
FIN_POLISH=2000         # --end_polish  }
FIN_EXTRA=              # more finalizer flags

# R. results
RECORD=465              # a board above this is announced
BEST_KEEP=100           # boards in best.csv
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
for v in THREADS ITERATIONS RNG_SEED ANNEAL_RESTARTS ANNEAL_STEPS KEEP DIVES DIVE_POLISH FIN_FROM FIN_STOP \
         FIN_WIDTH FIN_BACKTRACK FIN_TIME FIN_DIVES FIN_POLISH RECORD BEST_KEEP KEEP_LOGS; do
    [[ ${!v} =~ ^[0-9]+$ ]] || die "$v must be a whole number (got: ${!v})"
done
for v in THREADS ANNEAL_RESTARTS KEEP DIVES FIN_WIDTH FIN_TIME FIN_DIVES BEST_KEEP; do
    [ "${!v}" -ge 1 ] || die "$v must be at least 1"
done
[ "$KEEP" -le "$ANNEAL_RESTARTS" ] || die "KEEP=$KEEP is more than ANNEAL_RESTARTS=$ANNEAL_RESTARTS"
[ "$FIN_FROM" -le "$FIN_BACKTRACK" ] && [ "$FIN_BACKTRACK" -lt "$FIN_STOP" ] && [ "$FIN_STOP" -le 13 ] ||
    die "need FIN_FROM <= FIN_BACKTRACK < FIN_STOP <= 13 (got $FIN_FROM, $FIN_BACKTRACK, $FIN_STOP)"
[ "$KEEP_LOGS" -le 1 ] || die "KEEP_LOGS must be 0 or 1"

case "$RUN_DIR" in /*) ;; *) RUN_DIR="$PWD/$RUN_DIR" ;; esac
cd "$REPO" || die "REPO=$REPO does not exist"
[ -d bin ] && [ -d tools ] || die "REPO=$REPO is not an E555 checkout -- set REPO at the top"
make -s finalizer diver > /dev/null || die "the build failed: run make in $REPO (make ARCH=generic in a container)"
[ -f "$SEED" ] || die "seed file not found: $SEED"
SEED=$(readlink -f -- "$SEED")
mkdir -p "$RUN_DIR/logs" || die "cannot create RUN_DIR=$RUN_DIR"

BEST=$RUN_DIR/best.csv
LOG=$RUN_DIR/run.log
touch "$BEST" "$LOG" "$RUN_DIR/witnesses.csv" "$RUN_DIR/witness_dives.csv" "$RUN_DIR/borders.csv"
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
ANNEAL=(--double_decker ALL --restarts "$ANNEAL_RESTARTS" --steps "$ANNEAL_STEPS" --threads "$THREADS")
DIVE=(--end_dive "$DIVES" --end_polish "$DIVE_POLISH" --emit_score 0 --threads "$THREADS" --print_cmd)
FIN=(--finalize_from "$FIN_FROM" --stop_row "$FIN_STOP" --clue_center --beam_width "$FIN_WIDTH"
     --backtrack_row "$FIN_BACKTRACK" --end_dive "$FIN_DIVES" --end_polish "$FIN_POLISH" --emit_score 0
     --time_limit "$FIN_TIME" --threads "$THREADS" --print_cmd "${FIN_MORE[@]}")
TURNS=(0 2 1 3)         # quarter-turns clockwise, finalizer input line by line:
                        # 0 and 180 lock the same pieces, then 90 and 270

LIMIT="$(hms "$TOTAL_S")"; [ "$ITERATIONS" = 0 ] || LIMIT="$ITERATIONS iterations or $LIMIT"
echo "[af] $RUN_DIR: $THREADS threads, $LIMIT"
echo "[af] A: $ANNEAL_RESTARTS double-decker borders x $ANNEAL_STEPS steps, the best $KEEP by Score_dd kept"
echo "[af] D: each kept witness dived ($DIVES dives + $DIVE_POLISH polish), the best chosen"
echo "[af] F: finalizer from rows 0..$FIN_FROM to row $FIN_STOP at 0/180/90/270 degrees, width $FIN_WIDTH," \
     "exhaustive from row $FIN_BACKTRACK, $FIN_TIME s per configuration, dives $FIN_DIVES + $FIN_POLISH," \
     "centre clue unpinned${FIN_EXTRA:+, $FIN_EXTRA}"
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

    # -- A + K: anneal, keep the best KEEP by Score_dd and their witnesses
    T0=$SECONDS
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
    python3 tools/E555_sort_rotations.py "$D/borders.csv" --sort score_dd --top "$KEEP" \
        -o "$D/sorted.csv" >> "$D/anneal.log" 2>&1
    # the kept borders' witnesses, best Score_dd first
    grep -o 'Board=[^ ]*' "$D/sorted.csv" | cut -d= -f2 > "$D/names.txt"
    awk -F, 'NR == FNR { want[$1] = NR; n = NR; next } /^[[:space:]]*[#%]/ { next }
             { k = $1; gsub(/[[:space:]]/, "", k) } (k in want) { row[want[k]] = $0 }
             END { for (i = 1; i <= n; i++) if (i in row) print row[i] }' \
        "$D/names.txt" "$D/witnesses_all.csv" > "$D/witnesses.csv"
    NW=$(count "$D/witnesses.csv")
    DD=$(grep -o 'Score_dd=[^ ]*' "$D/sorted.csv" | cut -d= -f2 | awk 'NR == 1 { hi = $1 } { lo = $1 }
         END { if (NR) printf "%.2f..%.2f", lo, hi }')
    A="A $(hms $(( SECONDS - T0 ))): $NW of $ANNEAL_RESTARTS kept, Score_dd ${DD:--}"
    [ "$NW" -gt 0 ] || { fail "no witness of the kept borders found ($A)"; continue; }

    # -- D: dive every kept witness, choose the best
    T0=$SECONDS
    run_tool $(( $(left) > 60 ? $(left) - 30 : 30 )) bin/E555_diver "$SEED" "$D/witnesses.csv" "$D/dived.csv" \
        "${DIVE[@]}" --rng_seed "$RS" > "$D/dive.log" 2>&1
    rm -f "$D/dived.csv.outputs.txt"
    [ "$STOP" = 0 ] || { rm -rf "$D"; break; }
    [ "$(count "$D/dived.csv")" -gt 0 ] || { fail "the diver wrote nothing"; continue; }
    data "$D/dived.csv" >> "$RUN_DIR/witness_dives.csv"
    python3 tools/E555_rank.py "$D/dived.csv" --seed_file "$SEED" --sort score --top 1 --quiet \
        --out "$D/top.csv" > /dev/null
    WID=$(data "$D/top.csv" | head -1 | cut -d, -f1 | tr -d '[:space:]')
    WSC=$(best "$D/top.csv")
    awk -F, -v id="$WID" '/^[[:space:]]*[#%]/ { next } { k = $1; gsub(/[[:space:]]/, "", k) } k == id { print; exit }' \
        "$D/witnesses.csv" > "$D/witness.csv"
    [ -s "$D/witness.csv" ] || { fail "the chosen witness $WID is not in witnesses.csv"; continue; }
    cat "$D/witness.csv" >> "$RUN_DIR/witnesses.csv"
    DV="D $(hms $(( SECONDS - T0 ))): $WID dives to $WSC (kept witnesses $(python3 tools/E555_rank.py \
        "$D/dived.csv" --seed_file "$SEED" --csv 2>/dev/null | awk -F, 'NR > 1 { printf "%s%s", (n++ ? "/" : ""), $4 }'))"

    # -- F: the four turns, 0 and 180 first (one database), then 90 and 270
    T0=$SECONDS
    : > "$D/fin_in.csv"
    for t in "${TURNS[@]}"; do
        python3 tools/E555_rotate.py "$D/witness.csv" "$t" --out "$D/turn$t.csv" --seed_file "$SEED" \
            >> "$D/rotate.log" 2>&1 && data "$D/turn$t.csv" >> "$D/fin_in.csv"
    done
    [ "$(count "$D/fin_in.csv")" -eq 4 ] || { fail "turning the witness failed (rotate.log)"; continue; }
    run_tool $(( $(left) > 60 ? $(left) - 30 : 30 )) bin/E555_finalizer "$SEED" "$D/fin_in.csv" "${FIN[@]}" \
        --wall_time $(( $(left) > 90 ? $(left) - 60 : 30 )) --rng_seed "$RS" --out_dir "$D/fin" \
        > "$D/finalize.log" 2>&1
    RC=$?
    # finished.csv: every board, named <witness>_t<degrees>_<finalizer id>; the
    # finalizer's id p<line>... gives the input line, hence the turn
    : > "$D/finished.csv"
    if [ -s "$D/fin/outputs.txt" ]; then
        while read -r f; do
            case "$f" in *.csv) ;; *) continue ;; esac
            [ -s "$f" ] && data "$f" | awk -F, -v OFS=, -v w="$WID" '
                { id = $1; gsub(/[[:space:]]/, "", id); line = id; sub(/^p/, "", line); sub(/[^0-9].*/, "", line)
                  deg = (line == 0) ? 0 : (line == 1) ? 180 : (line == 2) ? 90 : 270
                  $1 = w "_t" deg "_" id; print }' >> "$D/finished.csv"
        done < "$D/fin/outputs.txt"
    fi
    NF=$(count "$D/finished.csv")
    PER=
    for deg in 0 90 180 270; do
        grep "_t${deg}_" "$D/finished.csv" > "$D/t$deg.csv"
        PER+=" ${deg}:$(count "$D/t$deg.csv")/$(best "$D/t$deg.csv")"
    done
    NDB=$(grep -c '^\[init\] DB inner stored' "$D/finalize.log")
    F="F $(hms $(( SECONDS - T0 ))): $NF boards (turn:boards/best$PER), $NDB database build(s)"
    [ "$RC" = 0 ] || [ "$STOP" = 1 ] || F+=", exit $RC"

    # -- R: best.csv
    IB=$(best "$D/finished.csv")
    merge "$BEST" "$D/finished.csv"
    [ "$IB" = - ] || [ "$IB" -le "$RECORD" ] ||
        echo "[af] *** $TAG: a board scores $IB, above RECORD=$RECORD ($BEST) ***"
    FAILS=0; DONE=$(( DONE + 1 ))
    echo "[af] $TAG | $A | $DV | $F | best $IB, best.csv $(best "$BEST") | $(hms $(( $(left) > 0 ? $(left) : 0 ))) left"
    echo "iteration $ITER seed $RS witness=$WID dive=$WSC score_dd=${DD:--} boards=$NF$PER best=$IB" \
         "best_all=$(best "$BEST") $(date '+%F %T')" >> "$LOG"
    if [ "$KEEP_LOGS" = 1 ]; then
        for f in "$D"/anneal.log "$D"/dive.log "$D"/finalize.log; do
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
