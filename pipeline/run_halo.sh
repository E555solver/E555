#!/bin/bash
# run_halo.sh -- grow boards to row 12 with their top-right quadrant left open,
# keep them, perfect and one-break alike, and complete each by diver dives.
# Repeat while TOTAL_TIME lasts.
#
#   bash pipeline/run_halo.sh
#   bash pipeline/run_halo.sh TOTAL_TIME=2d THREADS=32 DB_FILE=/data/E555.db
#   bash pipeline/run_halo.sh HALO=2 HALO_ROW=0          # the old L band: right 2 columns, every row
#   bash pipeline/run_halo.sh INCOMPLETE_TOP=0 EXHAUST_BORDER=1
#
# One round:
#   A  E555_beamer --random_edges: up to SAMPLES bottoms x COLUMNS left columns, a
#      beam BEAM_WIDTH wide to BACKTRACK_ROW (7), then an exhaustive search to
#      STOP_ROW (12) with --backtrack_unlock_right HALO,HALO_ROW (3,8): rows 0..7
#      whole, rows 8..12 over columns 0..12, so the right 3 columns of rows 8-15
#      and the top rows are left open -- the top-right quadrant -- and no piece
#      the beam placed is given back. No extension: the dives fill the band.
#      INCOMPLETE_TOP=1 also writes stop rows with exactly one break
#      (--incomplete_top, _partial.csv). The beam stops once it has written
#      BOARDS perfect boards; PARTIAL_BOARDS caps the one-break ones
#      (--max_emitted, --max_partials). EXHAUST_INNER=N uses N inner colours up
#      by the stop row, EXHAUST_BORDER=1 one frame colour within the bottom row
#      and column 0, BLACKWOOD=1 his c14 c22 schedule (PROJECT 5.3, 5.9).
#      KEEP_BEAM=1 appends every board, as written, to RUN_DIR/beam.csv.gz.
#   B  Every board completed by E555_diver --end_dive DIVES --end_polish
#      DIVE_POLISH (about 0.1 s a board on 4 threads). One-break boards are
#      named <id>_p; halo.log gives each kind's mean and best.
#   C  POLISH_TIME > 0: the POLISH_TOP best complete boards of the round get an
#      E555_diver --reopen auto polish of POLISH_TIME seconds each.
#      complete.csv keeps the COMPLETE_KEEP best complete boards, best.csv the
#      BEST_KEEP best boards of every fill.
#
# Measured on 4 threads, the defaults, CLUES=none, 7 rounds in 12 minutes
# (pipeline/README.md): ~9 s a configuration, ~5000 perfect and ~67000
# one-break stop rows each, so a round's boards come from the best-ranked roots
# of its first configuration and every round draws new ones. Dived, the
# perfect boards average 456.0 (best 459-461 a round), the one-break ones
# 454.8 (457-459). The 5 s polish improved 4 of 28 boards by 5 edges in all,
# one of them the run's best (460 -> 462), for ~20 s a round.
#
# What RUN_DIR holds afterwards:
#   complete.csv  the COMPLETE_KEEP best complete boards, polished ones included
#   best.csv      the BEST_KEEP best boards of every fill, complete or not
#   beam.csv.gz   every board the beam wrote, unfilled (KEEP_BEAM=1); zcat it to
#                 a .csv for the tools
#   halo.log      one line per round
#   logs/         each round's logs, gzipped (KEEP_LOGS=1)
# A rerun with the same RUN_DIR carries on: the round count and the files above.
# Ctrl-C is safe: the running tool stops cleanly, what it finished is kept, and
# the run ends.
# NEEDS ~8 GB RAM for the beamer, ~7 GB of disk for DB_FILE, bash 4.4+, GNU sed.
set -uo pipefail        # not -e: a round that fails must not kill the run

# ---- settings: edit here, or pass NAME=value on the command line ------------
REPO=$(cd "$(dirname "$0")/.." && pwd)  # E555 checkout. Set this if you copied
                                        # this script somewhere else.
SEED=data/seed_Edge5.txt                # relative to REPO
RUN_DIR=halo_out                        # relative to where you START it
THREADS=$(nproc)
TOTAL_TIME=4h           # the whole loop: seconds, or 90m, 4h, 2d. A step still
                        # running at the end is stopped and harvested.
DB_FILE=chain.db        # the chain database cache, ~6.5 GB. A bare name lands in
                        # RUN_DIR; give an absolute path to share it between runs.
                        # The clue setting is appended (chain.db.center): a clued
                        # database leaves the clue pieces out. Empty = rebuild
                        # it in memory every round (~2 minutes each on 4 threads).
CLUES=center            # center | none -- the centre clue, held by the beam
RNG_SEED=0              # 0 = a fresh seed every round; S = S, S+1, ... per round.
                        # The seed names the round's boards (h<seed>_...).

# A. beam (E555_beamer)
HALO=3                  # --backtrack_unlock_right HALO,HALO_ROW: the right HALO
HALO_ROW=8              # columns (2..13) open from row HALO_ROW up; 0 = every row
                        # (the old L band), empty = BACKTRACK_ROW + 1
SAMPLES=16              # --samples: random bottom rows per round, at most  } the beam stops
COLUMNS=4               # --top_columns: left columns per bottom            } at BOARDS boards
BEAM_WIDTH=10000
BACKTRACK_ROW=7         # --backtrack_row: rows BACKTRACK_ROW+1..STOP_ROW exhaustive
STOP_ROW=12
BC_WINDOW=7,7
POOL=64                 # --pool_factor
TAU=0.1                 # --tau_bottoms and --tau_columns
INCOMPLETE_TOP=1        # 1 = --incomplete_top: also stop rows with one break (_p boards)
EXHAUST_INNER=0         # --exhaust_inner_color N: N inner colours used up by the stop row
EXHAUST_BORDER=0        # 1 = --exhaust_border_color: one frame colour used up low
BLACKWOOD=0             # 1 = --blackwood: c14 c22 used up early, its checks on the beam rows
BEAM_WALL=30m           # cap on one beamer call: seconds, or 90m, 2h
BEAM_EXTRA=             # more beamer flags
BOARDS=                 # perfect boards a round (--max_emitted); empty = 100 per thread
PARTIAL_BOARDS=         # one-break boards a round (--max_partials); empty = BOARDS
KEEP_BEAM=1             # 1 = append every beam board to RUN_DIR/beam.csv.gz

# B. fill (E555_diver)
DIVES=5000              # --end_dive   } per board
DIVE_POLISH=2000        # --end_polish }
DIVE_EXTRA=             # more diver flags for the fill

# C. results
POLISH_TOP=4            # complete boards polished a round, the best first
POLISH_TIME=5           # seconds of E555_diver --reopen auto per polished board; 0 = none
POLISH_EXTRA=           # more diver flags for the polish
RECORD=465              # a complete board above this is announced
COMPLETE_KEEP=1000      # boards in complete.csv
BEST_KEEP=100           # boards in best.csv
KEEP_LOGS=1             # 1 = keep each round's logs, gzipped, in RUN_DIR/logs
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
[[ $THREADS =~ ^[0-9]+$ ]] && [ "$THREADS" -ge 1 ] || die "THREADS must be a whole number, at least 1 (got: $THREADS)"
: "${BOARDS:=$(( 100 * THREADS ))}"
: "${PARTIAL_BOARDS:=$BOARDS}"
TOTAL_S=$(secs TOTAL_TIME) || exit 1
BEAM_WALL_S=$(secs BEAM_WALL) || exit 1
case "$CLUES" in
    center) CLUE_ARG=(--clue_center) ;;
    none)   CLUE_ARG=() ;;
    *) die "CLUES must be center or none (got: $CLUES); the dives do not put corner clues back" ;;
esac
for v in SAMPLES COLUMNS BEAM_WIDTH BACKTRACK_ROW STOP_ROW POOL HALO INCOMPLETE_TOP EXHAUST_INNER \
         EXHAUST_BORDER BLACKWOOD BOARDS PARTIAL_BOARDS KEEP_BEAM DIVES DIVE_POLISH POLISH_TOP POLISH_TIME \
         RECORD COMPLETE_KEEP BEST_KEEP KEEP_LOGS RNG_SEED; do
    [[ ${!v} =~ ^[0-9]+$ ]] || die "$v must be a whole number (got: ${!v})"
done
[[ $TAU =~ ^[0-9]+([.][0-9]+)?$ ]] || die "TAU must be a number, 0 or more (got: $TAU)"
for v in SAMPLES COLUMNS BOARDS PARTIAL_BOARDS DIVES COMPLETE_KEEP BEST_KEEP; do
    [ "${!v}" -ge 1 ] || die "$v must be at least 1"
done
[ "$HALO" -ge 2 ] && [ "$HALO" -le 13 ] || die "HALO must be 2..13 (got: $HALO)"
[ -z "$HALO_ROW" ] || { [[ $HALO_ROW =~ ^[0-9]+$ ]] && [ "$HALO_ROW" -le 15 ]; } ||
    die "HALO_ROW must be empty or 0..15 (got: $HALO_ROW)"
[ "$BACKTRACK_ROW" -ge 1 ] && [ "$BACKTRACK_ROW" -lt "$STOP_ROW" ] ||
    die "BACKTRACK_ROW must be at least 1 and below STOP_ROW=$STOP_ROW"
for v in INCOMPLETE_TOP EXHAUST_BORDER BLACKWOOD KEEP_BEAM KEEP_LOGS; do
    [ "${!v}" -le 1 ] || die "$v must be 0 or 1"
done

case "$RUN_DIR" in /*) ;; *) RUN_DIR="$PWD/$RUN_DIR" ;; esac
cd "$REPO" || die "REPO=$REPO does not exist"
[ -d bin ] && [ -d tools ] || die "REPO=$REPO is not an E555 checkout -- set REPO at the top"
make -s beamer diver > /dev/null || die "the build failed: run make in $REPO (make ARCH=generic in a container)"
[ -f "$SEED" ] || die "seed file not found: $SEED"
SEED=$(readlink -f -- "$SEED")
mkdir -p "$RUN_DIR/logs" || die "cannot create RUN_DIR=$RUN_DIR"
DB_ARG=()
if [ -n "$DB_FILE" ]; then
    case "$DB_FILE" in /*) ;; *) DB_FILE="$RUN_DIR/$DB_FILE" ;; esac
    [ "$CLUES" = none ] || DB_FILE="$DB_FILE.$CLUES"
    mkdir -p "$(dirname "$DB_FILE")"
    if [ ! -s "$DB_FILE" ]; then
        FREE_GB=$(df -BG --output=avail "$(dirname "$DB_FILE")" 2>/dev/null | tail -1 | tr -dc 0-9)
        [ "${FREE_GB:-99}" -ge 7 ] ||
            echo "[warn] only ${FREE_GB}G free for $DB_FILE; the chain database needs about 6.5G"
    fi
    DB_ARG=(--db_file "$DB_FILE")
fi

COMPLETE=$RUN_DIR/complete.csv
BEST=$RUN_DIR/best.csv
BEAM_GZ=$RUN_DIR/beam.csv.gz
LOG=$RUN_DIR/halo.log
touch "$COMPLETE" "$BEST" "$LOG"
# The round count goes on from the last run in this RUN_DIR.
ROUND=$(sed -n 's/^round \([0-9][0-9]*\) .*/\1/p' "$LOG" | tail -1)
ROUND=${ROUND:-0}
rm -rf "$RUN_DIR"/round_*       # a round a previous run was killed in

hms()   { local s=$1; if [ "$s" -ge 3600 ]; then printf '%dh%02dm' $((s/3600)) $((s%3600/60))
          elif [ "$s" -ge 60 ]; then printf '%dm%02ds' $((s/60)) $((s%60)); else printf '%ds' "$s"; fi; }
count() { if [ -s "$1" ]; then python3 tools/E555_rank.py "$1" --count; else echo 0; fi; }
# best FILE MEASURE -- MEASURE (score, placed) of the best board by it; - for none
best()  { local v=; [ "$(count "$1")" -eq 0 ] ||
              v=$(python3 tools/E555_rank.py "$1" --seed_file "$SEED" --sort "$2" --field "$2"); echo "${v:--}"; }
# mean FILE -- the mean score of FILE's boards, one decimal; - for none
mean()  { local v=; [ "$(count "$1")" -eq 0 ] ||
              v=$(python3 tools/E555_rank.py "$1" --seed_file "$SEED" --csv 2>/dev/null |
                  awk -F, 'NR > 1 { s += $4; n++ } END { if (n) printf "%.1f", s / n }'); echo "${v:--}"; }
# merge OUT ARGS... FILE... -- rebuild OUT from itself and the FILEs that hold boards,
# best first, one row per distinct board
merge() {
    local out=$1 f in=() args=(); shift
    while [ "$#" -gt 0 ] && [ "${1#--}" != "$1" ]; do args+=("$1" "$2"); shift 2; done
    for f in "$out" "$@"; do [ "$(count "$f")" -eq 0 ] || in+=("$f"); done
    [ "${#in[@]}" -gt 0 ] || return 0
    python3 tools/E555_rank.py "${in[@]}" --seed_file "$SEED" --sort score --unique "${args[@]}" \
        --quiet --out "$out.tmp" > /dev/null 2> "$RUN_DIR/rank.log" && mv "$out.tmp" "$out" ||
        echo "[warn] $(basename "$out") not rebuilt: $(tail -1 "$RUN_DIR/rank.log")"
}

STOP=0
trap 'STOP=1' INT TERM
DEADLINE=$(( SECONDS + TOTAL_S ))
left() { echo $(( DEADLINE - SECONDS )); }

# run_tool SECS CMD... -- run CMD and return its status; SECS > 0 sends it
# SIGTERM after SECS seconds. CMD runs in the background and is waited for:
# a Ctrl-C then reaches it once (the C tools stop cleanly on a first signal and
# die on a second, which timeout(1) would forward) and also interrupts the wait,
# so the trap above ends the run.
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

read -r -a BEAM_MORE <<< "$BEAM_EXTRA"
read -r -a DIVE_MORE <<< "$DIVE_EXTRA"
read -r -a POLISH_MORE <<< "$POLISH_EXTRA"
OPT_ARG=()
[ "$BLACKWOOD" = 1 ]      && OPT_ARG+=(--blackwood)
[ "$EXHAUST_BORDER" = 1 ] && OPT_ARG+=(--exhaust_border_color)
[ "$INCOMPLETE_TOP" = 1 ] && OPT_ARG+=(--incomplete_top --max_partials "$PARTIAL_BOARDS")
UNLOCK=$HALO${HALO_ROW:+,$HALO_ROW}
# The beamer's defaults are its measured setting (PROJECT_E555.md 5.13); the
# halo keeps the factor and the score weights it was tuned with.
BEAM=(--random_edges --samples "$SAMPLES" --top_columns "$COLUMNS" --beam_width "$BEAM_WIDTH"
      --backtrack_row "$BACKTRACK_ROW" --stop_row "$STOP_ROW" --backtrack_unlock_right "$UNLOCK"
      --extend_nodes 0 --bc_window "$BC_WINDOW" --pool_factor "$POOL" --tau_bottoms "$TAU"
      --tau_columns "$TAU" --exhaust_inner_color "$EXHAUST_INNER" --max_emitted "$BOARDS"
      "${OPT_ARG[@]}" "${CLUE_ARG[@]}" "${DB_ARG[@]}" --threads "$THREADS" --print_cmd
      --backtrack_row_factor 2 --lambda_J 1 --lambda_Mahalanobis 1 "${BEAM_MORE[@]}")
[ "${#CLUE_ARG[@]}" -gt 0 ] || BEAM=(--no_clue_center "${BEAM[@]}")
DIVE=(--end_dive "$DIVES" --end_polish "$DIVE_POLISH" --emit_score 0 --threads "$THREADS"
      --print_cmd "${DIVE_MORE[@]}")
POLISH=(--reopen auto --copies 4 --end_dive 2000 --end_polish 2000 --rounds 1000000
        --emit_score 0 --threads "$THREADS" --print_cmd "${POLISH_MORE[@]}")
POLISHING=1
[ "$POLISH_TIME" -gt 0 ] && [ "$POLISH_TOP" -gt 0 ] || POLISHING=0

echo "[halo] $RUN_DIR: $THREADS threads, $(hms "$TOTAL_S"), clues $CLUES, db ${DB_FILE:-<in memory>}"
echo "[halo] A: random borders, up to $SAMPLES bottoms x $COLUMNS columns, width $BEAM_WIDTH," \
     "exhaustive from row $BACKTRACK_ROW to $STOP_ROW, --backtrack_unlock_right $UNLOCK;" \
     "$BOARDS perfect$([ "$INCOMPLETE_TOP" = 0 ] || echo " + $PARTIAL_BOARDS one-break") boards a round$(
     [ "$KEEP_BEAM" = 0 ] || echo ", all kept in $(basename "$BEAM_GZ")")"
echo "[halo] B: every board dived, $DIVES dives + $DIVE_POLISH polish${DIVE_EXTRA:+, $DIVE_EXTRA}"
if [ "$POLISHING" = 1 ]; then
    echo "[halo] C: the best $POLISH_TOP complete board(s) a round polished $(hms "$POLISH_TIME") each" \
         "(E555_diver --reopen auto${POLISH_EXTRA:+, $POLISH_EXTRA})"
else
    echo "[halo] C: no polish (POLISH_TIME=0 or POLISH_TOP=0)"
fi
[ -z "$DB_FILE" ] || [ -s "$DB_FILE" ] ||
    echo "[halo] the first round builds the chain database ($DB_FILE), about 2 minutes on 4 threads"
[ "$ROUND" -eq 0 ] || echo "[halo] going on from round $ROUND: complete.csv best $(best "$COMPLETE" score)," \
                           "best.csv best $(best "$BEST" score)"
echo "[halo] $(date '+%F %T') start, $(hms "$TOTAL_S"), unlock $UNLOCK incomplete_top=$INCOMPLETE_TOP" >> "$LOG"

DONE_ROUNDS=0; FAILS=0
while [ "$STOP" = 0 ] && [ "$(left)" -ge 120 ]; do
    ROUND=$(( ROUND + 1 ))
    RD=$RUN_DIR/round_$ROUND
    rm -rf "$RD"; mkdir -p "$RD"
    if [ "$RNG_SEED" = 0 ]; then RS=$(( ((RANDOM << 15) | RANDOM) + 1 ))
    else RS=$(( RNG_SEED + ROUND - 1 )); fi
    TAG="round $ROUND seed $RS"

    # -- A: the beam. It gets at most a quarter of what is left; the exhaustive
    #    search of the configuration in hand can run past --wall_time, hence the guard.
    BW=$(( $(left) / 4 )); [ "$BW" -le "$BEAM_WALL_S" ] || BW=$BEAM_WALL_S
    T0=$SECONDS
    # The beamer memory-maps the chain database. Out of the page cache, its
    # lookups wait on the disk: one configuration took 6 minutes instead of 8 s.
    # Reading the file first takes ~20 s cold and ~1 s cached.
    [ -z "$DB_FILE" ] || [ ! -s "$DB_FILE" ] || cat "$DB_FILE" > /dev/null
    run_tool $(( BW + 120 )) bin/E555_beamer "$SEED" "${BEAM[@]}" --rng_seed "$RS" --prefix "h$RS" \
        --wall_time "$BW" --out_dir "$RD/beam" > "$RD/beam.log" 2>&1
    RC=$?
    # boards.csv: the beam's boards, comments dropped, each named <config id>_<beam
    # index>, and <config id>_<index>_p for the one-break ones (_partial.csv)
    : > "$RD/boards.csv"
    if [ -s "$RD/beam/outputs.txt" ]; then
        while read -r f; do
            case "$f" in *_partial.csv) K=_p ;; *.csv) K= ;; *) continue ;; esac
            [ -s "$f" ] && sed -E '/^[[:space:]]*([#%]|$)/d
                s/^[[:space:]]*([^,[:space:]]+)[[:space:]]*,[[:space:]]*([0-9]+)[[:space:]]*,/\1_\2'"$K"',\2,/' \
                "$f" >> "$RD/boards.csv"
        done < "$RD/beam/outputs.txt"
    fi
    rm -rf "$RD/beam"
    NB=$(count "$RD/boards.csv")
    NBP=$(grep -c '^[^,]*_p,' "$RD/boards.csv")
    [ "$KEEP_BEAM" = 0 ] || [ "$NB" -eq 0 ] || gzip -c "$RD/boards.csv" >> "$BEAM_GZ"
    CFG=$(sed -n 's/^\[sum\] configs: \([0-9]*\),.*; \([0-9]*\) reached .*/\1 configs, \2 reached the stop row/p' \
          "$RD/beam.log" | tail -1)
    A="A $(hms $(( SECONDS - T0 ))): ${CFG:-? configs}, $(( NB - NBP )) boards + $NBP one-break"
    if [ "$RC" != 0 ] && [ "$STOP" = 0 ] && [ "$NB" -eq 0 ]; then
        FAILS=$(( FAILS + 1 ))
        cp "$RD/beam.log" "$RUN_DIR/logs/round_${ROUND}_beam_FAILED.log"
        echo "[halo] $TAG: the beamer FAILED (exit $RC); its log is in $RUN_DIR/logs"
        echo "round $ROUND seed $RS beamer_exit=$RC" >> "$LOG"
        rm -rf "$RD"
        [ "$FAILS" -lt 3 ] || { echo "[halo] three rounds failed in a row: stopping"; break; }
        continue
    fi
    FAILS=0

    # -- B: every board dived; stopped by SIGTERM at the deadline, when the boards
    #    in hand are written as far as they got.
    B="B skipped"; NF=0; NC=0; KINDS=
    if [ "$NB" -gt 0 ] && [ "$STOP" = 0 ] && [ "$(left)" -gt 60 ]; then
        T0=$SECONDS
        run_tool $(( $(left) - 30 )) bin/E555_diver "$SEED" "$RD/boards.csv" "$RD/filled.csv" \
            "${DIVE[@]}" --rng_seed "$RS" > "$RD/fill.log" 2>&1
        RC=$?
        rm -f "$RD/filled.csv.outputs.txt"
        NF=$(count "$RD/filled.csv")
        if [ "$NF" -gt 0 ]; then
            grep -v '^[^,]*_p,' "$RD/filled.csv" > "$RD/kind_full.csv"
            grep '^[^,]*_p,' "$RD/filled.csv" > "$RD/kind_p.csv"
            KINDS=" fill_mean=$(mean "$RD/kind_full.csv") fill_best=$(best "$RD/kind_full.csv" score)"
            KINDS+=" fill_p_mean=$(mean "$RD/kind_p.csv") fill_p_best=$(best "$RD/kind_p.csv" score)"
            python3 tools/E555_rank.py "$RD/filled.csv" --seed_file "$SEED" --quiet \
                --split placed 256 "$RD/new_complete.csv" "$RD/partial.csv" > /dev/null
            NC=$(count "$RD/new_complete.csv")
        fi
        B="B $(hms $(( SECONDS - T0 ))): $NF dived, mean $(mean "$RD/kind_full.csv" 2>/dev/null)"
        [ "$NBP" -eq 0 ] || B+=" (one-break $(mean "$RD/kind_p.csv"))"
        B+=", best $(best "$RD/filled.csv" score)"
        [ "$RC" = 0 ] || [ "$STOP" = 1 ] || B+=", exit $RC"
    fi
    rm -f "$RD/boards.csv" "$RD/filled.csv" "$RD/kind_full.csv" "$RD/kind_p.csv"

    # -- C: the POLISH_TOP best complete boards polished, each on its own clock
    #    (one diver call each, as --wall_time covers a whole call); the rest go
    #    to complete.csv as the fill wrote them
    C=; : > "$RD/polished.csv"; : > "$RD/rest.csv"
    if [ "$NC" -gt 0 ]; then
        merge "$RD/new_complete.csv"            # best first, repeats dropped
        NC=$(count "$RD/new_complete.csv")
        NP=0; [ "$POLISHING" = 0 ] || NP=$(( NC < POLISH_TOP ? NC : POLISH_TOP ))
        for (( i = 0; i < NP; i++ )); do
            rm -f "$RD/one.csv"
            if [ "$STOP" = 0 ] && [ "$(left)" -gt $(( POLISH_TIME + 30 )) ]; then
                run_tool $(( POLISH_TIME + 60 )) bin/E555_diver "$SEED" "$RD/new_complete.csv" "$RD/one.csv" \
                    --start_row "$i" --num_rows 1 "${POLISH[@]}" --wall_time "$POLISH_TIME" --rng_seed "$RS" \
                    >> "$RD/polish.log" 2>&1
            fi
            # never worse than the fill's board; a stopped polish keeps that board
            if [ "$(count "$RD/one.csv")" -gt 0 ]; then cat "$RD/one.csv" >> "$RD/polished.csv"
            else grep -v '^[[:space:]]*[#%]' "$RD/new_complete.csv" | sed -n "$(( i + 1 ))p" >> "$RD/polished.csv"; fi
        done
        grep -v '^[[:space:]]*[#%]' "$RD/new_complete.csv" | tail -n +$(( NP + 1 )) > "$RD/rest.csv"
        merge "$COMPLETE" --top "$COMPLETE_KEEP" "$RD/polished.csv" "$RD/rest.csv"
        BC=$(best "$RD/new_complete.csv" score)
        C=" | C: $NC complete, best $BC"
        if [ "$NP" -gt 0 ]; then
            BP=$(best "$RD/polished.csv" score)
            C="$C, $NP polished to best $BP"
            [ "$BP" = - ] || [ "$BP" -le "$BC" ] || BC=$BP
        fi
        [ "$BC" -le "$RECORD" ] ||
            echo "[halo] *** $TAG: a complete board scores $BC, above RECORD=$RECORD ($COMPLETE) ***"
    fi
    merge "$BEST" --top "$BEST_KEEP" "$RD/partial.csv" "$RD/polished.csv" "$RD/rest.csv"

    DONE_ROUNDS=$(( DONE_ROUNDS + 1 ))
    echo "[halo] $TAG | $A | $B$C | complete.csv best $(best "$COMPLETE" score)," \
         "best.csv best $(best "$BEST" score) | $(hms $(( $(left) > 0 ? $(left) : 0 ))) left"
    echo "round $ROUND seed $RS boards=$NB one_break=$NBP filled=$NF complete=$NC${KINDS}" \
         "best_complete=$(best "$COMPLETE" score) $(date '+%F %T')" >> "$LOG"

    if [ "$KEEP_LOGS" = 1 ]; then
        for f in "$RD"/beam.log "$RD"/fill.log "$RD"/polish.log; do
            [ -s "$f" ] && gzip -c "$f" > "$RUN_DIR/logs/round_${ROUND}_$(basename "$f").gz"
        done
    fi
    rm -rf "$RD"            # the round's work: deleted for good (beam.csv.gz keeps the boards)
done

echo
[ "$STOP" = 1 ] && echo "[halo] interrupted."
echo "[halo] $DONE_ROUNDS round(s); complete.csv $(count "$COMPLETE") board(s), best $(best "$COMPLETE" score);" \
     "best.csv best $(best "$BEST" score)"
[ "$KEEP_BEAM" = 0 ] || [ ! -s "$BEAM_GZ" ] ||
    echo "[halo] every beam board, unfilled: $BEAM_GZ (zcat it to a .csv for the tools)"
echo "[halo] $(date '+%F %T') end, $DONE_ROUNDS rounds, complete $(count "$COMPLETE")" >> "$LOG"
if [ "$(count "$COMPLETE")" -gt 0 ]; then
    echo "[halo] the best complete boards ($COMPLETE):"
    python3 tools/E555_rank.py "$COMPLETE" --seed_file "$SEED" --sort score --top 5
elif [ "$(count "$BEST")" -gt 0 ]; then
    echo "[halo] no complete board yet; the best boards ($BEST):"
    python3 tools/E555_rank.py "$BEST" --seed_file "$SEED" --sort score --top 5
fi
