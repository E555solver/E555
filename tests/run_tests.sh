#!/bin/bash
##SBATCH --job-name=E555_tests
##SBATCH --ntasks=1 --cpus-per-task=8 --mem=10G --time=01:00:00
##SBATCH --output=logs/tests_%j.out
#
# =============================================================================
# run_tests.sh -- the E555 release gate
# =============================================================================
# Runs the selected checks of ALL_STEPS below, in order, and stops at the first
# failure. That array is the ONLY list of checks: it fixes the numbering printed
# at run time, and every entry NAME has a function `step_NAME` further down with
# the reasoning for the check written above it. There is deliberately no second
# copy of the list in this header -- the two used to disagree.
#
#   bash tests/run_tests.sh                       the core checks (~1 min): the
#                                                 necessary set for any change
#   bash tests/run_tests.sh beamer                every check tagged beamer, plus
#                                                 compile and no_stray_output: the
#                                                 checks of the tool you changed
#   bash tests/run_tests.sh --all                 every check: the release gate
#   bash tests/run_tests.sh --list                the numbered list, then exit
#   bash tests/run_tests.sh 6                     just check 6
#   bash tests/run_tests.sh 8-11 14               checks 8, 9, 10, 11 and 14
#   bash tests/run_tests.sh roundhouse_cache      by name
#
# Tags name the tools a check exercises: tools (the Python tools), annealer,
# finalizer, roundhouse, backtracker, diver, reflow, beamer, cpsat, scripts,
# pipeline.
# A change to a shared source runs every tag that links it -- E555_database.c:
# beamer finalizer roundhouse diver reflow; E555_dive.c: beamer finalizer diver.
#
# Any check runs on its own: none of them consumes a previous step's artifacts
# (the roundhouse partials that four checks share are built on demand). Leaving
# check 1 out of the selection uses whatever is already in bin/.
#
# RUNTIME  --all: about 4 minutes with SKIP_BEAMER=1. The checks that need the
# real 6.4 GB chain database -- beamer_micro, beamer_backtrack_dive,
# beamer_min_col, beamer_resume, example_beamer and pipeline_full -- want ~8 GB
# of RAM and share one cache; no check builds a database of its own, and none
# runs the beamer on one thread. The beamer tag takes about 2 minutes once the
# cache exists. None is core.
#
# Environment switches:
#   ARCH=generic    build for any CPU rather than the build host. Set it in CI
#                   and containers; -march=native is the Makefile default.
#   SKIP_BEAMER=1   skip the database checks (low-RAM machines)
#   DB_FILE=path    keep the 6.4 GB chain database here (~6.5 GB on disk)
#                   instead of under tests/out, so it survives the wipe and
#                   every later run loads it rather than building it. The
#                   real-seed checks share one cache either way.
#   DB_IN_MEMORY=1  never write the database to disk: every beamer run builds
#                   it in RAM and drops it (full-disk machines). That is one
#                   build per run instead of one in all -- about a minute each
#                   on 4 cores, so the database checks take many minutes --
#                   each needing 8 GB free. Overrides DB_FILE.
#
# This gate proves the tools find the RIGHT answer.
#
# All artifacts go to tests/out/ (wiped at start).
# =============================================================================
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO"
OUT=tests/out

# The four checks that use the real seed each rebuilt the 6.4 GB chain database
# from scratch: 78 s of build apiece, five builds across the run, and most of
# the gate's wall time. They now share one cache, written by whichever runs
# first and mmapped by the rest. Only the beamer's full inner database is
# shareable -- the finalizer's is rebuilt per configuration without the locked
# pieces, and is cheap anyway (9 s).
#
# It lives under tests/out, so it is wiped with everything else and never
# outlives a run; DB_FILE=path in the environment points them at a cache that
# does, which turns the build into a load on every future run. SKIP_BEAMER=1
# skips all four, so nothing is built at all. DB_IN_MEMORY=1 empties GATE_DB:
# the tools and scripts all omit --db_file for an empty path and build in RAM,
# so a drive with no room for 6.5 GB can still run every check.
if [ "${DB_IN_MEMORY:-0}" = "1" ]; then GATE_DB=""
else GATE_DB="${DB_FILE:-$OUT/chain.db}"; fi
DB_BUILD_S=0        # seconds gate_db spent building it, kept out of the check times

# -----------------------------------------------------------------------------
# The checks, in order: "name|tier|tags|one-line label".
#   tier  core   the necessary set, run by default: fast, and between them they
#                cover every binary and the key regressions;
#         extra  run with --all (the release gate), or by name, number or tag.
#   tags  the tools a check exercises; naming a tag runs every check that
#         carries it (see the header). The label is what gets printed.
# -----------------------------------------------------------------------------
ALL_STEPS=(
    "compile|core||make all, zero compiler warnings tolerated"
    "viewer|core|tools|the known synthetic solution scores 480/480"
    "rank|core|tools|measures agree with the viewer, --out verbatim, --rescore canonical"
    "rotate|extra|tools|a quarter-turn preserves every measure, four turns are the identity"
    "sink|extra|tools|--sink drops N rows, frees the frame it broke, and keeps the core intact"
    "distiller|extra|tools,diver|screen, finish, probe, select: boards recount, reruns and gzip input give the same bytes"
    "consensus|extra|tools|four turns of one board score identically, and --border_out runs"
    "annealer|extra|annealer|Stage A short run: BEST lines, a beamer-format --out CSV, and spins that match their comment"
    "annealer_refine|extra|annealer|Stage A warm start: every shipped row round-trips, and refining one cannot lose ground"
    "annealer_rows|extra|annealer|Stage A whole-file refine: every row in input order, thread-invariant, default --out"
    "annealer_decker|extra|annealer,finalizer|Stage A --double_decker: exact strip counts, witness boards the finalizer can load"
    "sort_rotations|extra|tools,annealer|both comment forms sort alike, and --max_top turns every row onto its own best side"
    "finalizer_synth|core|finalizer|REGRESSION: rediscovers the synthetic solution from row 10"
    "finalizer_rotations|extra|finalizer|re-imposes a matching rotations row's side assignment"
    "finalizer_determinism|extra|finalizer|one seed re-run reproduces the search exactly"
    "finalizer_top_lock|extra|finalizer|a clean border locks its top rows (--keep_ring: its ring); --backtrack_row and --end_dive reach the solution"
    "roundhouse_synth|core|roundhouse|REGRESSION: rebuilds the solution at strip widths 3 and 5"
    "roundhouse_two_rounds|extra|roundhouse|closes the board in two rounds, rotating between them"
    "roundhouse_cache|extra|roundhouse|4 rounds keep the known solution (open start, --keep_base, --trim, --no_edge; the beam alike at 1 and 4 threads); --keep_base reopens the block in round 4; --passes reverses and holds"
    "roundhouse_legal|extra|roundhouse|every emitted board is break-free and frame-legal; the final side grows back from its far end (--one_end: not)"
    "roundhouse_cw|extra|roundhouse|--cw mirrors the seed, so the spiral runs the other way round"
    "roundhouse_hold_band|extra|roundhouse|--hold_band keeps the far half of the final side and searches the near half (refused with 4 rounds); a search falling short writes its input (--emit_any: its result)"
    "roundhouse_columns|extra|roundhouse|--columns refills column windows from the bottom: skylines rebuilt to 480, rotated and mirrored, one listed window; --reflow writes every same-score re-tiling once"
    "backtracker_dives|extra|backtracker|greedy dives on the example board, plus an own-output round-trip"
    "backtracker_exhaustive|core|backtracker|exhaustive enumeration identical at 1 and 4 threads"
    "backtracker_stop_band|extra|backtracker|--stop_row/--stop_column emit exact, finalizer-shaped bands"
    "backtracker_release|extra|backtracker|--early_release stops N cells early in every order; --reverse moves the gate; --frame_last, 2sides/4sides too"
    "backtracker_resume|extra|backtracker,finalizer|--resume: sessions add up to one run node for node; each run releases the next board; dedup, --resume_score, readers"
    "backtracker_breakcount|extra|backtracker|break classes agree with the per-candidate scan they replaced; --edge_supply and --closing_cut keep the minimum"
    "backtracker_clues|extra|backtracker|--clue_center/--clue_corners force the hints on, or drop the board"
    "diver|core|diver|E555_diver finishes held boards: identical at 1 and 4 threads, scores recount, placed cells untouched; --solid too"
    "diver_reopen|extra|diver|E555_diver --reopen: never worse, one row per board, only the band changes; scrambled top rows come back 480/480; copies differ"
    "diver_prepare|extra|diver|E555_diver --holes/--pin_clue/--stop_row: lifted rows rebuilt with zero breaks, kept rows untouched, thread-independent; clue conflicts dropped; --prefix ids frame"
    "reflow|extra|reflow|E555_reflow fills lifted regions back to 480/480 and finds a known second core; --columns keeps one run of holes a column, --holes_only moves nothing else; no breaks, repeats searched once, identical at 1 and 4 threads"
    "whirlpool_lap|extra|backtracker,finalizer,tools|one whirlpool lap: turn, re-cut rows 0..5, re-grow to row 11"
    "clue_orient|extra|finalizer|a band carrying no clue is searched at all four orientations"
    "band_with_frame|extra|backtracker,finalizer|--with_frame carries all 60 frame cells, so the finalizer fixes the sides"
    "cpsat_chain|extra|cpsat|topper -> ender -> ender, each fed by the last; topper --solid proved, one piece more refuted"
    "ender_repair|core|cpsat,diver|REGRESSION: a scrambled synthetic solution comes back 480/480; a real board redives and comes back no worse"
    "beamer_micro|extra|beamer|random_edges micro-run: builds the real 6.4 GB database; no border runs twice"
    "beamer_backtrack_dive|extra|beamer,diver|--backtrack_row then --end_dive/--end_polish and --solid: legal cores, scores that recount, E555_diver replays them exactly; --lambda_reserve keeps the reserve for last"
    "beamer_exhaust_exact|extra|beamer|--exhaust_inner_color with a stop-row tolerance: the edge rules drop no board the faces-left check alone keeps; --blackwood's default checks, replaced by an explicit --exhaust_check"
    "beamer_min_col|extra|beamer|--backtrack_min_col: the column check drops no written board, random column 0 too; near-duplicate filter; --cap_top closes every filled row-14 cell; log and score line; --incomplete_top one-break rows; --backtrack_unlock_right H,R block with --incomplete_top and --max_partials; --emit_hinges"
    "beamer_resume|extra|beamer|a sweep stopped in its second border row and resumed writes exactly the uninterrupted sweep's boards"
    "scripts_parse|core|scripts|every shipped script parses, and passes only flags that exist"
    "example_finalizer|extra|finalizer,scripts|examples/02 re-grows the synthetic board"
    "example_roundhouse|extra|roundhouse,scripts|examples/03 refills one strip"
    "example_bothways|extra|finalizer,roundhouse,scripts|examples/06 runs --passes from both directions, ids intact"
    "example_cpsat|extra|cpsat,scripts|examples/04a, scout -> promote -> polish -> close"
    "example_backtracker|extra|backtracker,scripts|examples/05 dives on the example board"
    "example_diver|extra|diver,scripts|examples/10 finishes the row-12 partial into a complete board"
    "example_diver_reopen|extra|diver,scripts|examples/11 re-dives the seven 463s: one row each, none worse; unknown settings refused"
    "example_reflow|extra|reflow,scripts|examples/12 fills the row-12 partial to at most 14 empty cells"
    "pipeline_topper_sweep|extra|cpsat,scripts|pipeline/topper_sweep.sh through a two-pass plan"
    "example_beamer|extra|beamer,annealer,scripts|examples/01 both ways, random and annealed borders"
    "pipeline_full|extra|pipeline,scripts|pipeline/run_pipeline.sh, all seven stages"
    "pipeline_whirl_lap|extra|pipeline,scripts|pipeline/run_pipeline_whirlpool.sh, one lap end to end"
    "farm_pools|extra|pipeline|run_farm.py: file handling, spread(), and the spiral guard"
    "no_stray_output|core||no check left a file in the repository root"
)
TOTAL=${#ALL_STEPS[@]}

# -----------------------------------------------------------------------------
# Harness
# -----------------------------------------------------------------------------
STEP=""
fail() { echo "!!! FAILED at: $STEP -- $1"; exit 1; }

usage() {
    echo "usage: bash tests/run_tests.sh [--all | --list] [N | N-M | NAME | TAG]..."
    echo "       no argument runs the core checks; --all runs every check (the release gate);"
    echo "       a TAG (tools annealer finalizer roundhouse backtracker diver reflow beamer cpsat"
    echo "       scripts pipeline) runs every check carrying it. See the header of this file."
}

# step_field N FIELD -- field 1..4 (name, tier, tags, label) of check N.
step_field() { local e="${ALL_STEPS[$1 - 1]}"; echo "$e" | cut -d'|' -f"$2"; }

list_steps() {
    local i
    for ((i = 1; i <= TOTAL; i++)); do
        printf '%3d  %-5s %-22s %-28s %s\n' "$i" "$(step_field $i 2)" "$(step_field $i 1)" \
            "[$(step_field $i 3)]" "$(step_field $i 4)"
    done
}

# steps_tagged TAG -- the numbers of the checks carrying TAG.
steps_tagged() {
    local i
    for ((i = 1; i <= TOTAL; i++)); do
        case ",$(step_field $i 3)," in *",$1,"*) echo "$i" ;; esac
    done
}

# index_of TOKEN -- 1-based position of a step name, or nothing.
index_of() {
    local i
    for ((i = 1; i <= TOTAL; i++)); do
        [ "$(step_field $i 1)" = "$1" ] && { echo "$i"; return 0; }
    done
    return 0
}

# first_match GLOB... -- print the first path that exists, or nothing.
# Never write this as `$(ls GLOB 2>/dev/null | head -1)`: when the glob matches
# nothing, `ls` exits 2, `pipefail` promotes that to the pipeline's status and
# `set -e` kills the script -- which is exactly the case some checks below are
# trying to detect ("the roundhouse must emit nothing here"). An unmatched glob
# stays literal in bash, so `-e` is the test that works. Always returns 0.
first_match() { local f; for f in "$@"; do [ -e "$f" ] && { printf '%s\n' "$f"; return 0; }; done; return 0; }

# The database checks share one cache (GATE_DB). The first of them builds it
# here, once and on every core: left to the check's own command it would be
# built at that command's --threads, often 1 -- minutes instead of seconds.
# The beamer checks pin the settings they were written for, from before the
# measured defaults (PROJECT_E555.md 5.13): no centre clue (a clue run builds a
# database of its own), the old lambdas and selection, and per run the
# backtracker's old off / factor 2 / min_col 0 where it relies on them. Every
# beamer check passes its own --top_columns, and --emit_score with --end_dive.
OLDB=(--no_clue_center --lambda_J 1 --lambda_Mahalanobis 1 --pool_factor 64 --bc_window 7,7
      --bc_window_accept 1 --frac_rand 0.1)
OLDBT=(--backtrack_row_factor 2 --backtrack_min_col 0)

gate_db() {
    [ -n "$GATE_DB" ] && [ ! -s "$GATE_DB" ] || return 0
    local t0=$SECONDS
    echo "[gate] building the 6.4 GB chain database on $(nproc) threads, once for this run" \
         "(DB_FILE=path keeps it for later runs)"
    bin/E555_beamer data/seed_Edge5.txt data/borders_annealed_fix12.csv "${OLDB[@]}" --num_rows 1 \
        --top_bottoms 1 --top_columns 1 --beam_width 1 --stop_row 1 --threads "$(nproc)" \
        --db_file "$GATE_DB" --out_dir "$OUT/db_build" > "$OUT/db_build.log" \
        || { tail -5 "$OUT/db_build.log"; fail "building the chain database failed"; }
    DB_BUILD_S=$((DB_BUILD_S + SECONDS - t0))
}

# has_step N -- is check N in this run's selection?
has_step() { local i; for i in "${SEL[@]}"; do [ "$i" = "$1" ] && return 0; done; return 1; }

# The roundhouse partials that four checks share. Built on demand so that any
# one of those checks can be selected on its own.
rh_fixtures() {
    [ -s "$OUT/rh_rows12.csv" ] && return 0
    python3 - data/synth_solution_480.csv "$OUT/rh_rows12.csv" "$OUT/rh_rows10.csv" \
            "$OUT/rh_damaged.csv" "$OUT/rh_corebreak.csv" <<'EOF'
import sys
src, out12, out10, damaged, corebreak = sys.argv[1:6]
line = [l for l in open(src) if l.strip() and not l.lstrip().startswith(("#", "%"))][0]
f = [t.strip() for t in line.split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
def write(dst, p):
    with open(dst, "w") as fh:
        fh.write("board, 0, " + ", ".join(str(x) for x in p) + ", " + ", ".join(rot) + "\n")
for dst, keep_upto in ((out12, 12), (out10, 10)):
    write(dst, [x if x == 999 or x // 16 <= keep_upto else 999 for x in pos])
at = {pos[p]: p for p in range(256) if pos[p] != 999}
# Damaged: holes AND breaks, but only inside the band a W=3 run frees anyway.
# The core (rows 0..12) is untouched, so the run must ignore all of it.
d = list(pos)
for c in range(3, 8): d[at[14 * 16 + c]] = 999
a, b = at[13 * 16 + 2], at[13 * 16 + 9]
d[a], d[b] = d[b], d[a]
write(damaged, d)
# The mirror image: one swap INSIDE the core, which must be refused outright.
cb = list(pos)
a, b = at[4 * 16 + 6], at[4 * 16 + 11]
cb[a], cb[b] = cb[b], cb[a]
write(corebreak, cb)
print("ok: partials cut at rows 12 and 10, plus damaged and core-break variants")
EOF
}

# =============================================================================
# The checks
# =============================================================================

step_compile() {
    make clean >/dev/null
    make -j"$(nproc 2>/dev/null || echo 4)" all 2> "$OUT/warnings.txt"
    if [ -s "$OUT/warnings.txt" ]; then cat "$OUT/warnings.txt"; fail "compiler warnings"; fi
    echo "ok: 5 binaries, no warnings"
}

step_viewer() {
    python3 tools/E555_viewer.py data/synth_solution_480.csv --seed_file data/synth_seed.txt \
        --no_board --no_url > /dev/null   # parse check; the retired --no_url is ignored
    # Not piped into `grep -q`: the match is on line 5 of 43, so grep exits at
    # once, the viewer takes SIGPIPE on the rest of the board, and `pipefail`
    # turns that into a failed check -- a gate that goes red on a passing tool.
    python3 tools/E555_viewer.py data/synth_solution_480.csv --seed_file data/synth_seed.txt \
        --url_bucas > "$OUT/viewer.txt"
    grep -q "Correct edges : 480 / 480" "$OUT/viewer.txt" || fail "expected 480/480"
    grep -q "Solid pieces  : 256 / 256   (100.0%) , span -" "$OUT/viewer.txt" \
        || fail "expected 256/256 solid and no span"
    grep -q "^https://e2.bucas.name/#" "$OUT/viewer.txt" || fail "--url_bucas printed no URL"
    python3 tools/E555_viewer.py data/synth_solution_480.csv --seed_file data/synth_seed.txt \
        > "$OUT/viewer_nourl.txt"
    ! grep -q "bucas" "$OUT/viewer_nourl.txt" || fail "the URL is printed without --url_bucas"
    echo "ok: 480/480, 256 solid, URL only with --url_bucas"
}

# --rescore is the only writer in the repo that rewrites field 2 as the true
# matched-edge count, which is what makes a mixed corpus sortable by score.
step_rank() {
    python3 tools/E555_rank.py data/board_example_462.csv --seed_file data/seed_Edge5.txt \
        --out "$OUT/norm.csv" --rescore | grep -q "1 canonical row" \
        || fail "rank --rescore did not write 1 canonical row"
    fields=$(awk -F, 'NR==1{print NF}' "$OUT/norm.csv")
    [ "$fields" = "514" ] || fail "canonical row has $fields fields, want 514"
    score=$(cut -d, -f2 "$OUT/norm.csv")
    [ "$score" = "462" ] || fail "expected score 462, got $score"
    # the rewrite must preserve the board itself: last 512 fields unchanged
    cmp -s <(cut -d, -f3- "$OUT/norm.csv") \
           <(cut -d, -f3- data/board_example_462.csv) \
        || fail "--rescore altered the board, not just the score column"
    echo "ok: canonical score 462, board preserved"

    # rank must agree with the viewer's independent count, and re-emit verbatim
    python3 tools/E555_rank.py data/board_example_462.csv --csv > "$OUT/rank.csv"
    rscore=$(awk -F, 'NR==2{print $5}' "$OUT/rank.csv")   # solid
    rbreak=$(awk -F, 'NR==2{print $3}' "$OUT/rank.csv")   # breaks
    # solid: 18 breaks, 12 pieces cover them all (exact minimum cover); clean_b:
    # rows 0..11 hold no mismatch, the breaks on the seam above row 11 count
    # against row 12 only
    [ "$rscore" = "244" ] || fail "rank solid=$rscore, want 244"
    [ "$rbreak" = "18" ] || fail "rank breaks=$rbreak, want 18"
    rclean=$(awk -F, 'NR==2{print $11}' "$OUT/rank.csv")  # clean_b
    [ "$rclean" = "12" ] || fail "rank clean_b=$rclean, want 12"
    python3 tools/E555_viewer.py data/board_example_462.csv > "$OUT/view_462.txt"
    grep -q "Solid pieces  : 244 / 256   (95.3%) , span 5x15" "$OUT/view_462.txt" \
        || fail "the viewer's solid line does not read 244 solid, span 5x15"
    python3 tools/E555_rank.py data/board_example_462.csv --out "$OUT/rank_emit.csv" > /dev/null
    cmp -s data/board_example_462.csv "$OUT/rank_emit.csv" \
        || fail "rank --out did not reproduce the input row verbatim"
    echo "ok: rank agrees with the viewer (18 breaks, 244 solid, span 5x15, clean_b 12), --out is verbatim"

    # Same file name in two folders: the file column names the folder too. The
    # derived columns (appended after clues, so older positions hold): span 5x15
    # sorts as area 75, clean = the four sides' sum, breaks = mismatches + open.
    mkdir -p "$OUT/ra" "$OUT/rb"
    cp data/board_example_462.csv "$OUT/ra/b.csv"
    sed 's/^\([^,]*,[^,]*\),[^,]*,/\1,999,/' data/board_example_462.csv > "$OUT/rb/b.csv"
    python3 tools/E555_rank.py "$OUT/ra/b.csv" "$OUT/rb/b.csv" --sort span,clean \
        --csv > "$OUT/rank_span.csv"
    # file,row,id,breaks,...,span=$11,clean_b..r=$12-15,..,span_area=$18,clean,clean_max,
    # clusters,bad_cells,mismatches=$23,open=$24
    awk -F, '$1=="ra/b.csv" && $18==75 && $19==$12+$13+$14+$15 && $20==12 && $4==$23+$24 && $24==0 {a=1}
             $1=="rb/b.csv" && $24>0 && $4==$23+$24 {b=1}
             END {exit !(a && b)}' "$OUT/rank_span.csv" \
        || fail "rank: folder labels or span_area/clean/clean_max/mismatches/open are wrong"
    python3 tools/E555_rank.py "$OUT/ra/b.csv" --split span 80 "$OUT/rank_hi.csv" "$OUT/rank_lo.csv" \
        --quiet && [ ! -s "$OUT/rank_hi.csv" ] && [ -s "$OUT/rank_lo.csv" ] \
        || fail "rank --split span 80 did not put the 5x15 board below 80"
    echo "ok: rank labels folder/file, sorts and splits on span area and clean"

    # scarce counts the unplaced pieces, or the ones --scarce_box lifts: rows
    # 13-15 left unplaced and the same rows lifted from the whole board agree (2).
    awk -F, 'BEGIN{OFS=","} {for (i = 3; i <= 258; i++) if ($i >= 208 && $i != 999) $i = 999; print}' \
        data/board_example_462.csv > "$OUT/rank_top.csv"
    [ "$(python3 tools/E555_rank.py "$OUT/rank_top.csv" --field scarce)" = 2 ] &&
    [ "$(python3 tools/E555_rank.py data/board_example_462.csv --scarce_box 13:15,0:15 --field scarce)" = 2 ] &&
        ! python3 tools/E555_rank.py data/board_example_462.csv --sort scarce > /dev/null 2>&1 \
        || fail "rank scarce: unplaced rows 13-15 and --scarce_box 13:15,0:15 should both give 2"
    echo "ok: rank scarce counts the unplaced pieces or the --scarce_box ones"

    # A region given as a mask file is the same region as the rectangle it draws;
    # --complete keeps a board only if it places every cell of the region.
    local r c line
    for ((r = 0; r < 16; r++)); do
        line=
        for ((c = 0; c < 16; c++)); do line+="${line:+,}$(( r >= 4 && r <= 11 && c <= 11 ))"; done
        echo "$line"
    done > "$OUT/rank_mask.csv"
    sed 's/^\([^,]*,[^,]*\),[^,]*,/\1,999,/' data/board_example_462.csv > "$OUT/rank_holed.csv"
    cat data/board_example_462.csv "$OUT/rank_holed.csv" > "$OUT/rank_two.csv"
    python3 tools/E555_rank.py "$OUT/rank_two.csv" --diverse 2 --diversity_box 4:11,0:11 \
        --csv > "$OUT/rank_box.txt" 2> /dev/null
    python3 tools/E555_rank.py "$OUT/rank_two.csv" --diverse 2 --diversity_box "$OUT/rank_mask.csv" \
        --csv > "$OUT/rank_mask.txt" 2> /dev/null
    cmp -s "$OUT/rank_box.txt" "$OUT/rank_mask.txt" \
        || fail "a mask file and the rectangle it draws gave different agreements"
    python3 tools/E555_rank.py "$OUT/rank_two.csv" --complete "$OUT/rank_mask.csv" \
        --quiet --out "$OUT/rank_c1.csv" 2> /dev/null
    python3 tools/E555_rank.py "$OUT/rank_two.csv" --complete 0:15,0:15 \
        --quiet --out "$OUT/rank_c2.csv" 2> /dev/null
    [ "$(grep -c . "$OUT/rank_c1.csv")" = 2 ] && [ "$(grep -c . "$OUT/rank_c2.csv")" = 1 ] &&
        cmp -s "$OUT/rank_c2.csv" data/board_example_462.csv \
        || fail "--complete did not keep exactly the boards that place the whole region"
    # --group_diverse: of three boards with one id, two of them identical, the
    # two kept are the ones that differ, not the best two.
    cat data/board_example_462.csv "$OUT/rank_two.csv" > "$OUT/rank_three.csv"
    python3 tools/E555_rank.py "$OUT/rank_three.csv" --group_id --per_group 2 --group_diverse \
        --quiet --out "$OUT/rank_gd.csv" 2> /dev/null
    [ "$(grep -c . "$OUT/rank_gd.csv")" = 2 ] && grep -qxFf "$OUT/rank_holed.csv" "$OUT/rank_gd.csv" \
        || fail "--group_diverse did not keep the two different boards of the group"
    echo "ok: a mask region equals its rectangle; --complete drops the board with a hole; --group_diverse keeps a group's most different"
}

# A quarter-turn must move the board without changing it: same breaks, same
# solid count, transposed span. Four turns must return the original bytes.
# The distiller: screen -> finish -> probe -> select, every diver call seeded.
# A 12-board slice must give complete boards whose scores recount, and the same
# bytes from a fresh run on gzip input and from a resumed run (which spells out
# the default stage options and --threads 1: neither may force a fresh start);
# complete input boards must never come back worse; the plan must run the
# ender, without --holes. --prefix must name the boards, and --dry_run must
# stop at its [plan] line with nothing written (run_cycles.sh relies on both).
step_distiller() {
    head -12 data/E565_lowB_baseline.csv > "$OUT/dst_slice.csv"
    ( cd "$OUT" && python3 "$REPO/tools/E555_distiller.py" dst_slice.csv --top 2 \
        --out dst_a.csv > dst_a.log 2>&1 ) \
        || { tail -5 "$OUT/dst_a.log"; fail "the distiller exited nonzero"; }
    n=$(grep -c . "$OUT/dst_a.csv")
    [ "$n" = 2 ] || fail "--top 2 wrote $n rows"
    python3 - data/seed_Edge5.txt "$OUT/dst_a.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
for l in open(sys.argv[2]):
    f = [x.strip() for x in l.split(",")]
    pos, rot = list(map(int, f[-512:-256])), list(map(int, f[-256:]))
    if sorted(pos) != list(range(256)):
        sys.exit("!!! %s: not a complete board" % f[0])
    at = {pos[p]: p for p in range(256)}
    side = lambda x, d: seed[at[x]][(d + rot[at[x]]) % 4]
    m = sum(side(x, 1) == side(x + 1, 3) for x in range(256) if x % 16 < 15) \
      + sum(side(x, 0) == side(x + 16, 2) for x in range(240))
    if m != int(f[1]):
        sys.exit("!!! %s: score field %s, recount %d" % (f[0], f[1], m))
EOF
    gzip -c "$OUT/dst_slice.csv" > "$OUT/dst_slice.csv.gz"
    ( cd "$OUT" && python3 "$REPO/tools/E555_distiller.py" dst_slice.csv.gz --top 2 \
        --out dst_b.csv > dst_b.log 2>&1 ) || fail "the distiller failed on gzip input"
    cmp -s "$OUT/dst_a.csv" "$OUT/dst_b.csv" \
        || fail "a fresh run on the gzip copy wrote different boards"
    ( cd "$OUT" && python3 "$REPO/tools/E555_distiller.py" dst_slice.csv --top 2 \
        --out dst_a.csv --threads 1 --screen_dives 300 --finish_keep 0.5 --finish_dives 20000 \
        --finish_polish 5000 --probe_per_top 4 --max_agree 0.8 > dst_r.log 2>&1 ) \
        || fail "the resumed run exited nonzero"
    grep -q "resuming" "$OUT/dst_r.log" || fail "the rerun did not reuse its work directory"
    ! grep -q "E555_diver --" "$OUT/dst_r.log" || fail "the resumed run dived again"
    cmp -s "$OUT/dst_a.csv" "$OUT/dst_b.csv" || fail "the resumed run changed the boards"
    bash -n "$OUT/dst_a.plan.sh" || fail "the plan does not parse"
    grep -q "E555_ender.py" "$OUT/dst_a.plan.sh" || fail "the plan does not run the ender"
    ! grep -q -- "--holes" "$OUT/dst_a.plan.sh" || fail "the plan still passes --holes"

    # The first seven rows of best_463.csv: the original 463s, enough and fast.
    head -n 7 data/best_463.csv > "$OUT/dst_463.csv"
    ( cd "$OUT" && python3 "$REPO/tools/E555_distiller.py" dst_463.csv \
        --top 1 --prefix gate --out dst_c.csv > dst_c.log 2>&1 ) || fail "the distiller failed on complete boards"
    python3 tools/E555_rank.py "$OUT/dst_c.csv" --seed_file data/seed_Edge5.txt --csv \
        > "$OUT/dst_c_rank.csv"
    worse=$(awk -F, 'NR>1 && $4<463' "$OUT/dst_c_rank.csv" | head -1)
    [ -z "$worse" ] || fail "a complete 463 came back worse: $worse"
    grep -q '^gate_' "$OUT/dst_c.csv" || fail "--prefix gate did not name the boards gate_<id>"
    ( cd "$OUT" && python3 "$REPO/tools/E555_distiller.py" dst_slice.csv --top 2 \
        --out dst_d.csv --dry_run > dst_d.log 2>&1 ) || fail "--dry_run exited nonzero"
    grep -q '^\[plan\] screen' "$OUT/dst_d.log" && [ ! -e "$OUT/dst_d.csv" ] && [ ! -e "$OUT/dst_d_work" ] \
        || fail "--dry_run did not stop at its plan with nothing written"
    echo "ok: complete boards that recount; identical on gzip input and on resume;" \
         "no 463 made worse; the plan runs the ender without --holes;" \
         "--prefix names the boards; --dry_run stops at its plan"
}

step_rotate() {
    python3 tools/E555_rotate.py data/board_example_462.csv 0 \
        --seed_file data/seed_Edge5.txt --out "$OUT/rot0.csv" > /dev/null
    prev="$OUT/rot0.csv"
    for t in 1 2 3 4; do
        python3 tools/E555_rotate.py "$prev" 1 --seed_file data/seed_Edge5.txt \
            --out "$OUT/rot$t.csv" > /dev/null || fail "rotate failed at turn $t"
        prev="$OUT/rot$t.csv"
    done
    cmp -s "$OUT/rot0.csv" "$OUT/rot4.csv" \
        || fail "four quarter-turns did not return the original board"
    python3 tools/E555_rank.py "$OUT/rot0.csv" "$OUT/rot1.csv" "$OUT/rot2.csv" \
        "$OUT/rot3.csv" --seed_file data/seed_Edge5.txt --csv > "$OUT/rot_rank.csv"
    # columns: file,row,id,breaks,score,solid,placed,border,break_rows,break_cols,span
    awk -F, 'NR>1{b[$4]=1; s[$6]=1; sp[$11]=1}
             END{ if (length(b)!=1) exit 1
                  if (length(s)!=1) exit 2
                  if (length(sp)!=2) exit 3 }' "$OUT/rot_rank.csv" \
        || fail "a turn changed breaks/solid, or span did not transpose"
    # rank sorts its output, so look the two spans up by file name, not by row
    span_of() { awk -F, -v f="$1" 'NR>1 && $1==f {print $11}' "$OUT/rot_rank.csv"; }
    [ "$(span_of rot0.csv)" = "5x15" ] || fail "unrotated span is not 5x15"
    [ "$(span_of rot1.csv)" = "15x5" ] || fail "90-degree span did not transpose to 15x5"

    # --rotations turns a Stage A border's side assignment instead of a board.
    # Same identity law, and the spins it writes must be the ones the turned
    # board carries -- that equality is exactly what fin_rot_match compares.
    python3 tools/E555_rotate.py data/borders_annealed_fix12.csv 0 --rotations \
        --seed_file data/seed_Edge5.txt --out "$OUT/br0.csv" > /dev/null
    prev="$OUT/br0.csv"
    for t in 1 2 3 4; do
        python3 tools/E555_rotate.py "$prev" 1 --rotations --seed_file data/seed_Edge5.txt \
            --out "$OUT/br$t.csv" > /dev/null || fail "--rotations failed at turn $t"
        prev="$OUT/br$t.csv"
    done
    grep -v '^ *#' "$OUT/br0.csv" > "$OUT/br0.spins"
    grep -v '^ *#' "$OUT/br4.csv" > "$OUT/br4.spins"
    cmp -s "$OUT/br0.spins" "$OUT/br4.spins" \
        || fail "four --rotations turns did not return the original spins"
    n=$(grep -vc '^ *#' "$OUT/br0.csv")
    [ "$n" = 12 ] || fail "--rotations kept $n border rows of data/borders_annealed_fix12.csv, expected 12"

    python3 - "$OUT" <<'EOF' || exit 1
import csv, subprocess, sys
out = sys.argv[1]
def frame_spins(path):                     # {piece: rotation} over the 60 frame cells
    row = next(r for r in csv.reader(open(path))
               if r and not r[0].lstrip().startswith("#"))
    f = [x.strip() for x in row][-512:]
    pos, rot = [int(x) for x in f[:256]], [int(x) for x in f[256:]]
    return {p: rot[p] for p, v in enumerate(pos)
            if v != 999 and (v // 16 in (0, 15) or v % 16 in (0, 15))}
subprocess.run(["python3", "tools/E555_rank.py", "data/best_463.csv",
                "--seed_file", "data/seed_Edge5.txt", "--border_only",
                "--out", f"{out}/rr_full.csv"], check=True,
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
open(f"{out}/rr_board.csv", "w").write(open(f"{out}/rr_full.csv").readline())
sp = [0] * 256
for p, s in frame_spins(f"{out}/rr_board.csv").items():
    sp[p] = s
open(f"{out}/rr_row.csv", "w").write("000," + ",".join(str(x) for x in sp) + "\n")
for tool, src, dst, extra in (
        ("board", f"{out}/rr_board.csv", f"{out}/rr_board1.csv", []),
        ("row",   f"{out}/rr_row.csv",   f"{out}/rr_row1.csv",   ["--rotations"])):
    subprocess.run(["python3", "tools/E555_rotate.py", src, "1",
                    "--seed_file", "data/seed_Edge5.txt", "--out", dst] + extra,
                   check=True, stdout=subprocess.DEVNULL)
turned = frame_spins(f"{out}/rr_board1.csv")
row = next(r for r in csv.reader(open(f"{out}/rr_row1.csv"))
           if r and not r[0].lstrip().startswith("#"))
row = [int(v.strip()) for v in row][-256:]
bad = [p for p, s in turned.items() if row[p] != s]
if len(turned) != 60 or bad:
    print(f"!!! --rotations disagreed with the turned board on {len(bad)} of "
          f"{len(turned)} frame pieces", file=sys.stderr)
    raise SystemExit(1)
EOF
    echo "ok: rotation is lossless, span transposes, 4 turns = identity;"
    echo "    --rotations agrees with the turned board on all 60 frame spins"
}

step_sink() {
    # The first seven rows of best_463.csv: the original 463s these counts are of.
    head -n 7 data/best_463.csv > "$OUT/sink_463.csv"
    # --sink 0 must leave the rotate path byte for byte where it was.
    python3 tools/E555_rotate.py "$OUT/sink_463.csv" 1 --seed_file data/seed_Edge5.txt \
        --out "$OUT/sink_none.csv" > /dev/null
    python3 tools/E555_rotate.py "$OUT/sink_463.csv" 1 --sink 0 \
        --seed_file data/seed_Edge5.txt --out "$OUT/sink_zero.csv" > /dev/null
    cmp -s "$OUT/sink_none.csv" "$OUT/sink_zero.csv" \
        || fail "--sink 0 is not the identity"

    for d in 2 3; do
        python3 tools/E555_rotate.py "$OUT/sink_463.csv" 2 --sink $d \
            --seed_file data/seed_Edge5.txt --out "$OUT/sink$d.csv" \
            > "$OUT/sink$d.log" || fail "--sink $d failed"
    done
    # the shipped boards carry their 17 breaks in the top rows, so a 180-degree
    # turn puts them at the bottom and --sink 3 drops all but one of them.
    grep -q "6 of 7 clean" "$OUT/sink3.log" \
        || fail "--sink 3 no longer leaves 6 of 7 cores break-free"

    python3 - "$OUT" <<'EOF' || exit 1
import sys
sys.path.insert(0, "tools")
import E555_viewer as V, E555_rank as R
out, seed = sys.argv[1], V.load_seed(V.find_seed("data/seed_Edge5.txt"))
SIDE, UNP = V.SIDE, V.UNPLACED
grey = [sum(1 for x in e if x == 0) for e in seed]
for depth in (2, 3):
    rows = list(V.iter_records(f"{out}/sink{depth}.csv"))
    if len(rows) != 7:
        raise SystemExit(f"!!! --sink {depth} wrote {len(rows)} rows, expected 7")
    for idx, cid, sol, pos, rot in rows:
        board = V.build_board(pos, rot)          # also proves no two pieces collide
        empty = [r * SIDE + c for r in range(SIDE) for c in range(SIDE)
                 if board[r][c] is None]
        # --sink N opens row 0 and rows 15-N..15, and nothing else
        want = [0] + list(range(SIDE - 1 - depth, SIDE))
        if sorted({c // SIDE for c in empty}) != want or len(empty) != 16 * (depth + 2):
            raise SystemExit(f"!!! --sink {depth} row {idx}: opened {len(empty)} "
                             f"cell(s) in rows {sorted({c // SIDE for c in empty})}")
        # every piece still placed is legal where it sits: its grey sides are
        # exactly the sides of its cell that face out of the board
        for p in range(256):
            if pos[p] == UNP:
                continue
            shown = V.rotate_edges(seed[p], rot[p])
            faces = R.FRAME_SIDES.get(pos[p], ())
            if any((shown[d] == 0) != (d in faces) for d in range(4)):
                raise SystemExit(f"!!! --sink {depth} row {idx}: piece {p} shows "
                                 f"grey into the board at cell {pos[p]}")
        # and the freed pieces are exactly what the holes need, kind for kind --
        # 4 corners, borders for the ring, inner for the interior. Without this
        # the board is short a corner and can never be completed.
        need, have = {0: 0, 1: 0, 2: 0}, {0: 0, 1: 0, 2: 0}
        for c in empty:
            need[len(R.FRAME_SIDES.get(c, ()))] += 1
        for p in range(256):
            if pos[p] == UNP:
                have[grey[p]] += 1
        if need != have:
            raise SystemExit(f"!!! --sink {depth} row {idx}: holes need {need}, "
                             f"the sink freed {have}")
EOF

    # Sinks compose, which is what lets N be turned one notch at a time on a
    # file that has already been sunk.
    python3 tools/E555_rotate.py "$OUT/sink_463.csv" 2 --sink 1 \
        --seed_file data/seed_Edge5.txt --out "$OUT/sink_1a.csv" > /dev/null
    python3 tools/E555_rotate.py "$OUT/sink_1a.csv" 0 --sink 1 \
        --seed_file data/seed_Edge5.txt --out "$OUT/sink_1b.csv" > /dev/null
    cmp -s "$OUT/sink_1b.csv" "$OUT/sink2.csv" \
        || fail "--sink 1 twice did not give what --sink 2 gives once"

    # the centre clue moves with the board but its spin does not, so the filter
    # keeps only a board already carrying the spin of the cell it lands on.
    python3 tools/E555_rotate.py "$OUT/sink_463.csv" 0 --sink 4 --clue_center \
        --seed_file data/seed_Edge5.txt --out "$OUT/sink_clue.csv" > /dev/null \
        || fail "--clue_center dropped the one qualifying board"
    n=$(python3 tools/E555_rank.py "$OUT/sink_clue.csv" --seed_file data/seed_Edge5.txt --count)
    [ "$n" = 1 ] || fail "--clue_center kept $n of the 7 boards, expected 1"
    if python3 tools/E555_rotate.py "$OUT/sink_463.csv" 2 --sink 2 --clue_center \
            --seed_file data/seed_Edge5.txt --out "$OUT/sink_noclue.csv" \
            > /dev/null 2>&1; then
        fail "--clue_center kept a board at a setting where none qualifies"
    fi

    for bad in "--sink 15" "--sink 2 --rotations" \
               "--sink 2 --holes data/holes_open_border_TR.csv"; do
        if python3 tools/E555_rotate.py "$OUT/sink_463.csv" 0 $bad \
                --seed_file data/seed_Edge5.txt --out "$OUT/sink_bad.csv" \
                > /dev/null 2>&1; then
            fail "'$bad' was accepted"
        fi
    done

    echo "ok: --sink opens row 0 and the top N+1 rows and nothing else, every"
    echo "    surviving piece is frame-legal, the freed pieces balance the holes"
    echo "    kind for kind, sinks compose, and --clue_center keeps 1 of 7"
}

# --verbose: the BEST lines grepped below are verbose-only, the default being
# one summary line per restart.
# The consensus ranker pools boards across the four clue frames, so the error
# that matters is a wrong canonicalisation: it would leave every number
# plausible and every ranking meaningless. The test is an identity. One board
# and its three quarter-turns are the SAME board once canonicalised, so they
# have to score bit for bit alike -- and the band --best_top picks has to be
# the band rotate_cell actually sends the top rows to, checked against the map
# rather than against the tool's own table.
step_consensus() {
    # The first seven rows of best_463.csv: the original 463s, none of them
    # clued (the later rows carry the centre clue).
    head -n 7 data/best_463.csv > "$OUT/cons_463.csv"
    python3 - "$OUT/cons_463.csv" "$OUT/cons_clued.csv" <<'EOF' || exit 1
import sys, csv
sys.path.insert(0, "tools")
import E555_viewer as V
# These seven boards carry no clue, and this tool reads nothing else. Piece 138 and
# cell (7,7) are both interior, so planting the centre clue by swapping leaves
# every frame piece where it was and the board frame-legal.
w = csv.writer(open(sys.argv[2], "w", newline=""), lineterminator="\n")
n = 0
for raw in csv.reader(open(sys.argv[1], newline="")):
    rec = V.parse_row(raw)
    if rec is None:
        continue
    cid, sol, pos, rot = rec
    cell, piece, spin = 7 * 16 + 7, 138, 0
    other = next((p for p, c in enumerate(pos) if c == cell), None)
    if other is not None and other != piece:
        pos[other], pos[piece] = pos[piece], cell
        rot[other], rot[piece] = rot[piece], spin
    # Two rows of best_463.csv share a config_id, and the identity below
    # groups the four turns of one board by id -- so number them here.
    w.writerow([f"{cid}_c{n}", sol] + pos + rot)
    n += 1
assert n == 7, n
EOF
    : > "$OUT/cons_corpus.csv"
    for k in 0 1 2 3; do
        python3 tools/E555_rotate.py "$OUT/cons_clued.csv" $k \
            --out "$OUT/cons_rot$k.csv" > /dev/null
        cat "$OUT/cons_rot$k.csv" >> "$OUT/cons_corpus.csv"
    done
    n=$(python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" --count)
    [ "$n" = "28" ] || fail "--count saw $n clued boards, want 28"

    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" \
        --seed_file data/seed_Edge5.txt --csv --quiet > "$OUT/cons_rank.csv"
    python3 - "$OUT/cons_rank.csv" <<'EOF' || exit 1
import sys, csv, collections
rows = list(csv.DictReader(open(sys.argv[1])))
assert len(rows) == 28, len(rows)
# The identity: a board and its three turns canonicalise to one board, so the
# four have to agree on every measure. Grouped by the id the turns share.
by = collections.defaultdict(list)
for r in rows:
    by[r["id"]].append(r)
assert len(by) == 7, sorted(by)
for cid, group in by.items():
    assert len(group) == 4, (cid, len(group))
    assert sorted(int(r["orient"]) for r in group) == [0, 1, 2, 3], cid
    for k in ("lift", "logp", "rank", "top1", "cells"):
        vals = {r[k] for r in group}
        assert len(vals) == 1, f"{cid}: {k} differs across turns: {vals}"
print("ok: each board and its three quarter-turns score identically")
EOF

    # --out is verbatim, in the input's own un-rotated frame: the same bytes back.
    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" --quiet \
        --out "$OUT/cons_emit.csv"
    cmp -s <(sort "$OUT/cons_corpus.csv") <(sort "$OUT/cons_emit.csv") \
        || fail "--out did not reproduce the input rows verbatim"

    # The band --best_top scores against must be the band the rotation map
    # really sends the top rows to, for each of the four clue frames.
    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" \
        --best_top --csv --quiet > "$OUT/cons_top.csv"
    python3 - "$OUT/cons_top.csv" <<'EOF' || exit 1
import sys, csv
sys.path.insert(0, "tools")
import E555_rotate as RT
NAMES = ("TOP", "RIGHT", "BOTTOM", "LEFT")
def band_of(k):
    """Where rows 11..15 land after k quarter-turns clockwise, from the map."""
    dst = {divmod(RT.rotate_cell(r * 16 + c, k), 16)
           for r in range(11, 16) for c in range(16)}
    rows, cols = {a for a, _ in dst}, {b for _, b in dst}
    if len(rows) == 5:
        return "TOP" if min(rows) == 11 else "BOTTOM"
    return "RIGHT" if min(cols) == 11 else "LEFT"
for r in csv.DictReader(open(sys.argv[1])):
    o = int(r["orient"])
    want = band_of((4 - o) % 4)          # the turn that canonicalises it
    assert r["band"] == want, (o, r["band"], want)
print("ok: --best_top scores each clue frame against the band the map gives it")
EOF

    # --border_out must produce rows the rest of the toolkit accepts as borders:
    # the 14/14/14/14-plus-four-corners partition E555_database.c's
    # classify_deal_from_rotations demands. --BL/--BR/--TR/--TL pin all four
    # corners, which leaves exactly ONE corner class and so exactly one row.
    # Two seconds of search reaches a legal partition; the trail floor is not
    # the point here.
    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" \
        --border_out "$OUT/cons_border.csv" --border_time 2 --min_trails 1 \
        --BL 1 --BR 2 --TR 0 --TL 3 --min_corner_boards 1 \
        --quiet > "$OUT/cons_border.log" 2>&1
    rows=$(grep -c '^c0,' "$OUT/cons_border.csv")
    [ "$rows" = "1" ] || fail "--border_out with all four corners pinned wrote $rows rows, want 1"
    python3 tools/E555_rotate.py --rotations "$OUT/cons_border.csv" 0 \
        --out "$OUT/cons_border_rot.csv" > "$OUT/cons_border_rot.log"
    grep -q "1 border row(s) turned" "$OUT/cons_border_rot.log" \
        || { cat "$OUT/cons_border_rot.log"; fail "the emitted border is not a legal 14/14/14/14 partition"; }
    echo "ok: --border_out wrote a border the rotations reader accepts"

    # THE FAIRNESS TEST. Scoring each board on its own placed cells ranks a
    # pool largely BY STOP ROW: the higher rows carry less consensus, so every
    # extra placed cell drags a board's mean down. Measured on this exact
    # fixture, all seven row-10 copies outranked all seven row-11 copies of the
    # SAME boards. --cells common must make the twins identical -- and --cells
    # placed must still separate them, or the flag has quietly stopped working
    # and a one-sided test would not notice.
    python3 - "$OUT/cons_clued.csv" "$OUT/cons_twins.csv" <<'EOF' || exit 1
import sys, csv
sys.path.insert(0, "tools")
import E555_viewer as V
w = csv.writer(open(sys.argv[2], "w", newline=""), lineterminator="\n")
n = 0
for idx, cid, sol, pos, rot in V.iter_records(sys.argv[1]):
    for stop in (10, 11):
        p = [c if c != 999 and c // 16 <= stop else 999 for c in pos]
        r = [rot[i] if p[i] != 999 else 0 for i in range(256)]
        w.writerow([f"b{n // 2}@{stop}", sol] + p + r)
        n += 1
assert n == 14, n
EOF
    for mode in common placed; do
        python3 tools/E555_extract_consensus.py "$OUT/cons_twins.csv" \
            --cells $mode --csv --quiet > "$OUT/cons_twins_$mode.csv"
    done
    python3 - "$OUT/cons_twins_common.csv" "$OUT/cons_twins_placed.csv" <<'EOF' || exit 1
import sys, csv, collections
def twins(path):
    by = collections.defaultdict(dict)
    for r in csv.DictReader(open(path)):
        name, stop = r["id"].split("@")
        by[name][stop] = r
    assert len(by) == 7, sorted(by)
    return by
common, placed = twins(sys.argv[1]), twins(sys.argv[2])
for name, pair in common.items():
    assert pair["10"]["lift"] == pair["11"]["lift"], \
        f"--cells common: {name} scored {pair['10']['lift']} at row 10 and " \
        f"{pair['11']['lift']} at row 11; the stop row still reaches the score"
    assert pair["10"]["cells"] == pair["11"]["cells"], name
assert any(p["10"]["lift"] != p["11"]["lift"] for p in placed.values()), \
    "--cells placed no longer separates the stop rows, so the common-cell " \
    "test above is proving nothing"
print("ok: --cells common makes a board's stop row invisible to the score, "
      "and --cells placed still does not")
EOF

    # --border_out emits one row per corner class, and each row has to SEAT the
    # corners its own comment claims. Get that mapping wrong -- CLI order BL BR
    # TR TL against the annealer's TL TR BR BL -- and every number downstream
    # still looks healthy while the border is wrong.
    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" \
        --border_out "$OUT/cons_classes.csv" --min_corner_boards 4 \
        --border_time 6 --min_trails 1 --quiet > "$OUT/cons_classes.log" 2>&1
    python3 tools/E555_rotate.py --rotations "$OUT/cons_classes.csv" 0 \
        --out "$OUT/cons_classes_rot.csv" > "$OUT/cons_classes_rot.log"
    grep -q "border row(s) turned" "$OUT/cons_classes_rot.log" \
        || { cat "$OUT/cons_classes_rot.log"; fail "an emitted class row is not a legal partition"; }
    python3 - "$OUT/cons_classes.csv" <<'EOF' || exit 1
import sys, re
sys.path.insert(0, "tools")
import E555_viewer as V
seed = V.load_seed("data/seed_Edge5.txt")
N, E, S, W = 0, 1, 2, 3
WHERE = {frozenset((S, W)): "BL", frozenset((S, E)): "BR",
         frozenset((N, E)): "TR", frozenset((N, W)): "TL"}
claims, rows = [], []
for line in open(sys.argv[1]):
    if line.startswith("#"):
        m = re.match(r"#  (BL=\d+ BR=\d+ TR=\d+ TL=\d+)", line)
        if m:
            claims.append({k: int(v) for k, v in
                           (kv.split("=") for kv in m.group(1).split())})
    elif line.strip():
        rows.append([int(x) for x in line.split(",")[1:]])
assert rows and len(rows) == len(claims), (len(rows), len(claims))
for i, (claim, spins) in enumerate(zip(claims, rows)):
    seat = {}
    for pid, e in enumerate(seed):
        shown = V.rotate_edges(e, spins[pid])
        grey = frozenset(d for d in range(4) if shown[d] == 0)
        if len(grey) == 2:
            seat[WHERE[grey]] = pid
    assert seat == claim, f"row {i}: claimed {claim}, seated {seat}"
print(f"ok: {len(rows)} corner-class row(s), each seating the corners it claims")
EOF

    # --border_out also lays the 60 border pieces onto their cells, as a board
    # the finalizer can lock. The rotations row only says which SIDE each piece
    # belongs on; turning that into a frame means choosing one Euler trail per
    # side, and a side walked backwards would still pass every structural check
    # while handing Stage C a broken border. rank.py is the independent judge:
    # border==60 is only reachable when all 60 cells are placed, frame-legal,
    # and every one of the 60 seams matches.
    frame="$OUT/cons_border_frame.csv"
    [ -s "$frame" ] || fail "--border_out wrote no companion frame file"
    for field in border score placed; do
        got=$(python3 tools/E555_rank.py "$frame" --field "$field")
        [ "$got" = "60" ] || fail "the laid-out frame has $field=$got, want 60"
    done
    nb=$(grep -c '^c' "$OUT/cons_border.csv")
    nf=$(grep -c '^c' "$frame")
    [ "$nb" = "$nf" ] || fail "$nb border row(s) but $nf frame row(s); they must correspond"
    fields=$(grep -v '^#' "$frame" | head -1 | awk -F, '{print NF}')
    [ "$fields" = "514" ] || fail "frame row has $fields fields, want 514"

    # The finalizer itself is NOT run here. --finalize_from 0 locks only row 0,
    # so it rebuilds essentially the whole 6.44 GB inner database -- 68 of the
    # 80 seconds that invocation costs, for an assertion this check already
    # makes: fin_pos_border_complete() tests exactly that row 0, row 15, column
    # 0 and column 15 are occupied, and border==60 above is strictly stronger
    # (it needs those 60 cells placed, frame-legal AND every seam matched).
    # The end-to-end run was done by hand and reported mode=fixed, lock rows
    # 0..0, 145053 boards grown from row 1.
    echo "ok: the laid-out frame is a clean 60-seam border, 1:1 with the rotations rows"

    # No class can clear the default bar on a 28-board fixture, and that must be
    # a refusal with the largest count named -- not a border built from noise.
    if python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" \
            --border_out "$OUT/cons_noise.csv" > "$OUT/cons_noise.log" 2>&1; then
        fail "--border_out emitted a border with no class clearing --min_corner_boards"
    fi
    grep -q "no corner class has the --min_corner_boards" "$OUT/cons_noise.log" \
        || { tail -3 "$OUT/cons_noise.log"; fail "the min_corner_boards refusal did not fire"; }

    # The corner filter selects in the canonical frame, and an unplaced corner
    # cannot contradict it.
    python3 tools/E555_extract_consensus.py "$OUT/cons_corpus.csv" --BL 1 --BR 2 \
        --csv --quiet > "$OUT/cons_bl.csv"
    kept=$(($(wc -l < "$OUT/cons_bl.csv") - 1))
    [ "$kept" -gt 0 ] && [ "$kept" -lt 28 ] \
        || fail "--BL/--BR kept $kept of 28 boards, expected a proper subset"
    echo "ok: corner classes, the seating check, and the corner filter"

    # A corpus with no centre clue is refused, loudly and nonzero: the whole
    # tool rests on being able to read a board's clue frame.
    if python3 tools/E555_extract_consensus.py "$OUT/cons_463.csv" \
            > "$OUT/cons_unclued.log" 2>&1; then
        fail "an unclued corpus was accepted"
    fi
    grep -q "no board in the input carries the centre clue" "$OUT/cons_unclued.log" \
        || fail "the unclued corpus failed for the wrong reason"
    echo "ok: an unclued corpus is refused"
}

step_annealer() {
    rm -f "$OUT/rotations.csv"
    python3 -u src/A_border/E555_edge_annealer.py data/seed_Edge5.txt \
        --restarts 2 --steps 3000 --rng_seed 42 --verbose \
        --out "$OUT/rotations.csv" > "$OUT/annealer.log"
    grep -c "^BEST," "$OUT/annealer.log" | grep -q "^2$" || fail "expected 2 BEST lines"
    python3 - "$OUT/rotations.csv" <<'EOF' || exit 1
import sys
rows = [l for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
assert len(rows) == 2, f"expected 2 data rows, got {len(rows)}"
for l in rows:
    f = l.replace(","," ").split()
    spins = [int(x) for x in f[1:]]
    assert len(spins) == 256, f"need id+256 spins, got {len(spins)}"
    assert all(0 <= s <= 3 for s in spins), "spin out of range"
    assert spins[60:] == [0]*196, "inner pads must be zero"
print("ok: 2 beamer-format rotation rows")
EOF

    # The spins are the deliverable and the comment is the only description of
    # them, so they have to agree: reconstruct each row's border from its spins
    # alone and recompute the four counts. This is what catches a best recorded
    # from a CANDIDATE swap whose rotation vector was assembled wrongly -- the
    # counts would still look plausible, and Stage B would search a border
    # nobody scored. Corner swaps and edge swaps both take that path.
    python3 - "$OUT/rotations.csv" <<'EOF' || exit 1
import re, sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi    = {p.id: p for p in pieces}
cap    = A.build_inner_capacity(pieces)
cfg    = A.AnnealingConfig()
rows   = A.read_rotations(sys.argv[1])
assert len(rows) == 2, f"expected 2 rows, got {len(rows)}"
for i, (spins, comment, lineno) in enumerate(rows):
    state = A._build_run_state(pbi, *A.border_from_spins(pbi, spins), cap, cfg)
    got  = {A.SIDE_NAMES[s]: state.evals[s].euler_count for s in A.Side}
    want = A.counts_in_comment(comment)
    assert want == got, f"row {i} (line {lineno}): comment {want} != spins {got}"
print("ok: both rows' spins reproduce the counts their comments claim")
EOF
}

# --input hands the annealer a border it did not find itself, which means two
# things can now go wrong silently. A row reconstructed against the wrong seed
# file would anneal a different board than the one named -- so the four trail
# counts are recomputed from the spins and checked against the comment, and
# that check is what this step exercises on every shipped row. And a warm run
# that came back WORSE than its input would quietly poison a refined pool: the
# starting border is seeded as the restart's first best precisely so it cannot,
# and the run summary states the count, so the guarantee is asserted, not
# assumed. Uses data/borders_annealed_fix12.csv, which is shipped (so this step
# consumes no other step's artifacts) and carries the older comma comment form,
# so the two-form comment reader is covered here too.
step_annealer_refine() {
    local IN=data/borders_annealed_fix12.csv
    local A=src/A_border/E555_edge_annealer.py
    rm -f "$OUT/refined.csv"

    python3 - "$IN" <<'EOF' || exit 1
import sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi    = {p.id: p for p in pieces}
cap    = A.build_inner_capacity(pieces)
cfg    = A.AnnealingConfig()
rows   = A.read_rotations(sys.argv[1])
assert len(rows) == 12, f"expected 12 data rows, got {len(rows)}"
for i, (spins, comment, lineno) in enumerate(rows):
    edge_side, corner_pos = A.border_from_spins(pbi, spins)
    per = {s: sum(1 for v in edge_side.values() if v == s) for s in A.Side}
    assert all(per[s] == A.EDGE_PER_SIDE for s in A.Side), f"row {i}: {per}"
    assert len(set(corner_pos.values())) == 4, f"row {i}: corners {corner_pos}"
    state = A._build_run_state(pbi, edge_side, corner_pos, cap, cfg)
    got  = {A.SIDE_NAMES[s]: state.evals[s].euler_count for s in A.Side}
    want = A.counts_in_comment(comment)
    assert want is not None, f"row {i} (line {lineno}): comma-form counts not read"
    assert want == got, f"row {i} (line {lineno}): comment {want} != recomputed {got}"
    assert A.hard_penalty(state.evals, state.inward_tally, cap, cfg) == 0.0, \
        f"row {i}: reconstructed border is not feasible"
print(f"ok: {len(rows)} legacy-form rows round-trip through their spins")
EOF

    # Naming a row that is not there, and naming the corners twice, are both
    # refusals -- a warm start that silently fell back to row 0 or to random
    # corners would be worse than no warm start at all.
    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --row 99 \
        --restarts 1 --steps 1 > "$OUT/refine_row99.log" 2>&1 \
        && fail "--row 99 was accepted"
    grep -q "12 data row" "$OUT/refine_row99.log" \
        || fail "--row out of range did not say how many rows the file holds"
    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --fix_corners 1 \
        --restarts 1 --steps 1 > "$OUT/refine_clash.log" 2>&1 \
        && fail "--fix_corners together with --input was accepted"
    python3 -u "$A" data/seed_Edge5.txt --row 2 \
        --restarts 1 --steps 1 > "$OUT/refine_norow.log" 2>&1 \
        && fail "--row without --input was accepted"

    # The schedule is probed once in the parent, so it must depend on
    # --rng_seed alone: same seed, same sigma, whatever the thread count.
    # Every run names --out: without it the borders would land beside $IN.
    for t in 1 2; do
        python3 -u "$A" data/seed_Edge5.txt --input "$IN" --row 1 --rng_seed 42 \
            --threads "$t" --restarts 1 --steps 1 --out "$OUT/refine_sigma$t.csv" \
            2>&1 | grep "move scale sigma"
    done > "$OUT/refine_sigma.txt"
    [ "$(sort -u "$OUT/refine_sigma.txt" | wc -l)" = "1" ] \
        || { cat "$OUT/refine_sigma.txt"; fail "the probe is not reproducible"; }
    grep -q "polishing:" "$OUT/refine_sigma.txt" \
        || { cat "$OUT/refine_sigma.txt"; fail "a row already suited to these weights did not get the polishing schedule"; }

    # The same row, scored against targets it was never annealed for, is not a
    # refinement target any more and must get the cold schedule instead. This
    # is the one branch the polish/search rule exists to make: a cool schedule
    # here sat stuck 35 points below what a hot one reached.
    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --row 1 --restarts 1 --steps 1 \
        --target_scale 250 --w_top 60 --w_right 20 --w_bottom 20 --w_left 1 \
        --out "$OUT/refine_search.csv" > "$OUT/refine_search.log" 2>&1 || { cat "$OUT/refine_search.log"; fail "target-mode warm start failed"; }
    grep -q "schedule: searching:" "$OUT/refine_search.log" \
        || { grep schedule "$OUT/refine_search.log"; fail "a row far from these weights still got the polishing schedule"; }

    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --row 1 \
        --restarts 3 --steps 4000 --rng_seed 42 --threads 2 \
        --out "$OUT/refined.csv" > "$OUT/refine.log" 2>&1 \
        || { cat "$OUT/refine.log"; fail "the refine run failed"; }
    grep -q "3/3 restarts matched or beat the input row" "$OUT/refine.log" \
        || { cat "$OUT/refine.log"; fail "a refinement lost ground against its input"; }

    python3 - "$OUT/refined.csv" "$IN" <<'EOF' || exit 1
import sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi    = {p.id: p for p in pieces}
cap    = A.build_inner_capacity(pieces)
cfg    = A.AnnealingConfig()
src    = A.read_rotations(sys.argv[2])
base   = A._build_run_state(pbi, *A.border_from_spins(pbi, src[1][0]), cap, cfg).score

rows = A.read_rotations(sys.argv[1])
assert len(rows) == 3, f"expected 3 refined rows, got {len(rows)}"
raw = [l.rstrip("\n") for l in open(sys.argv[1]) if l.lstrip().startswith("#")]
assert any("input=" in l and "row=1" in l for l in raw), "the # run marker lost --input/--row"
for i, (spins, comment, lineno) in enumerate(rows):
    assert "From=" in comment and ":row1" in comment, f"row {i}: no provenance: {comment}"
    assert spins[60:] == [0] * 196, f"row {i}: inner pads must stay zero"
    state = A._build_run_state(pbi, *A.border_from_spins(pbi, spins), cap, cfg)
    assert A.hard_penalty(state.evals, state.inward_tally, cap, cfg) == 0.0, \
        f"row {i}: emitted an unusable border"
    got  = {A.SIDE_NAMES[s]: state.evals[s].euler_count for s in A.Side}
    want = A.counts_in_comment(comment)
    assert want == got, f"row {i}: comment {want} != recomputed {got}"
    assert state.score >= base - 1e-12, \
        f"row {i}: scored {state.score:.4f} below its input's {base:.4f}"
print(f"ok: 3 refined rows, all provenant and none below the input's {base:.4f}")
EOF
}

# --input without --row refines the WHOLE file: every row gets --restarts
# restarts on a shared pool and the best of them is written back, one row per
# input row. Three things can go wrong quietly there. The rows can come back
# out of order -- the pool finishes jobs in any order it likes -- so the output
# is checked row by row against its provenance, and a 1-worker run against a
# 4-worker one. A row can come back as something --row N would never have
# given, which would make the result unreproducible -- so row 5 is checked
# against a --row 5 run at the same seed. And without --out the borders used
# to go nowhere at all: the default file is checked for both a warm and a cold
# run. Works on a copy of data/borders_annealed_fix12.csv inside $OUT, so the
# default FILE_refined.csv lands there too.
step_annealer_rows() {
    local A=src/A_border/E555_edge_annealer.py
    local IN="$OUT/rows_in.csv"
    cp data/borders_annealed_fix12.csv "$IN"
    rm -f "$OUT/rows_in_refined.csv" "$OUT"/rows_t*.csv "$OUT/rows_one.csv"
    rm -rf "$OUT/rows_cold"

    # No --out: the rows must land in rows_in_refined.csv, beside the input.
    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --restarts 2 --steps 3000 \
        --rng_seed 42 --threads 3 > "$OUT/rows.log" 2>&1 \
        || { cat "$OUT/rows.log"; fail "the whole-file refine failed"; }
    [ -s "$OUT/rows_in_refined.csv" ] \
        || { cat "$OUT/rows.log"; fail "no --out, and no default rows_in_refined.csv was written"; }
    grep -q "12/12 rows matched or beat their input row" "$OUT/rows.log" \
        || { cat "$OUT/rows.log"; fail "a row lost ground against its input"; }
    [ "$(grep -cE '^  row +[0-9]+  (polish|search)  score=.* -> .*TOP [0-9]+->[0-9]+ \([-+][0-9]+\)' "$OUT/rows.log")" = 12 ] \
        || { cat "$OUT/rows.log"; fail "expected 12 per-row lines with each side's trail change"; }

    python3 - "$OUT/rows_in_refined.csv" "$IN" <<'EOF' || exit 1
import sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi    = {p.id: p for p in pieces}
cap    = A.build_inner_capacity(pieces)
cfg    = A.AnnealingConfig()
score  = lambda spins: A._build_run_state(pbi, *A.border_from_spins(pbi, spins), cap, cfg)

src  = A.read_rotations(sys.argv[2])
rows = A.read_rotations(sys.argv[1])
assert len(rows) == len(src) == 12, f"expected 12 rows back, got {len(rows)}"
ids = [l.split(",", 1)[0] for l in open(sys.argv[1])
       if l.strip() and not l.lstrip().startswith("#")]
assert ids == [f"r{i}" for i in range(12)], f"row ids out of order: {ids}"
for i, (spins, comment, lineno) in enumerate(rows):
    assert comment.rstrip().endswith(f"From={sys.argv[2]}:row{i}"), \
        f"line {lineno}: expected row {i}'s provenance, got: {comment}"
    assert spins[60:] == [0] * 196, f"row {i}: inner pads must stay zero"
    state = score(spins)
    assert A.hard_penalty(state.evals, state.inward_tally, cap, cfg) == 0.0, \
        f"row {i}: emitted an unusable border"
    got  = {A.SIDE_NAMES[s]: state.evals[s].euler_count for s in A.Side}
    want = A.counts_in_comment(comment)
    assert want == got, f"row {i}: comment {want} != recomputed {got}"
    base = score(src[i][0]).score
    assert state.score >= base - 1e-12, \
        f"row {i}: scored {state.score:.4f} below its input's {base:.4f}"
print("ok: 12 rows back in input order, each provenant, consistent and no worse than its input")
EOF

    # The pool must not decide the order, or anything else: 1 worker and 4
    # have to write the same rows, byte for byte, once the dated markers go.
    for t in 1 4; do
        python3 -u "$A" data/seed_Edge5.txt --input "$IN" --restarts 2 --steps 3000 \
            --rng_seed 42 --threads "$t" --out "$OUT/rows_t$t.csv" > "$OUT/rows_t$t.log" 2>&1 \
            || { cat "$OUT/rows_t$t.log"; fail "the --threads $t whole-file refine failed"; }
        grep -v '^# run' "$OUT/rows_t$t.csv" > "$OUT/rows_t$t.body"
    done
    cmp -s "$OUT/rows_t1.body" "$OUT/rows_t4.body" \
        || fail "--threads 1 and --threads 4 wrote different rows"
    grep -v '^# run' "$OUT/rows_in_refined.csv" | cmp -s - "$OUT/rows_t1.body" \
        || fail "--threads 3 and --threads 1 wrote different rows"
    echo "ok: 1, 3 and 4 workers write identical rows"

    # Each row runs exactly as --row N would, so any row can be reproduced alone.
    python3 -u "$A" data/seed_Edge5.txt --input "$IN" --row 5 --restarts 2 --steps 3000 \
        --rng_seed 42 --out "$OUT/rows_one.csv" > "$OUT/rows_one.log" 2>&1 \
        || { cat "$OUT/rows_one.log"; fail "the --row 5 run failed"; }
    python3 - "$OUT/rows_t1.csv" "$OUT/rows_one.csv" <<'EOF' || exit 1
import sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi    = {p.id: p for p in pieces}
cap    = A.build_inner_capacity(pieces)
cfg    = A.AnnealingConfig()
score  = lambda spins: A._build_run_state(pbi, *A.border_from_spins(pbi, spins), cap, cfg).score

whole = A.read_rotations(sys.argv[1])
one   = A.read_rotations(sys.argv[2])
assert len(one) == 2, f"expected the 2 restarts of --row 5, got {len(one)}"
best  = max(one, key=lambda r: score(r[0]))      # max keeps the first of a tie
assert whole[5][0] == best[0], "row 5 of the whole-file run is not the best of --row 5"
print("ok: row 5 of the whole-file run is exactly the best of --row 5")
EOF

    # A cold run without --out writes rotations.csv in the working directory.
    # Run from inside $OUT so the repository root stays clean.
    mkdir -p "$OUT/rows_cold"
    ( cd "$OUT/rows_cold" && python3 -u "$REPO/$A" "$REPO/data/seed_Edge5.txt" \
        --restarts 1 --steps 500 --rng_seed 42 --threads 1 > cold.log 2>&1 ) \
        || { cat "$OUT/rows_cold/cold.log"; fail "the cold run without --out failed"; }
    grep -q '^# run ' "$OUT/rows_cold/rotations.csv" 2>/dev/null \
        || fail "a cold run without --out did not write rotations.csv"
    echo "ok: without --out, a cold run writes rotations.csv where it runs"
}

# --double_decker scores sides as two-tall strips and writes, beside every
# border, a witness board of the outer two rings. Everything about that is easy
# to get subtly wrong -- a corner block read from the wrong face, a strip laid
# out backwards, a flag on the wrong piece -- and all of it would still look
# plausible. So: the strip counts are checked against brute force, and every
# output is re-derived from the files alone by tests/check_decker.py, which
# shares nothing with the annealer's double-decker geometry. Each witness must
# also be something the finalizer will load (fin_load_partial's checks), since
# that is what it is for.
step_annealer_decker() {
    local A=src/A_border/E555_edge_annealer.py
    rm -rf "$OUT/decker" && mkdir -p "$OUT/decker"

    # Exact counting: pieces of real strips, each with a reserve of its own
    # pieces plus spares that fit its edges, counted by the annealer's
    # memoized walk and by a plain exhaustive search.
    python3 - <<'EOF' || exit 1
import random, sys
from dataclasses import replace
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A

pieces = A.read_pieces("data/seed_Edge5.txt")
pbi = {p.id: p for p in pieces}
corners, edges = A.classify_boundary_pieces(pieces)
rows = A.read_rotations("data/annealer_MaxSides.csv")
cfg = replace(A.AnnealingConfig(), decker_sides=(0, 1, 2, 3), decker_reserve=16)
ctx = A.decker_context(pbi, corners, edges, cfg)

def exhaustive(s, mids, start, end, reserve):
    src, dst, total = A.DD_SRC[s], A.DD_DST[s], 0
    def walk(left, used, node):
        nonlocal total
        if not left:
            total += node == end
            return
        for e in left:
            E = ctx.edge_rot[e][s]
            if E[src] != node >> 5:
                continue
            for p in reserve:
                if p in used:
                    continue
                for r in range(4):
                    P = ctx.rot[p][r]
                    if P[s] == E[A.DD_INWARD[s]] and P[src] == node & 31:
                        walk([x for x in left if x != e], used | {p},
                             A.decker_node(E[dst], P[dst]))
    walk(list(mids), frozenset(), start)
    return total

rng = random.Random(4)
checked = several = 0
A.DD_SEED_STARTS = 1          # the seed is only a source of layouts here
for k in (1, 3, 12):
    st = A.dd_seed(ctx, *A.border_from_spins(pbi, rows[k][0]), random.Random(k), cfg)
    assert st is not None and st.hard == 0.0, f"row {k}: no feasible seed"
    for s in ctx.dd_sides:
        lay = A.dd_counter(ctx, st, s).sample(random.Random(2))
        src, dst = A.DD_SRC[s], A.DD_DST[s]
        for w in (4, 5):
            for i in range(0, len(lay) - w + 1, 2):
                win = lay[i:i + w]
                (e0, p0, f0), (e1, p1, f1) = win[0], win[-1]
                start = A.decker_node(ctx.edge_rot[e0][s][src], ctx.rot[p0][(f0 - s) % 4][src])
                end = A.decker_node(ctx.edge_rot[e1][s][dst], ctx.rot[p1][(f1 - s) % 4][dst])
                mids, own = [e for e, _, _ in win], [p for _, p, _ in win]
                fit = sorted({p for e in mids for (iw, _), lst in ctx.strip_index[s].items()
                              if iw == ctx.inward[e] for p, _, _ in lst} - set(own))
                res = own + rng.sample(fit, min(len(fit), 20))
                got = A.ReserveCounter(ctx, s, mids, start, end, res).count()
                want = exhaustive(s, mids, start, end, res)
                assert got == want, f"row {k} {A.SIDE_NAMES[s]} window {i}+{w}: {got} != {want}"
                checked += 1
                several += got > 1
assert several >= 10, f"only {several} windows with more than one layout: a weak test"
print(f"ok: {checked} strip pieces counted exactly as exhaustive search counts "
      f"({several} with several layouts)")
EOF

    # Cold, the bare flag (ALL four sides): the classic warm-up, then the double
    # decker. Rows 0 and 1 are complete, so the finalizer takes it at
    # --finalize_from 1.
    for t in 1 2; do
        python3 -u "$A" data/seed_Edge5.txt --double_decker --decker_reserve 16 \
            --restarts 2 --steps 6000 \
            --rng_seed 11 --threads "$t" --out "$OUT/decker/cold$t.csv" \
            > "$OUT/decker/cold$t.log" 2>&1 \
            || { cat "$OUT/decker/cold$t.log"; fail "the cold --double_decker run failed"; }
    done
    python3 tests/check_decker.py "$OUT/decker/cold1.csv" "$OUT/decker/cold1_decker.csv" \
        ALL 1 || fail "the cold double-decker outputs do not check out"
    python3 - "$OUT/decker/cold1.csv" <<'EOF' || exit 1
import sys
rows = [l.split(",")[1:] for l in open(sys.argv[1]) if l.strip() and l[0] not in "#%"]
codes = {x.strip() for r in rows for x in r[60:]}
assert codes == {"0", "1", "2", "3"}, f"inner spins {sorted(codes)}: want side codes 1, 2 and 3"
print("ok: the bare flag marks all four sides' reserves, with codes 1, 2 and 3")
EOF
    for f in cold cold_decker; do
        cmp -s <(grep -v '^# run' "$OUT/decker/${f/cold/cold1}.csv") \
               <(grep -v '^# run' "$OUT/decker/${f/cold/cold2}.csv") \
            || fail "--threads 1 and 2 wrote different ${f}.csv"
    done
    echo "ok: 1 and 2 workers write identical rows and boards"

    # The default, no reserve: every side counted over the whole free pool,
    # nothing marked; the count is recounted by check_decker.py.
    for t in 1 2; do
        python3 -u "$A" data/seed_Edge5.txt --double_decker --restarts 2 --steps 2000 \
            --rng_seed 11 --threads "$t" --out "$OUT/decker/pool$t.csv" \
            > "$OUT/decker/pool$t.log" 2>&1 \
            || { cat "$OUT/decker/pool$t.log"; fail "the whole-pool --double_decker run failed"; }
    done
    python3 tests/check_decker.py "$OUT/decker/pool1.csv" "$OUT/decker/pool1_decker.csv" \
        ALL 1 || fail "the whole-pool double-decker outputs do not check out"
    for f in pool pool_decker; do
        cmp -s <(grep -v '^# run' "$OUT/decker/${f/pool/pool1}.csv") \
               <(grep -v '^# run' "$OUT/decker/${f/pool/pool2}.csv") \
            || fail "--threads 1 and 2 wrote different whole-pool ${f}.csv"
    done
    grep -q "reserve=none" "$OUT/decker/pool1.csv" || fail "the whole-pool run names a reserve"

    # The real loader, not a copy of it: the finalizer reads, validates and
    # locks the first witness, then starts building its database -- which is
    # where this stops it. Seeing its [sweep] line is the proof. SIGKILL,
    # because it takes SIGTERM as "stop after this step", and this step is
    # a database build.
    local log="$OUT/decker/finalizer.log" pid i
    ( cd "$OUT/decker" && exec "$REPO/bin/E555_finalizer" "$REPO/data/seed_Edge5.txt" \
        cold1_decker.csv cold1.csv --finalize_from 1 --stop_row 3 --num_rows 1 \
        --out_dir . ) > "$log" 2>&1 &
    pid=$!
    for i in $(seq 1 150); do
        grep -q '\[sweep\] line 0:' "$log" && break
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.2
    done
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    grep -q "\[sweep\] line 0: source 'dd11_r[0-9]*'  depth=1  lock rows 0..1  mode=fixed" "$log" \
        || { cat "$log"; fail "the finalizer did not load a witness board at --finalize_from 1"; }
    # The witness is a complete, clean border with row 14 filled under it, so
    # the finalizer locks rows 14..15 from the top.
    grep -q "\[sweep\] line 0: .*, top rows 14..15 locked" "$log" \
        || { cat "$log"; fail "the finalizer did not lock the witness's rows 14..15"; }
    echo "ok: the finalizer loads a witness board, locks rows 0..1 and 14..15, fixes its sides"

    # TOP only, refining one row: row 14 is the whole second ring, 14 flags.
    python3 -u "$A" data/seed_Edge5.txt --input data/borders_annealed_fix12.csv --row 4 \
        --double_decker TOP --decker_reserve 16 --restarts 2 --steps 3000 --rng_seed 42 \
        --out "$OUT/decker/top.csv" > "$OUT/decker/top.log" 2>&1 \
        || { cat "$OUT/decker/top.log"; fail "the --double_decker TOP refine failed"; }
    grep -q "2/2 restarts matched or beat the seeded double decker" "$OUT/decker/top.log" \
        || { cat "$OUT/decker/top.log"; fail "a double-decker refine lost ground against its seed"; }
    python3 tests/check_decker.py "$OUT/decker/top.csv" "$OUT/decker/top_decker.csv" TOP 0 \
        || fail "the TOP double-decker outputs do not check out"
    python3 - "$OUT/decker/top_decker.csv" <<'EOF' || exit 1
import sys
for line in open(sys.argv[1]):
    if line.lstrip().startswith("#"):
        continue
    pos = [int(x) for x in line.split(",")[2:258]]
    inner = sorted(c for p, c in enumerate(pos) if c != 999 and p >= 60)
    assert inner == [14 * 16 + c for c in range(1, 15)], f"inner cells {inner}"
print("ok: --double_decker TOP places exactly row 14's 14 inner pieces")
EOF

    # --decker_keep_border searches the blocks and the reserve only: the spins
    # that come back are the input row's, to the last one.
    python3 -u "$A" data/seed_Edge5.txt --input data/borders_annealed_fix12.csv --row 4 \
        --double_decker TOP --decker_reserve 16 --decker_keep_border --restarts 2 --steps 3000 --rng_seed 42 \
        --out "$OUT/decker/keep.csv" > "$OUT/decker/keep.log" 2>&1 \
        || { cat "$OUT/decker/keep.log"; fail "the --decker_keep_border refine failed"; }
    python3 tests/check_decker.py "$OUT/decker/keep.csv" "$OUT/decker/keep_decker.csv" TOP 0 \
        || fail "the keep-border outputs do not check out"
    python3 - "$OUT/decker/keep.csv" <<'EOF' || exit 1
import sys
sys.path.insert(0, "src/A_border")
import E555_edge_annealer as A
want = A.read_rotations("data/borders_annealed_fix12.csv")[4][0][:60]
rows = A.read_rotations(sys.argv[1])
assert rows and all(spins[:60] == want for spins, _, _ in rows), "the border moved"
print(f"ok: --decker_keep_border hands back the input's border in all {len(rows)} rows")
EOF

    # The whole file, TOP and LEFT, no --out: both files land beside the
    # input, one row and one board per input row, in input order.
    cp data/borders_annealed_fix12.csv "$OUT/decker/in.csv"
    python3 -u "$A" data/seed_Edge5.txt --input "$OUT/decker/in.csv" --double_decker TOP,LEFT \
        --decker_reserve 16 \
        --restarts 1 --steps 800 --rng_seed 42 --threads 3 > "$OUT/decker/rows.log" 2>&1 \
        || { cat "$OUT/decker/rows.log"; fail "the whole-file --double_decker run failed"; }
    python3 tests/check_decker.py "$OUT/decker/in_refined.csv" "$OUT/decker/in_refined_decker.csv" \
        TOP,LEFT 0 || fail "the whole-file double-decker outputs do not check out"
    [ "$(grep -o 'From=[^ ]*' "$OUT/decker/in_refined.csv" | sed 's/.*:row//' | tr '\n' ' ')" \
      = "0 1 2 3 4 5 6 7 8 9 10 11 " ] || fail "whole-file double-decker rows out of input order"
    echo "ok: 12 rows and 12 boards, in input order"

    # A turn would leave the witness behind: sort_rotations keeps such rows
    # unturned, and E555_rotate --rotations refuses the file.
    python3 tools/E555_sort_rotations.py "$OUT/decker/top.csv" --max_left \
        -o "$OUT/decker/turned.csv" > "$OUT/decker/turned.log" 2>&1 \
        || { cat "$OUT/decker/turned.log"; fail "sort_rotations failed on a double-decker file"; }
    grep -q "Turn=" "$OUT/decker/turned.csv" && fail "sort_rotations turned a double-decker row"
    grep -q "left unturned" "$OUT/decker/turned.log" || fail "sort_rotations did not say why"
    if python3 tools/E555_rotate.py "$OUT/decker/top.csv" 1 --rotations \
            --out "$OUT/decker/rot.csv" > "$OUT/decker/rot.log" 2>&1; then
        fail "E555_rotate turned a double-decker file"
    fi
    echo "ok: neither turning tool moves a double-decker row"

    # Sorting (not turning) a bare-flag file -- all four sides, codes 1, 2 and
    # 3 -- copies every row and the comment above it verbatim.
    python3 tools/E555_sort_rotations.py "$OUT/decker/in_refined.csv" --sort top,-min_side \
        --top 5 -o "$OUT/decker/sorted.csv" > "$OUT/decker/sorted.log" 2>&1 \
        || { cat "$OUT/decker/sorted.log"; fail "sort_rotations failed on a double-decker file"; }
    python3 - "$OUT/decker/cold1.csv" "$OUT/decker/in_refined.csv" "$OUT/decker/sorted.csv" <<'EOF' || exit 1
import sys, subprocess
def rows(p):
    out, pend = {}, None
    for l in open(p):
        l = l.rstrip("\n")
        if l.startswith("#"):
            pend = l
        elif l.strip():
            out[l.split(",")[0].strip()] = (pend, l)
    return out
src, got = rows(sys.argv[2]), rows(sys.argv[3])
assert len(got) == 5, f"--top 5 kept {len(got)}"
assert all(got[k] == src[k] for k in got), "a sorted row or its comment changed"
# and the four-sided cold file, whose codes include 3
out = subprocess.run([sys.executable, "tools/E555_sort_rotations.py", sys.argv[1]],
                     capture_output=True, text=True, check=True).stdout
row = [l for l in out.splitlines() if l.strip() and not l.startswith("#")][0]
assert "3" in {x.strip() for x in row.split(",")[61:]}, "code 3 lost in sorting"
print("ok: sort_rotations sorts double-decker files verbatim, side codes 1-3 included")
EOF
}

# The tool reads a score and four trail counts out of the annealer's PROSE, and
# it can now turn each row by its own angle. Both halves fail silently: an
# unreadable comment sorts the row last and degenerates the order to the input's
# (which is what data/borders_annealed_fix12.csv's older comma form did to every
# one of its rows), and a relabelled comment looks perfectly plausible whatever
# the spins actually did. So this checks the numbers against a second reader and
# the spins against the tool that already owns rotations turns.
step_sort_rotations() {
    src=data/borders_annealed_fix12.csv
    SR="python3 tools/E555_sort_rotations.py"

    # The same 12 borders with their comments rewritten into the annealer's `=`
    # form. Two readers, one set of numbers: the orders have to agree.
    sed -E 's/Score,([0-9.]+)/Score=\1/; s/(TOP|RIGHT|BOTTOM|LEFT),([0-9]+)/\1=\2/g' \
        "$src" > "$OUT/sr_eq.csv"
    grep -q 'TOP=' "$OUT/sr_eq.csv" || fail "the = fixture was not rewritten"

    # Without --out the file goes to stdout -- it used to go nowhere at all,
    # taking --top with it -- and stdout must stay free of diagnostics.
    $SR "$src" > "$OUT/sr_comma.csv" 2>/dev/null || fail "sort to stdout exited nonzero"
    n=$(grep -cv '^ *#' "$OUT/sr_comma.csv")
    [ "$n" = "12" ] || fail "stdout carried $n row(s), expected 12"
    n=$($SR "$src" --top 4 2>/dev/null | grep -cv '^ *#')
    [ "$n" = "4" ] || fail "--top 4 kept $n row(s) on stdout"

    for f in "$src" "$OUT/sr_eq.csv"; do
        $SR "$f" > /dev/null 2>"$OUT/sr.err"
        grep -q 'no readable' "$OUT/sr.err" && fail "$f: a comment went unread"
    done
    $SR "$OUT/sr_eq.csv" 2>/dev/null | grep -v '^ *#' > "$OUT/sr_eq_out.csv"
    cmp -s <(grep -v '^ *#' "$OUT/sr_comma.csv") "$OUT/sr_eq_out.csv" \
        || fail "the two comment forms sorted the same borders differently"

    # --max_top must leave every row showing its own largest count on top, with
    # the four numbers only permuted; --sort min_side must invert the file.
    $SR "$OUT/sr_eq.csv" --max_top --seed_file data/seed_Edge5.txt \
        -o "$OUT/sr_maxtop.csv" 2>/dev/null || fail "--max_top exited nonzero"
    n=$(grep -cv '^ *#' "$OUT/sr_maxtop.csv")
    [ "$n" = "12" ] || fail "--max_top dropped rows: $n of 12 survived"
    python3 - "$OUT/sr_eq.csv" "$OUT/sr_maxtop.csv" <<'EOF' || exit 1
import re, subprocess, sys
KEY = re.compile(r'(TOP|RIGHT|BOTTOM|LEFT)=(\d+)')
def sides(p):
    return [dict((k, int(v)) for k, v in KEY.findall(l))
            for l in open(p) if l.lstrip().startswith('#') and 'TOP=' in l]
src, turned = sides(sys.argv[1]), sides(sys.argv[2])
assert len(src) == len(turned) == 12, (len(src), len(turned))
for v in turned:
    assert v['TOP'] == max(v.values()), f"largest count is not on top: {v}"
assert sorted(tuple(sorted(v.values())) for v in src) == \
       sorted(tuple(sorted(v.values())) for v in turned), \
       "the turned counts are not a permutation of the originals"
# --sort min_side asks the opposite question from --sort score, so on a file
# the annealer built to score well it has to come back in a different order.
def ids(*flags):
    out = subprocess.run(["python3", "tools/E555_sort_rotations.py", sys.argv[1], *flags],
                         capture_output=True, text=True, check=True).stdout
    return [l.split(",")[0] for l in out.splitlines() if not l.lstrip().startswith("#")]
by_score, by_tight = ids("--sort", "score"), ids("--sort", "min_side")
assert sorted(by_score) == sorted(by_tight), "a sort key lost or invented a row"
assert by_score != by_tight, "--sort min_side reproduced the score order"
print(f"ok: 12 borders turned onto their own best side, {len(set(by_score))} ids intact")
EOF

    # The spins, not just the prose: four quarter-turns by the tool that owns
    # rotations turns must bring the turned file back to itself.
    prev="$OUT/sr_maxtop.csv"
    for t in 1 2 3 4; do
        python3 tools/E555_rotate.py "$prev" 1 --rotations \
            --seed_file data/seed_Edge5.txt --out "$OUT/sr_t$t.csv" > /dev/null \
            || fail "rotating the turned file failed at turn $t"
        prev="$OUT/sr_t$t.csv"
    done
    grep -v '^ *#' "$OUT/sr_maxtop.csv" | tr -d ' ' > "$OUT/sr_a.spins"
    grep -v '^ *#' "$OUT/sr_t4.csv"     | tr -d ' ' > "$OUT/sr_b.spins"
    cmp -s "$OUT/sr_a.spins" "$OUT/sr_b.spins" \
        || fail "four turns of the --max_top file did not return its own spins"
    echo "ok: both comment forms agree, --max_top permutes the counts, four turns are the identity"
}

# The strongest correctness proof in the repo: the beam machinery, the database,
# parity pruning and emission all have to be right for this to pass.
step_finalizer_synth() {
    bin/E555_finalizer data/synth_seed.txt data/synth_solution_480.csv \
        --finalize_from 10 --stop_row 14 --beam_width 20000 --frac_rand 0 \
        --rng_seed 1 --out_dir "$OUT/fin" > "$OUT/finalizer.log"
    comp="$OUT/fin/beam_completions_finalized_14.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/finalizer.log"; fail "no boards emitted"; }
    python3 - "$comp" data/synth_solution_480.csv <<'EOF' || exit 1
import sys
def rows(p): return [l.split(",") for l in open(p) if l.strip() and not l.startswith("#")]
truth = rows(sys.argv[2])[0]
tpos, trot = truth[-512:-256], truth[-256:]
hit = False
for r in rows(sys.argv[1]):
    pos, rot = r[-512:-256], [x.strip() for x in r[-256:]]
    # every piece the finalizer placed must sit exactly where the truth put it
    # (row 15, the top border, is deliberately left unplaced at stop_row 14)
    ok = all(p.strip() == "999" or (p.strip() == tp.strip() and ro == tr.strip())
             for p, ro, tp, tr in zip(pos, rot, tpos, trot))
    hit = hit or ok
assert hit, "no emitted board matches the known solution"
print("ok: known solution rediscovered")
EOF
}

# A partial with an incomplete border normally falls back to --free_edges, where
# all 56 edges are candidates for every side. Given the Stage A rotations row the
# board came from, the finalizer must recognize it from the LOCKED border alone
# and re-impose that row's piece->side assignment -- far fewer left columns, same
# answer. stop_row 12 (< 14) also covers the left-interface demand accounting,
# which the exhaustive enumerator leaves partly unfixed.
step_finalizer_rotations() {
    python3 - data/synth_seed.txt data/synth_solution_480.csv \
             "$OUT/rot_row.csv" "$OUT/rot_partial.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
row  = [f.strip() for f in open(sys.argv[2]).read().strip().split(",")]
pos, rot = list(map(int, row[-512:-256])), list(map(int, row[-256:]))
border = [sum(1 for x in p if x == 0) > 0 for p in seed]
# Stage A rotations row: the solution's 60 border spins, 196 inner zeros.
spins = [rot[p] if border[p] else 0 for p in range(256)]
open(sys.argv[3], "w").write("# derived from synth_solution_480\n"
                             "synthrot," + ",".join(map(str, spins)) + "\n")
# The same board with everything above row 10 unplaced: border incomplete.
p2, r2 = pos[:], rot[:]
for p in range(256):
    if pos[p] // 16 > 10: p2[p], r2[p] = 999, 0
open(sys.argv[4], "w").write("synthp10,0," + ",".join(map(str, p2)) + ","
                             + ",".join(map(str, r2)) + "\n")
EOF
    for sr in 12 14; do
        for mode in free rot; do
            rotarg=""; [ "$mode" = rot ] && rotarg="$OUT/rot_row.csv"
            bin/E555_finalizer data/synth_seed.txt "$OUT/rot_partial.csv" $rotarg \
                --finalize_from 10 --stop_row "$sr" --top_columns 0 --frac_rand 0 \
                --beam_width 20000 --rng_seed 1 --out_dir "$OUT/rot_${mode}_$sr" \
                > "$OUT/rot_${mode}_$sr.log"
        done
        nf=$(grep -oE 'enumerated [0-9]+' "$OUT/rot_free_$sr.log" | grep -oE '[0-9]+')
        nr=$(grep -oE 'enumerated [0-9]+' "$OUT/rot_rot_$sr.log"  | grep -oE '[0-9]+')
        grep -q "matches rotations row 0" "$OUT/rot_rot_$sr.log" \
            || fail "stop_row $sr: rotations row was not matched"
        [ -n "$nr" ] && [ "$nr" -ge 1 ] || fail "stop_row $sr: constrained run enumerated no column"
        [ "$nr" -lt "$nf" ] || fail "stop_row $sr: constrained columns $nr not fewer than free $nf"
        comp="$OUT/rot_rot_$sr/beam_completions_finalized_$sr.csv"
        [ -s "$comp" ] || { tail -5 "$OUT/rot_rot_$sr.log"; fail "stop_row $sr: no boards emitted"; }
        echo "ok: stop_row $sr -- left columns $nf -> $nr, boards emitted"
    done
    # The constrained stop_row-14 run must still contain the known solution.
    python3 - "$OUT/rot_rot_14/beam_completions_finalized_14.csv" data/synth_solution_480.csv <<'EOF' || exit 1
import sys
def rows(p): return [l.split(",") for l in open(p) if l.strip() and not l.startswith("#")]
truth = rows(sys.argv[2])[0]
tpos, trot = truth[-512:-256], truth[-256:]
hit = any(all(p.strip() == "999" or (p.strip() == tp.strip() and ro.strip() == tr.strip())
              for p, ro, tp, tr in zip(r[-512:-256], r[-256:], tpos, trot))
          for r in rows(sys.argv[1]))
assert hit, "constrained run lost the known solution"
print("ok: known solution still rediscovered with sides constrained")
EOF
    # A rotations file that describes a different border must be rejected, not
    # misapplied: the run falls back to free mode and behaves exactly as before.
    bin/E555_finalizer data/seed_Edge5.txt data/board_partial_row12.csv \
        data/borders_annealed_fix12.csv --finalize_from 10 --stop_row 11 \
        --top_columns 2 --beam_width 2048 --rng_seed 1 --wall_time 60 \
        --out_dir "$OUT/rot_nomatch" > "$OUT/rot_nomatch.log" || true
    grep -q "no rotations row matches the locked border" "$OUT/rot_nomatch.log" \
        || fail "a non-matching rotations file was not rejected"
    grep -q "mode=free" "$OUT/rot_nomatch.log" || fail "no-match did not fall back to free mode"
    echo "ok: non-matching rotations file falls back to free mode"
}

# A randomized, threaded beam that cannot be reproduced cannot be bisected: a
# regression shows up as a run that went differently, with no way to tell a real
# change from the scheduler. Two runs on one seed must produce the same search,
# configuration for configuration.
#
# What this fixture had to get right, and nearly did not:
#
#   * --beam_width 200, not the 20000 the other synthetic checks use. Above the
#     candidate pool, select_beam returns early and the entire selection path --
#     score, random band, parent cap -- never runs. At 20000 on this board it
#     never ran: two DIFFERENT seeds produced byte-identical output, so the
#     check would have passed with the RNG disconnected.
#   * --finalize_from 5, so several rows clear the 64-sample Mahalanobis floor
#     and the per-thread reduction behind it is actually exercised.
#   * --free_top: the solution's complete border would otherwise lock rows
#     11..15, and that board then has almost nothing left to select.
#
# Both arms fix --threads. Reproducibility across thread counts is deliberately
# NOT asserted, because the finalizer does not offer it: the work partition
# follows the thread count, and a beam that keeps a bounded number of candidates
# keeps a different subset from a different partition -- at 2 vs 4 threads this
# board scores 8731 candidates against 9009. Same count, same seed, same answer
# is the contract; reproducing a run means recording --threads with the seed.
step_finalizer_determinism() {
    for arm in a b; do
        bin/E555_finalizer data/synth_seed.txt data/synth_solution_480.csv \
            --finalize_from 5 --stop_row 10 --beam_width 200 --frac_rand 0.30 --free_top \
            --finalize_repeats 2 --threads 4 --rng_seed 777 --verbose \
            --out_dir "$OUT/det_$arm" > "$OUT/det_$arm.log" \
            || { tail -5 "$OUT/det_$arm.log"; fail "the finalizer failed on arm $arm"; }
        # keep the lines that describe the SEARCH, drop every timing field
        grep -E "^\[sweep\] p|^\[sum\] (configs|rows|extinctions|emitted|maha)" \
            "$OUT/det_$arm.log" \
          | sed -E 's/wall=[0-9.]+s//g
                    s/\([0-9.]+ s\/config, [0-9.]+ configs\/hour\)//g
                    s/\([0-9.]+ Mcand\/s in expand\)//g' > "$OUT/det_$arm.norm"
    done

    # Three guards against a check that passes without testing anything -- the
    # state the first version of this check was actually in.
    n=$(grep -c "^\[sweep\] p" "$OUT/det_a.norm" || true)
    [ "${n:-0}" -ge 2 ] || fail "only $n configurations captured (want >= 2)"
    grep -q "maha sd by row:  r" "$OUT/det_a.norm" \
        || fail "no row cleared the Mahalanobis sample floor -- its reduction went unchecked"
    # If selection were inert the repeats would be identical to each other, and
    # two runs matching would prove nothing.
    [ "$(sort -u "$OUT/det_a.norm" | grep -c "^\[sweep\] p" || true)" -ge 2 ] \
        || fail "every repeat searched identically -- the random band is not running"

    diff "$OUT/det_a.norm" "$OUT/det_b.norm" > "$OUT/det.diff" \
        || { head -10 "$OUT/det.diff"; fail "two runs on one seed searched differently"; }
    echo "ok: $n configurations reproduced exactly on a re-run"
}

# A line whose border is complete and clean locks its clean top rows (T = the
# lowest row above --stop_row with rows T..15 complete and matched), and with
# --keep_ring holds its ring in place too. On the synthetic solution locked at row 6 and stopped
# at 9 that is rows 10..15, so the search must meet row 10 exactly and the
# emitted board is the whole solution -- which also proves the parity and
# demand bookkeeping accepts the truth. Then the same through the exhaustive
# search, with no beam (--backtrack_row = --finalize_from) and after one beam
# row; a gap between the stop row and the locked top, filled by --end_dive; and
# --free_top, which keeps only the sides. The backtracker's output must not
# depend on the thread count, checked on a free-mode partial with some width.
step_finalizer_top_lock() {
    local d="$OUT/toplock"
    mkdir -p "$d"
    python3 - data/synth_solution_480.csv "$d" <<'EOF' || exit 1
import sys
f = [x.strip() for x in open(sys.argv[1]).read().strip().split("\n")[-1].split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
def put(name, keep):
    p = [c if keep(c) else 999 for c in pos]
    open(f"{sys.argv[2]}/{name}.csv", "w").write(
        f"{name}, 0, " + ", ".join(map(str, p)) + ", " + ", ".join(rot) + "\n")
put("gap", lambda c: not (c // 16 in (10, 11) and c % 16 not in (0, 15)))   # rows 10-11 open
put("low", lambda c: c // 16 <= 7)                                           # rows 0..7 only
EOF
    cat > "$d/match.py" <<'EOF'
import sys
def rows(p): return [[x.strip() for x in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
t = rows(sys.argv[2])[0]; tp, tr = t[-512:-256], t[-256:]
best = -1
for r in rows(sys.argv[1]):
    p, ro = r[-512:-256], r[-256:]
    if all(a == "999" or (a == b and c == e) for a, c, b, e in zip(p, ro, tp, tr)):
        best = max(best, sum(1 for x in p if x != "999"))
want = int(sys.argv[3])
assert best >= want, f"{sys.argv[1]}: best matching board places {best} pieces, want {want}"
EOF
    tl_run() {   # name, input, extra flags...
        local n=$1 in=$2; shift 2
        bin/E555_finalizer data/synth_seed.txt "$in" --beam_width 20000 --rng_seed 1 \
            --out_dir "$d/$n" "$@" > "$d/$n.log" 2>&1 \
            || { tail -5 "$d/$n.log"; fail "finalizer run $n failed"; }
    }
    tl_run auto data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --threads 4
    grep -q "left column kept, right edges a set, top rows 10..15 locked" "$d/auto.log" \
        || { grep sweep "$d/auto.log"; fail "the clean top rows were not locked"; }
    python3 "$d/match.py" "$d/auto/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "the top-locked search did not write the whole solution"

    tl_run bt1 data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --backtrack_row 6 --threads 1
    tl_run bt4 data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --backtrack_row 6 --threads 4 --verbose
    grep -q "no beam: an exhaustive row-major search from the locked board" "$d/bt4.log" \
        || fail "--backtrack_row = --finalize_from did not say it skips the beam"
    if grep -q "^\[beam\] .* row=" "$d/bt4.log"; then
        fail "a beam row ran under --backtrack_row = --finalize_from"
    fi
    python3 "$d/match.py" "$d/bt4/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "the exhaustive search from the lock missed the solution"
    cmp -s "$d/bt1/beam_completions_finalized_9.csv" "$d/bt4/beam_completions_finalized_9.csv" \
        || fail "the backtrack from the lock differs between 1 and 4 threads"
    tl_run bt7 data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --backtrack_row 7 --threads 4
    python3 "$d/match.py" "$d/bt7/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "beam to row 7 then the exhaustive search missed the solution"

    tl_run gap "$d/gap.csv" --finalize_from 6 --stop_row 9 --backtrack_row 6 \
        --end_dive 2000 --end_polish 50 --emit_score 400 --threads 4
    grep -q "top rows 12..15 locked (the rows between are left open)" "$d/gap.log" \
        || { grep sweep "$d/gap.log"; fail "the gap partial did not lock rows 12..15"; }
    python3 "$d/match.py" "$d/gap/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "--end_dive did not fill the open rows back to the solution"

    tl_run free data/synth_solution_480.csv --finalize_from 8 --stop_row 12 --free_top --threads 4
    if grep -q "locked" "$d/free.log"; then fail "--free_top still locked the top"; fi
    python3 - "$d/free/beam_completions_finalized_12.csv" <<'EOF' || exit 1
import sys
for l in open(sys.argv[1]):
    pos = [int(x) for x in l.split(",")[-512:-256]]
    top = [c for c in pos if c != 999 and c // 16 >= 13 and c % 16 not in (0, 15)]
    assert not top, f"--free_top wrote cells above the stop row: {top}"
EOF
    python3 "$d/match.py" "$d/free/beam_completions_finalized_12.csv" data/synth_solution_480.csv 212 \
        || fail "--free_top lost the solution (rows 0..12 plus the left column and TR)"

    # --keep_ring pins every searched row's right edge to the input's own.
    tl_run ring data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --keep_ring \
        --backtrack_row 6 --threads 4
    grep -q "ring kept in place, top rows 10..15 locked" "$d/ring.log" \
        || { grep sweep "$d/ring.log"; fail "--keep_ring did not keep the ring"; }
    python3 "$d/match.py" "$d/ring/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "--keep_ring missed the solution"

    # --free_sides: the top rows stay locked, the sides below them are sets and
    # the left column is sampled -- through the sampler and through the
    # enumerator, which must both close onto the locked column at row 10.
    tl_run sides data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --free_sides --threads 4
    tl_run sides0 data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --free_sides \
        --top_columns 0 --backtrack_row 6 --threads 4
    for n in sides sides0; do
        grep -q "mode=sides(ring)" "$d/$n.log" && grep -q "top rows 10..15 locked" "$d/$n.log" \
            || { grep sweep "$d/$n.log"; fail "--free_sides ($n) did not take the sides from the ring"; }
        python3 "$d/match.py" "$d/$n/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
            || fail "--free_sides ($n) missed the solution"
    done

    tl_run low1 "$d/low.csv" --finalize_from 7 --backtrack_row 7 --stop_row 10 --top_columns 20 --threads 1
    tl_run low4 "$d/low.csv" --finalize_from 7 --backtrack_row 7 --stop_row 10 --top_columns 20 --threads 4
    local nb; nb=$(wc -l < "$d/low4/beam_completions_finalized_10.csv")
    [ "$nb" -ge 50 ] || fail "the free-mode backtrack wrote only $nb boards (want >= 50)"
    cmp -s "$d/low1/beam_completions_finalized_10.csv" "$d/low4/beam_completions_finalized_10.csv" \
        || fail "the free-mode backtrack differs between 1 and 4 threads"
    # --max_per_line keeps a line's first boards in write order, across its
    # sampled columns; --keep_ids numbers them after the input's id.
    tl_run lowcap "$d/low.csv" --finalize_from 7 --backtrack_row 7 --stop_row 10 --top_columns 20 \
        --threads 4 --max_per_line 7 --keep_ids
    cmp -s <(head -7 "$d/low4/beam_completions_finalized_10.csv" | cut -d, -f3-) \
           <(cut -d, -f3- "$d/lowcap/beam_completions_finalized_10.csv") \
        || fail "--max_per_line 7 did not write the uncapped run's first 7 boards"
    [ "$(cut -d, -f1 "$d/lowcap/beam_completions_finalized_10.csv" | tr '\n' ' ')" = \
      "low.1 low.2 low.3 low.4 low.5 low.6 low.7 " ] || fail "--keep_ids did not write ids low.1 .. low.7"
    if bin/E555_finalizer data/synth_seed.txt "$d/low.csv" --keep_ids --end_dive 100 \
           --out_dir "$d/refused" > "$d/refused.log" 2>&1; then
        fail "--keep_ids was accepted with --end_dive"
    fi

    # --backtrack_row_factor: the roots are the beam's own selection of row N,
    # so M = 1 at row 8 selects the very boards a factor-0 run at row 9 grows
    # its row 9 from, and searches row 9 exhaustively: it must write every board
    # that run writes. The root cut must bind (width 20, no expansion), and the
    # pool is large enough that no per-slice quota binds, so the beam rows do
    # not depend on the thread count either.
    tl_run bt7f data/synth_solution_480.csv --finalize_from 6 --stop_row 9 --backtrack_row 7 \
        --backtrack_row_factor 1 --threads 4
    python3 "$d/match.py" "$d/bt7f/beam_completions_finalized_9.csv" data/synth_solution_480.csv 256 \
        || fail "--backtrack_row_factor 1 missed the solution"
    local cut=(--finalize_from 7 --stop_row 10 --top_columns 3 --beam_width 20 --beam_expand 1
               --pool_factor 1000 --verbose)
    tl_run f0 "$d/low.csv" "${cut[@]}" --backtrack_row 9 --backtrack_row_factor 0 --threads 4
    tl_run f1 "$d/low.csv" "${cut[@]}" --backtrack_row 8 --backtrack_row_factor 1 --threads 1
    tl_run f1t4 "$d/low.csv" "${cut[@]}" --backtrack_row 8 --backtrack_row_factor 1 --threads 4
    grep -q "^\[beam\] .* row=8 cands=.* uniq=.* roots=20 " "$d/f1.log" \
        || fail "--backtrack_row_factor 1 did not cut row 8 to 20 roots"
    grep -q "^\[beam\] .* row=9 cands=\([0-9]*\) ranked=\1 roots=\1 " "$d/f0.log" \
        || fail "--backtrack_row_factor 0 did not keep every row-9 candidate"
    cmp -s "$d/f1/beam_completions_finalized_10.csv" "$d/f1t4/beam_completions_finalized_10.csv" \
        || fail "--backtrack_row_factor 1 differs between 1 and 4 threads"
    python3 - "$d/f0/beam_completions_finalized_10.csv" "$d/f1/beam_completions_finalized_10.csv" <<'EOF' || exit 1
import sys
def boards(p):
    return {",".join(x.strip() for x in l.split(",")[-512:])
            for l in open(p) if l.strip() and l[0] not in "#%"}
f0, f1 = boards(sys.argv[1]), boards(sys.argv[2])
assert f0, "the factor-0 run wrote no boards"
assert f0 <= f1, f"{len(f0 - f1)} of {len(f0)} factor-0 boards missing from the factor-1 run"
EOF
    if bin/E555_finalizer data/synth_seed.txt "$d/low.csv" --backtrack_row_factor 2 \
            --out_dir "$d/fbad" > "$d/fbad.log" 2>&1; then
        fail "--backtrack_row_factor without --backtrack_row was accepted"
    fi
    echo "ok: top rows locked (and the ring with --keep_ring); the solution found by beam, by backtrack from the lock and"
    echo "    from row 7, and by dives across a gap; --free_sides samples the sides under the"
    echo "    locked top; --free_top keeps sides only;"
    echo "    $nb free-mode backtrack boards identical at 1 and 4 threads;"
    echo "    --backtrack_row_factor 1 cuts the roots, finds the solution and contains the factor-0 run one row up"
}

# The roundhouse rebuilds a board from a rotated frame, so a wrong rotation, a
# wrong spin transform or an off-by-one in the strip geometry all surface here
# as "solution not found". Two widths are exercised because W sets the chain
# length, the cell index and the oracle's state space at once.
#
# --ties 50 because the search is exhaustive and a band usually has several
# break-free refills: with the default --ties 1 only ONE of them is written, and
# the known solution need not be the one picked.
step_roundhouse_synth() {
    rh_fixtures
    for spec in "rh_rows12.csv:0" "rh_rows10.csv:5" "rh_damaged.csv:0"; do
        src="${spec%%:*}"; w="${spec##*:}"
        # Third positional = the file every emitted board goes to. Named per
        # fixture because two specs share W=0 and would otherwise collide.
        comp="$OUT/rh_${src%.csv}_$w.csv"
        bin/E555_roundhouse data/synth_seed.txt "$OUT/$src" "$comp" --rounds 1 \
            --strip_width "$w" --ties 50 > "$OUT/roundhouse_$w.log"
        [ -s "$comp" ] || { tail -5 "$OUT/roundhouse_$w.log"; fail "roundhouse ($src) emitted nothing"; }
        python3 - "$comp" data/synth_solution_480.csv "$src" <<'EOF' || exit 1
import sys
def rows(p): return [l.split(",") for l in open(p) if l.strip() and not l.startswith("#")]
truth = rows(sys.argv[2])[0]
tpos, trot = [x.strip() for x in truth[-512:-256]], [x.strip() for x in truth[-256:]]
hit = False
for r in rows(sys.argv[1]):
    pos, rot = [x.strip() for x in r[-512:-256]], [x.strip() for x in r[-256:]]
    assert "999" not in pos, "a --rounds 1 completion must be a full 256-piece board"
    hit = hit or (pos == tpos and rot == trot)
assert hit, "no emitted board matches the known solution (%s)" % sys.argv[3]
print("ok: known solution rediscovered from %s" % sys.argv[3])
EOF
    done
    # The complement: breaks are tolerated only where the run frees them. One
    # inside the core has to be refused, or every strip would be grown against
    # a lie.
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_corebreak.csv" "$OUT/rh_cb.csv" \
        --rounds 1 --strip_width 0 > "$OUT/roundhouse_corebreak.log" 2>&1 || true
    grep -q "break in kept shape" "$OUT/roundhouse_corebreak.log" || \
        { cat "$OUT/roundhouse_corebreak.log"; fail "a break inside the core was not refused"; }
    # The output file is created and left empty when nothing is emitted.
    if [ -s "$OUT/rh_cb.csv" ]; then fail "a core-break board must emit nothing"; fi
    echo "ok: a break inside the core is refused, one in the freed band is ignored"
}

# --rounds 2 frees the right and top bands and refills both, so like --rounds 1
# it ends on a COMPLETE board -- and unlike --rounds 1 it exercises the rotation
# between rounds, an open-topped strip followed by a closed one. If a board can
# be finished in two rounds this is what has to see it.
step_roundhouse_two_rounds() {
    rh_fixtures
    comp="$OUT/rh_r2.csv"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_rows10.csv" "$comp" --rounds 2 \
        --strip_width 5 --ties 50 --wall_time 300 > "$OUT/roundhouse_r2.log"
    [ -s "$comp" ] || { tail -5 "$OUT/roundhouse_r2.log"; fail "two-round run emitted nothing"; }
    python3 - "$comp" data/synth_solution_480.csv <<'EOF' || exit 1
import sys
def rows(p): return [l.split(",") for l in open(p) if l.strip() and not l.startswith("#")]
truth = rows(sys.argv[2])[0]
tpos, trot = [x.strip() for x in truth[-512:-256]], [x.strip() for x in truth[-256:]]
full = hit = 0
for r in rows(sys.argv[1]):
    pos, rot = [x.strip() for x in r[-512:-256]], [x.strip() for x in r[-256:]]
    if "999" not in pos: full += 1
    hit += (pos == tpos and rot == trot)
assert full, "a completed two-round run must leave no cell unplaced"
assert hit, "no emitted board matches the known solution"
print("ok: %d complete board(s), the known solution among them" % full)
EOF
}

# The oracle cache: a later round reuses the sweep of the levels whose walls did
# not change and memoises the rest by wall colours. A stale or misplaced table
# does not crash -- it silently prunes live branches. --rounds 4 from the KNOWN
# SOLUTION is exhaustive and keeps a fixed seam on its final side, so every
# rotation in both directions must give the complete board back.
#
# Then --passes: pass 1 refills three sides of the row-12 partial, pass 2 turns
# the spiral round from each pass-1 tie and takes 4 rounds (the shape is
# complete by then), and the ids carry the tie of each pass.
step_roundhouse_cache() {
    rh_fixtures
    # 4 rounds keep only the core: round 1 starts open (W=3), on the kept base
    # (--keep_base), or as a beam that keeps the input's path (--trim 1, W=4;
    # bare --trim: its first beam completes round 4 and the sampling stops).
    # --no_edge: the same without the frame, 196 inner pieces.
    for dir in --ccw --cw; do
        for rot in 0 1 2 3; do
            for mode in "3" "3 --keep_base" "4 --keep_base --trim 1" "4 --trim" "4 --trim --no_edge"; do
                want=256; [[ $mode == *no_edge* ]] && want=196
                tag="${dir#--}${rot}_$(echo "$mode" | tr -d ' -')"
                log="$OUT/roundhouse_r4_$tag.log"
                bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv \
                    "$OUT/rh_r4_$tag.csv" --rounds 4 --strip_width $mode --rotate "$rot" "$dir" > "$log"
                grep -q "pieces=$want->$want" "$log" || \
                    { grep "\[board\]" "$log"; fail "--rounds 4 W=$mode $dir --rotate $rot lost the known solution"; }
            done
        done
    done
    grep -q " beams=1 best_beam=1 " "$OUT/roundhouse_r4_ccw0_4trim.log" && \
        grep -q "^\[sum\] --trim per board: 1.0 beams, .* ended by: complete 1$" "$OUT/roundhouse_r4_ccw0_4trim.log" || \
        { grep "\[board\]\|\[sum\] --trim" "$OUT/roundhouse_r4_ccw0_4trim.log"; fail "bare --trim did not stop at its first beam on the solution"; }
    echo "ok: --rounds 4 keeps the known solution at every rotation, both ways, with --keep_base, --trim and --no_edge"
    # --keep_base: round 4 lifts the base block and closes the corner again
    # (levels 0..15); --one_end keeps the block and ends on it.
    for e in "" --one_end; do
        bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv "$OUT/rh_lift$e.csv" --rounds 4 \
            --strip_width 3 --keep_base --verbose --threads 1 $e > "$OUT/roundhouse_lift$e.log"
    done
    grep -q "^\[round\] .* n=4 .* levels=0..15 start=border suffix=0 closure=1 " "$OUT/roundhouse_lift.log" && \
        grep -q "^\[round\] .* n=4 .* levels=0..12 start=border suffix=3 closure=0 " "$OUT/roundhouse_lift--one_end.log" && \
        grep -q "pieces=256->256 " "$OUT/roundhouse_lift.log" || \
        { grep -h "\[round\].* n=4\|\[board\]" "$OUT"/roundhouse_lift*.log; fail "--keep_base: round 4 did not search the base block again (or --one_end did)"; }
    echo "ok: --keep_base round 4 searches the base block again from its corner; --one_end ends on it"
    # The beam is the same at any thread count (one board: split over 4).
    for t in 1 4; do
        bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv "$OUT/rh_trim$t.csv" \
            --rounds 4 --strip_width 3 --rotate 1 --trim 3 --threads $t --verbose > "$OUT/roundhouse_trim$t.log"
        grep -E "^\[trim\]|pieces=" "$OUT/roundhouse_trim$t.log" | sed 's/ ties=.*//; s/ sec=.*//' > "$OUT/roundhouse_trim$t.beam"
    done
    grep -q "^\[trim\] .* completions=" "$OUT/roundhouse_trim1.beam" || { cat "$OUT/roundhouse_trim1.log"; fail "--trim --verbose wrote no [trim] line"; }
    cmp -s "$OUT/roundhouse_trim1.beam" "$OUT/roundhouse_trim4.beam" || \
        { diff "$OUT/roundhouse_trim1.beam" "$OUT/roundhouse_trim4.beam" | head; fail "--trim differs between 1 and 4 threads"; }
    echo "ok: --trim 3 keeps the same boards at 1 and 4 threads"

    comp="$OUT/rh_passes.csv"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_rows12.csv" "$comp" --rounds 3 \
        --strip_width 4 --rotate -1 --passes 2 --ties 4 > "$OUT/roundhouse_passes.log"
    grep -qE "\[board\] .*pass=2( branch=[0-9-]+)? status=DONE .*spiral=CW:[A-Z]+>[A-Z]+>TOP W=4 hold=" \
        "$OUT/roundhouse_passes.log" || \
        { grep "\[board\]" "$OUT/roundhouse_passes.log"; fail "pass 2 did not hold 3 rounds ending on TOP"; }
    # Pass 2 starts one search from each of the 4 pass-1 ties (branch=4: the
    # fourth), and the summary counts the ties found to calibrate --ties.
    grep -qE "\[board\] .*pass=2 branch=4 status=(DONE|DUP)" "$OUT/roundhouse_passes.log" && \
        grep -qE "\[sum\] ties per search: found median [0-9]+" "$OUT/roundhouse_passes.log" || \
        { grep -E "\[board\]|\[sum\]" "$OUT/roundhouse_passes.log"; fail "pass 2 did not search from every pass-1 tie"; }
    python3 - "$comp" <<'EOF' || exit 1
import re, sys
def rows(p): return [[x.strip() for x in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
got = rows(sys.argv[1])
assert got, "--passes wrote nothing"
bad = [r[0] for r in got if not re.fullmatch(r"board_0p[12][sdj][0-9]+(-[0-9]+)*", r[0])]
assert not bad, "ids without their pass: %s" % bad[:3]
assert all("999" not in r[-512:-256] and r[1] == "480" for r in got), "a board is not a complete 480"
print("ok: --passes 2 wrote %d complete board(s), ids %s.." % (len(got), got[0][0]))
EOF
}

# --cw mirrors the seed left-right, runs the unchanged right/top/left spiral
# in that mirror, and mirrors every emitted board back. Four maps have to compose
# to the identity for that to work -- the seed, the clue table, the board in and
# the board out -- and rebuilding the KNOWN SOLUTION is what proves they do.
# Break-freeness alone could not: a mirror preserves every match, so a board
# emitted still mirrored would score a clean 480 and look perfectly fine. Only
# equality with data/synth_solution_480.csv catches a missing un-mirror.
step_roundhouse_cw() {
    rh_fixtures
    for spec in "rh_rows12.csv:0" "rh_rows10.csv:5"; do
        src="${spec%%:*}"; w="${spec##*:}"
        comp="$OUT/rh_cw_$w.csv"
        bin/E555_roundhouse data/synth_seed.txt "$OUT/$src" "$comp" --cw --rounds 1 \
            --strip_width "$w" --ties 50 > "$OUT/roundhouse_cw_$w.log"
        [ -s "$comp" ] || { tail -5 "$OUT/roundhouse_cw_$w.log"; fail "--cw ($src) emitted nothing"; }
        python3 - "$comp" data/synth_solution_480.csv "$src" <<'EOF' || exit 1
import sys
def rows(p): return [l.split(",") for l in open(p) if l.strip() and not l.startswith("#")]
truth = rows(sys.argv[2])[0]
tpos, trot = [x.strip() for x in truth[-512:-256]], [x.strip() for x in truth[-256:]]
hit = False
for r in rows(sys.argv[1]):
    pos, rot = [x.strip() for x in r[-512:-256]], [x.strip() for x in r[-256:]]
    assert "999" not in pos, "a --rounds 1 completion must be a full 256-piece board"
    hit = hit or (pos == tpos and rot == trot)
assert hit, "the mirrored search did not rebuild the known solution (%s)" % sys.argv[3]
print("ok: mirrored spiral rebuilt the known solution from %s" % sys.argv[3])
EOF
    done

    # The spiral really turned round. --rotate names the side round 1 attacks and
    # keeps it for odd K, so it is rounds 2 and 3 that have to diverge. Nothing is
    # searched here: --start_row is past the end of the one-line CSV. The side
    # order is read from the header:
    #   [cfg] pass 1: CCW TOP > LEFT > BOTTOM; rounds=3 rotate=1 W=3 ...
    plan() {
        bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_rows12.csv" "$OUT/rh_plan.csv" \
            --rounds 3 --strip_width 3 --rotate 1 --start_row 9 "$@" > "$OUT/rh_plan.log" 2>&1
        sed -n 's/^\[cfg\] pass 1: [A-Z]* \(.*\); rounds=.*/\1/p' "$OUT/rh_plan.log"
    }
    [ "$(plan --ccw)" = "TOP > LEFT > BOTTOM" ] || \
        fail "the CCW spiral changed: $(plan --ccw)"
    [ "$(plan --cw)" = "TOP > RIGHT > BOTTOM" ] || \
        fail "--cw did not turn the spiral round: $(plan --cw)"
    echo "ok: --rotate 1 refills TOP > LEFT > BOTTOM, and TOP > RIGHT > BOTTOM under --cw"

    # Corner roles are read in the INPUT's coordinates, so --BL still means the
    # board the user handed in. --rotate 3 frees the bottom band either way, and
    # the synthetic solution has piece 95 at (0,0) and piece 31 at (0,15): pinning
    # the right one must find the solution, pinning the other must not.
    #
    # "Must not" is no longer "emits nothing". The final side runs the depth
    # oracle, which keeps the deepest exact prefix when the endpoint cannot be
    # reached -- so the impossible pin yields 253-piece boards with the pinned
    # corner cell empty, not an empty file. The assertion is therefore on the
    # boards: the good pin rebuilds the known solution, the bad pin never
    # produces a complete board and never seats piece 31 at (0,0). --emit_any
    # writes those results; by default the input (the solution) would be
    # written back in their place.
    for spec in "95:1" "31:0"; do
        pid="${spec%%:*}"; want="${spec##*:}"
        got="$OUT/rh_cw_pin$pid.csv"
        bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv "$got" --cw \
            --rounds 1 --strip_width 3 --rotate 3 --ties 50 --BL "$pid" --emit_any \
            > "$OUT/roundhouse_cw_pin$pid.log"
        python3 - "$got" data/synth_solution_480.csv "$pid" "$want" <<'EOF' || exit 1
import sys
def rows(p):
    try: return [[x.strip() for x in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
    except OSError: return []
got, truth, pid, want = rows(sys.argv[1]), rows(sys.argv[2])[0], int(sys.argv[3]), sys.argv[4]
t = tuple(truth[-512:])
solved = any(tuple(r[-512:]) == t for r in got)
complete = any("999" not in r[-512:-256] for r in got)
seated = any(r[-512:-256][pid] == "0" for r in got)
if want == "1":
    assert solved, "--cw --BL %d did not rebuild the known solution" % pid
else:
    assert not complete, "--cw --BL %d produced a complete board from an impossible pin" % pid
    assert not seated, "--cw --BL %d seated the pinned piece at (0,0) anyway" % pid
print("ok: --BL %d -> %d board(s), solution=%s, complete=%s" % (pid, len(got), solved, complete))
EOF
    done
    echo "ok: --BL still names the input board's bottom-left corner under --cw"

    # A break inside the kept core must be reported on the user's board, not in
    # mirror space. The fixture swaps the pieces at (4,6) and (4,11), so both
    # directions have to name a row-4 cell -- and un-mirroring the column is the
    # only way the reversed run can.
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_corebreak.csv" "$OUT/rh_cw_cb.csv" \
        --cw --rounds 1 --strip_width 3 --rotate 1 \
        > "$OUT/roundhouse_cw_cb.log" 2>&1 || true
    grep -qE "break in kept shape at \(4,[0-9]+\)-\(4,[0-9]+\)" "$OUT/roundhouse_cw_cb.log" || \
        { cat "$OUT/roundhouse_cw_cb.log"; fail "the core break was not reported in the input's coordinates"; }
    echo "ok: a core break is reported on the input board, not on its mirror"
}

# --hold_band stops the last round freeing what is already standing in the FAR
# half of its final side, so two passes can compound instead of the second
# erasing the first. The fixture is the known solution with the near half of the
# right band emptied: rows 8..15 stay standing -- exactly the half the flag
# retains -- and the search refills rows 0..7 beneath them.
#
# The seam between the two halves is deliberately NOT constrained: the retained
# half is a ceiling, not a required endpoint, so a shorter prefix is a legal
# result and a mismatched join is emitted and labelled hold-join. Getting all
# 256 pieces back is still the assertion here, because the held pieces are never
# re-placed and the deepest reach on this fixture is the completion that fits
# them. verify_hold_snapshot() aborts the run if a held piece ever moves, so the
# "held pieces untouched" check below is belt and braces.
step_roundhouse_hold_band() {
    rh_fixtures
    python3 - data/synth_solution_480.csv "$OUT/rh_hold.csv" <<'EOF' || exit 1
import sys
src, dst = sys.argv[1:3]
line = [l for l in open(src) if l.strip() and not l.lstrip().startswith(("#", "%"))][0]
f = [t.strip() for t in line.split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
# Columns 13..15 are the band a W=3 --rounds 1 --rotate 0 run frees; emptying
# rows 0..7 of it leaves rows 8..15 standing as eight whole levels.
free = {r * 16 + c for r in range(8) for c in range(13, 16)}
open(dst, "w").write("held, 0, " + ", ".join(str(999 if p in free else p) for p in pos)
                     + ", " + ", ".join(rot) + "\n")
print("ok: fixture keeps rows 8..15 of the right band, empties rows 0..7")
EOF
    # The [hold] line is a --verbose line; kept=24 is 8 levels x W=3.
    comp="$OUT/rh_hold.out.csv"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_hold.csv" "$comp" --rounds 1 \
        --strip_width 3 --rotate 0 --hold_band --ties 1 --verbose \
        > "$OUT/roundhouse_hold.log" 2>&1
    grep -qE "\[hold\].*status=ACTIVE.*kept=24" "$OUT/roundhouse_hold.log" || \
        { cat "$OUT/roundhouse_hold.log"; fail "--hold_band did not hold the standing levels"; }
    [ -s "$comp" ] || { tail -5 "$OUT/roundhouse_hold.log"; fail "--hold_band emitted nothing"; }
    python3 - "$comp" "$OUT/rh_hold.csv" data/synth_solution_480.csv <<'EOF' || exit 1
import sys
def row(p):
    l = [x for x in open(p) if x.strip() and not x.lstrip().startswith(("#", "%"))][0]
    f = [t.strip() for t in l.split(",")]
    return f[0], [int(x) for x in f[-512:-256]], f[-256:]
oid, opos, orot = row(sys.argv[1])
_,   hpos, hrot = row(sys.argv[2])
_,   tpos, trot = row(sys.argv[3])
held = [p for p in range(256) if hpos[p] != 999]
moved = [p for p in held if opos[p] != hpos[p] or orot[p] != hrot[p]]
assert not moved, "held pieces were moved: %s" % moved[:5]
assert "999" not in [str(x) for x in opos], "the board is not complete"
assert opos == tpos and orot == trot, "the completion is not the known solution"
assert oid.startswith("held_"), "the input config_id was not kept: %s" % oid
print("ok: 232 held/core pieces untouched, 24 filled to meet them, id %s" % oid)
EOF
    # A band that cannot be held is NOT a refusal: it is freed and searched from
    # nothing, exactly as without the flag, so a damaged band still gets a run.
    fb="$OUT/rh_hold_fb.csv"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_damaged.csv" "$fb" --rounds 1 \
        --strip_width 3 --hold_band --verbose \
        > "$OUT/roundhouse_hold_fb.log" 2>&1 || true
    grep -qE "\[hold\].*status=FALLBACK" "$OUT/roundhouse_hold_fb.log" || \
        { cat "$OUT/roundhouse_hold_fb.log"; fail "an unholdable band was not reported"; }
    [ -s "$fb" ] || { tail -5 "$OUT/roundhouse_hold_fb.log"; fail "the fallback did not search"; }
    # --stop_row would move the strip's top, which the held block already fixes.
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_hold.csv" "$OUT/rh_hold_bad.csv" \
        --rounds 1 --strip_width 3 --hold_band --stop_row 5 \
        > "$OUT/roundhouse_hold_bad.log" 2>&1 && fail "--hold_band --stop_row was accepted"
    grep -q "already fixes the final-side endpoint" "$OUT/roundhouse_hold_bad.log" || \
        { cat "$OUT/roundhouse_hold_bad.log"; fail "the conflicting pair was not explained"; }
    # 4 rounds keep only the core: holding part of the final side, or later
    # passes (which hold), would fix where round 1 starts again; refused, as
    # are the 4-round flags without 4 rounds.
    for bad in "--rounds 4 --hold_band:is for --rounds 1..3" "--rounds 4 --passes 2:with --rounds 4 run one pass" \
               "--rounds 3 --trim 5:needs --rounds 4" "--rounds 3 --keep_base:needs --rounds 4"; do
        bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv "$OUT/rh_refused.csv" \
            ${bad%%:*} > "$OUT/roundhouse_refused.log" 2>&1 && fail "${bad%%:*} was accepted"
        grep -q -- "${bad#*:}" "$OUT/roundhouse_refused.log" || \
            { cat "$OUT/roundhouse_refused.log"; fail "${bad%%:*} was refused without its reason"; }
    done
    # A top-gap board with clean columns 0..5; two gap pieces get swapped
    # colours, so the top cannot complete.
    python3 - data/synth_solution_480.csv data/synth_seed.txt "$OUT/rh_hold4.csv" "$OUT/rh_hold4_seed.txt" <<'EOF' || exit 1
import sys
src, seed, dst, dseed = sys.argv[1:5]
line = [l for l in open(src) if l.strip() and not l.lstrip().startswith(("#", "%"))][0]
f = [t.strip() for t in line.split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
cells = [l.split() for l in open(seed)]
at = {x: p for p, x in enumerate(pos)}
for x in (13 * 16 + 9, 14 * 16 + 12):
    c = cells[at[x]]; c[0], c[1] = c[1], c[0]
open(dseed, "w").write("".join(" ".join(c) + "\n" for c in cells))
keep = [x if x // 16 < 12 or x % 16 < 6 else 999 for x in pos]
open(dst, "w").write("left6, 0, " + ", ".join(map(str, keep)) + ", " + ", ".join(rot) + "\n")
EOF
    # The same board with --cw --rotate 0 --rounds 3 puts the gap on round 2,
    # which cannot complete: the search falls short. By default its input is
    # written back (tag i); --emit_any writes the shorter result instead.
    for m in input any; do
        bin/E555_roundhouse "$OUT/rh_hold4_seed.txt" "$OUT/rh_hold4.csv" "$OUT/rh_short_$m.csv" \
            --rounds 3 --rotate 0 --cw $([ $m = any ] && echo --emit_any) \
            > "$OUT/roundhouse_short_$m.log" 2>&1
    done
    python3 - "$OUT/rh_hold4.csv" "$OUT/rh_short_input.csv" "$OUT/rh_short_any.csv" <<'EOF' || exit 1
import sys
def rows(p):
    out = []
    for l in open(p):
        if not l.strip() or l.lstrip().startswith(("#", "%")): continue
        f = [t.strip() for t in l.split(",")]
        out.append((f[0], f[-512:]))
    return out
(_, inp), = rows(sys.argv[1])
(iid, ib), = rows(sys.argv[2])
(aid, ab), = rows(sys.argv[3])
n = lambda b: sum(x != "999" for x in b[:256])
assert iid == "left6_0i" and ib == inp, "a search that fell short did not write its input back: %s" % iid
assert aid.startswith("left6_0d") and n(ab) < n(inp), "--emit_any did not write the shorter result"
print("ok: a search that falls short writes its input (%d pieces); --emit_any its result (%d)" % (n(ib), n(ab)))
EOF
    echo "ok: held levels met, a damaged band falls back and still runs, --stop_row and the 4-round conflicts refused"
}

# --columns slides a W-column window across the frame and refills it from the
# bottom; no column may end lower than it started. Fixtures cut columns of the
# known solution to uneven heights: the sweep must rebuild a complete 480, and
# columns that no searched window touched must come back byte-identical -- a
# board left rotated or mirrored would still score 480, so only that catches
# a broken map back to the input.
step_roundhouse_columns() {
    python3 - data/synth_solution_480.csv "$OUT/rh_cols.csv" "$OUT/rh_cols_rot1.csv" "$OUT/rh_cols_brk.csv" <<'EOF'
import sys
src, out0, out1, out2 = sys.argv[1:5]
line = [l for l in open(src) if l.strip() and not l.lstrip().startswith(("#", "%"))][0]
f = [t.strip() for t in line.split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
def cut(heights, turned):
    # turned: cut the columns of the frame --rotate 1 sees, i.e. input row c
    # loses its cells from the left edge up to 15 - height.
    out = []
    for x in pos:
        r, c = divmod(x, 16)
        col, h = (r, 15 - c) if turned else (c, r)
        out.append(x if h < heights.get(col, 16) else 999)
    return out
def write(dst, boards):
    with open(dst, "w") as fh:
        for name, p in boards:
            fh.write(name + ", 0, " + ", ".join(str(x) for x in p) + ", " + ", ".join(rot) + "\n")
sky = {4: 9, 5: 12, 6: 7, 11: 13}
write(out0, [("sky", cut(sky, False)), ("full", pos), ("low", cut({2: 3, 3: 0, 8: 5, 9: 11}, False)),
             ("mid", cut({6: 8, 7: 8, 8: 8}, False)), ("edge", cut({0: 4, 15: 6}, False)),
             ("r11", cut({c: 12 for c in range(16)}, False))])
write(out1, [("sky", cut(sky, True))])
# hide: columns 4-6 cut to 8, and the piece of (12,5) floats alone on (14,13)
# (its neighbours cut away), so column 5 stops at 12 without a break.
hide = cut({4: 8, 5: 8, 6: 8, 12: 14, 13: 13, 14: 14}, False)
at = {x: p for p, x in enumerate(pos)}
hide[at[14 * 16 + 13]] = 999
hide[at[12 * 16 + 5]] = 14 * 16 + 13
write(out2, [("hide", hide)])
print("ok: column fixtures written")
EOF
    local t
    for t in 1 4; do
        bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_t$t.csv" \
            --columns --threads "$t" > "$OUT/roundhouse_cols_t$t.log"
    done
    cmp -s "$OUT/rh_cols_t1.csv" "$OUT/rh_cols_t4.csv" || fail "--columns output differs between 1 and 4 threads"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_cw.csv" \
        --columns --cw --num_rows 1 > "$OUT/roundhouse_cols_cw.log"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols_rot1.csv" "$OUT/rh_cols_r1.csv" \
        --columns --rotate 1 > "$OUT/roundhouse_cols_r1.log"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_list.csv" \
        --columns 4 --num_rows 1 > "$OUT/roundhouse_cols_list.log"
    grep -q "id=sky status=DONE .* windows=1 " "$OUT/roundhouse_cols_list.log" || \
        { grep "^\[board\]" "$OUT/roundhouse_cols_list.log"; fail "--columns 4 did not search one window"; }
    # --breaks 1: at most one break per column, on a piece's left or bottom side.
    for t in 1 4; do
        bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols_brk.csv" "$OUT/rh_cols_brk_t$t.csv" \
            --columns 4 --breaks 1 --threads "$t" > "$OUT/roundhouse_cols_brk_t$t.log"
    done
    cmp -s "$OUT/rh_cols_brk_t1.csv" "$OUT/rh_cols_brk_t4.csv" || fail "--columns --breaks output differs between 1 and 4 threads"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols_brk.csv" "$OUT/rh_cols_brk_0.csv" \
        --columns 4 > "$OUT/roundhouse_cols_brk_0.log"
    grep -q "id=hide status=DONE pieces=226->246 (+20) " "$OUT/roundhouse_cols_brk_0.log" || \
        { grep "^\[board\]" "$OUT/roundhouse_cols_brk_0.log"; fail "the break-free refill of the hide fixture changed"; }
    grep -q "id=hide status=DONE pieces=226->247 (+21) breaks=0->2 " "$OUT/roundhouse_cols_brk_t1.log" || \
        { grep "^\[board\]" "$OUT/roundhouse_cols_brk_t1.log"; fail "--breaks 1 did not pass the hidden piece"; }
    python3 - data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_t1.csv" "$OUT/rh_cols_cw.csv" \
              "$OUT/rh_cols_rot1.csv" "$OUT/rh_cols_r1.csv" "$OUT/rh_cols_list.csv" \
              "$OUT/rh_cols_brk.csv" "$OUT/rh_cols_brk_t1.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split()[-4:])) for l in open(sys.argv[1])
        if len(l.split()) >= 4 and all(t.lstrip("-").isdigit() for t in l.split()[-4:])]
def rows(p): return [[x.strip() for x in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
def cells(r):
    pos, rot = [int(x) for x in r[-512:-256]], [int(x) for x in r[-256:]]
    return {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
def breaks(g):
    n = 0
    for cell, (p, s) in g.items():
        e = [seed[p][(d + s) % 4] for d in range(4)]          # top right bottom left
        r, c = divmod(cell, 16)
        if c < 15 and cell + 1 in g:
            q, t = g[cell + 1]; n += e[1] != seed[q][(3 + t) % 4]
        if r < 15 and cell + 16 in g:
            q, t = g[cell + 16]; n += e[0] != seed[q][(2 + t) % 4]
    return n
def same_outside(a, b, keep):
    return all(a.get(x) == b.get(x) for x in range(256) if (x % 16) in keep)
inp, t1, cw, inp1, r1, lst = (rows(p) for p in sys.argv[2:8])
names = [r[0] for r in t1]
assert names == ["sky_0s23", "full_1s0", "low_2s45", "mid_3s24", "edge_4s22", "r11_5s64"], names
for a, b in zip(inp, t1):
    ga, gb = cells(a), cells(b)
    assert len(gb) == 256 and b[1] == "480" and breaks(gb) == 0, "%s is not a complete 480" % b[0]
    assert len({p for p, _ in gb.values()}) == 256, "a piece twice in " + b[0]
assert t1[1][2:] == inp[1][2:], "a complete board must come back unchanged"
# Windows 2-4 .. 9-11 hold the cut columns of sky: 0-1 and 12-15 are never searched.
assert same_outside(cells(inp[0]), cells(t1[0]), {0, 1, 12, 13, 14, 15}), "untouched columns moved"
assert cw[0][1] == "480" and same_outside(cells(inp[0]), cells(cw[0]), {0, 1, 12, 13, 14, 15}), \
    "--cw: untouched columns moved (a missing un-mirror?)"
assert r1[0][1] == "480", "--rotate 1 did not rebuild the turned skyline"
untouched = {x for x in range(256) if x // 16 in (0, 1, 12, 13, 14, 15)}
a, b = cells(inp1[0]), cells(r1[0])
assert all(a.get(x) == b.get(x) for x in untouched), "--rotate 1: untouched rows moved (a missing un-rotate?)"
# --columns 4: only the window 4-6 (cut to 9/12/7 between full columns) is
# searched; it comes back complete, and column 11 stays cut.
ga, gl = cells(inp[0]), cells(lst[0])
assert all(x in gl for x in range(256) if x % 16 in (4, 5, 6)) and breaks(gl) == 0, \
    "--columns 4 did not complete columns 4-6"
assert same_outside(ga, gl, set(range(16)) - {4, 5, 6}), "--columns 4 changed a column outside 4-6"
# --breaks 1: each column owns at most one break (the left and bottom sides of
# its pieces), and nothing outside columns 4-6 moved.
hb, ho = cells(rows(sys.argv[8])[0]), cells(rows(sys.argv[9])[0])
assert same_outside(hb, ho, set(range(16)) - {4, 5, 6}), "--breaks: a column outside 4-6 changed"
own = [0] * 16
for cell, (p, s) in ho.items():
    e = [seed[p][(d + s) % 4] for d in range(4)]          # top right bottom left
    r, c = divmod(cell, 16)
    if c > 0 and cell - 1 in ho:
        q, t = ho[cell - 1]; own[c] += e[3] != seed[q][(1 + t) % 4]
    if r > 0 and cell - 16 in ho:
        q, t = ho[cell - 16]; own[c] += e[2] != seed[q][t % 4]
assert max(own) <= 1 and sum(own) == 2, "--breaks 1: breaks per column %s" % own
print("ok: --columns rebuilt 6 skylines to 480 (identical at 1 and 4 threads), --cw and --rotate 1 too;"
      " --columns 4 completed only columns 4-6; --breaks 1 passed a hidden piece with 2 breaks")
EOF
    # The row-11 cut is only rebuilt by moving pieces below the start heights.
    grep -q "id=r11 status=DONE pieces=192->256 (+64) .* moved=[1-9]" "$OUT/roundhouse_cols_t1.log" || \
        { grep "^\[board\]" "$OUT/roundhouse_cols_t1.log"; fail "the row-11 cut was not rebuilt by reorganising"; }
    if bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_bad.csv" \
            --columns --passes 2 > "$OUT/roundhouse_cols_bad.log" 2>&1; then
        fail "--columns --passes 2 was accepted"
    fi
    grep -q "strip-search option" "$OUT/roundhouse_cols_bad.log" || \
        { cat "$OUT/roundhouse_cols_bad.log"; fail "--columns --passes 2: no refusal message"; }
    if bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_cols.csv" "$OUT/rh_cols_bad.csv" \
            --columns 14 > "$OUT/roundhouse_cols_bad14.log" 2>&1; then
        fail "--columns 14 was accepted at --strip_width 3"
    fi
    grep -q "out of 0..13" "$OUT/roundhouse_cols_bad14.log" || \
        { cat "$OUT/roundhouse_cols_bad14.log"; fail "--columns 14: no range message"; }
    echo "ok: a strip-search flag and a window past column 13 are refused with --columns"
    # --reflow: every break-free re-tiling of each window's cells, each board
    # once. The counts for r12 and r8 (18 and 455 variants) match a brute-force
    # enumeration of every 3-column window; a 2-column window's variants are
    # all among them.
    python3 - data/synth_solution_480.csv "$OUT/rh_reflow.csv" <<'EOF'
import sys
line = [l for l in open(sys.argv[1]) if l.strip() and not l.lstrip().startswith(("#", "%"))][0]
f = [t.strip() for t in line.split(",")]
pos, rot = [int(x) for x in f[-512:-256]], f[-256:]
cut = lambda h: [x if x // 16 < h.get(x % 16, 16) else 999 for x in pos]
with open(sys.argv[2], "w") as fh:
    for name, h in (("r12", {c: 12 for c in range(16)}), ("sky", {4: 9, 5: 12, 6: 7, 11: 13}),
                    ("r8", {c: 8 for c in range(16)})):
        fh.write(name + ", 0, " + ", ".join(map(str, cut(h))) + ", " + ", ".join(rot) + "\n")
EOF
    for t in 1 4; do
        bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_reflow.csv" "$OUT/rh_reflow_t$t.csv" \
            --reflow --threads "$t" > "$OUT/roundhouse_reflow_t$t.log"
    done
    cmp -s "$OUT/rh_reflow_t1.csv" "$OUT/rh_reflow_t4.csv" || fail "--reflow output differs between 1 and 4 threads"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_reflow.csv" "$OUT/rh_reflow_w2.csv" \
        --reflow --strip_width 2 > "$OUT/roundhouse_reflow_w2.log"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_reflow.csv" "$OUT/rh_reflow_ties.csv" \
        --reflow --ties 2 > "$OUT/roundhouse_reflow_ties.log"
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_reflow.csv" "$OUT/rh_reflow_deep.csv" \
        --reflow --tie_depth 3 > "$OUT/roundhouse_reflow_deep.log"
    python3 - data/synth_seed.txt "$OUT/rh_reflow.csv" "$OUT/rh_reflow_t1.csv" "$OUT/rh_reflow_w2.csv" \
              "$OUT/rh_reflow_ties.csv" "$OUT/rh_reflow_deep.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split()[-4:])) for l in open(sys.argv[1])
        if len(l.split()) >= 4 and all(t.lstrip("-").isdigit() for t in l.split()[-4:])]
def rows(p): return [[x.strip() for x in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
def cells(r):
    pos, rot = [int(x) for x in r[-512:-256]], [int(x) for x in r[-256:]]
    return {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
def score(g):
    sc = br = 0
    for cell, (p, s) in g.items():
        e = [seed[p][(d + s) % 4] for d in range(4)]          # top right bottom left
        r, c = divmod(cell, 16)
        for n, mine, theirs in ((cell + 1, 1, 3), (cell + 16, 0, 2)):
            if (n == cell + 1 and c == 15) or (n == cell + 16 and r == 15) or n not in g: continue
            q, t = g[n]
            if e[mine] == seed[q][(theirs + t) % 4]: sc += 1
            else: br += 1
    return sc, br
inp = {r[0]: cells(r) for r in rows(sys.argv[2])}
def check(path, cap=None, depth=0):
    seen, per = set(), {}
    for r in rows(path):
        name, tag = r[0].split("_")[0], r[0].split("_")[1]
        g, gi = cells(r), inp[name]
        key = tuple(r[-512:])
        assert key not in seen, "%s: %s written twice" % (path, r[0])
        seen.add(key)
        assert set(g) == set(gi) and len({p for p, _ in g.values()}) == len(g), "%s: %s moved cells" % (path, r[0])
        assert score(g) == (score(gi)[0], 0) and int(r[1]) == score(gi)[0], "%s: %s changed the score" % (path, r[0])
        per.setdefault(name, []).append(tag)
        if depth and not tag.endswith("i"):
            h = {c: max([x // 16 for x in g if x % 16 == c], default=-1) + 1 for c in range(16)}
            assert any(g[x] != gi[x] and h[x % 16] - 1 - x // 16 >= depth for x in g), \
                "%s: %s changes nothing %d rows deep" % (path, r[0], depth)
    for name, tags in per.items():
        assert tags[0].endswith("i"), "%s: %s does not start with its input" % (path, name)
        assert cap is None or len(tags) <= cap + 1, "%s: %s has %d rows" % (path, name, len(tags))
    return seen, {n: len(t) - 1 for n, t in per.items()}
w3, n3 = check(sys.argv[3])
assert n3["r12"] == 18 and n3["r8"] == 455, "variants per board changed: %s" % n3
w2, _ = check(sys.argv[4])
assert w2 <= w3, "a 2-column variant is missing from the 3-column sweep"
check(sys.argv[5], cap=2)
_, nd = check(sys.argv[6], depth=3)
print("ok: --reflow wrote %s variants (same cells and score, each once, 1 = 4 threads); W=2 within W=3;"
      " --ties 2 and --tie_depth 3 hold (%s)" % (n3, nd))
EOF
}

# The roundhouse only ever places pieces matching on every committed side, so a
# break or a frame violation in its output is a bug, not merely a worse board.
step_roundhouse_legal() {
    rh_fixtures
    # --rounds 3 --strip_width 5 is the one cut too wide to exhaust, so this run
    # stops on its budget and the emitted set is whatever it reached. Legality is
    # the assertion, not which boards came out.
    bin/E555_roundhouse data/synth_seed.txt "$OUT/rh_rows10.csv" "$OUT/rh_r3.csv" \
        --rounds 3 --strip_width 5 --ties 4 --wall_time 8 > "$OUT/roundhouse_r3.log"
    # A wrong corner piece pinned where the final side starts leaves it no start
    # chain: the side grows back from its closing corner to the row above the
    # start (256->253); --one_end places nothing (256->208).
    for e in "" --one_end; do
        bin/E555_roundhouse data/synth_seed.txt data/synth_solution_480.csv "$OUT/rh_far$e.csv" \
            --rounds 1 --strip_width 3 --TR 31 $e > "$OUT/roundhouse_far$e.log"
    done
    grep -q "pieces=256->253 " "$OUT/roundhouse_far.log" && grep -q "pieces=256->208 " "$OUT/roundhouse_far--one_end.log" || \
        { grep -h "\[board\]" "$OUT"/roundhouse_far*.log; fail "the far end of the final side did not grow back (or --one_end did not stop it)"; }
    python3 - data/synth_seed.txt "$OUT/rh_r3.csv" "$OUT/rh_far.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip()]
face = lambda p, rot, d: seed[p][(d + rot) % 4]
n = 0
for line in open(sys.argv[2]).readlines() + open(sys.argv[3]).readlines():
    if not line.strip() or line.lstrip()[0] in "#%": continue
    f = [t.strip() for t in line.split(",")][-512:]
    cell = {}
    for p, x in enumerate(int(v) for v in f[:256]):
        if x != 999: cell[divmod(x, 16)] = (p, int(f[256 + p]))
    for (r, c), (p, ro) in cell.items():
        if (r, c + 1) in cell:
            q, qo = cell[(r, c + 1)]
            assert face(p, ro, 1) == face(q, qo, 3), "break at (%d,%d)-(%d,%d)" % (r, c, r, c + 1)
        if (r + 1, c) in cell:
            q, qo = cell[(r + 1, c)]
            assert face(p, ro, 0) == face(q, qo, 2), "break at (%d,%d)-(%d,%d)" % (r, c, r + 1, c)
        for d, on in ((0, r == 15), (1, c == 15), (2, r == 0), (3, c == 0)):
            assert (face(p, ro, d) == 0) == on, "frame violation at (%d,%d)" % (r, c)
    n += 1
assert n, "no boards emitted"
print("ok: %d board(s), every placed junction matched, frame intact" % n)
EOF
}

# Default --break_mode stuck is the greedy dive engine: every dive fills all 256
# cells, so this run must always produce a complete board.
step_backtracker_dives() {
    bin/E555_backtracker data/seed_Edge5.txt data/board_example_462.csv "$OUT/bt1.csv" \
        --holes data/holes_open_border_TRL.csv --breaks 60 \
        --restarts 500 --time_limit 15 --threads 4 > "$OUT/bt1.log"
    nf=$(awk -F, '!/^#/{print NF; exit}' "$OUT/bt1.csv")
    [ "$nf" = "514" ] || fail "expected 514 fields, got $nf"
    grep -q "\[dive\]" "$OUT/bt1.log" || fail "greedy engine did not run for --break_mode stuck"
    # Every dive completes, so the streamed best board must have no unplaced cell.
    unplaced=$(awk -F, '!/^#/{n=0; for(i=3;i<=258;i++) if ($i==999) n++; print n; exit}' "$OUT/bt1.csv")
    [ "$unplaced" = "0" ] || fail "greedy dive left $unplaced cells unplaced"
    bin/E555_backtracker data/seed_Edge5.txt "$OUT/bt1.csv" "$OUT/bt2.csv" \
        --holes data/holes_open_border_TRL.csv --breaks 60 \
        --restarts 500 --time_limit 5 --threads 4 > "$OUT/bt2.log"
    [ -s "$OUT/bt2.csv" ] || fail "round-trip run produced no output"
    echo "ok: greedy dives complete the board, canonical output, round-trip accepted"
}

# The exhaustive modes exist to produce trustworthy negative results, so the
# solution count must not depend on how many threads happen to be available.
# tests/fixtures/holes_top3.csv reopens the top three rows of the known
# solution: small enough to enumerate exhaustively in well under a second.
step_backtracker_exhaustive() {
    for t in 1 4; do
        bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv "$OUT/ex$t.csv" \
            --holes tests/fixtures/holes_top3.csv --order mrv --breaks 0 \
            --max_emitted 0 --threads $t > "$OUT/ex$t.log"
    done
    s1=$(grep -oE 'full_solutions *= *[0-9]+' "$OUT/ex1.log" | grep -oE '[0-9]+$')
    s4=$(grep -oE 'full_solutions *= *[0-9]+' "$OUT/ex4.log" | grep -oE '[0-9]+$')
    [ -n "$s1" ] && [ "$s1" = "$s4" ] || fail "solution count differs by thread count: 1thr=$s1 4thr=$s4"
    echo "ok: $s1 solutions at both thread counts"
}

# --stop_row/--stop_column restrict the search to a band and emit every way to
# fill it, for the finalizer to resume from.  tests/fixtures/holes_row0_x4.csv
# reopens four cells of the bottom border row, which enumerates exhaustively in
# well under a second.  The three things that must hold are the three the
# finalizer depends on: exactly the band is placed, nothing outside it is, and
# the band is perfectly matched (score 15 = the 15 horizontal edges of one row).
step_backtracker_stop_band() {
    bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv "$OUT/sb.csv" \
        --holes tests/fixtures/holes_row0_x4.csv --stop_row 0 --order rowmajor \
        --breaks 0 --max_emitted 0 --threads 4 > "$OUT/sb.log"
    band="$OUT/sb.csv.stop_row0.csv"
    [ -s "$band" ] || fail "no stop-band file at $band"
    n=$(grep -vc '^#' "$band")
    [ "$n" -gt 0 ] || fail "stop-band file has no data lines"
    bad=$(awk -F, '!/^#/{p=0; out=0; for(i=3;i<=258;i++) if ($i!=999) { p++; if ($i>15) out++ }
                          if (p!=16 || out!=0 || $2!=15) n++ } END{print n+0}' "$band")
    [ "$bad" = "0" ] || fail "$bad of $n bands are not an exact, row-0-only band"

    # Emission order is racy across threads, but the SET enumerated must not be.
    for t in 1 4; do
        bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv "$OUT/sb$t.csv" \
            --holes tests/fixtures/holes_row0_x4.csv --stop_row 0 --order rowmajor \
            --breaks 0 --max_emitted 0 --threads $t > "$OUT/sb$t.log"
        grep -v '^#' "$OUT/sb$t.csv.stop_row0.csv" | cut -d, -f2- | sort > "$OUT/sbset$t.txt"
    done
    cmp -s "$OUT/sbset1.txt" "$OUT/sbset4.txt" \
        || fail "stop-band enumeration differs between 1 and 4 threads"

    # --reverse anchors the band at the far side: rows 15..15 for --stop_row 0.
    bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv "$OUT/sbr.csv" \
        --stop_row 0 --reverse --breaks 0 --max_emitted 1 --threads 1 > "$OUT/sbr.log"
    [ -s "$OUT/sbr.csv.stop_row0_rev.csv" ] || fail "no reversed stop-band file"
    top=$(awk -F, '!/^#/{for(i=3;i<=258;i++) if ($i!=999 && $i<240) bad++} END{print bad+0}' \
          "$OUT/sbr.csv.stop_row0_rev.csv")
    [ "$top" = "0" ] || fail "--reverse band placed $top cells outside the top row"

    # A band must be refused where it could only mislead: a broken edge would be
    # rejected by the finalizer later, and --jump can never complete the band.
    bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv "$OUT/sbx.csv" \
        --stop_row 3 --breaks 5 > "$OUT/sbx.log" 2>&1 && \
        fail "--stop_row accepted --breaks 5"
    grep -q "requires --breaks 0" "$OUT/sbx.log" || fail "wrong error for --breaks"

    echo "ok: $n exact row-0 bands, thread-independent, --reverse and guards correct"
}

# --early_release N moves the DFS leaf N cells before the end of the search
# sequence.  N=44 on the 48 cells holes_top3.csv opens adds four pieces, so every
# run is instant.  Every order must stop with exactly 44 cells open and no break;
# rowmajor and spiralout also pin WHICH four cells, both ways round, which is
# what shows the gate follows --order and --reverse.  The gate can fall inside
# the frontier builder that splits one record across threads, and N=0 must be
# exactly the run without the flag.
step_backtracker_release() {
    local o rev extra tags=()
    local bt=(bin/E555_backtracker data/synth_seed.txt data/synth_solution_480.csv)
    local open=(--holes tests/fixtures/holes_top3.csv --breaks 0)
    for o in rowmajor colmajor snake spiral centerout spiralout mrv; do
        for rev in "" --reverse; do
            "${bt[@]}" "$OUT/er_$o$rev.csv" "${open[@]}" --order "$o" $rev \
                --early_release 44 --threads 1 > "$OUT/er_$o$rev.log" \
                || fail "--early_release 44 --order $o $rev failed"
            tags+=("$o$rev")
        done
    done
    # Gate at sequence position 2, inside the search-parallel frontier builder.
    "${bt[@]}" "$OUT/er_par.csv" "${open[@]}" --order rowmajor --early_release 46 \
        --threads 4 > "$OUT/er_par.log" || fail "--early_release 46 --threads 4 failed"
    python3 - "$OUT" "${tags[@]}" par <<'EOF' || exit 1
import sys
out, tags = sys.argv[1], sys.argv[2:]
seed = [list(map(int, l.split())) for l in open("data/synth_seed.txt") if l.strip()]
face = lambda p, s, d: seed[p][(d + s) % 4]
want = {                       # the cells placed before the gate, in board order
    "rowmajor": [(13, 0), (13, 1), (13, 2), (13, 3)],
    "rowmajor--reverse": [(13, 12), (13, 13), (13, 14), (13, 15)],
    "spiralout": [(13, 10), (13, 11), (13, 12), (13, 13)],
    "spiralout--reverse": [(13, 2), (13, 3), (13, 4), (13, 5)],
    "par": [(13, 0), (13, 1)],
}
for tag in tags:
    path = "%s/er_%s.csv" % (out, tag)
    rows = [l for l in open(path) if l.strip() and l.lstrip()[0] not in "#%"]
    assert len(rows) == 1, "%s: %d rows, expected 1" % (path, len(rows))
    f = [t.strip() for t in rows[0].split(",")][-512:]
    cell = {int(x): (p, int(f[256 + p])) for p, x in enumerate(f[:256]) if int(x) != 999}
    for x, (p, s) in cell.items():
        r, c = divmod(x, 16)
        if c < 15 and x + 1 in cell:
            assert face(p, s, 1) == face(*cell[x + 1], 3), "%s: break right of (%d,%d)" % (path, r, c)
        if r < 15 and x + 16 in cell:
            assert face(p, s, 0) == face(*cell[x + 16], 2), "%s: break above (%d,%d)" % (path, r, c)
        for d, edge in ((0, r == 15), (1, c == 15), (2, r == 0), (3, c == 0)):
            assert (face(p, s, d) == 0) == edge, "%s: frame violation at (%d,%d)" % (path, r, c)
    assert all(x >= 208 for x in range(256) if x not in cell), "%s: a cell outside the holes is open" % path
    added = sorted(divmod(x, 16) for x in cell if x >= 208)
    k = 2 if tag == "par" else 4
    assert len(added) == k, "%s: %d pieces added, expected %d" % (path, len(added), k)
    if tag in want:
        assert added == want[tag], "%s: placed %s, expected %s" % (path, added, want[tag])
print("ok: %d runs stop at the gate break-free; rowmajor and spiralout place the expected cells both ways" % len(tags))
EOF

    # N=0 is off: byte-identical to the run without the flag.
    "${bt[@]}" "$OUT/er_off0.csv" "${open[@]}" --order rowmajor --early_release 0 \
        --threads 1 > "$OUT/er_off0.log" || fail "--early_release 0 failed"
    "${bt[@]}" "$OUT/er_off.csv" "${open[@]}" --order rowmajor \
        --threads 1 > "$OUT/er_off.log" || fail "the run without --early_release failed"
    cmp -s "$OUT/er_off0.csv" "$OUT/er_off.csv" || fail "--early_release 0 changed the output"

    # Anything that would make "N cells before the end" mean something else is refused.
    for extra in "--breaks 5" "--jump" "--order 2sides" "--stop_row 3" "--max_emitted 2"; do
        "${bt[@]}" "$OUT/er_bad.csv" --early_release 10 $extra > "$OUT/er_bad.log" 2>&1 \
            && fail "--early_release accepted $extra"
        grep -q -- "--early_release" "$OUT/er_bad.log" || fail "no --early_release refusal for $extra"
    done
    echo "ok: N=0 is the plain run; --breaks, --jump, 2sides, --stop_row and --max_emitted 2 refused"

    # --early_release R,C releases right after the named cell: K is the number of
    # searched cells after it in --order, so the 4th cell placed gives K=44.
    "${bt[@]}" "$OUT/er_cell.csv" "${open[@]}" --order rowmajor --early_release 13,3 \
        --threads 1 > "$OUT/er_cell.log" || fail "--early_release 13,3 failed"
    cmp -s "$OUT/er_cell.csv" "$OUT/er_rowmajor.csv" || fail "rowmajor 13,3 differs from 44"
    "${bt[@]}" "$OUT/er_cell_rev.csv" "${open[@]}" --order spiralout --reverse \
        --early_release 13,5 --threads 1 > "$OUT/er_cell_rev.log" || fail "--early_release 13,5 failed"
    cmp -s "$OUT/er_cell_rev.csv" "$OUT/er_spiralout--reverse.csv" || fail "spiralout --reverse 13,5 differs from 44"
    "${bt[@]}" "$OUT/er_bad.csv" "${open[@]}" --order mrv --early_release 13,3 > "$OUT/er_bad.log" 2>&1 \
        && fail "--early_release R,C accepted with mrv"
    "${bt[@]}" "$OUT/er_closed.csv" "${open[@]}" --order rowmajor --early_release 0,0 \
        > "$OUT/er_closed.log" || fail "--early_release 0,0 failed"
    grep -q "release cell (r=0,c=0) is not open" "$OUT/er_closed.log" || fail "a closed release cell was not reported"
    [ "$(grep -vc '^#' "$OUT/er_closed.csv")" = 0 ] || fail "a board with a closed release cell was written"
    echo "ok: R,C gives the K of its place in the order; mrv refused; a closed cell is reported, not written"

    # --order frontier fills the layers around the placed pieces one by one: on
    # holes_top3 those are rows 13, 14, 15, so 13,5 releases after row 13 = K 32.
    local fr=(--order frontier --threads 1)
    "${bt[@]}" "$OUT/fr_cell.csv" "${open[@]}" "${fr[@]}" --early_release 13,5 > "$OUT/fr_cell.log" \
        || fail "frontier --early_release 13,5 failed"
    "${bt[@]}" "$OUT/fr_k.csv" "${open[@]}" "${fr[@]}" --early_release 32 > "$OUT/fr_k.log" \
        || fail "frontier --early_release 32 failed"
    "${bt[@]}" "$OUT/fr_t4.csv" "${open[@]}" --order frontier --threads 4 --early_release 32 \
        --no_hall --no_colour_count > "$OUT/fr_t4.log" || fail "frontier at 4 threads failed"
    grep -q "colour_count=off" "$OUT/fr_t4.log" || fail "--no_colour_count not in the header"
    cmp -s "$OUT/fr_cell.csv" "$OUT/fr_k.csv" || fail "frontier 13,5 differs from 32"
    [ "$(grep -c 'frontier layers' "$OUT/fr_cell.log")" = 1 ] \
        && grep -q "layer cells: 1:16 2:16 3:16   --early_release 13,5 is in layer 1: 32 cell(s) (layers 2-3)" \
            "$OUT/fr_cell.log" || fail "frontier did not draw its layer map once"
    cmp -s "$OUT/fr_k.csv" "$OUT/fr_t4.csv" || fail "frontier differs at 4 threads"
    python3 - "$OUT/fr_cell.csv" <<'PY' || fail "frontier did not release after a complete row 13"
import sys
f = [l for l in open(sys.argv[1]) if not l.startswith("#")][0].split(",")[-512:]
cells = {int(x) for x in f[:256] if int(x) != 999}
assert all(208 + c in cells for c in range(16)) and not any(x >= 224 for x in cells)
PY
    echo "ok: frontier releases after whole layers (13,5 == 32), the same at 4 threads; the layer map is drawn once"

    # --frame_last: with the frame and the ring inside it lifted, --early_release
    # 60 (the open frame cells) releases a board whose 196 inner cells are placed.
    local ring=(--holes data/holes_open_border_TBLR.csv --breaks 0 --no_hall
                --no_colour_count --frame_last --early_release 60 --threads 1)
    for o in frontier mrv rowmajor; do
        "${bt[@]}" "$OUT/fl_$o.csv" "${ring[@]}" --order "$o" > "$OUT/fl_$o.log" \
            || fail "--frame_last --order $o failed"
        python3 - "$OUT/fl_$o.csv" <<'PY' || fail "--frame_last --order $o: not the whole interior with the frame open"
import sys
f = [l for l in open(sys.argv[1]) if not l.startswith("#")][0].split(",")[-512:]
cells = {int(x) for x in f[:256] if int(x) != 999}
assert len(cells) == 196 and not any(x // 16 in (0, 15) or x % 16 in (0, 15) for x in cells)
PY
    done
    "${bt[@]}" "$OUT/fl_res.csv" "${ring[@]}" --order frontier --resume > "$OUT/fl_res.log" \
        || fail "--frame_last --resume failed"
    grep -q ';frame_last=1;' "$OUT/fl_res.csv" || fail "the identifier does not record --frame_last"
    bin/E555_backtracker data/synth_seed.txt "$OUT/fl_res.csv" "$OUT/fl_res2.csv" --order frontier \
        --early_release 60 --breaks 0 --resume > "$OUT/fl_res2.log" 2>&1 \
        && fail "a --frame_last row was resumed without --frame_last"
    # 2sides/4sides sweep the open inner cells first, the frame cells after them:
    # the 32 targets the side preview draws hold no frame cell (79 inner are open).
    for o in 2sides 4sides; do
        "${bt[@]}" "$OUT/fl_$o.csv" --holes data/holes_open_border_TBLR.csv --breaks 0 \
            --frame_last --order "$o" --verbose --time_limit 2 --threads 1 > "$OUT/fl_$o.log" \
            || fail "--frame_last --order $o failed"
        python3 - "$OUT/fl_$o.log" <<'PY' || fail "--frame_last --order $o: a frame cell before an inner one"
import re, sys
line = [l for l in open(sys.argv[1]) if l.startswith("[side-order]")][0]
cells = [(int(r), int(c)) for r, c in re.findall(r"\((\d+),(\d+)\)", line)]
assert len(cells) == 32 and not any(r in (0, 15) or c in (0, 15) for r, c in cells)
PY
    done
    echo "ok: --frame_last releases the whole interior, frame open, in frontier, mrv and rowmajor; recorded by --resume; 2sides/4sides sweep the frame last"
}

# --resume cuts one exact search into sessions.  The proof that nothing is
# skipped and nothing searched twice is a count: the test hook
# E555_BT_NODE_BUDGET stops every session at a fixed node, and the sessions'
# DFS visits must add up to one straight run's exactly, plus the nodes each
# session re-places to get back to where the last one stopped.  The real row-12
# partial with rows 9-15 open is searched to the end in about a second in each
# order used (mrv 1.06 M visits, the others under 100 k), on rows and turned.
step_backtracker_resume() {
    local bt=bin/E555_backtracker seed=data/seed_Edge5.txt part=data/board_partial_row12.csv
    local d="$OUT/resume" spec tag budget in n ref sum placed extra
    mkdir -p "$d"
    python3 -c "print(','.join('1' if c // 16 >= 9 else '0' for c in range(256)))" > "$d/ge9.csv"
    python3 -c "print(','.join('1' if c // 16 <= 6 else '0' for c in range(256)))" > "$d/le6.csv"
    # Length of the at= path of a one-row --resume output (0 for done).
    local plen='!/^#/ { s = $3; if (s ~ /;done/) { print 0; next }
                        sub(/.*;at=/, "", s); sub(/\+$/, "", s); print (s == "" ? 0 : split(s, a, ".")) }'

    # 1. Stops at the time limit: the sessions are one run, node for node.
    for spec in "rm 4096 --order rowmajor --holes $d/ge9.csv" \
                "mrv 65536 --order mrv --holes $d/ge9.csv" \
                "rot 16384 --order centerout --rotate 2 --holes $d/le6.csv" \
                "fr 4096 --order frontier --holes $d/ge9.csv"; do
        set -- $spec; tag=$1; budget=$2; shift 2
        "$bt" "$seed" "$part" "$d/$tag.ref.csv" "$@" --threads 1 --verbose \
            > "$d/$tag.ref.log" || fail "$tag: the straight run failed"
        ref=$(sed -n 's/.*DFS visits=\([0-9]*\).*/\1/p' "$d/$tag.ref.log")
        in=$part; n=0; sum=0; placed=0
        while :; do
            n=$((n + 1)); [ "$n" -le 60 ] || fail "$tag: the search did not end in 60 sessions"
            E555_BT_NODE_BUDGET=$budget "$bt" "$seed" "$in" "$d/$tag.$n.csv" "$@" \
                --threads 1 --verbose --resume > "$d/$tag.$n.log" || fail "$tag: session $n failed"
            sum=$((sum + $(sed -n 's/.*DFS visits=\([0-9]*\).*/\1/p' "$d/$tag.$n.log")))
            in="$d/$tag.$n.csv"
            grep -q ';done,' "$in" && break
            placed=$((placed + $(awk -F, "$plen" "$in")))
        done
        [ "$n" -ge 3 ] || fail "$tag: $n session(s): the node budget did not cut the search"
        [ "$sum" -eq $((ref + placed)) ] \
            || fail "$tag: the sessions visited $sum nodes; one run visits $ref, plus $placed re-placed"
        [ "$(grep -v '^#' "$in" | cut -d, -f2)" = "$(grep -v '^#' "$d/$tag.ref.csv" | cut -d, -f2)" ] \
            || fail "$tag: the sessions end on another score than the straight run"
        echo "ok: $tag: $n sessions visit $sum nodes = one run's $ref + $placed re-placed"
    done

    # 2. Stops after a released board: each run releases the NEXT one, until done.
    #    Synthetic, turned: the truth's own prefix survives every prune, so it
    #    must be among them -- whichever region a wrong skip would lose.
    for spec in "er $seed $part --holes $d/ge9.csv --early_release 108" \
                "ers data/synth_seed.txt data/synth_solution_480.csv --rotate 1 --early_release 44 --holes tests/fixtures/holes_top3.csv"; do
        set -- $spec; tag=$1; local s=$2; in=$3; shift 3
        n=0
        while :; do
            n=$((n + 1)); [ "$n" -le 40 ] || fail "$tag: no end in 40 sessions"
            "$bt" "$s" "$in" "$d/$tag.$n.csv" "$@" --order rowmajor --resume --threads 1 \
                > "$d/$tag.$n.log" || fail "$tag: session $n failed"
            in="$d/$tag.$n.csv"
            grep -q ';done,' "$in" && break
        done
    done
    python3 - "$d" <<'EOF' || exit 1
import glob, sys
d = sys.argv[1]
def rows(path):
    return [l.strip().split(",") for l in open(path) if l.strip() and not l.startswith("#")]
for tag, seedf, rot, n_open, want in (("er", "data/seed_Edge5.txt", 0, 108, 5),
                                      ("ers", "data/synth_seed.txt", 1, 44, 1)):
    seed = [list(map(int, l.split())) for l in open(seedf) if l.strip()]
    face = lambda p, s, k: seed[p][(k + s) % 4]
    files = sorted(glob.glob("%s/%s.*.csv" % (d, tag)), key=lambda f: int(f.split(".")[-2]))
    boards, paths = [], []
    for f in files[:-1]:
        (r,) = rows(f)
        ident = r[2]
        assert ";at=" in ident and ident.endswith("+"), "%s: not stopped after a board: %s" % (f, ident[-40:])
        pos, sp = r[-512:-256], r[-256:]
        cell = {int(x): (p, int(sp[p])) for p, x in enumerate(pos) if int(x) != 999}
        assert 256 - len(cell) == n_open, "%s: %d cells open, expected %d" % (f, 256 - len(cell), n_open)
        for x, (p, s) in cell.items():
            rr, c = divmod(x, 16)
            if c < 15 and x + 1 in cell: assert face(p, s, 1) == face(*cell[x + 1], 3), "%s: break" % f
            if rr < 15 and x + 16 in cell: assert face(p, s, 0) == face(*cell[x + 16], 2), "%s: break" % f
        boards.append(tuple(sorted(cell.items())))
        keys = [int(k) for k in ident.split(";at=")[1].rstrip("+").split(".")]
        paths.append([(k & ~3) | ((k + rot) & 3) for k in keys])    # search-frame keys
    assert len(boards) >= want, "%s: %d released boards, expected at least %d" % (tag, len(boards), want)
    assert len(set(boards)) == len(boards), "%s: a released board came twice" % tag
    assert all(a < b for a, b in zip(paths, paths[1:])), "%s: a run went back in search order" % tag
    (last,) = rows(files[-1])
    assert last[2].endswith(";done"), "%s: the last run is not done" % tag
    assert last[-512:] == rows(files[-2])[0][-512:], "%s: done lost the last released board" % tag
    if tag == "ers":
        t = rows("data/synth_solution_480.csv")[0]
        truth = {int(t[-512 + p]): (p, int(t[-256 + p])) for p in range(256)}
        assert any(all(truth[x] == v for x, v in b) for b in boards), "ers: the truth's prefix was skipped"
    print("ok: %s: %d runs release %d distinct boards in search order, then done" % (tag, len(files), len(boards)))
EOF
    # A done row is not written again: the file that first wrote it keeps it.
    "$bt" data/synth_seed.txt "$in" "$d/ers.again.csv" --rotate 1 --early_release 44 \
        --order rowmajor --resume --threads 1 > "$d/ers.again.log" || fail "the run on a done row failed"
    [ "$(grep -vc '^#' "$d/ers.again.csv")" = 0 ] && grep -q "skipped(done)        = 1" "$d/ers.again.log" \
        || fail "a done row was written again"

    # 3. Many records: thread-independent, --resume_score, the score summary.
    python3 - "$d" <<'EOF' || exit 1
import sys
d = sys.argv[1]
seed = [list(map(int, l.split())) for l in open("data/synth_seed.txt") if l.strip()]
t = [l.strip().split(",") for l in open("data/synth_solution_480.csv") if l.strip() and not l.startswith("#")][0]
pos, rot = [int(x) for x in t[-512:-256]], t[-256:]
def score(p):
    cell = {x: (i, int(rot[i])) for i, x in enumerate(p) if x != 999}
    f = lambda q, s, k: seed[q][(k + s) % 4]
    return sum((x % 16 < 15 and x + 1 in cell and f(*cell[x], 1) == f(*cell[x + 1], 3)) +
               (x < 240 and x + 16 in cell and f(*cell[x], 0) == f(*cell[x + 16], 2)) for x in cell)
with open(d + "/multi.csv", "w") as out:            # the truth, its top 1..3 rows emptied
    for k in (1, 2, 3):
        p = [x if x < 256 - 16 * k else 999 for x in pos]
        out.write(",".join(["top%d" % k, "0"] + [str(x) for x in p] + rot) + "\n")
open(d + "/score_top2", "w").write(str(score([x if x < 224 else 999 for x in pos])))
cells = {c: i for i, c in enumerate(pos)}
with open(d + "/dup.csv", "w") as out:              # identical once rows 13-15 are holes
    for k in range(3):
        q = pos[:]
        a, b = cells[208 + k], cells[240 + k]
        q[a], q[b] = q[b], q[a]
        out.write(",".join(["d%d" % k, "0"] + [str(x) for x in q] + rot) + "\n")
EOF
    local sbt=("$bt" data/synth_seed.txt)
    for n in 1 4; do
        "${sbt[@]}" "$d/multi.csv" "$d/m$n.csv" --order rowmajor --early_release 20 --resume \
            --threads "$n" --verbose > "$d/m$n.log" || fail "the three-row run at $n thread(s) failed"
        [ "$(grep -c '=== INITIAL BOARD \[row ' "$d/m$n.log")$(grep -c '=== FINAL BOARD \[row ' "$d/m$n.log")" = 11 ] \
            || fail "--verbose should draw one example row, before and after, at $n thread(s)"
    done
    cmp -s <(grep -v '^#' "$d/m1.csv" | sort) <(grep -v '^#' "$d/m4.csv" | sort) \
        || fail "--resume wrote other rows at 4 threads than at 1"
    "${sbt[@]}" "$d/multi.csv" "$d/ms.csv" --resume --resume_score "$(cat "$d/score_top2")" \
        --order rowmajor --early_release 20 --threads 2 > "$d/ms.log" || fail "--resume_score run failed"
    [ "$(grep -v '^#' "$d/ms.csv" | cut -d, -f1 | sort | tr '\n' ' ')" = "top1 top2 " ] \
        || fail "--resume_score should keep top1 and top2 (ids as read) and drop top3"
    grep -q "skipped(below" "$d/ms.log" || fail "no --resume_score count in the summary"
    # The summary against the rows: 3 boards (odd), then 2 (even: 449 and 441 give 445.0).
    python3 - "$d/m1.csv" "$d/m1.log" "$d/ms.csv" "$d/ms.log" <<'EOF' || exit 1
import math, re, statistics, sys
for csv, log in ((sys.argv[1], sys.argv[2]), (sys.argv[3], sys.argv[4])):
    s = sorted(int(l.split(",")[1]) for l in open(csv) if l.strip() and not l.startswith("#"))
    m = re.search(r"output scores: boards=(\d+) min=(\d+) max=(\d+) mean=([\d.]+) std=([\d.]+) "
                  r"median=([\d.]+) \(--resume_score (\d+) keeps (\d+)\)", open(log).read())
    assert m, "no output scores line in " + log
    med = statistics.median(s)
    want = (len(s), s[0], s[-1], "%.2f" % statistics.fmean(s), "%.2f" % statistics.pstdev(s),
            "%.1f" % med, math.ceil(med), sum(x >= math.ceil(med) for x in s))
    got = (int(m[1]), int(m[2]), int(m[3]), m[4], m[5], m[6], int(m[7]), int(m[8]))
    assert got == want, "summary %s, the rows say %s" % (got, want)
    print("ok: output scores line agrees with its %d rows: %s" % (len(s), m[0]))
EOF

    # 4. Dedup: fresh rows identical after --holes are skipped and not written;
    #    rows carrying an identifier are each their own search state.
    "${sbt[@]}" "$d/dup.csv" "$d/dd.csv" --resume --holes tests/fixtures/holes_top3.csv \
        --threads 2 > "$d/dd.log" || fail "dedup run failed"
    [ "$(grep -vc '^#' "$d/dd.csv")" = 1 ] || fail "duplicates after --holes were written"
    [ "$(grep -c 'DUPLICATE.*not written' "$d/dd.log")" = 2 ] || fail "two duplicates not reported"
    grep -hv '^#' "$d/er.1.csv" "$d/er.5.csv" > "$d/two.csv"
    "$bt" "$seed" "$d/two.csv" "$d/two_out.csv" --order rowmajor --early_release 108 --resume \
        --threads 2 > "$d/two.log" || fail "two identifier rows failed"
    [ "$(grep -vc '^#' "$d/two_out.csv")" = 2 ] || fail "identifier rows were deduplicated"
    echo "ok: thread-independent; --resume_score drops the low row; duplicates skip only fresh rows"

    # 5. Readers: rank keeps the identifier, the viewer and the finalizer read
    #    the row, and without --resume it is a plain board.
    python3 tools/E555_rank.py "$d/er.1.csv" --seed_file "$seed" --sort score --top 1 \
        --out "$d/rank.csv" > /dev/null || fail "rank failed on a --resume row"
    cmp -s <(grep -v '^#' "$d/er.1.csv") "$d/rank.csv" || fail "rank --out changed a --resume row"
    python3 tools/E555_viewer.py "$d/er.1.csv" --seed_file "$seed" > "$d/view.txt" \
        || fail "viewer failed on a --resume row"
    "$bt" "$seed" "$d/er.1.csv" "$d/plain.csv" --threads 4 > "$d/plain.log" \
        || fail "a plain run on a --resume row failed"
    grep -q "carry a resume identifier" "$d/plain.log" || fail "no note on identifier rows"
    [ "$(grep -v '^#' "$d/plain.csv" | awk -F, '{print NF}')" = 514 ] || fail "a plain run wrote no 514-field row"
    grep -v '^#' data/synth_solution_480.csv \
        | awk -F, 'BEGIN { OFS = "," } { $2 = $2 ",bt1;done"; print }' > "$d/truth515.csv"
    for n in 514 515; do
        in=data/synth_solution_480.csv; [ "$n" = 515 ] && in="$d/truth515.csv"
        bin/E555_finalizer data/synth_seed.txt "$in" --finalize_from 10 --stop_row 14 \
            --beam_width 2000 --frac_rand 0 --rng_seed 1 --out_dir "$d/fin$n" > "$d/fin$n.log" \
            || fail "finalizer on a $n-field row failed"
    done
    [ -s "$d/fin514/beam_completions_finalized_14.csv" ] || fail "the finalizer emitted nothing"
    cmp -s "$d/fin514/beam_completions_finalized_14.csv" "$d/fin515/beam_completions_finalized_14.csv" \
        || fail "the finalizer reads a 515-field row differently"
    echo "ok: rank, viewer and the finalizer read --resume rows; without --resume they are plain boards"

    # 6. Refused: anything that would make the recorded path mean something else.
    for extra in "--max_emitted 2" "--max_emitted 0" "--breaks 1" "--jump" "--order 2sides" \
                 "--stop_row 3" "--all_for_one"; do
        "${sbt[@]}" "$d/multi.csv" "$d/bad.csv" --resume $extra > "$d/bad.log" 2>&1 \
            && fail "--resume accepted $extra"
        grep -q -- "--resume" "$d/bad.log" || fail "no --resume refusal for $extra"
    done
    "${sbt[@]}" "$d/multi.csv" "$d/bad.csv" --resume_score 400 > "$d/bad.log" 2>&1 \
        && fail "--resume_score accepted without --resume"
    "$bt" "$seed" "$d/er.1.csv" "$d/bad.csv" --order spiralout --early_release 108 --resume \
        > "$d/bad.log" 2>&1 && fail "an identifier was resumed with another --order"
    grep -q "order rowmajor, this run has --order spiralout" "$d/bad.log" || fail "the mismatch does not name --order"
    cp "$d/multi.csv" "$d/same.csv"
    "${sbt[@]}" "$d/same.csv" "$d/same.csv" > "$d/bad.log" 2>&1 && fail "input == output accepted"
    [ "$(grep -vc '^#' "$d/same.csv")" = 3 ] || fail "input == output emptied the input"
    echo "ok: --max_emitted, --breaks, --jump, 2sides, bands, --all_for_one, other settings and input == output refused"

    # 7. SIGTERM: the running row stops and is written with its resume point; the
    #    row not started is copied unchanged under --resume, else not written.
    python3 - "$d" <<'EOF' || exit 1
import sys
d = sys.argv[1]
l = [x for x in open("data/board_partial_row12.csv") if x.strip() and not x.startswith("#")][0]
f = [v.strip() for v in l.split(",")]
g = list(f); g[0] = "second"
g[2 + [int(v) for v in f[2:258]].index(3 * 16 + 5)] = "999"     # one more open cell
open(d + "/sig.csv", "w").write(",".join(f) + "\n" + ",".join(g) + "\n")
open(d + "/r4.csv", "w").write("".join(",".join("1" if r >= 4 else "0" for c in range(16)) + "\n"
                                       for r in range(16)))
EOF
    local pid i
    for tag in sigr sign; do
        extra=""; [ "$tag" = sigr ] && extra=--resume
        "$bt" "$seed" "$d/sig.csv" "$d/$tag.csv" --holes "$d/r4.csv" --order rowmajor --threads 1 \
            $extra > "$d/$tag.log" &
        pid=$!
        for i in $(seq 100); do grep -q '^\[5/5\]' "$d/$tag.log" && break; sleep 0.1; done
        sleep 1
        kill -TERM "$pid"
        wait "$pid" || fail "$tag: the run did not exit 0 after SIGTERM"
        grep -q "stopped by signal: yes  not_started=1" "$d/$tag.log" || fail "$tag: no signal summary"
    done
    python3 - "$d" <<'EOF' || exit 1
import sys
d = sys.argv[1]
def rows(p):
    return [[v.strip() for v in l.split(",")] for l in open(p) if l.strip() and not l.startswith("#")]
src, r, n = rows(d + "/sig.csv"), rows(d + "/sigr.csv"), rows(d + "/sign.csv")
assert [x[0] for x in r] == ["r0c669", "second"], "sigr rows: %s" % [x[0] for x in r]
assert len(r[0]) == 515 and ";at=" in r[0][2], "sigr: row 1 has no resume point: " + r[0][2][:60]
assert len(r[1]) == 514 and r[1][-512:] == src[1][-512:], "sigr: row 2 was not copied unchanged"
assert [x[0] for x in n] == ["r0c669"], "sign: want row 1 only, got %s" % [x[0] for x in n]
EOF
    E555_BT_NODE_BUDGET=4096 "$bt" "$seed" "$d/sigr.csv" "$d/sig2.csv" --holes "$d/r4.csv" \
        --order rowmajor --resume --threads 1 > "$d/sig2.log" || fail "the run after SIGTERM failed"
    grep -q "fresh                = 1" "$d/sig2.log" && grep -q "continued            = 1" "$d/sig2.log" \
        || fail "after SIGTERM: row 1 should continue and row 2 start fresh"
    echo "ok: SIGTERM writes the running row with its resume point; the row not started is copied (--resume) or not written"
}

# The mismatch engines no longer test candidates one at a time: a placement's
# break count is derived from the neighbour fit masks by bit arithmetic, and the
# count MRV asks for at every cell of every node comes from two running counters.
# That is worth about 2.4x, and it is also a class of bug the other checks cannot
# see -- a wrong class mask or a stale availability counter changes which
# candidates a node considers while leaving the search perfectly self-consistent,
# so it still emits legal boards and still agrees with itself across threads.
#
# -DVERIFY_BREAKCOUNT rebuilds the solver with the scan that was replaced kept as
# an oracle, recomputing every fast-path answer and aborting on disagreement.
# This check exists to make sure that oracle still compiles, still runs, and
# still agrees -- on both the O(1) path (a budget at or above the cell's placed
# neighbour count, which every greedy dive takes) and the bit-sliced path below
# it -- and that the instrumented build searches identically to the shipped one.
step_backtracker_breakcount() {
    bt="$OUT/bt_breakcount"
    ${CC:-gcc} -Wall -Wextra -O2 -fopenmp -DVERIFY_BREAKCOUNT \
        src/C_tail/E555_backtracker.c -o "$bt" -lm 2> "$OUT/btbc_build.txt" \
        || { cat "$OUT/btbc_build.txt"; fail "VERIFY_BREAKCOUNT build failed"; }
    if [ -s "$OUT/btbc_build.txt" ]; then
        cat "$OUT/btbc_build.txt"; fail "VERIFY_BREAKCOUNT build emitted warnings"
    fi

    # Greedy dives: almost every placement is a break placement, and DIVE_BREAK_CAP
    # is 4, so the budget always reaches the neighbour count -- the O(1) path.
    "$bt" data/seed_Edge5.txt data/board_example_462.csv "$OUT/btbc_dive.csv" \
        --holes data/holes_open_border_TR.csv --num_rows 1 --threads 2 \
        --break_mode stuck --breaks 30 --restarts 1500 --time_limit 0 \
        > "$OUT/btbc_dive.log" 2>&1 \
        || { tail -3 "$OUT/btbc_dive.log"; fail "the oracle rejected a greedy dive"; }

    # --breaks 3 on a region whose root Hall deficiency is 2 leaves a budget below
    # four, so these exhaust through the bit-sliced classification instead.
    for m in any lds; do
        "$bt" data/seed_Edge5.txt data/board_example_462.csv "$OUT/btbc_$m.csv" \
            --holes data/holes_open_border_TR.csv --order mrv --break_mode "$m" \
            --lds_max 2 --breaks 3 --max_emitted 0 --threads 1 --time_limit 0 \
            > "$OUT/btbc_$m.log" 2>&1 \
            || { tail -3 "$OUT/btbc_$m.log"; fail "the oracle rejected --break_mode $m"; }
        bin/E555_backtracker data/seed_Edge5.txt data/board_example_462.csv \
            "$OUT/btbc_${m}_plain.csv" \
            --holes data/holes_open_border_TR.csv --order mrv --break_mode "$m" \
            --lds_max 2 --breaks 3 --max_emitted 0 --threads 1 --time_limit 0 \
            > "$OUT/btbc_${m}_plain.log" 2>&1 \
            || fail "the shipped build failed the --break_mode $m run"
        cmp -s <(grep -v "^#" "$OUT/btbc_$m.csv") \
               <(grep -v "^#" "$OUT/btbc_${m}_plain.csv") \
            || fail "--break_mode $m differs between the instrumented and shipped builds"
    done

    # --edge_supply is a sound cut: the synthetic solution with two ring-1 pieces
    # swapped and the frame open has a frame deficit at the root, and the swapped
    # board's minimum (8 or 6 breaks) must come out the same, the same board,
    # with the cut as without it (~3 s, against 0.03 s with it).  With Hall and
    # the colour count off, nothing else sees the deficit.
    python3 - data/synth_solution_480.csv > "$OUT/btes_in.csv" <<'EOF' || exit 1
import sys
f = open(sys.argv[1]).read().strip().split('\n')[-1].split(',')
pos = [int(x) for x in f[-512:-256]]; rot = f[-256:]
at = {c: p for p, c in enumerate(pos)}
for i, (a, b) in enumerate([(21, 233), (40, 94), (18, 225), (30, 172)]):
    P = pos[:]
    P[at[a]], P[at[b]] = b, a
    for c in range(256):
        if c // 16 in (0, 15) or c % 16 in (0, 15): P[at[c]] = 999
    print(','.join([f'swap{i}', '0'] + [str(x) for x in P] + rot))
EOF
    for f in plain cut; do
        bin/E555_backtracker data/synth_seed.txt "$OUT/btes_in.csv" "$OUT/btes_$f.csv" \
            --order mrv --break_mode lds --breaks 12 --no_hall --no_colour_count \
            --threads 1 --time_limit 0 --verbose $([ $f = cut ] && echo --edge_supply) \
            > "$OUT/btes_$f.log" 2>&1 || fail "the --edge_supply comparison run ($f) failed"
    done
    cmp -s <(grep -v "^#" "$OUT/btes_plain.csv") <(grep -v "^#" "$OUT/btes_cut.csv") \
        || fail "--edge_supply changed the minimum-break boards"
    [ "$(grep -c 'root edge supply deficit=' "$OUT/btes_cut.log")" = 4 ] \
        || fail "--edge_supply did not lift the first break level of every record"
    grep -qE 'edge_supply_rejects=[1-9]' "$OUT/btes_cut.log" \
        || fail "--edge_supply cut nothing inside the search"

    # --closing_cut is sound too: the same boards under --break_mode any reach the
    # same minimum, on one thread and split over four.
    for t in 1 4; do
        bin/E555_backtracker data/synth_seed.txt "$OUT/btes_in.csv" "$OUT/btcc_$t.csv" \
            --break_mode any --breaks 12 --closing_cut --threads "$t" --all_for_one \
            --time_limit 0 --verbose > "$OUT/btcc_$t.log" 2>&1 \
            || fail "the --closing_cut run on $t thread(s) failed"
        cmp -s <(grep -v "^#" "$OUT/btes_plain.csv" | cut -d, -f1,2) \
               <(grep -v "^#" "$OUT/btcc_$t.csv" | cut -d, -f1,2) \
            || fail "--closing_cut changed the fewest breaks ($t thread(s))"
    done
    grep -qE 'closing_rejects=[1-9]' "$OUT/btcc_1.log" \
        || fail "--closing_cut cut nothing inside the search"

    echo "ok: break classes and availability counters match the scan, on both paths; --edge_supply and --closing_cut keep the minimum"
}

# --clue_center/--clue_corners force the published hint pieces onto their cells
# before the DFS starts, so the finished board carries them.  Two things make
# this worth a check of its own.
#
# The clue table is a COPY -- src/B_beam/E555_database.c holds the original and
# tools/E555_viewer.py holds the Python one -- and the backtracker is standalone,
# so nothing links them.  Driving all four orientations through the C flag and
# verifying the result against the Python table is what would catch the copies
# drifting apart; a wrong entry would otherwise just pin the wrong piece forever.
#
# And the failure modes are refusals, which are easy to break silently: a board
# whose clue cell is taken, or whose clue piece is stranded elsewhere, must be
# dropped AND must not reach the output file, because a board written without its
# clues is exactly what the flags exist to prevent.
step_backtracker_clues() {
    # `local` is not decoration here: the dispatcher holds the step name in
    # `name`, so a bare assignment would rename this check in the run summary.
    local E=data/seed_Edge5.txt B=data/board_example_462.csv
    local o k spec cname extra nlines
    # The example board carries no clue at all: every clue cell holds some other
    # piece and every clue piece sits elsewhere, so it exercises both refusals as
    # it stands, and every placement once holes free the cells and the pieces.
    python3 - "$OUT" <<'PY'
import sys, os
sys.path.insert(0, "tools"); import E555_viewer as V
out = sys.argv[1]
row = open("data/board_example_462.csv").readline().strip().split(",")[-512:]
pos = [int(x) for x in row[:256]]
def write(cells, name):
    m = [0]*256
    for c in cells: m[c] = 1
    open(os.path.join(out, name), "w").write(",".join(map(str, m)) + "\n")
def turn(cell, k):
    r, c = divmod(cell, 16)
    for _ in range(k): r, c = c, 15 - r
    return r*16 + c
for o in range(4):
    cl = V.clue_list(o)
    write([c for c, _p, _s in cl] + [pos[p] for _c, p, _s in cl], "clue_all_o%d.csv" % o)
centre = V.CLUE[0][0]
cell0 = centre[0]*16 + centre[1]
write([cell0], "clue_cell_only.csv")                      # cell freed, piece 138 is not
for k in range(4):                                        # --holes is read in the ROTATED frame
    write([turn(cell0, k), turn(pos[centre[2]], k)], "clue_rot%d.csv" % k)
PY

    run_bt() { bin/E555_backtracker $E $B "$1" --num_rows 1 --threads 1 \
                   --break_mode stuck --breaks 90 --restarts 60 --time_limit 0 "${@:2}"; }

    # 1. All five clues, at each of the four orientations, must reach the output
    #    board exactly where the shared Python table says they belong.
    for o in 0 1 2 3; do
        run_bt "$OUT/clue_o$o.csv" --holes "$OUT/clue_all_o$o.csv" \
               --clue_center --clue_corners --clue_orient $o > "$OUT/clue_o$o.log" 2>&1 \
            || { tail -3 "$OUT/clue_o$o.log"; fail "clue run at orientation $o failed"; }
        grep -q "clues: orientation $o, 5 placed" "$OUT/clue_o$o.log" \
            || fail "orientation $o did not place all five clues"
        python3 - "$OUT/clue_o$o.csv" "$o" <<'PY'
import sys
sys.path.insert(0, "tools"); import E555_viewer as V
path, o = sys.argv[1], int(sys.argv[2])
for ln in open(path):
    if ln.startswith("#") or not ln.strip(): continue
    f = ln.strip().split(",")[-512:]
    pos = [int(x) for x in f[:256]]; rot = [int(x) for x in f[256:]]
    bad = [(c, p, s) for c, p, s in V.clue_list(o) if pos[p] != c or rot[p] != s]
    assert not bad, "orientation %d: %d clue(s) missing from the output: %r" % (o, len(bad), bad)
    print("ok")
    sys.exit(0)
sys.exit("no data row in %s" % path)
PY
    done

    # 2. A board that already carries a clue has committed: what it holds must
    #    win over --clue_orient, because this tool cannot move a placed piece.
    bin/E555_backtracker $E "$OUT/clue_o0.csv" "$OUT/clue_back.csv" --num_rows 1 --threads 1 \
        --break_mode stuck --breaks 90 --restarts 20 --time_limit 0 \
        --clue_center --clue_orient 2 > "$OUT/clue_back.log" 2>&1 \
        || fail "re-reading a clued board failed"
    grep -q "clues: orientation 0, 0 placed, 1 already in place" "$OUT/clue_back.log" \
        || { grep clues "$OUT/clue_back.log"; fail "--clue_orient 2 overrode a board already at orientation 0"; }

    # 3. Both conflicts drop the board, and neither may reach the output file.
    for spec in "taken:" "stranded:--holes $OUT/clue_cell_only.csv"; do
        cname=${spec%%:*}; extra=${spec#*:}
        run_bt "$OUT/clue_$cname.csv" $extra --clue_center --clue_orient 0 \
            > "$OUT/clue_$cname.log" 2>&1 || fail "the $cname conflict run exited non-zero"
        grep -q "DROPPED (clues)" "$OUT/clue_$cname.log" || fail "$cname conflict was not dropped"
        nlines=$(grep -v '^#' "$OUT/clue_$cname.csv" | grep -c . || true)
        [ "$nlines" = "0" ] || fail "$cname conflict wrote $nlines board(s) to the output"
    done

    # 4. An unclued board with no --clue_orient cannot be oriented; say so by name.
    run_bt "$OUT/clue_noor.csv" --holes "$OUT/clue_all_o0.csv" --clue_center \
        > "$OUT/clue_noor.log" 2>&1 || fail "the unoriented run exited non-zero"
    grep -q -- "--clue_orient 0..3" "$OUT/clue_noor.log" \
        || fail "an unclued board did not name --clue_orient"

    # 5. --rotate turns the clue set with the board, so --clue_orient keeps naming
    #    the CSV frame: the centre clue must land on the same cell and spin at all
    #    four rotations.  A sign error here would be invisible without this.
    for k in 0 1 2 3; do
        run_bt "$OUT/clue_r$k.csv" --holes "$OUT/clue_rot$k.csv" --rotate $k \
               --clue_center --clue_orient 0 > "$OUT/clue_r$k.log" 2>&1 \
            || fail "--rotate $k with clues failed"
        python3 - "$OUT/clue_r$k.csv" <<'PY'
import sys
sys.path.insert(0, "tools"); import E555_viewer as V
cell, piece, spin = V.clue_list(0, V.CLUE_CENTER)[0]
for ln in open(sys.argv[1]):
    if ln.startswith("#") or not ln.strip(): continue
    f = ln.strip().split(",")[-512:]
    pos = [int(x) for x in f[:256]]; rot = [int(x) for x in f[256:]]
    assert pos[piece] == cell and rot[piece] == spin, \
        "centre clue landed at cell %d spin %d, wanted %d/%d" % (pos[piece], rot[piece], cell, spin)
    print("ok"); sys.exit(0)
sys.exit("no data row")
PY
    done

    # 6. A stop band keeps the clues on their own cells, outside the band too;
    #    and the argument refusal.
    bin/E555_backtracker $E $B "$OUT/clue_x1.csv" --stop_row 5 --breaks 0 --clue_center \
        --clue_orient 0 --threads 1 > "$OUT/clue_x1.log" 2>&1 || fail "--stop_row with --clue_center failed"
    python3 - "$OUT/clue_x1.csv.stop_row5.csv" <<'PY' || fail "the band line lost the centre clue"
import sys
sys.path.insert(0, "tools"); import E555_viewer as V
cell, piece, spin = V.clue_list(0, V.CLUE_CENTER)[0]
f = [l for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")][0].strip().split(",")[-512:]
assert int(f[piece]) == cell and int(f[256 + piece]) == spin, "centre clue not on its cell"
PY
    bin/E555_backtracker $E $B "$OUT/clue_x2.csv" --clue_orient 1 \
        > "$OUT/clue_x2.log" 2>&1 && fail "--clue_orient accepted without a clue flag"
    grep -q "only means something with" "$OUT/clue_x2.log" || fail "wrong error for a lone --clue_orient"

    echo "ok: all four orientations land, the board wins, both conflicts drop unwritten"
}

# The diver on held boards of the synthetic puzzle. The input covers what the
# front-end decides for itself: a beamer id "r0b..." whose boards fit rotations
# row 0 (dealt edges, corner seeding on), an "r1b..." id whose row deals every
# border piece to another side (the boards cannot fit it and must fall back to
# free edges), an id naming no row, a complete board (nothing to dive) and a
# row with two pieces on one cell (skipped). Every written board must be
# complete, its score must recount, and its placed cells must be exactly one
# input board's of the same id -- dives and polish fill holes, never move a
# piece. Two runs at 1 and 4 threads must write the same bytes: every dive's
# stream is keyed by its board, and the polish candidates by (score, dive).
step_diver() {
    python3 - data/synth_seed.txt data/synth_solution_480.csv "$OUT/dv_in.csv" "$OUT/dv_rot.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
f = [x.strip() for x in open(sys.argv[2]).read().strip().split(",")]
pos, rot = list(map(int, f[-512:-256])), list(map(int, f[-256:]))
border = [0 in p for p in seed]
spins = [rot[p] if border[p] else 0 for p in range(256)]
turned = [(s + 1) % 4 if border[p] else 0 for p, s in enumerate(spins)]
open(sys.argv[4], "w").write("# row 0: the solution's border; row 1: every border piece turned once\n"
                             "r0," + ",".join(map(str, spins)) + "\nr1," + ",".join(map(str, turned)) + "\n")
def board(id_, blank, dup=False):
    p = [999 if pos[i] in blank else pos[i] for i in range(256)]
    r = [0 if pos[i] in blank else rot[i] for i in range(256)]
    if dup:
        a, b = [i for i in range(256) if p[i] != 999][:2]
        p[b] = p[a]
    return ", ".join([id_, "0"] + [str(x) for x in p + r])
box   = lambda r0, r1, c0, c1: {r * 16 + c for r in range(r0, r1) for c in range(c0, c1)}
rows  = lambda a, b: box(a, b, 0, 16)
inner = lambda a, b: box(a, b, 1, 16)            # keeps column 0, as the beamer writes it
out = ["# E555_diver gate boards"]
out += [board("r0b0l0", inner(8, 16)), board("r0b0l0", inner(9, 16)),
        board("r0b0l0", inner(7, 16)), board("r0b0l0", inner(8, 16) | box(3, 6, 3, 9))]
out += [board("r1b0l0", inner(8, 16)), board("r1b0l0", inner(10, 16))]
out += [board("p3r0l5", rows(7, 16)), board("p3r0l5", box(4, 12, 2, 14))]
out += [board("done", set()), board("bad", rows(13, 16), dup=True)]
open(sys.argv[3], "w").write("\n".join(out) + "\n")
EOF
    for t in 1 4; do
        bin/E555_diver data/synth_seed.txt "$OUT/dv_in.csv" "$OUT/dv_out$t.csv" \
            --rotations "$OUT/dv_rot.csv" --corner_seeds 2 --end_dive 400 --end_polish 20 \
            --emit_score 0 --threads $t --print_cmd --verbose > "$OUT/dv_$t.log" \
            || fail "E555_diver failed at $t thread(s)"
    done
    cmp -s "$OUT/dv_out1.csv" "$OUT/dv_out4.csv" || fail "1 and 4 threads wrote different boards"
    [ -s "$OUT/dv_out1.csv.outputs.txt" ] || fail "no outputs.txt"
    grep -q "2 board(s) do not fit rotations row 1" "$OUT/dv_1.log" || fail "the misfit boards did not fall back to free edges"
    grep -q "1 already complete" "$OUT/dv_1.log" || fail "the complete board was not recognized"
    grep -q "two pieces on one cell" "$OUT/dv_1.log" || fail "the malformed row was not skipped"
    grep -q "seeded=" "$OUT/dv_1.log" || fail "corner seeding did not run on the r0 batch"
    python3 - data/synth_seed.txt "$OUT/dv_in.csv" "$OUT/dv_out1.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
def rows(path):
    for l in open(path):
        if l.strip() and l[0] not in "#%":
            f = [x.strip() for x in l.split(",")]
            yield f[0], int(f[1]), list(map(int, f[-512:-256])), list(map(int, f[-256:]))
def cells(pos, rot):
    return {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
held = {}
for id_, _, pos, rot in rows(sys.argv[2]):
    held.setdefault(id_, []).append(cells(pos, rot))
n = 0
for id_, score, pos, rot in rows(sys.argv[3]):
    c = cells(pos, rot)
    if len(c) != 256 or sorted(pos) != list(range(256)):
        sys.exit("!!! %s: a written board is not complete" % id_)
    side = lambda x, d: seed[c[x][0]][(d + c[x][1]) % 4]   # seed sides: top right bottom left
    m = sum(side(x, 1) == side(x + 1, 3) for x in range(256) if x % 16 < 15) \
      + sum(side(x, 0) == side(x + 16, 2) for x in range(240))
    if m != score:
        sys.exit("!!! %s: score field %d, recount %d" % (id_, score, m))
    if not any(all(c[x] == v for x, v in h.items()) for h in held.get(id_, [])):
        sys.exit("!!! %s: a written board moved a placed piece" % id_)
    n += 1
if n < 8:
    sys.exit("!!! only %d boards written" % n)
print("ok: %d finished boards, complete, scores recount, placed cells untouched" % n)
EOF
    # --solid on a real board (its broken joints lifted): identical at 1 and 4
    # threads, alone and chained into dives and walks.
    for t in 1 4; do
        bin/E555_diver data/seed_Edge5.txt data/board_example_462.csv "$OUT/dv_sol$t.csv" \
            --solid 300 --threads $t > "$OUT/dv_sol$t.log" || fail "E555_diver --solid failed"
        bin/E555_diver data/seed_Edge5.txt data/board_example_462.csv "$OUT/dv_solc$t.csv" \
            --solid 300 --end_dive 100 --end_polish 30 --emit_score 0 --threads $t \
            > "$OUT/dv_solc$t.log" || fail "E555_diver --solid --end_dive failed"
    done
    cmp -s "$OUT/dv_sol1.csv" "$OUT/dv_sol4.csv" && cmp -s "$OUT/dv_solc1.csv" "$OUT/dv_solc4.csv" \
        || fail "--solid wrote different boards at 1 and 4 threads"
    grep -q "_s2[0-9][0-9], " "$OUT/dv_solc1.csv" || fail "the chained --solid row has no _s<pieces> tag"
    echo "ok: --solid, alone and chained, identical at 1 and 4 threads"
    echo "ok: identical at 1 and 4 threads; misfit, complete and malformed rows handled"
}

# --reopen, --copies, --rounds: a complete board comes back as one row, never
# worse, changed only inside the band it was reopened on; a synthetic solution
# with its top rows scrambled comes back 480/480 (the band has a perfect fill,
# and the dive finds it); copies dive differently; output independent of
# --threads.
step_diver_reopen() {
    python3 - "$OUT/dvr_synth.csv" <<'EOF' || fail "could not build the reopen fixtures"
import csv, random, sys
row = next(csv.reader(open("data/synth_solution_480.csv")))
f = [x.strip() for x in row]
pos, rot = [int(x) for x in f[-512:-256]], [int(x) for x in f[-256:]]
at = {pos[p]: p for p in range(256)}
w = csv.writer(open(sys.argv[1], "w", newline=""), lineterminator="\n")
w.writerow(["synth_clean", 480] + pos + rot)
rng = random.Random(3)
inner = [r * 16 + c for r in range(12, 15) for c in range(1, 15)]
ps = [at[c] for c in inner]
rng.shuffle(ps)                                  # rows 12-14 inner pieces shuffled, re-spun
for c, p in zip(inner, ps):
    pos[p], rot[p] = c, rng.randrange(4)
a, b = at[15 * 16 + 4], at[15 * 16 + 10]         # two top-border pieces exchanged
pos[a], pos[b] = pos[b], pos[a]
w.writerow(["synth_top", 0] + pos + rot)
EOF
    bin/E555_diver data/synth_seed.txt "$OUT/dvr_synth.csv" "$OUT/dvr_synth_out.csv" \
        --reopen top:4 --copies 4 --end_dive 2000 --end_polish 200 --emit_score 0 \
        --threads 4 --rng_seed 3 > "$OUT/dvr_synth.log" || fail "E555_diver --reopen failed"
    grep -q "1 board(s) score 480/480: nothing is broken" "$OUT/dvr_synth.log" \
        || grep -q "reopened" "$OUT/dvr_synth.log" || fail "no reopen summary"
    n=$(grep -c . "$OUT/dvr_synth_out.csv")
    [ "$n" = 2 ] || fail "two boards in, $n rows out (one per board expected)"
    python3 tools/E555_rank.py "$OUT/dvr_synth_out.csv" --seed_file data/synth_seed.txt \
        --csv > "$OUT/dvr_synth_rank.csv"
    bad=$(awk -F, 'NR>1 && $4!=480' "$OUT/dvr_synth_rank.csv" | head -1)
    [ -z "$bad" ] || { cat "$OUT/dvr_synth_rank.csv"; tail -4 "$OUT/dvr_synth.log";
        fail "the scrambled top rows did not come back to 480/480"; }

    # A real board, auto band, copies and rounds: one row, never worse, only
    # the band changed, identical at 1 and 4 threads.
    for t in 1 4; do
        bin/E555_diver data/seed_Edge5.txt data/board_example_462.csv "$OUT/dvr_462_$t.csv" \
            --reopen auto --rounds 2 --copies 3 --orders mrv,left,centre --prior 1 --nogo 1 \
            --end_dive 400 --end_polish 40 --emit_score 0 --threads $t --rng_seed 9 \
            --print_cmd --verbose > "$OUT/dvr_462_$t.log" \
            || fail "E555_diver --reopen auto failed at $t thread(s)"
    done
    cmp -s "$OUT/dvr_462_1.csv" "$OUT/dvr_462_4.csv" || fail "1 and 4 threads wrote different boards"
    grep -q "\[copies\]" "$OUT/dvr_462_1.log" || fail "no per-copy report under --verbose"
    python3 - data/seed_Edge5.txt data/board_example_462.csv "$OUT/dvr_462_1.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip() and not l.startswith("#")]
def rows(path):
    return [[x.strip() for x in l.split(",")] for l in open(path) if l.strip() and l[0] not in "#%"]
def cells(f):
    pos, rot = list(map(int, f[-512:-256])), list(map(int, f[-256:]))
    return {pos[p]: (p, rot[p]) for p in range(256)}
def score(c):
    side = lambda x, d: seed[c[x][0]][(d + c[x][1]) % 4]
    return sum(side(x, 1) == side(x + 1, 3) for x in range(256) if x % 16 < 15) \
         + sum(side(x, 0) == side(x + 16, 2) for x in range(240))
src, out = rows(sys.argv[2]), rows(sys.argv[3])
if len(out) != len(src):
    sys.exit("!!! %d boards in, %d rows out" % (len(src), len(out)))
a, b = cells(src[0]), cells(out[0])
if sorted(b) != list(range(256)):
    sys.exit("!!! the written board is not complete")
if score(b) != int(out[0][1]) or score(b) < score(a):
    sys.exit("!!! score field %s, recount %d, input %d" % (out[0][1], score(b), score(a)))
moved = [x for x in range(256) if a[x] != b[x]]
dist = lambda x, k: (15 - x // 16, x // 16, x % 16, 15 - x % 16)[k]
if moved and not any(all(dist(x, k) < 5 for x in moved) for k in range(4)):
    sys.exit("!!! cells changed outside any 5-deep band: %s" % moved)
print("ok: %d -> %d, %d cells changed, all in one band" % (score(a), score(b), len(moved)))
EOF

    # Copies of a partial board dive differently (they once shared one stream).
    bin/E555_diver data/seed_Edge5.txt data/board_partial_row12.csv "$OUT/dvr_cp.csv" \
        --copies 4 --end_dive 200 --emit_score 0 --threads 4 --rng_seed 5 --verbose \
        > "$OUT/dvr_cp.log" || fail "E555_diver --copies failed"
    grep "\[copies\]" "$OUT/dvr_cp.log" > "$OUT/dvr_cp_lines.txt" || fail "no [copies] line"
    python3 - "$OUT/dvr_cp_lines.txt" <<'EOF' || exit 1
import re, sys
for l in open(sys.argv[1]):
    s = [int(x) for x in re.findall(r"-?\d+", l.split(":", 1)[1].split("->")[0])]
    if len(s) == 4 and len(set(s)) > 1:
        print("ok: four copies scored %s" % s)
        sys.exit(0)
sys.exit("!!! the four copies scored alike: %s" % open(sys.argv[1]).read().strip())
EOF
    echo "ok: reopened boards never worse and one row each; scrambled top rows restored to" \
         "480/480; copies differ; identical at 1 and 4 threads"
}

# The reflow tool. The synthetic solution with its top 3 rows or right 3
# columns lifted comes back complete. A real 464 cut to rows 0-10 plus columns
# 0-5 has a known second core in those six columns (93 cells differ): the search
# of 6-wide groups must find it and run that group to the end; the same board
# repeated or turned is searched once. --columns must fill half of its empty
# cells and leave the rest of each column in one run. --holes_only must change no
# placed cell outside its holes. Every row is recounted: legal seats, no
# piece twice, no break. --nodes makes 1 and 4 threads write the same bytes.
step_reflow() {
    python3 - "$OUT" <<'EOF' || fail "could not build the reflow fixtures"
import sys
def rows(p):
    return [[x.strip() for x in l.split(",")] for l in open(p) if l[0] not in "#%\n"]
def cut(f, keep):
    pos, rot = [int(x) for x in f[-512:-256]], [int(x) for x in f[-256:]]
    for p in range(256):
        if not keep(pos[p] // 16, pos[p] % 16): pos[p], rot[p] = 999, 0
    return pos, rot
def put(o, name, pos, rot): o.write(",".join(map(str, [name, 0] + pos + rot)) + "\n")
s = rows("data/synth_solution_480.csv")[0]
with open(sys.argv[1] + "/rfl_synth.csv", "w") as o:
    put(o, "top3", *cut(s, lambda r, c: r < 13))
    put(o, "right3", *cut(s, lambda r, c: c < 13))
t = [f for f in rows("data/best_464.csv") if f[0] == "exh_s10_bt6_c5_rndb82l3_464"][0]
pos, rot = cut(t, lambda r, c: r <= 10 or c <= 5)
with open(sys.argv[1] + "/rfl_real.csv", "w") as o:
    put(o, "cut", pos, rot)
    put(o, "again", pos, rot)
    put(o, "turned", [x if x == 999 else x % 16 * 16 + 15 - x // 16 for x in pos],
        [r if x == 999 else (r + 1) % 4 for x, r in zip(pos, rot)])
EOF
    local th
    for th in 1 4; do
        bin/E555_reflow data/synth_seed.txt "$OUT/rfl_synth.csv" "$OUT/rfl_synth_$th.csv" \
            --nodes 50000000 --threads $th --rng_seed 3 > "$OUT/rfl_synth_$th.log" \
            || fail "E555_reflow failed on the synthetic boards"
        bin/E555_reflow data/seed_Edge5.txt "$OUT/rfl_real.csv" "$OUT/rfl_real_$th.csv" \
            --clue_center --twin_columns 6 --sides b --nodes 50000000 --copies 2 --threads $th \
            --twins_out "$OUT/rfl_twins_$th.csv" --verbose > "$OUT/rfl_real_$th.log" \
            || fail "E555_reflow failed on the cut 464"
        bin/E555_reflow data/seed_Edge5.txt "$OUT/rfl_real.csv" "$OUT/rfl_slide_$th.csv" --columns \
            --clue_center --no_twins --nodes 50000000 --copies 2 --threads $th > "$OUT/rfl_slide_$th.log" \
            || fail "E555_reflow --columns failed on the cut 464"
        bin/E555_reflow data/seed_Edge5.txt "$OUT/rfl_real.csv" "$OUT/rfl_nobias_$th.csv" --no_hole_bias \
            --clue_center --no_twins --nodes 50000000 --copies 2 --threads $th > "$OUT/rfl_nobias_$th.log" \
            || fail "E555_reflow --no_hole_bias failed on the cut 464"
        bin/E555_reflow data/seed_Edge5.txt "$OUT/rfl_real.csv" "$OUT/rfl_holes_$th.csv" --holes box:4-7,6-9 \
            --holes data/holes_open_border_TR.csv --holes_only --clue_center --ties 40 --nodes 50000000 \
            --copies 2 --threads $th > "$OUT/rfl_holes_$th.log" || fail "E555_reflow --holes failed on the cut 464"
    done
    cmp "$OUT/rfl_synth_1.csv" "$OUT/rfl_synth_4.csv" || fail "synthetic boards: 1 and 4 threads differ"
    cmp "$OUT/rfl_real_1.csv" "$OUT/rfl_real_4.csv" || fail "cut 464: 1 and 4 threads differ"
    cmp "$OUT/rfl_twins_1.csv" "$OUT/rfl_twins_4.csv" || fail "--twins_out: 1 and 4 threads differ"
    cmp "$OUT/rfl_slide_1.csv" "$OUT/rfl_slide_4.csv" || fail "--columns: 1 and 4 threads differ"
    cmp "$OUT/rfl_nobias_1.csv" "$OUT/rfl_nobias_4.csv" || fail "--no_hole_bias: 1 and 4 threads differ"
    cmp "$OUT/rfl_holes_1.csv" "$OUT/rfl_holes_4.csv" || fail "--holes: 1 and 4 threads differ"
    python3 - "$OUT" <<'EOF' || exit 1
import sys
out = sys.argv[1]
def load(path, seed_file, scored=True):
    seed = [tuple(map(int, l.split()[:4])) for l in open(seed_file) if l.strip() and l[0] != "#"]
    boards = []
    for l in open(path):
        if l[0] in "#%\n": continue
        f = [x.strip() for x in l.split(",")]
        pos, rot = [int(x) for x in f[-512:-256]], [int(x) for x in f[-256:]]
        g, score = {}, 0
        for p in range(256):
            if pos[p] == 999: continue
            if pos[p] in g: sys.exit("!!! %s: two pieces on cell %d" % (f[0], pos[p]))
            g[pos[p]] = (p, rot[p], [seed[p][(d + rot[p]) % 4] for d in range(4)])
        for x, (_, _, e) in g.items():
            r, c = divmod(x, 16)
            if [k == 0 for k in e] != [r == 15, c == 15, r == 0, c == 0]:
                sys.exit("!!! %s: cell %d breaks the frame" % (f[0], x))
            for y, d in ((x + 16, 0), (x + 1 if c < 15 else -1, 1)):
                if y not in g: continue
                score += 1
                if g[y][2][d ^ 2] != e[d]: sys.exit("!!! %s: a break at cell %d" % (f[0], x))
        if scored and score != int(f[1]):
            sys.exit("!!! %s: score field %s, recount %d" % (f[0], f[1], score))
        boards.append((f[0], {x: v[:2] for x, v in g.items()}))
    return boards
synth = load(out + "/rfl_synth_1.csv", "data/synth_seed.txt")
for name in ("top3", "right3"):
    if not any(n.startswith(name) and len(g) == 256 for n, g in synth):
        sys.exit("!!! %s did not come back 480/480" % name)
real = load(out + "/rfl_real_1.csv", "data/seed_Edge5.txt")
if {n.split("_")[0] for n, g in real} != {"cut"}:
    sys.exit("!!! a repeated or turned board was searched again")
if len({tuple(sorted(g.items())) for n, g in real}) != len(real):
    sys.exit("!!! one board was written twice")
base = load(out + "/rfl_real.csv", "data/seed_Edge5.txt", False)[0][1]
apart = [sum(base[x] != g.get(x) for x in base)
         for n, g in load(out + "/rfl_twins_1.csv", "data/seed_Edge5.txt")]
if 93 not in apart: sys.exit("!!! the known second core (93 cells) was not found: %s" % apart)
if not any("side=b lines=0-5" in l and "done=1" in l for l in open(out + "/rfl_real_1.log")):
    sys.exit("!!! columns 0-5 were not searched to the end")
base_open = 256 - len(base)
for g in (g for n, g in load(out + "/rfl_slide_1.csv", "data/seed_Edge5.txt")):
    if 256 - len(g) > base_open // 2: sys.exit("!!! --columns left %d of %d cells empty" % (256 - len(g), base_open))
    for c in range(16):                         # one run of empty cells a column
        rows = [r for r in range(16) if r * 16 + c not in g]
        if rows and rows[-1] - rows[0] >= len(rows): sys.exit("!!! --columns: column %d has two holes" % c)
load(out + "/rfl_nobias_1.csv", "data/seed_Edge5.txt")
free = [k == "1" for l in open("data/holes_open_border_TR.csv") if l[0] not in "#%" for k in l if k in "01"]
free = [k or (4 <= x // 16 <= 7 and 6 <= x % 16 <= 9) for x, k in enumerate(free)]
starts = dict(load(out + "/rfl_real.csv", "data/seed_Edge5.txt", False))     # a turned board: other holes
holed = [(starts[n.split("_")[0]], g) for n, g in load(out + "/rfl_holes_1.csv", "data/seed_Edge5.txt")]
moved = {x for b, g in holed for x in b if b[x] != g.get(x)}
if not moved or not all(free[x] for x in moved): sys.exit("!!! --holes --holes_only moved %s" % sorted(moved))
print("ok: 480/480 twice; the second core found; %d legal rows without a break, best %d empty; "
      "1 and 4 threads agree" % (len(synth) + len(real), min(256 - len(g) for n, g in real)))
EOF
}

# --holes, --pin_clue, --backtrack/--stop_row prepare a board before its dives:
# a synthetic solution with its top rows lifted is rebuilt with zero breaks
# (rows up to S, then the column extension), its kept rows untouched; the
# same output at 1 and 4 threads; --start_row/--num_rows pick records; a clue
# the board cannot carry drops the board; a beamer --prefix id still names
# its rotations row.
step_diver_prepare() {
    python3 - "$OUT/dvp_in.csv" <<'EOF' || fail "could not build the prepare fixtures"
import sys
f = [x.strip() for x in open("data/synth_solution_480.csv").readline().split(",")]
with open(sys.argv[1], "w") as o:
    for k in range(3):
        o.write(", ".join([f"synth{k}", "480"] + f[-512:]) + "\n")
EOF
    bin/E555_diver data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_s13.csv" --num_rows 1 \
        --holes top:4 --stop_row 13 --end_dive 0 > "$OUT/dvp_s13.log" \
        || fail "--holes top:4 --stop_row 13 failed"
    bin/E555_diver data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_s13c0.csv" --num_rows 1 \
        --holes top:4 --stop_row 13 --end_dive 0 --cap_top 0 > "$OUT/dvp_s13c0.log" \
        || fail "--holes top:4 --stop_row 13 --cap_top 0 failed"
    python3 - data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_s13.csv" "$OUT/dvp_s13c0.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip()]
def cells(line):
    v = [x.strip() for x in line.split(",")]
    pos, rot = list(map(int, v[-512:-256])), list(map(int, v[-256:]))
    return v[0], int(v[1]), {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
_, _, src = cells(open(sys.argv[2]).readline())
def check(path):
    out = [cells(l) for l in open(path) if l.strip()]
    assert len(out) == 1, f"one record in, {len(out)} rows out"
    name, score, c = out[0]
    side = lambda x, d: seed[c[x][0]][(d + c[x][1]) % 4]
    m = 0
    for x in c:
        r, col = divmod(x, 16)
        if col < 15 and x + 1 in c:
            assert side(x, 1) == side(x + 1, 3), f"break at cell {x}"; m += 1
        if r < 15 and x + 16 in c:
            assert side(x, 0) == side(x + 16, 2), f"break at cell {x}"; m += 1
    assert m == score, f"score {score} is not the {m} matched edges"
    assert all(c[x] == src[x] for x in range(12 * 16)), "a kept row changed"
    return c, m
# --cap_top (on by default) closes row 15 over the 14 whole columns, from the
# top-left corner; --cap_top 0 leaves row 15 to the dives.
c, m = check(sys.argv[3])
c0, _ = check(sys.argv[4])
want = set(range(14 * 16)) | {14 * 16 + k for k in range(15)}
assert set(c0) == want, f"--cap_top 0: rows 12-13 plus row 14 cols 0-14 expected, got {len(c0)} cells"
assert set(c) == want | {15 * 16 + k for k in range(15)}, \
    f"rows 12-13 plus rows 14-15 cols 0-14 expected, got {len(c)} cells"
assert all(c[x] == c0[x] for x in want), "--cap_top changed a cell below row 15"
print(f"ok: top:4 lifted, rows 12-13 rebuilt, row 14 extended to column 14 and capped on row 15, "
      f"zero breaks ({m} edges); --cap_top 0 leaves row 15 empty")
EOF
    for t in 1 4; do
        bin/E555_diver data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_t$t.csv" --holes top:5 \
            --stop_row 11 --end_dive 300 --end_polish 10 --emit_score 0 --threads $t \
            > "$OUT/dvp_t$t.log" || fail "a prepared dive run failed at $t thread(s)"
    done
    cmp -s "$OUT/dvp_t1.csv" "$OUT/dvp_t4.csv" || fail "prepared dives differ between 1 and 4 threads"
    grep -q "^\[sum\] backtrack: 3 board(s)" "$OUT/dvp_t4.log" || fail "no backtrack summary"
    grep -q "^\[sum\] extension (--extend_nodes 100000)" "$OUT/dvp_t4.log" || fail "no extension summary"
    bin/E555_diver data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_rec.csv" --start_row 1 \
        --num_rows 1 --holes top:2 --end_dive 0 > "$OUT/dvp_rec.log" || fail "--start_row run failed"
    [ "$(cut -d, -f1 "$OUT/dvp_rec.csv")" = "synth1" ] || fail "--start_row 1 --num_rows 1 did not read record 1 alone"
    echo "ok: identical at 1 and 4 threads; --start_row 1 --num_rows 1 reads one record"

    # Clues: the example board holds another piece on (7,7), so --pin_clue 1
    # drops it; with rows 7-15 lifted, --pin_clue 3 puts piece 138 on (8,8).
    bin/E555_diver data/seed_Edge5.txt data/board_example_462.csv "$OUT/dvp_c1.csv" \
        --holes top:6 --pin_clue 1 --end_dive 0 > "$OUT/dvp_c1.log" || fail "--pin_clue 1 run failed"
    grep -q "1 board(s) dropped" "$OUT/dvp_c1.log" || fail "a clue conflict did not drop the board"
    bin/E555_diver data/seed_Edge5.txt data/board_example_462.csv "$OUT/dvp_c3.csv" \
        --holes top:9 --pin_clue 3 --stop_row 11 --end_dive 0 > "$OUT/dvp_c3.log" || fail "--pin_clue 3 run failed"
    python3 - "$OUT/dvp_c3.csv" <<'EOF' || exit 1
import sys
v = [x.strip() for x in open(sys.argv[1]).readline().split(",")]
pos, rot = v[-512:-256], v[-256:]
assert pos[138] == str(8 * 16 + 8) and rot[138] == "2", f"piece 138 at {pos[138]} spin {rot[138]}"
print("ok: --pin_clue 3 places piece 138 on (8,8) at spin 2; a conflicting board is dropped")
EOF
    if bin/E555_diver data/synth_seed.txt "$OUT/dvp_in.csv" "$OUT/dvp_bad.csv" --holes top:2 \
        --reopen auto > "$OUT/dvp_bad.log" 2>&1; then
        fail "--holes with --reopen was accepted"
    fi

    # A beamer --prefix id ("NAME_r0b...") names rotations row 0 like "r0b...".
    python3 - "$OUT/dvp_rot.csv" "$OUT/dvp_frame.csv" <<'EOF' || exit 1
import sys
v = [x.strip() for x in open("data/best_463.csv").readline().split(",")]
rot = v[-256:]
open(sys.argv[1], "w").write("0, " + ", ".join(rot) + "\n")
with open(sys.argv[2], "w") as o:
    for name in ("r0b0l0", "gate_r0b0l0", "gate"):
        o.write(", ".join([name, "0"] + v[-512:]) + "\n")
EOF
    bin/E555_diver data/seed_Edge5.txt "$OUT/dvp_frame.csv" "$OUT/dvp_frame_out.csv" \
        --rotations "$OUT/dvp_rot.csv" --holes top:3 --end_dive 0 --verbose > "$OUT/dvp_frame.log" \
        || fail "the framing run failed"
    for id in r0b0l0 gate_r0b0l0; do
        grep -q "^\[batch\] $id: 1 board(s), dealt edges" "$OUT/dvp_frame.log" \
            || { cat "$OUT/dvp_frame.log"; fail "id $id did not frame under --rotations"; }
    done
    grep -q "^\[batch\] gate: 1 board(s), free edges" "$OUT/dvp_frame.log" \
        || fail "an id naming no row framed"
    echo "ok: --holes with --reopen refused; a --prefix id still names its rotations row"
}

# One whirlpool lap: turn the board, re-cut rows 0..5 exactly, re-grow to row 11.
# The assertions are the lap's geometry, which is what a rotation-sense error
# would silently break: a turned rows-0..10 board must have 11 complete COLUMNS
# and no complete row (that is why the band cut is needed at all), the band must
# be rows 0..5 at the theoretical 170, and the re-grow must reach rows 0..11 at
# the theoretical 356 = 15*12 + 16*11.
step_whirlpool_lap() {
    python3 - "$OUT/wp_row10.csv" <<'EOF'
import sys
line = [l for l in open("data/synth_solution_480.csv")
        if l.strip() and not l.startswith(("#", "%"))][0].rstrip("\n")
f = line.split(",")
meta, pos, rot = f[:-512], [p.strip() for p in f[-512:-256]], [r.strip() for r in f[-256:]]
pos = ["999" if p != "999" and int(p) // 16 > 10 else p for p in pos]
open(sys.argv[1], "w").write(",".join(meta + pos + rot) + "\n")
EOF
    n=$(awk -F, '!/^#/{p=0; for(i=3;i<=258;i++) if($i!=999)p++; print p}' "$OUT/wp_row10.csv")
    [ "$n" = 176 ] || fail "the rows-0..10 fixture has $n placed cells, expected 176"

    # A quarter-turn CW puts the filled region on columns 0..10 and leaves NO
    # complete row, so no finalizer could start from it.
    python3 tools/E555_rotate.py "$OUT/wp_row10.csv" 1 \
        --out "$OUT/wp_rot.csv" --seed_file data/synth_seed.txt > /dev/null
    read -r nc nr <<<"$(awk -F, '!/^#/{delete col; delete row;
        for(i=3;i<=258;i++) if($i!=999){col[$i%16]++; row[int($i/16)]++}
        nc=0; for(c=0;c<16;c++) if(col[c]==16)nc++
        nr=0; for(r=0;r<16;r++) if(row[r]==16)nr++
        print nc, nr}' "$OUT/wp_rot.csv")"
    [ "$nc" = 11 ] || fail "a turned rows-0..10 board has $nc complete columns, expected 11"
    [ "$nr" = 0 ]  || fail "a turned rows-0..10 board has $nr complete rows, expected 0"

    bin/E555_backtracker data/synth_seed.txt "$OUT/wp_rot.csv" "$OUT/wp_bt.csv" \
        --stop_row 5 --order rowmajor --break_mode any --breaks 0 \
        --max_emitted 2 --time_limit 60 --threads 4 > "$OUT/wp_bt.log"
    band="$OUT/wp_bt.csv.stop_row5.csv"
    [ -s "$band" ] || { tail -5 "$OUT/wp_bt.log"; fail "the band cut emitted nothing"; }
    bad=$(awk -F, '!/^#/{p=0; hi=0; for(i=3;i<=258;i++) if($i!=999){p++; if(int($i/16)>5)hi++}
                          if (p!=96 || hi!=0 || $2!=170) n++} END{print n+0}' "$band")
    [ "$bad" = 0 ] || fail "$bad emitted bands are not an exact rows-0..5 band at 170"

    bin/E555_finalizer data/synth_seed.txt "$band" \
        --out_dir "$OUT/wp_fin" --threads 4 \
        --finalize_from 5 --stop_row 11 --beam_width 20000 --frac_rand 0 \
        --num_rows "$(grep -vc '^#' "$band")" --top_columns 0 \
        --rng_seed 1 --max_emitted 8 --wall_time 300 > "$OUT/wp_fin.log"
    comp="$OUT/wp_fin/beam_completions_finalized_11.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/wp_fin.log"; fail "no board re-grew from row 5 to row 11"; }
    # Stage B writes its solution INDEX in field 2, so the score has to be
    # recomputed from the seed before it can be asserted on.
    python3 tools/E555_rank.py "$comp" --seed_file data/synth_seed.txt \
        --out "$OUT/wp_final.csv" --rescore > /dev/null
    comp="$OUT/wp_final.csv"
    bad=$(awk -F, '!/^#/{p=0; hi=0; for(i=3;i<=258;i++) if($i!=999){p++; if(int($i/16)>11)hi++}
                          if (p!=192 || hi!=0 || $2!=356) n++} END{print n+0}' "$comp")
    [ "$bad" = 0 ] || fail "$bad re-grown boards are not an exact rows-0..11 board at 356"
    echo "ok: turn -> band(170) -> re-grow(356), $(grep -vc '^#' "$comp") boards"
}

# A plain --stop_row clears everything outside the band, the outer frame with it,
# so the band reaches the finalizer holding 26 of 60 border cells and fixed-sides
# mode is not available to it. --with_frame widens the band to take the frame in:
# border cells the turned board already holds are retained, the ones it does not
# are searched, and the band arrives complete. This check pins both halves of
# that -- the count, and the mode the finalizer actually chooses because of it.
step_band_with_frame() {
    python3 - "$OUT/wf_row10.csv" <<'EOF'
import sys
line = [l for l in open("data/synth_solution_480.csv")
        if l.strip() and not l.startswith(("#", "%"))][0].rstrip("\n")
f = line.split(",")
meta, pos, rot = f[:-512], [p.strip() for p in f[-512:-256]], [r.strip() for r in f[-256:]]
pos = ["999" if p != "999" and int(p) // 16 > 10 else p for p in pos]
open(sys.argv[1], "w").write(",".join(meta + pos + rot) + "\n")
EOF
    python3 tools/E555_rotate.py "$OUT/wf_row10.csv" 1 \
        --out "$OUT/wf_rot.csv" --seed_file data/synth_seed.txt > /dev/null

    # count_frame FILE -- placed cells and frame cells of the first board.
    count_frame='!/^#/{p=0; f=0
        for(i=3;i<=258;i++) if($i!=999){p++; v=$i+0
            if(int(v/16)==0||int(v/16)==15||v%16==0||v%16==15) f++}
        print p, f; exit}'

    bin/E555_backtracker data/synth_seed.txt "$OUT/wf_rot.csv" "$OUT/wf_plain.csv" \
        --stop_row 5 --order rowmajor --break_mode any --breaks 0 \
        --max_emitted 1 --time_limit 90 --threads 4 > "$OUT/wf_plain.log"
    plain="$OUT/wf_plain.csv.stop_row5.csv"
    [ -s "$plain" ] || { tail -5 "$OUT/wf_plain.log"; fail "the plain band cut emitted nothing"; }
    read -r p f <<<"$(awk -F, "$count_frame" "$plain")"
    [ "$p" = 96 ] || fail "a plain rows-0..5 band has $p placed cells, expected 96"
    [ "$f" = 26 ] || fail "a plain rows-0..5 band carries $f frame cells, expected 26"

    bin/E555_backtracker data/synth_seed.txt "$OUT/wf_rot.csv" "$OUT/wf_frame.csv" \
        --stop_row 5 --with_frame --order rowmajor --break_mode any --breaks 0 \
        --max_emitted 1 --time_limit 120 --threads 4 > "$OUT/wf_frame.log"
    band="$OUT/wf_frame.csv.stop_row5.csv"
    [ -s "$band" ] || { tail -5 "$OUT/wf_frame.log"; fail "--with_frame emitted no band"; }
    read -r p f <<<"$(awk -F, "$count_frame" "$band")"
    # 96 band cells, plus the 34 frame cells that sit outside rows 0..5:
    # columns 0 and 15 over rows 6..14, and the whole of row 15.
    [ "$p" = 130 ] || fail "a --with_frame band has $p placed cells, expected 130"
    [ "$f" = 60 ]  || fail "a --with_frame band carries $f frame cells, expected 60"

    # The point of the count: 60 is what fixed-sides mode requires. 26 is not.
    bin/E555_finalizer data/synth_seed.txt "$band" \
        --out_dir "$OUT/wf_fin" --threads 4 \
        --finalize_from 5 --stop_row 10 --beam_width 20000 --frac_rand 0 \
        --num_rows 1 --top_columns 0 \
        --rng_seed 1 --max_emitted 8 --wall_time 300 > "$OUT/wf_fin.log"
    grep -q "mode=fixed" "$OUT/wf_fin.log" \
        || { grep -m2 "mode=" "$OUT/wf_fin.log"; fail "a complete frame did not select fixed sides"; }
    comp="$OUT/wf_fin/beam_completions_finalized_10.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/wf_fin.log"; fail "no board re-grew from the framed band"; }

    bin/E555_finalizer data/synth_seed.txt "$plain" \
        --out_dir "$OUT/wf_fin2" --threads 4 \
        --finalize_from 5 --stop_row 10 --beam_width 2000 --frac_rand 0 \
        --num_rows 1 --top_columns 1 \
        --rng_seed 1 --max_emitted 1 --wall_time 120 > "$OUT/wf_fin2.log"
    grep -q "mode=free" "$OUT/wf_fin2.log" \
        || { grep -m2 "mode=" "$OUT/wf_fin2.log"; fail "an incomplete frame did not fall back to free sides"; }

    # --with_frame widens a band; without one there is nothing to widen.
    if bin/E555_backtracker data/synth_seed.txt "$OUT/wf_rot.csv" "$OUT/wf_bad.csv" \
           --with_frame --breaks 0 --threads 1 > "$OUT/wf_bad.log" 2>&1; then
        fail "--with_frame without a stop band was accepted"
    fi

    echo "ok: band 96/26 frame cells plain, 130/60 with --with_frame -> mode=fixed"
}

step_clue_orient() {
    # The real seed, not the synthetic one: the clue table names real piece ids.
    # A band cut at row 5 carries no clue -- the centre sits on row 7 or 8 -- so
    # the finalizer has to CHOOSE an orientation rather than read one, which is
    # exactly the case that used to be refused outright.
    python3 - "$OUT/co_band.csv" <<'EOF'
import sys
line = [l for l in open("data/board_partial_row12.csv")
        if l.strip() and not l.startswith(("#", "%"))][0].rstrip("\n")
f = line.split(",")
meta, pos, rot = f[:-512], [p.strip() for p in f[-512:-256]], [r.strip() for r in f[-256:]]
pos = ["999" if p != "999" and int(p) // 16 > 5 else p for p in pos]
open(sys.argv[1], "w").write(",".join(meta + pos + rot) + "\n")
EOF
    n=$(python3 tools/E555_rank.py "$OUT/co_band.csv" --seed_file data/seed_Edge5.txt --field clues)
    [ "$n" = 0 ] || fail "the rows-0..5 band carries $n clue(s), expected none"

    # stop_row 10, never lower: every orientation's centre cell (row 7 or 8) is
    # inside the searched region well before that, and depth is what keeps the
    # output small -- measured here, row 10 writes 51 boards and 100 KB where
    # row 8 wrote 109 and 208 KB, in the same 10 s.
    bin/E555_finalizer data/seed_Edge5.txt "$OUT/co_band.csv" \
        --out_dir "$OUT/co_fin" --threads 4 --clue_center \
        --finalize_from 5 --stop_row 10 --beam_width 2000 --top_columns 1 \
        --rng_seed 3 --wall_time 300 > "$OUT/co_fin.log"
    comp="$OUT/co_fin/beam_completions_finalized_10.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/co_fin.log"; fail "the unclued band emitted nothing"; }

    n=$(grep -cE "^\[sweep\] line 0: orientation [0-3] \(" "$OUT/co_fin.log")
    [ "$n" = 4 ] || fail "expected 4 orientation passes, saw $n"
    # One database for all four: the clue pieces are the same set in every
    # orientation, so only the pins move between passes.
    n=$(grep -c "DB inner stored" "$OUT/co_fin.log")
    [ "$n" = 1 ] || fail "expected 1 database build for the line, saw $n"

    # Every emitted board carries the centre clue, whichever orientation placed it.
    bad=$(python3 tools/E555_rank.py "$comp" --seed_file data/seed_Edge5.txt --csv |
          awk -F, 'NR>1 && $NF < 1 {n++} END{print n+0}')
    [ "$bad" = 0 ] || fail "$bad emitted boards lost the centre clue"

    # Pinning one orientation runs one pass and puts piece 138 on that cell only.
    # Orientation 1 because it is the one that survives to row 10 from this band
    # -- the other three go extinct, which is itself the point of searching all
    # four rather than picking one.
    bin/E555_finalizer data/seed_Edge5.txt "$OUT/co_band.csv" \
        --out_dir "$OUT/co_fin2" --threads 4 --clue_center --clue_orient 1 \
        --finalize_from 5 --stop_row 10 --beam_width 2000 --top_columns 1 \
        --rng_seed 3 --wall_time 300 > "$OUT/co_fin2.log"
    comp2="$OUT/co_fin2/beam_completions_finalized_10.csv"
    [ -s "$comp2" ] || { tail -5 "$OUT/co_fin2.log"; fail "--clue_orient 1 emitted nothing"; }
    # Piece 138 is field 3+138 of the pos block; orientation 1 puts it on cell 135.
    bad=$(awk -F, '!/^#/{ if ($(3+138)+0 != 135) n++ } END{print n+0}' "$comp2")
    [ "$bad" = 0 ] || fail "$bad boards from --clue_orient 1 do not hold the clue at cell 135"

    echo "ok: 4 orientations over 1 database, $(grep -vc '^#' "$comp") boards, all clued"
}

step_cpsat_chain() {
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (pip install ortools)"
        return 0
    fi
    # topper: an L-shaped band plus a real 2-board beam (chain1 holds the beam)
    python3 src/C_tail/E555_topper.py data/seed_Edge5.txt \
        data/board_example_462.csv "$OUT/chain1.csv" \
        --side TR --band_depth 4 --top 2 --beam_diff 4 \
        --time_limit 20 --stall_time 8 --threads 4 > "$OUT/topper.log"
    # Two adaptive ender passes, each fed by the previous one. There is no mode
    # to choose any more: the ender picks its own focused and broad
    # neighbourhoods, so a pass is a profile plus a true per-board budget.
    # --board_time_limit is that budget -- every call the portfolio makes is
    # inside it -- and is not the same thing as the topper's --time_limit.
    python3 src/C_tail/E555_ender.py data/seed_Edge5.txt \
        "$OUT/chain1.csv" "$OUT/chain2.csv" \
        --profile overnight --search_mode improve \
        --board_time_limit 12 --threads 4 > "$OUT/ender_1.log"
    python3 src/C_tail/E555_ender.py data/seed_Edge5.txt \
        "$OUT/chain2.csv" "$OUT/chain3.csv" \
        --profile overnight --search_mode improve \
        --board_time_limit 12 --threads 4 > "$OUT/ender_2.log"
    for f in chain1 chain2 chain3; do
        nf=$(awk -F, '{print NF; exit}' "$OUT/$f.csv")
        [ "$nf" = "514" ] || fail "$f.csv has $nf fields (want 514)"
        python3 tools/E555_viewer.py "$OUT/$f.csv" --no_board
    done
    # the topper beam ranks must be genuinely different boards, not near-duplicates
    diffs=$(awk -F, 'NR<=2{for(i=3;i<=258;i++)a[NR,i]=$i}
                     END{n=0; for(i=3;i<=258;i++) if(a[1,i]!=a[2,i]) n++; print n}' "$OUT/chain1.csv")
    rows=$(wc -l < "$OUT/chain1.csv")
    if [ "$rows" -ge 2 ]; then
        [ "${diffs:-0}" -ge 4 ] || fail "beam ranks differ in only $diffs cells (want >= 4)"
        echo "ok: beam ranks differ in $diffs cells"
    else
        echo "note: only $rows rank emitted (no distinct board within slack)"
    fi
    echo "ok: three stages chained, all outputs canonical"
    # --solid: the most pieces with no break, then one piece more refuted
    python3 src/C_tail/E555_topper.py data/seed_Edge5.txt data/board_example_462.csv \
        "$OUT/solid1.csv" --solid --time_limit 20 --threads 4 --rng_seed 1 > "$OUT/topper_solid.log" \
        || fail "topper --solid failed"
    local k
    k=$(python3 - data/seed_Edge5.txt data/board_example_462.csv "$OUT/solid1.csv" <<'EOF'
import sys
seed = [tuple(map(int, l.split()[:4])) for l in open(sys.argv[1]) if l.strip() and l[0] != "#"]
def board(line):
    f = [x.strip() for x in line.split(",")]
    pos, rot = [int(x) for x in f[-512:-256]], [int(x) for x in f[-256:]]
    g = {}
    for p in range(256):
        if pos[p] == 999: continue
        if pos[p] in g: sys.exit("!!! two pieces on cell %d" % pos[p])
        g[pos[p]] = [seed[p][(d + rot[p]) % 4] for d in range(4)]
    bad = set()
    for x, e in g.items():
        r, c = divmod(x, 16)
        if [k == 0 for k in e] != [r == 15, c == 15, r == 0, c == 0]: sys.exit("!!! cell %d breaks the frame" % x)
        for y, d in ((x + 16, 0), (x + 1 if c < 15 else -1, 1)):
            if y in g and g[y][d ^ 2] != e[d]: bad |= {x, y}
    return f, g, bad
_, g0, bad0 = board(open(sys.argv[2]).readline())
rows = [l for l in open(sys.argv[3]) if l.strip()]
if len(rows) != 1: sys.exit("!!! --solid wrote %d rows for one board" % len(rows))
f, g, bad = board(rows[0])
if bad: sys.exit("!!! --solid left %d cells at a break" % len(bad))
if int(f[1]) != len(g): sys.exit("!!! score field %s, pieces %d" % (f[1], len(g)))
if len(g) < 256 - len(bad0): sys.exit("!!! %d pieces, fewer than the %d away from a break" % (len(g), 256 - len(bad0)))
print(len(g))
EOF
) || fail "topper --solid wrote a bad board"
    grep -q "proved the most" "$OUT/topper_solid.log" || fail "topper --solid did not prove its count"
    python3 src/C_tail/E555_topper.py data/seed_Edge5.txt data/board_example_462.csv \
        "$OUT/solid2.csv" --solid --solid_min $((k + 1)) --time_limit 20 --threads 4 --rng_seed 1 \
        > "$OUT/topper_solid2.log" || fail "topper --solid --solid_min failed"
    [ ! -s "$OUT/solid2.csv" ] || fail "--solid_min $((k + 1)) wrote a board"
    grep -q "proved short of $((k + 1))" "$OUT/topper_solid2.log" || fail "--solid_min $((k + 1)) was not refuted"
    echo "ok: --solid placed $k pieces with no break, proved; --solid_min $((k + 1)) refuted"
}

step_ender_repair() {
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (pip install ortools)"
        return 0
    fi
    # Scramble the known synthetic solution three ways the ender has to undo:
    # two 2x3 blocks whose pieces are cycled and re-spun (adjacent damage),
    # three long-range swaps of inner pieces, and two top-border pieces
    # exchanged along the frame. Every break is repairable by construction --
    # the solution is still there to be found -- so anything short of 480 is a
    # regression in the engine, the exchange move or the frame handling.
    # With --rng_seed 8 the exchange move alone restores it, in about 2 s at
    # any thread count; the 8 s cap only bounds a regression.
    python3 - "$OUT/ender_scrambled.csv" <<'EOF' || fail "could not scramble the synthetic solution"
import csv, random, sys
row = next(csv.reader(open("data/synth_solution_480.csv")))
f = [x.strip() for x in row]
pos = [int(x) for x in f[-512:-256]]
rot = [int(x) for x in f[-256:]]
at = {pos[p]: p for p in range(256)}
rng = random.Random(8)
def put(p, c, s):
    pos[p], at[c], rot[p] = c, p, s
for r0, c0 in ((12, 3), (11, 9)):              # two 2x3 blocks, cycled and re-spun
    cells = [r * 16 + c for r in range(r0, r0 + 2) for c in range(c0, c0 + 3)]
    ps = [at[c] for c in cells]
    for c, p in zip(cells, ps[1:] + ps[:1]):
        put(p, c, rng.randrange(4))
inner = [c for c in range(256) if 0 < c // 16 < 15 and 0 < c % 16 < 15
         and not (11 <= c // 16 <= 13 and 3 <= c % 16 <= 11)]
for _ in range(3):                             # three long-range swaps
    a, b = rng.sample(inner, 2)
    pa, pb = at[a], at[b]
    put(pa, b, rot[pa]); put(pb, a, rot[pb])
a, b = 15 * 16 + 5, 15 * 16 + 9                # two top-border pieces exchanged
pa, pb = at[a], at[b]
put(pa, b, rot[pa]); put(pb, a, rot[pb])
csv.writer(open(sys.argv[1], "w", newline=""), lineterminator="\n").writerow(
    ["synth_scrambled", 0] + pos + rot)
EOF
    before=$(python3 tools/E555_rank.py "$OUT/ender_scrambled.csv" \
             --seed_file data/synth_seed.txt --csv | awk -F, 'NR==2{print $4}')
    [ "${before:-480}" -lt 480 ] || fail "the scramble left the board intact"
    python3 src/C_tail/E555_ender.py data/synth_seed.txt "$OUT/ender_scrambled.csv" \
        "$OUT/ender_repaired.csv" --profile overnight --board_time_limit 8 \
        --threads 4 --rng_seed 8 > "$OUT/ender_repair.log" \
        || { tail -5 "$OUT/ender_repair.log"; fail "the ender exited non-zero"; }
    nf=$(awk -F, '{print NF; exit}' "$OUT/ender_repaired.csv")
    [ "$nf" = "514" ] || fail "the repaired board has $nf fields (want 514)"
    after=$(python3 tools/E555_rank.py "$OUT/ender_repaired.csv" \
            --seed_file data/synth_seed.txt --csv | awk -F, 'NR==2{print $4}')
    [ "$after" = 480 ] || { tail -3 "$OUT/ender_repair.log";
        fail "the scrambled solution came back at $after/480, not 480"; }

    # The redive step hands a board to bin/E555_diver and reads the result
    # back; the synthetic repair above never reaches it (the exchange move
    # finishes first), so run a real board long enough for one redive.  The
    # ender starts a redive only with 5 s of the board's budget left, so 10 s
    # leaves room for one (it starts within a second and runs 4-5 s).
    python3 src/C_tail/E555_ender.py data/seed_Edge5.txt data/board_example_462.csv \
        "$OUT/ender_462.csv" --profile overnight --board_time_limit 10 \
        --threads 4 --rng_seed 5 > "$OUT/ender_462.log" \
        || { tail -5 "$OUT/ender_462.log"; fail "the ender exited non-zero on the 462 board"; }
    grep -Eq " [1-9][0-9]* redive\(s\); stopped" "$OUT/ender_462.log" \
        || { tail -3 "$OUT/ender_462.log"; fail "no redive ran on the 462 board"; }
    ! grep -q "redive: .* failed" "$OUT/ender_462.log" \
        || { grep "redive:" "$OUT/ender_462.log"; fail "the redive's E555_diver call failed"; }
    score=$(python3 tools/E555_rank.py "$OUT/ender_462.csv" \
            --seed_file data/seed_Edge5.txt --csv | awk -F, 'NR==2{print $4}')
    [ "${score:-0}" -ge 462 ] || fail "the 462 board came back at $score"
    echo "ok: a scrambled synthetic solution ($before/480) restored to 480/480;" \
         "the 462 board redived and kept at $score"
}

step_beamer_micro() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    # No --lambda_Mahalanobis: it used to pass 8, a value in the raw-d2n units
    # the term had before it was normalised by the live per-row spread. In
    # score-SD, 8 is enormous and drowns the colour objective. The same stale
    # value came out of the pipelines; leaving the flag off exercises the
    # shipped default, which is what a smoke test should be testing.
    CMD=(bin/E555_beamer data/seed_Edge5.txt --random_edges "${OLDB[@]}" --backtrack_row 0
         --samples 1 --top_columns 1 --beam_width 20000 --stop_row 10
         --rng_seed 1 --out_dir "$OUT/beam")
    if [ -n "$GATE_DB" ]; then CMD+=(--db_file "$GATE_DB"); fi
    # E555_COL_VERIFY needs a real database to build strips out of, and this is
    # the only check that has one. It asserts the left-column window score reads
    # the board the right way up -- a direction that fails silently, since a
    # reversed read still returns a large plausible number for every column.
    E555_COL_VERIFY=1 "${CMD[@]}" > "$OUT/beamer.log"
    grep -q "run summary" "$OUT/beamer.log" || fail "no run summary in beamer log"
    grep -qE "^\[colv\] [0-9]+ strips: downward ([0-9]+)/\1 exact,.* 0 error" "$OUT/beamer.log" \
        || { grep "^\[colv\]" "$OUT/beamer.log"; fail "column rotation self-check did not pass"; }
    comp="$OUT/beam/beam_completions_random_10.csv"
    if [ -s "$comp" ]; then
        python3 tools/E555_viewer.py "$comp" --no_board
        echo "ok: run complete, emissions parse"
    else
        echo "ok: run complete (this config went extinct -- normal for a micro-run)"
    fi
    # No (bottom, column) pair runs twice in a run: E555_BORDER_KEYS writes the
    # key of every border run to stderr, and 80 tiny configs over 2 bottoms
    # must give 80 distinct keys.
    DD=(bin/E555_beamer data/seed_Edge5.txt --random_edges --exhaust_border_color "${OLDB[@]}"
        --backtrack_row 0 --samples 2 --top_columns 40 --stop_row 8 --beam_width 1 --pool_factor 1
        --rng_seed 3 --threads 4 --out_dir "$OUT/beam_dd")
    if [ -n "$GATE_DB" ]; then DD+=(--db_file "$GATE_DB"); fi
    E555_BORDER_KEYS=1 "${DD[@]}" > "$OUT/beam_dd.log" 2> "$OUT/beam_dd.err" \
        || { tail -5 "$OUT/beam_dd.log" "$OUT/beam_dd.err"; fail "the border-dedup run exited non-zero"; }
    grep "^\[bkey\]" "$OUT/beam_dd.err" > "$OUT/beam_dd.keys" || true
    nk=$(wc -l < "$OUT/beam_dd.keys")
    nu=$(sort -u "$OUT/beam_dd.keys" | wc -l)
    ncfg=$(sed -n 's/^\[sum\] configs: \([0-9]*\)[ ,].*/\1/p' "$OUT/beam_dd.log" | head -1)
    [ "$nk" -gt 0 ] && [ "$nk" = "$nu" ] && [ "$nk" = "${ncfg:-x}" ] \
        || fail "border dedup: $nk keys, $nu distinct, ${ncfg:-?} configs"
    echo "ok: $nk random borders run, all distinct"
}

# --resume: one sweep over border rows 1..2, and the same sweep stopped by
# --max_emitted inside row 2 and resumed. The resumed run must stay inside rows
# 1..2 (a job that owns a slice of the rotations file must not spill into the
# next job's rows) and run exactly the configurations the first run did not.
# The two runs together run the uninterrupted sweep's configurations, each of
# which writes boards; at 4 threads the boards themselves may differ (PROJECT
# 5.15), so they are not compared.
step_beamer_resume() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    # The beam settings are pinned: the --max_emitted below is sized for them.
    # Border row 1 writes about 84,000 boards and rows 1-2 about 165,000, so the
    # stop at 120,000 falls inside border row 2.
    CMD=(bin/E555_beamer data/seed_Edge5.txt data/borders_annealed_fix12.csv "${OLDB[@]}"
         --start_row 1 --num_rows 2 --top_bottoms 2 --top_columns 3 --beam_width 2000
         --stop_row 6 --rng_seed 5 --threads 4 --verbose
         --bc_window 3,3 --pool_factor 8 --beam_expand 4)
    if [ -n "$GATE_DB" ]; then CMD+=(--db_file "$GATE_DB"); fi
    "${CMD[@]}" --out_dir "$OUT/rs_ref" > "$OUT/rs_ref.log" || fail "reference sweep failed"
    "${CMD[@]}" --out_dir "$OUT/rs_part" --max_emitted 120000 > "$OUT/rs_1.log" || fail "first half failed"
    "${CMD[@]}" --out_dir "$OUT/rs_part" --resume > "$OUT/rs_2.log" || fail "resume failed"
    grep -q '^\[resume\] start_row=2' "$OUT/rs_2.log" || fail "the resume did not start inside border row 2"
    grep -q '^\[sweep\] r3' "$OUT/rs_2.log" && fail "the resumed run left its border rows"
    grep -oE '^\[sweep\] r[0-9]+b[0-9]+l[0-9]+' "$OUT/rs_ref.log" > "$OUT/rs_ref.cfg"
    cat "$OUT/rs_1.log" "$OUT/rs_2.log" | grep -oE '^\[sweep\] r[0-9]+b[0-9]+l[0-9]+' > "$OUT/rs_part.cfg"
    cmp -s "$OUT/rs_ref.cfg" "$OUT/rs_part.cfg" || fail "stop + resume ran different configurations"
    cut -d, -f1 "$OUT"/rs_ref/beam_completions_*.csv | sort -u > "$OUT/rs_ref.ids"
    cut -d, -f1 "$OUT"/rs_part/beam_completions_*.csv | sort -u > "$OUT/rs_part.ids"
    cmp -s "$OUT/rs_ref.ids" "$OUT/rs_part.ids" || fail "stop + resume wrote boards for other configurations"
    echo "ok: $(wc -l < "$OUT/rs_ref.cfg") configurations, the same after a stop and --resume"
}

# The backtracker and the end dives, on a rotations row. Two runs share every
# setting but --end_dive (at this width the beam repeats at 4 threads):
#  - the plain run writes stop-row boards; every pair of placed cells that
#    touch must match (the backtracker's rows AND the fixed frame it writes
#    above the stop row), and the frame must be there;
#  - the dived run writes complete boards (256 pieces each). Their score field
#    must equal a recount of matched edges, and rows 0..stop_row of each must
#    be exactly one of the plain run's boards -- the dives and the polish may
#    only fill the top, never touch what the search placed.
# --lambda_corners with the default --corner_seeds also sends seeded copies
# through the same checks, their extra fixed corner cells above the stop row.
step_beamer_backtrack_dive() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    # --no_top_dedup: the near-duplicate filter compares top rows under the
    # run's --backtrack_min_col, so a K=1 run would drop other twins than the
    # K=0 run its boards are checked against; beamer_min_col covers it.
    CMD=(bin/E555_beamer data/seed_Edge5.txt data/borders_annealed_fix12.csv "${OLDB[@]}" "${OLDBT[@]}"
         --num_rows 1 --top_bottoms 1 --top_columns 1 --beam_width 2000
         --backtrack_row 8 --stop_row 10 --lambda_corners --rng_seed 7 --threads 4
         --no_top_dedup)
    if [ -n "$GATE_DB" ]; then CMD+=(--db_file "$GATE_DB"); fi
    "${CMD[@]}" --out_dir "$OUT/btd_plain" > "$OUT/btd_plain.log" \
        || { tail -5 "$OUT/btd_plain.log"; fail "backtrack run exited non-zero"; }
    "${CMD[@]}" --end_dive 100 --end_polish 50 --emit_score 0 --out_dir "$OUT/btd_dive" \
        > "$OUT/btd_dive.log" \
        || { tail -5 "$OUT/btd_dive.log"; fail "end-dive run exited non-zero"; }
    grep -q "^\[sum\] backtrack: " "$OUT/btd_plain.log" || fail "no backtrack summary"

    # --lambda_reserve: mark 26 inner pieces as Stage A --double_decker TOP does
    # (side code 1, Decker= in the comment), then run the same small beam with
    # and without the penalty, --lambda_corners on both so the two terms share
    # their unit. The penalised boards must leave more of the reserve free. A
    # second row whose Decker= also names BOTTOM but carries no code 2 is in the
    # older all-1 format and is not tracked.
    python3 - data/borders_annealed_fix12.csv "$OUT/btd_rsv.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open("data/seed_Edge5.txt") if l.strip()]
inner = [p for p in range(256) if 0 not in seed[p]]
clues = {138, 207, 254, 180, 248}                # piece ids are 0-based here
rows = [l for l in open(sys.argv[1]) if l.strip() and l[0] not in "#%"]
f = [x.strip() for x in rows[0].split(",")]
spins = f[1:]
for p in [p for p in inner if p not in clues][3::7][:26]:
    spins[p] = "1"
with open(sys.argv[2], "w") as o:
    for dk in ("12/-/-/-", "12/-/5/-"):
        o.write(f"#  TOP=1 RIGHT=1 BOTTOM=1 LEFT=1  Decker={dk}  Board=t\n")
        o.write(f[0] + ", " + ", ".join(spins) + "\n")
EOF
    for lam in 0 2; do
        RSV=(bin/E555_beamer data/seed_Edge5.txt "$OUT/btd_rsv.csv" "${OLDB[@]}" --backtrack_row 0
             --num_rows 2 --top_bottoms 1 --top_columns 1 --beam_width 2000
             --stop_row 9 --lambda_corners --lambda_reserve "$lam" --rng_seed 7 --threads 4)
        if [ -n "$GATE_DB" ]; then RSV+=(--db_file "$GATE_DB"); fi
        "${RSV[@]}" --out_dir "$OUT/btd_rsv$lam" > "$OUT/btd_rsv$lam.log" \
            || { tail -5 "$OUT/btd_rsv$lam.log"; fail "--lambda_reserve $lam run exited non-zero"; }
    done
    grep -q "^\[reserve\] border row 0: 26 TOP reserve piece(s), each placed one costs" "$OUT/btd_rsv2.log" \
        || { grep reserve "$OUT/btd_rsv2.log"; fail "--lambda_reserve did not read row 0's 26 marks"; }
    grep -q "^\[reserve\] border row 1: marks from an older --double_decker" "$OUT/btd_rsv2.log" \
        || fail "an old-format two-sided row was not set aside"
    python3 - "$OUT/btd_rsv0.log" "$OUT/btd_rsv2.log" <<'EOF' || exit 1
import re, sys
def free(path):
    for l in open(path):
        m = re.match(r"\[sum\] reserve: ([0-9.]+) of 26 TOP pieces free", l)
        if m:
            return float(m.group(1))
    raise SystemExit(f"no reserve summary in {path}")
a, b = free(sys.argv[1]), free(sys.argv[2])
assert b > a, f"--lambda_reserve 2 left {b} of 26 free, no more than {a} without it"
print(f"ok: --lambda_reserve 2 with --lambda_corners keeps {b:.1f} of 26 reserve pieces free "
      f"at the stop row, against {a:.1f} without it; an old-format row is set aside")
EOF
    grep -q "^\[sum\] scores: " "$OUT/btd_dive.log" || fail "no score line in the summary"
    # The diver replaying the plain run's boards is the same finish (at the
    # beamer's --polish_top), so it must write the dived run's rows byte for
    # byte -- corner seeds included, and at another thread count.
    bin/E555_diver data/seed_Edge5.txt "$OUT/btd_plain/beam_completions_0_10.csv" \
        "$OUT/btd_replay.csv" --rotations data/borders_annealed_fix12.csv --corner_seeds 4 \
        --end_dive 100 --end_polish 50 --polish_top 32 --emit_score 0 --rng_seed 7 --threads 3 \
        > "$OUT/btd_replay.log" || fail "E555_diver replay exited non-zero"
    grep -v '^#' "$OUT/btd_dive/beam_completions_0_10.csv" > "$OUT/btd_dive_rows.csv" || true
    cmp -s "$OUT/btd_dive_rows.csv" "$OUT/btd_replay.csv" \
        || fail "E555_diver on the stop-row boards differs from the beamer's own --end_dive"
    echo "ok: E555_diver on the stop-row boards writes the dived run's rows byte for byte"
    python3 - data/seed_Edge5.txt "$OUT/btd_plain/beam_completions_0_10.csv" \
              "$OUT/btd_dive/beam_completions_0_10.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip()]
def boards(p):
    for l in open(p):
        if not l.strip() or l[0] in "#%": continue
        v = [x.strip() for x in l.split(",")]
        yield int(v[1]), list(map(int, v[-512:-256])), list(map(int, v[-256:]))
def cells(pos, rot):
    return {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
def side(c, x, d):
    p, r = c[x]; return seed[p][(d + r) % 4]
def matched_broken(c):
    m = b = 0
    for x in c:
        r, col = divmod(x, 16)
        for y, d, e in ((x + 1, 1, 3), (x + 16, 0, 2)):
            if (d == 1 and col == 15) or (d == 0 and r == 15) or y not in c: continue
            if side(c, x, d) == side(c, y, e): m += 1
            else: b += 1
    return m, b
STOP = 10
plain = set()
for _, pos, rot in boards(sys.argv[2]):
    c = cells(pos, rot)
    _, broken = matched_broken(c)
    assert broken == 0, "a stop-row board has a broken edge"
    assert all(r * 16 in c for r in range(16)) and 255 in c, "the fixed frame is missing"
    plain.add(tuple(sorted((x, v) for x, v in c.items() if x < 16 * (STOP + 1))))
assert plain, "the backtrack run wrote no board"
n = 0
for score, pos, rot in boards(sys.argv[3]):
    assert sorted(pos) == list(range(256)), "a dived board is not complete"
    c = cells(pos, rot)
    assert matched_broken(c)[0] == score, "score field is not the matched-edge count"
    core = tuple(sorted((x, v) for x, v in c.items() if x < 16 * (STOP + 1)))
    assert core in plain, "a dived board changed the rows the search placed"
    n += 1
assert n >= len(plain), "fewer dived boards than stop-row boards"
print("ok: %d stop-row boards legal with the frame; %d dived boards complete, "
      "scores recount, cores untouched" % (len(plain), n))
EOF

    # --solid: the same stop-row boards get solid dives (pieces with no break)
    # and, with --end_dive, the passing fills are dived and walked. Both files
    # must be legal and E555_diver --solid must replay each byte for byte.
    local SOL=(--solid 200 --solid_min 0) f
    "${CMD[@]}" "${SOL[@]}" --out_dir "$OUT/btd_sol" > "$OUT/btd_sol.log" \
        || { tail -5 "$OUT/btd_sol.log"; fail "--solid run exited non-zero"; }
    "${CMD[@]}" "${SOL[@]}" --end_dive 100 --end_polish 50 --emit_score 0 --out_dir "$OUT/btd_sold" \
        > "$OUT/btd_sold.log" || { tail -5 "$OUT/btd_sold.log"; fail "--solid --end_dive run exited non-zero"; }
    grep -q "^\[sum\] boards: found [0-9]*, solid-searched " "$OUT/btd_sold.log" || fail "no solid summary"
    for f in sol sold; do
        local more=()
        [ "$f" = sold ] && more=(--end_dive 100 --end_polish 50 --emit_score 0)
        bin/E555_diver data/seed_Edge5.txt "$OUT/btd_plain/beam_completions_0_10.csv" \
            "$OUT/btd_${f}_replay.csv" --rotations data/borders_annealed_fix12.csv "${SOL[@]}" \
            "${more[@]}" --polish_top 32 --rng_seed 7 --threads 3 > "$OUT/btd_${f}_replay.log" \
            || fail "E555_diver --solid replay exited non-zero"
        grep -v '^#' "$OUT/btd_$f/beam_completions_0_10.csv" > "$OUT/btd_${f}_rows.csv" || true
        cmp -s "$OUT/btd_${f}_rows.csv" "$OUT/btd_${f}_replay.csv" \
            || fail "E555_diver --solid differs from the beamer's own (btd_$f)"
    done
    python3 - data/seed_Edge5.txt "$OUT/btd_plain/beam_completions_0_10.csv" \
              "$OUT/btd_sol_rows.csv" "$OUT/btd_sold_rows.csv" <<'EOF' || exit 1
import sys
seed = [list(map(int, l.split())) for l in open(sys.argv[1]) if l.strip()]
def boards(p):
    for l in open(p):
        if not l.strip() or l[0] in "#%": continue
        v = [x.strip() for x in l.split(",")]
        yield v[0], int(v[1]), list(map(int, v[-512:-256])), list(map(int, v[-256:]))
def edges(pos, rot):
    c = {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
    s = lambda x, d: seed[c[x][0]][(d + c[x][1]) % 4]
    m = b = 0
    for x in c:
        for y, d, e in ((x + 1, 1, 3), (x + 16, 0, 2)):
            if (d == 1 and x % 16 == 15) or y not in c: continue
            if s(x, d) == s(y, e): m += 1
            else: b += 1
    return len(c), m, b
n_in = sum(1 for _ in boards(sys.argv[2]))
sol = list(boards(sys.argv[3]))
assert len(sol) == n_in, "--solid --solid_min 0 wrote %d of %d boards" % (len(sol), n_in)
for bid, score, pos, rot in sol:
    placed = [p for p in pos if p != 999]
    assert len(placed) == len(set(placed)), "a solid board repeats a cell"
    k, _, b = edges(pos, rot)
    assert b == 0 and score == k and bid.endswith("_s%d" % k), "a solid row is not k pieces, no break"
dived = list(boards(sys.argv[4]))
assert len(dived) == n_in, "--solid --end_dive wrote %d of %d boards" % (len(dived), n_in)
for bid, score, pos, rot in dived:
    assert sorted(pos) == list(range(256)), "a dived solid board is not complete"
    assert edges(pos, rot)[1] == score and "_s" in bid, "a dived solid row does not recount"
print("ok: --solid wrote %d boards with no break, score = pieces (best %d); --solid --end_dive "
      "%d complete boards that recount (best %d); E555_diver replays both byte for byte"
      % (len(sol), max(r[1] for r in sol), len(dived), max(r[1] for r in dived)))
EOF

    # The column-major extension (on by default under --backtrack_row): the
    # same run with --extend_nodes 0 must write the same stop-row boards, the
    # extension only adding cells above the stop row, in column-major order
    # from column 1, and its --cap_top closure a run on row 15 from column 1
    # over the whole columns (checked by the legality pass above: no break
    # anywhere).
    # --backtrack_min_col 1 writes the subset whose extension fills column 1;
    # --prefix names the boards.
    grep -q "^\[sum\] extension: " "$OUT/btd_plain.log" \
        || fail "no extension summary"
    "${CMD[@]}" --extend_nodes 0 --prefix gate1 --out_dir "$OUT/btd_noext" > "$OUT/btd_noext.log" \
        || { tail -5 "$OUT/btd_noext.log"; fail "--extend_nodes 0 run exited non-zero"; }
    "${CMD[@]}" --backtrack_min_col 1 --out_dir "$OUT/btd_min1" --prefix > "$OUT/btd_min1.log" \
        || { tail -5 "$OUT/btd_min1.log"; fail "--backtrack_min_col 1 run exited non-zero"; }
    local code
    code=$(sed -n 's/^\[cfg\] run prefix: \([A-Z0-9]\{6\}\) .*/\1/p' "$OUT/btd_min1.log")
    [ -n "$code" ] || fail "a bare --prefix printed no 6-character run code"
    for bad in "a b" "a,b"; do
        if "${CMD[@]}" --prefix "$bad" --out_dir "$OUT/btd_bad" > "$OUT/btd_bad.log" 2>&1; then
            fail "--prefix '$bad' was accepted"
        fi
    done
    python3 - "$OUT/btd_plain/beam_completions_0_10.csv" "$OUT/btd_noext/beam_completions_0_10.csv" \
              "$OUT/btd_min1/beam_completions_0_10.csv" "$code" <<'EOF' || exit 1
import sys
STOP, H = 10, 4
def rows(p):
    for l in open(p):
        if l.strip() and l[0] not in "#%":
            v = [x.strip() for x in l.split(",")]
            yield v[0], list(map(int, v[-512:-256])), v[-256:]
def split(pos, rot):
    core = tuple(sorted((c, p, rot[p]) for p, c in enumerate(pos) if c != 999 and (c < 16 * (STOP + 1) or c % 16 in (0, 15))))
    ext = sorted(c for c in pos if c != 999 and STOP < c // 16 < 15 and 0 < c % 16 < 15)
    cap = sorted(c for c in pos if c != 999 and c >= 240 and 0 < c % 16 < 15)
    assert cap == list(range(241, 241 + len(cap))) and len(cap) <= len(ext) // H, \
        f"the --cap_top cells are not a run over the whole columns: {cap}"
    return core, ext
order = [r * 16 + c for c in range(1, 15) for r in range(STOP + 1, 15)]
ext_rows = list(rows(sys.argv[1]))
cores, n_ext = [], 0
for name, pos, rot in ext_rows:
    core, ext = split(pos, rot)
    assert ext == sorted(order[:len(ext)]), f"{name}: extension cells are not a column-major prefix: {ext}"
    cores.append(core); n_ext += len(ext)
noext = list(rows(sys.argv[2]))
plain = [split(p, r)[0] for _, p, r in noext]
assert all(not split(p, r)[1] for _, p, r in noext), "--extend_nodes 0 placed cells above the stop row"
assert cores == plain, "the extension changed the stop-row boards or their order"
assert all(n.startswith("gate1_") for n, _, _ in noext), "--prefix gate1 did not name the boards"
m1 = list(rows(sys.argv[3]))
assert all(n.startswith(sys.argv[4] + "_") for n, _, _ in m1), "the bare --prefix code does not name the boards"
full1 = [(p, r) for _, p, r in ext_rows if len(split(p, r)[1]) >= H]
assert [(p, r) for _, p, r in m1] == full1, "--backtrack_min_col 1 did not write exactly the boards filling column 1"
print(f"ok: extension on {len(ext_rows)} boards ({n_ext} cells, column-major, stop-row boards unchanged); "
      f"--backtrack_min_col 1 keeps {len(m1)}; --prefix names the rows")
EOF

    # E555_diver --stop_row runs the same extension on the same candidate order:
    # fed the --extend_nodes 0 boards, it must place exactly what the beamer's
    # extension placed, board for board. Both with --cap_top 0: the beamer's
    # cap is committed inside its extension, the diver's is still a tie-break.
    "${CMD[@]}" --cap_top 0 --out_dir "$OUT/btd_cap0" > "$OUT/btd_cap0.log" \
        || { tail -5 "$OUT/btd_cap0.log"; fail "--cap_top 0 run exited non-zero"; }
    bin/E555_diver data/seed_Edge5.txt "$OUT/btd_noext/beam_completions_0_10.csv" \
        "$OUT/btd_dvext.csv" --rotations data/borders_annealed_fix12.csv --stop_row 10 \
        --end_dive 0 --cap_top 0 --threads 3 > "$OUT/btd_dvext.log" || fail "E555_diver --stop_row exited non-zero"
    python3 - "$OUT/btd_cap0/beam_completions_0_10.csv" "$OUT/btd_dvext.csv" <<'EOF' || exit 1
import sys
def rows(p):
    return [[x.strip() for x in l.split(",")][-512:] for l in open(p) if l.strip() and l[0] not in "#%"]
a, b = rows(sys.argv[1]), rows(sys.argv[2])
assert len(a) == len(b), f"the diver wrote {len(b)} boards for the beamer's {len(a)}"
bad = sum(x != y for x, y in zip(a, b))
assert not bad, f"{bad} of {len(a)} boards differ from the beamer's extension"
print(f"ok: E555_diver --stop_row 10 extends the {len(a)} stop-row boards exactly as the beamer does")
EOF
}

# --backtrack_min_col and what serves it, on one rotations row (at this width
# the beam repeats at 4 threads, so the runs compare board for board):
#  - the column check cuts partial rows whose column 1 cannot reach row 14, so
#    a run at K = 2 must write exactly the K = 0 run's boards (no check there)
#    whose extension fills 2 columns, while finding fewer;
#  - under --random_edges, where the extension and the check choose column 0
#    above the stop row, the boards are legal, fill 2 columns and hold
#    frame-left edges in column 0 (one run, checked on its own); the
#    run also passes --exhaust_border_color, so no border piece outside the
#    bottom row and column 0 rows 1..10 carries the colour the border used up,
#    unless the summary says the bottom fell back to a plain one (beamer_micro
#    keeps the plain random path);
#  - the near-duplicate filter (on by default) writes a subset of the
#    --no_top_dedup boards and says how many it dropped;
#  - --cap_top (on by default) commits the top-left border inside the
#    extension: a --cap_top 0 run writes the same boards (both at K = 0), with
#    the same rows up to the stop row and extensions no shorter; under the cap
#    every filled row-14 cell has a grey-on-top piece above it and nothing
#    breaks;
#  - the compact log has no [progress] line, the border line carries the run
#    time, and the summary's last [sum] line counts the written boards by score
#    as a recount of their matched edges does;
step_beamer_exhaust_exact() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    # The edge rules are exact under --exhaust_check S:k: a run without them
    # (E555_EXIN_NO_EDGE, gate only) writes the same boards. On the beam rows
    # (1..6) a cut would only change the beam's fill, so the check also
    # requires that no edge cut happened there.
    CMD=(bin/E555_beamer data/seed_Edge5.txt --random_edges --samples 2 --top_columns 1
         "${OLDB[@]}" "${OLDBT[@]}"
         --beam_width 1000 --backtrack_row 6 --stop_row 10 --exhaust_inner_color 2
         --exhaust_check 10:8 --rng_seed 1 --threads 4)
    if [ -n "$GATE_DB" ]; then CMD+=(--db_file "$GATE_DB"); fi
    "${CMD[@]}" --out_dir "$OUT/exx_on" > "$OUT/exx_on.log" \
        || { tail -5 "$OUT/exx_on.log"; fail "the run with the edge rules exited non-zero"; }
    E555_EXIN_NO_EDGE=1 "${CMD[@]}" --out_dir "$OUT/exx_off" > "$OUT/exx_off.log" \
        || { tail -5 "$OUT/exx_off.log"; fail "the run without the edge rules exited non-zero"; }
    local a b
    a=$(first_match "$OUT"/exx_on/beam_completions_*.csv); b=$(first_match "$OUT"/exx_off/beam_completions_*.csv)
    [ -n "$a" ] && [ -n "$b" ] || fail "no completions file written"
    [ "$(grep -vc '^[#%]' "$a")" -gt 0 ] || fail "no stop-row board written: the comparison would be empty"
    cmp -s "$a" "$b" || fail "the edge rules changed the written boards (diff $a $b)"
    grep '^\[sum\] exhaust cuts by row' "$OUT/exx_on.log" > "$OUT/exx_cuts.txt" || fail "no [sum] exhaust cuts line"
    python3 - "$OUT/exx_cuts.txt" <<'EOF' || fail "an edge cut on a beam row: the comparison is not exact here"
import re, sys
for r, e in re.findall(r" r(\d+) \d+: (\d+)/", open(sys.argv[1]).read()):
    if int(r) <= 6 and int(e): sys.exit(1)
EOF
    # --blackwood's default checks by stop row, and an explicit --exhaust_check
    # replacing every default, the stop row included (--print_cmd shows them).
    local bw=(bin/E555_beamer data/seed_Edge5.txt --random_edges --samples 1 --top_columns 1
              "${OLDB[@]}" --backtrack_row_factor 2
              --blackwood --beam_width 300 --backtrack_row 5 --stop_row 12 --max_emitted 1
              --end_dive 10 --emit_score 480 --time_limit 20 --rng_seed 1 --threads 4 --print_cmd)
    if [ -n "$GATE_DB" ]; then bw+=(--db_file "$GATE_DB"); fi
    "${bw[@]}" --out_dir "$OUT/exx_bw" > "$OUT/exx_bw.log" \
        || { tail -5 "$OUT/exx_bw.log"; fail "the --blackwood run exited non-zero"; }
    grep -q -- '--exhaust_check 2:f66,3:f49,4:f36,5:f26,6:f18,7:f14,8:f13,9:f11,10:f9,11:f7,12:3 ' "$OUT/exx_bw.log" \
        || fail "--blackwood at stop row 12: not the default ramp (see $OUT/exx_bw.log)"
    "${bw[@]}" --exhaust_check 6:f19 --out_dir "$OUT/exx_bw1" > "$OUT/exx_bw1.log" \
        || { tail -5 "$OUT/exx_bw1.log"; fail "the --blackwood --exhaust_check 6:f19 run exited non-zero"; }
    grep -q -- '--exhaust_check 6:f19 ' "$OUT/exx_bw1.log" && grep -q 'no stop-row check' "$OUT/exx_bw1.log" \
        || fail "an explicit --exhaust_check did not replace every default (see $OUT/exx_bw1.log)"
    echo "ok: $(grep -vc '^[#%]' "$a") boards identical with and without the edge rules; --blackwood ramp, replaced by an explicit --exhaust_check"
}

step_beamer_min_col() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    CMD=(bin/E555_beamer data/seed_Edge5.txt data/borders_annealed_fix12.csv "${OLDB[@]}" "${OLDBT[@]}"
         --num_rows 1 --top_bottoms 1 --top_columns 2 --beam_width 2000
         --backtrack_row 7 --stop_row 10 --rng_seed 7 --threads 4)
    if [ -n "$GATE_DB" ]; then CMD+=(--db_file "$GATE_DB"); fi
    local k
    for k in 0 2; do
        "${CMD[@]}" --backtrack_min_col "$k" --no_top_dedup --out_dir "$OUT/mc_k$k" > "$OUT/mc_k$k.log" \
            || { tail -5 "$OUT/mc_k$k.log"; fail "--backtrack_min_col $k run exited non-zero"; }
    done
    # --emit_hinges at 4 and 2 threads: the K=0 run's boards, and the same hinges.
    "${CMD[@]}" --backtrack_min_col 0 --no_top_dedup --emit_hinges 1 --out_dir "$OUT/mc_hg4" > "$OUT/mc_hg4.log" \
        || { tail -5 "$OUT/mc_hg4.log"; fail "the --emit_hinges run exited non-zero"; }
    "${CMD[@]}" --backtrack_min_col 0 --no_top_dedup --emit_hinges 1 --threads 2 --out_dir "$OUT/mc_hg2" \
        > "$OUT/mc_hg2.log" || { tail -5 "$OUT/mc_hg2.log"; fail "the 2-thread --emit_hinges run exited non-zero"; }
    "${CMD[@]}" --backtrack_min_col 0 --no_top_dedup --cap_top 0 --out_dir "$OUT/mc_nocap" > "$OUT/mc_nocap.log" \
        || { tail -5 "$OUT/mc_nocap.log"; fail "the --cap_top 0 run exited non-zero"; }
    "${CMD[@]}" --backtrack_min_col 2 --out_dir "$OUT/mc_dd" > "$OUT/mc_dd.log" \
        || { tail -5 "$OUT/mc_dd.log"; fail "the near-duplicate run exited non-zero"; }
    RND=(bin/E555_beamer data/seed_Edge5.txt --random_edges --exhaust_border_color --samples 1 --top_columns 1
         "${OLDB[@]}" --backtrack_row_factor 2
         --beam_width 2000 --backtrack_row 8 --stop_row 10 --backtrack_min_col 2 --rng_seed 3
         --threads 4 --out_dir "$OUT/mc_rnd2")
    if [ -n "$GATE_DB" ]; then RND+=(--db_file "$GATE_DB"); fi
    "${RND[@]}" > "$OUT/mc_rnd2.log" || { tail -5 "$OUT/mc_rnd2.log"; fail "the --random_edges run exited non-zero"; }
    # --incomplete_top at K=4: ~1400 one-break rows in ~14 s (at K=2 it writes 140 000).
    "${RND[@]}" --backtrack_min_col 4 --incomplete_top --out_dir "$OUT/mc_brk" > "$OUT/mc_brk.log" \
        || { tail -5 "$OUT/mc_brk.log"; fail "the --incomplete_top run exited non-zero"; }
    # --backtrack_unlock_right 3 (R = 9, the row after the backtrack row) with one-break
    # rows and both budgets: ~7 s.
    "${RND[@]}" --backtrack_min_col 3 --backtrack_unlock_right 3 --incomplete_top --extend_nodes 2000 \
        --max_emitted 100 --max_partials 100 --print_cmd --out_dir "$OUT/mc_ul" > "$OUT/mc_ul.log" \
        || { tail -5 "$OUT/mc_ul.log"; fail "the --backtrack_unlock_right run exited non-zero"; }
    python3 - "$OUT" <<'EOF' || exit 1
import glob, re, sys
out = sys.argv[1]
seed = [list(map(int, l.split())) for l in open("data/seed_Edge5.txt") if l.strip()]
def rows(d, partial=False):
    for p in sorted(glob.glob(f"{out}/{d}/beam_completions_*.csv")):
        if ("_partial" in p) != partial: continue
        for l in open(p):
            if l.strip() and l[0] not in "#%":
                yield l
def board(l):
    v = [x.strip() for x in l.split(",")]
    pos, rot = list(map(int, v[-512:-256])), list(map(int, v[-256:]))
    return {pos[p]: (p, rot[p]) for p in range(256) if pos[p] != 999}
def side(c, x, d):
    p, r = c[x]; return seed[p][(d + r) % 4]
def matched_broken(c):
    m = b = 0
    for x in c:
        r, col = divmod(x, 16)
        for y, d, e in ((x + 1, 1, 3), (x + 16, 0, 2)):
            if (d == 1 and col == 15) or (d == 0 and r == 15) or y not in c: continue
            if side(c, x, d) == side(c, y, e): m += 1
            else: b += 1
    return m, b
def log(d): return open(f"{out}/{d}.log").read()
def found(d): return int(re.search(r"^\[sum\] boards: found (\d+)", log(d), re.M).group(1))
def content(l): return ",".join(l.split(",")[-512:])
STOP = 10
def ext_cols(l):
    c, n = board(l), 0
    while n < 14 and all(r * 16 + n + 1 in c for r in range(STOP + 1, 15)): n += 1
    return n

nc, kc = [board(l) for l in rows("mc_nocap")], [board(l) for l in rows("mc_k0")]
assert nc and len(nc) == len(kc), f"--cap_top 0 wrote {len(nc)} boards, the default {len(kc)}"
capped = 0
for a, b in zip(nc, kc):
    assert all(a.get(x) == b.get(x) for x in range(16 * (STOP + 1))), "--cap_top changed rows up to the stop row"
    ext = lambda c: sum(1 for x in c if 16 * (STOP + 1) <= x < 240)
    assert ext(b) <= ext(a), "--cap_top made an extension longer"
    for x in b:
        if 224 < x < 239:
            assert x + 16 in b, "--cap_top left a filled row-14 cell without its top edge"
        if x >= 240 and x not in a:
            assert seed[b[x][0]][b[x][1] % 4] == 0, "a cap piece without grey on top"
            capped += 1
    assert matched_broken(b)[1] == 0, "a --cap_top board has a broken edge"
assert capped, "--cap_top placed nothing: the check would prove nothing"
assert re.search(r"^\[sum\] extension: .*, top cap [0-9.]+ cells per board", log("mc_k2"), re.M), "no top-cap figure"

want = [content(l) for l in rows("mc_k0") if ext_cols(l) >= 2]
got = [content(l) for l in rows("mc_k2")]
assert want, "no K=0 board fills 2 columns: the check would prove nothing"
assert got == want, f"K=2 wrote {len(got)} boards, K=0 has {len(want)} filling 2 columns"
assert found("mc_k2") < found("mc_k0"), "the column check found no fewer boards"
assert re.search(r"^\[sum\] min_col 2: column check cut ", log("mc_k2"), re.M), "no min_col line"

dd = list(rows("mc_dd"))
assert {content(l) for l in dd} <= {content(l) for l in rows("mc_k2")}, \
    "the near-duplicate filter wrote a board --no_top_dedup did not"
nd = re.search(r"^\[sum\] boards: .*near-dups (\d+)", log("mc_dd"), re.M)
assert nd and int(nd.group(1)) > 0, "the near-duplicate filter reported no near-dups"

for d in ("mc_k2", "mc_dd", "mc_rnd2"):
    t = log(d)
    assert "[progress]" not in t, f"{d}: a [progress] line is back"
    m = re.search(r"^\[sum\] scores:(.*) \((\d+) written(?:, mean [0-9.]+)?\)$", t, re.M)
    assert m, f"{d}: no score line in the summary"
    assert "ext_max=" not in t and " near_dups=" not in t, f"{d}: the [sweep] line kept ext_max/near_dups"
    bs = list(rows(d))
    assert int(m.group(2)) == len(bs), f"{d}: the score line counts {m.group(2)}, the CSV holds {len(bs)}"
    hist = {}
    for l in bs:
        c = board(l)
        assert len({p for p, _ in c.values()}) == len(c), f"{d}: a piece placed twice"
        sc, brk = matched_broken(c)
        assert brk == 0, f"{d}: a written board has a broken edge"
        hist[sc] = hist.get(sc, 0) + 1
    shown = re.findall(r"(\d+):(\d+)", m.group(1))
    top = sorted(hist.items(), reverse=True)[:len(shown)]
    assert [(int(a), int(b)) for a, b in shown] == top, f"{d}: score line {shown} vs recount {top}"
    # The location lines: each listed row (0-based data row of the named file)
    # holds that score / that many extension cells, best first.
    best = sorted((s for s in (matched_broken(board(l))[0] for l in bs)), reverse=True)
    for what, pat in (("best boards", r"(\d+) row (\d+)"), ("longest extensions", r"(\d+) \(\d+ cols\) row (\d+)")):
        lm = re.search(rf"^\[sum\] {what}: (.*) in (\S+)$", t, re.M)
        assert lm, f"{d}: no '{what}' line"
        fr = [l for l in open(lm.group(2)) if l.strip() and l[0] not in "#%"]
        got = [(int(v), int(r)) for v, r in re.findall(pat, lm.group(1))]
        assert got and [v for v, _ in got] == sorted((v for v, _ in got), reverse=True), f"{d}: {what} not best first"
        for v, r in got:
            c = board(fr[r])
            have = matched_broken(c)[0] if what == "best boards" else \
                sum(1 for x in c if STOP < x // 16 < 15 and (x % 16 < 15) and (x % 16 > 0 or d == "mc_rnd2"))
            assert have == v, f"{d}: {what} row {r} holds {have}, the line says {v}"
        if what == "best boards":
            assert [v for v, _ in got] == best[:len(got)], f"{d}: best boards {got} vs recount {best[:5]}"
assert re.search(r"^========== border row 0   run \d+ s = [0-9.]+ min ==========$", log("mc_k2"), re.M), \
    "the border line carries no run time"

rb, c0 = list(rows("mc_rnd2")), 0
assert rb, "the random-edges run wrote no board"
for l in rb:
    assert ext_cols(l) >= 2, "a random-edges board written short of 2 columns"
    c = board(l)
    for r in range(STOP + 1, 15):
        if r * 16 in c:
            p, rot = c[r * 16]
            assert seed[p].count(0) == 1 and seed[p][(3 + rot) % 4] == 0, "column 0 holds no frame-left edge"
            c0 += 1
assert c0, "no random-mode extension reached column 0"
for l in rb:
    c = board(l)
    top = sorted(x for x in c if x >= 240)
    if top:                                   # the cap: the TL corner, then edges rightwards
        assert top == list(range(240, 240 + len(top))), "a random-mode cap with a hole"
        p, r = c[240]
        assert seed[p][r % 4] == 0 and seed[p][(3 + r) % 4] == 0, "no TL corner at (15,0)"
xm = re.search(r"^\[sum\] exhausted colour: (c\d|plain) 1 configs$", log("mc_rnd2"), re.M)
assert xm, "no exhausted-colour line for the one config"
frame = [p for p in range(256) if seed[p].count(0) >= 1]
for l in rb if xm.group(1) != "plain" else []:      # a plain fallback uses nothing up
    c = board(l)
    kept = {c[x][0] for x in list(range(16)) + [r * 16 for r in range(1, STOP + 1)]}
    assert any(not any(k in seed[p] for p in frame if p not in kept)
               and side(c, STOP * 16, 0) != k and side(c, 15, 0) != k for k in range(1, 6)), \
        "--exhaust_border_color: a frame colour is left outside the written border"
# --incomplete_top (mc_brk, K=4): stop rows with exactly one break, on row 10 past
# column 4 (never column 15's frame joint), at most one more in the extension,
# and no two rows the partial dedup should have merged.
def breaks(c):
    out = []
    for x in c:
        r, col = divmod(x, 16)
        for y, d, e in ((x + 1, 1, 3), (x + 16, 0, 2)):
            if (d == 1 and col == 15) or (d == 0 and r == 15) or y not in c: continue
            if side(c, x, d) != side(c, y, e): out.append((r, col, d, y))
    return out
pr, seen, ext_b = list(rows("mc_brk", partial=True)), {}, 0
assert pr, "--incomplete_top wrote no one-break row"
for l in pr:
    c = board(l)
    assert len({p for p, _ in c.values()}) == len(c), "a one-break row places a piece twice"
    bs = breaks(c)
    stop = [b for b in bs if b[3] // 16 == STOP]          # the joint's upper/right cell on row 10
    assert len(stop) == 1, f"{len(stop)} breaks on the stop row of a one-break row"
    yc = stop[0][3] % 16
    assert yc > 4 and not (stop[0][2] == 0 and yc == 15), f"the stop-row break at column {yc}"
    above = [b for b in bs if b[3] // 16 > STOP]
    assert len(bs) == 1 + len(above) and len(above) <= 1, f"breaks {bs}: one on row 10, at most one above"
    ext_b += len(above)
    below = frozenset(p for x, (p, _) in c.items() if x < 16 * STOP)
    top = tuple(c[16 * STOP + k][0] for k in range(1, 16))
    for t in seen.get(below, []):
        assert sum(a != b for a, b in zip(t, top)) > 1, "two one-break rows the partial dedup should merge"
    seen.setdefault(below, []).append(top)
om = re.search(r"^\[sum\] one-break stop rows: .*written after the partial dedup (\d+), (\d+) of them",
               log("mc_brk"), re.M)
assert om and int(om.group(1)) == len(pr) and int(om.group(2)) == ext_b, \
    f"the one-break line {om and om.groups()} vs the file: {len(pr)} rows, {ext_b} extension breaks"
assert ext_b, "no one-break row used its extension break: the check would prove nothing"
assert re.search(rf"^\[sum\] partials: {len(pr)} \(.*1brk {len(pr)}\)$", log("mc_brk"), re.M), "no 1brk count"
# --backtrack_unlock_right 3 (mc_ul): rows 0..8 whole, rows 9..10 over columns 0..12;
# band cells only outside that block; perfect boards break-free, one-break rows
# with one break on row 10 at columns 1..12 and at most one more in the band.
W, U = 12, 9
assert re.search(r"--backtrack_unlock_right 3,9 ", log("mc_ul")), "print_cmd does not resolve R to 9"
def block(x): return x < 16 * (STOP + 1) and (x < 16 * U or x % 16 <= W)
ul = {False: list(rows("mc_ul")), True: list(rows("mc_ul", partial=True))}
assert ul[False] and ul[True], "the unlock run wrote no perfect or no one-break board"
ul_ext = 0
for part, ls in ul.items():
    assert len(ls) <= 100 or not part, f"--max_partials 100: {len(ls)} one-break rows"
    seen = {}
    for l in ls:
        c = board(l)
        assert len({p for p, _ in c.values()}) == len(c), "an unlock board places a piece twice"
        assert all(x in c for x in range(256) if block(x)), "an unlock board with a hole in its block"
        bs = breaks(c)
        if not part:
            assert not bs, "a perfect unlock board has a broken edge"
            continue
        stop = [b for b in bs if b[3] // 16 == STOP and block(b[0] * 16 + b[1]) and block(b[3])]
        assert len(stop) == 1 and 1 <= stop[0][3] % 16 <= W, f"unlock one-break row: stop-row breaks {stop}"
        rest = [b for b in bs if b not in stop]
        assert len(rest) <= 1 and all(not block(b[3]) for b in rest), f"unlock breaks {bs}"
        ul_ext += len(rest)
        below = frozenset(p for x, (p, _) in c.items() if block(x) and x < 16 * STOP)
        top = tuple(c[16 * STOP + k][0] for k in range(1, W + 1))
        for t in seen.get(below, []):
            assert sum(a != b for a, b in zip(t, top)) > 1, "two unlock one-break rows the dedup should merge"
        seen.setdefault(below, []).append(top)
um = re.search(r"^\[sum\] one-break stop rows: .*written after the partial dedup (\d+), (\d+) of them",
               log("mc_ul"), re.M)
assert um and int(um.group(1)) == len(ul[True]) and int(um.group(2)) == ul_ext, \
    f"the unlock one-break line {um and um.groups()} vs the file: {len(ul[True])} rows, {ul_ext} band breaks"
assert ul_ext, "no unlock one-break row used its band break: the check would prove nothing"
assert re.search(r"^\[sum\] max_partials 100: reached", log("mc_ul"), re.M), "--max_partials 100 not reached"
# --emit_hinges: nothing else changes, the files repeat at any thread count, and each
# hinge is its legal rows 0..r (plus the left column and top-right corner every board
# carries) with counts that add up. With K=0 and no near-dup filter every stop row is kept.
assert list(rows("mc_hg4")) == list(rows("mc_k0")), "--emit_hinges changed the written boards"
for f in ("beam_hinges_10.csv", "beam_hinges_10_best.csv"):
    assert open(f"{out}/mc_hg4/{f}").read() == open(f"{out}/mc_hg2/{f}").read(), f"{f}: 4 and 2 threads differ"
hg = [l for l in open(f"{out}/mc_hg4/beam_hinges_10_best.csv") if l[0] != "#"]
assert hg, "--emit_hinges wrote no hinge"
for l in hg:
    v = [x.strip() for x in l.split(",")]
    r, sets, stop, distinct, kept, cut = (int(v[k]) for k in (1, 2, 3, 4, 5, 7))
    lv = [int(x) for x in v[8].split("/")]
    assert len(lv) == STOP - r and sum(lv) == sets and lv[-1] == stop, f"hinge counts do not add up: {v[:9]}"
    assert distinct <= stop and kept == stop and cut == 0, f"hinge counts: {v[:9]}"
    c = board(l)
    assert matched_broken(c)[1] == 0, "a hinge board has a break"
    assert all(x in c for x in range(16 * (r + 1))), "a hinge board misses a cell of its rows"
    assert all(x < 16 * (r + 1) or x % 16 == 0 or x == 255 for x in c), "a hinge board holds a cell above its row"
assert max(int(l.split(",")[3]) for l in hg if int(l.split(",")[1]) == 7) <= found("mc_k0"), \
    "a root hinge has more stop rows than the configuration found"
assert re.search(r"^\[sum\] hinges: 2 configurations", log("mc_hg4"), re.M), "no [sum] hinges line"
print(f"ok: --cap_top closes every filled row-14 cell ({capped} cap cells over {len(kc)} boards); "
      f"K=2 writes exactly the K=0 boards filling 2 columns (found {found('mc_k0')} -> "
      f"{found('mc_k2')}); {nd.group(1)} near-dups dropped; random edges: {len(rb)} boards, "
      f"{c0} column-0 edges, exhausted colour {xm.group(1)}; score lines recount; "
      f"{len(pr)} one-break rows, {ext_b} with an extension break; unlock 3,9: {len(ul[False])} boards, "
      f"{len(ul[True])} one-break rows, {ul_ext} with a band break; {len(hg)} hinges, same at 2 and 4 threads")
EOF
}
# =============================================================================
# The shipped scripts. Everything above calls bin/* and the Python tools
# directly, which is how two scripts that could not complete a run at all came
# to ship. Every check below runs a real example or pipeline script at its
# smallest useful settings, with every output path redirected into tests/out.
# No script here caches the chain database to disk: the examples have no such
# option, and the pipeline runner is handed an empty DB_FILE.
# =============================================================================

# WHIRL_ROWS with a single entry is one lap, which is the whole reason lap() no
# longer talks to its caller through globals. It needs a board to whirl, so it
# is handed the rows-0..10 fixture the roundhouse checks build, and stage 0 is
# skipped -- the 6.4 GB beam is already covered by beamer_micro.
step_pipeline_whirl_lap() {
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (the closing stages would be skipped)"
        return 0
    fi
    rh_fixtures
    bash pipeline/run_pipeline_whirlpool.sh SEED=data/synth_seed.txt \
        INPUT="$OUT/rh_rows12.csv" RUN_DIR="$PWD/$OUT/whirl" THREADS=4 \
        WHIRL_ROWS=10 BAND_ROW=5 BT_LIMIT=20 BT_PICK=2 BT_TIME=15 POP=4 \
        FIN_WIDTH=2000 FIN_BOARDS=4 FIN_WALL=120 FIN_COLUMNS=2 \
        RH_WIDTH=3 RH_ROUNDS=1 RH_LINES=2 RH_WALL=60 \
        BT_RESTARTS=2000 BT_FINAL_TIME=15 TOP_N=4 > "$OUT/whirl.log" \
        || { tail -20 "$OUT/whirl.log"; fail "the whirlpool exited non-zero"; }
    grep -q "LAP 1/1" "$OUT/whirl.log" || fail "the run never reached lap 1"
    grep -q "WHIRLPOOL DONE" "$OUT/whirl.log" || fail "the lap never finished"
    echo "ok: one whirlpool lap ran end to end"
}

step_scripts_parse() {
    n=0
    for s in examples/*.sh pipeline/*.sh tests/*.sh; do
        bash -n "$s" || fail "$s does not parse"
        n=$((n + 1))
    done
    for s in pipeline/*.py; do
        python3 -m py_compile "$s" || fail "$s does not compile"
        n=$((n + 1))
    done
    echo "ok: $n scripts parse"
    # Parsing is not running. When --gumbel_tau0/--gumbel_tau1 were removed
    # from the beamer, two pipelines went on passing them and went on parsing
    # perfectly; the binary rejects an unknown flag at startup, so the failure
    # waited for whoever ran the pipeline next. This reads the accepted flags
    # out of the parsers themselves, so it cannot drift from the code.
    python3 tests/check_script_flags.py || fail "a script passes a flag its binary rejects"
}

# On the synthetic fixture, where the finalizer's chain database is 0.03 GB and
# builds in half a second -- the real seed would want ~6 GB here.
step_example_finalizer() {
    bash examples/02_finalizer_regrow.sh SEED=data/synth_seed.txt \
        BOARDS=data/synth_solution_480.csv OUT_DIR="$OUT/ex03" \
        FROM=10 STOP_ROW=12 REPEATS=1 BEAM_WIDTH=20000 N_LINES=1 \
        MAX_WALL=120 THREADS=4 > "$OUT/ex03.log" \
        || { tail -5 "$OUT/ex03.log"; fail "examples/02 exited non-zero"; }
    comp="$OUT/ex03/beam_completions_finalized_12.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/ex03.log"; fail "examples/02 emitted nothing"; }
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$comp")
    [ "$nf" = "514" ] || fail "examples/02 wrote $nf fields, want 514"
    echo "ok: examples/02 re-grew rows 11..12, canonical output"
}

step_example_roundhouse() {
    rh_fixtures
    bash examples/03_roundhouse_strip.sh SEED=data/synth_seed.txt \
        BOARDS="$OUT/rh_rows12.csv" OUT_DIR="$OUT/ex04" \
        ROUNDS=1 WIDTH=3 ROTATE=1 TIES=1 BREAKS=0 N_LINES=1 \
        MAX_WALL=120 THREADS=4 > "$OUT/ex04.log" \
        || { tail -5 "$OUT/ex04.log"; fail "examples/03 exited non-zero"; }
    comp="$OUT/ex04/strip.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/ex04.log"; fail "examples/03 emitted nothing"; }
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$comp")
    [ "$nf" = "514" ] || fail "examples/03 wrote $nf fields, want 514"
    echo "ok: examples/03 refilled one strip, canonical output"
}

# examples/06 runs the roundhouse with --passes twice, starting each way round.
# On the synthetic board pass 1 already closes the puzzle, so both chains report
# 480, and the ids carry the line and the pass that found each board.
step_example_bothways() {
    rh_fixtures
    bash examples/06_roundhouse_both_ways.sh SEED=data/synth_seed.txt \
        BOARDS="$OUT/rh_rows12.csv" OUT_DIR="$OUT/ex06" \
        ROUNDS=1 WIDTH=3 ROTATE=1 N_LINES=1 PASSES=2 TIME_LIMIT=120 \
        THREADS=4 > "$OUT/ex06.log" \
        || { tail -5 "$OUT/ex06.log"; fail "examples/06 exited non-zero"; }
    grep -q "a=480 *b=480" "$OUT/ex06.log" || \
        { tail -8 "$OUT/ex06.log"; fail "both chains should reach the known solution"; }
    comp="$OUT/ex06/a.csv"
    [ -s "$comp" ] || { tail -5 "$OUT/ex06.log"; fail "examples/06 emitted nothing"; }
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$comp")
    [ "$nf" = "514" ] || fail "examples/06 wrote $nf fields, want 514"
    id=$(awk -F, '!/^ *[#%]/{print $1; exit}' "$comp")
    case "$id" in board_0p[12]s[0-9]*) ;; *) fail "id lost its provenance: $id" ;; esac
    grep -q "\[board\] .*pass=2" "$OUT/ex06/a.log" || \
        { tail -5 "$OUT/ex06/a.log"; fail "the second pass reported nothing"; }
    echo "ok: examples/06 ran both chains to 480, id $id"
}

step_example_cpsat() {
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (pip install ortools)"
        return 0
    fi
    # examples/04a is the funnel: topper scout -> diverse promotion -> topper
    # polish -> one adaptive ender close, each pass fed by the previous one.
    # There is no ring stage any more; the ender picks its own neighbourhoods.
    bash examples/04a_CP-SAT_top_and_end.sh OUT_DIR="$OUT/ex04cp" \
        SIDE=T WORK_ROWS=3 N_LINES=1 THREADS=4 \
        SCOUT_TIME=10 SCOUT_STALL=5 POLISH_TIME=10 POLISH_STALL=5 \
        ENDER_PROFILE=overnight ENDER_BOARD_TIME=20 > "$OUT/ex04c.log" \
        || { tail -5 "$OUT/ex04c.log"; fail "examples/04a exited non-zero"; }
    for f in "$OUT/ex04cp/1_scout.csv" "$OUT/ex04cp/2_promoted.csv" \
             "$OUT/ex04cp/3_polished.csv" "$OUT/ex04cp/4_closed.csv"; do
        [ -s "$f" ] || fail "$(basename "$f") was not written"
        nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$f")
        [ "$nf" = "514" ] || fail "$(basename "$f") has $nf fields, want 514"
    done
    echo "ok: examples/04a chained scout, promote, polish and close"
}

step_example_backtracker() {
    bash examples/05_backtracker_dives.sh OUT="$OUT/ex07.csv" \
        MODE=stuck MAX_MISMATCH=60 RESTARTS=2000 N_LINES=1 THREADS=4 \
        TIME_LIMIT=15 > "$OUT/ex07.log" \
        || { tail -5 "$OUT/ex07.log"; fail "examples/05 exited non-zero"; }
    [ -s "$OUT/ex07.csv" ] || fail "examples/05 emitted nothing"
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$OUT/ex07.csv")
    [ "$nf" = "514" ] || fail "examples/05 wrote $nf fields, want 514"
    echo "ok: examples/05 dived and wrote a canonical board"
}

step_example_diver() {
    bash examples/10_diver_quickstart.sh OUT="$OUT/ex10.csv" END_DIVE=500 END_POLISH=50 \
        THREADS=4 > "$OUT/ex10.log" \
        || { tail -5 "$OUT/ex10.log"; fail "examples/10 exited non-zero"; }
    [ -s "$OUT/ex10.csv" ] || fail "examples/10 emitted nothing"
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$OUT/ex10.csv")
    [ "$nf" = "514" ] || fail "examples/10 wrote $nf fields, want 514"
    grep -q "placed=256" "$OUT/ex10.log" || fail "examples/10 did not finish the board"
    echo "ok: examples/10 finished the partial into a canonical 256-piece board"
}

# examples/12 on its default board, 3 s: under 15 empty cells, a best-of file.
step_example_reflow() {
    bash examples/12_reflow_quickstart.sh OUT="$OUT/ex12.csv" TIME_LIMIT=3 MAX_EMPTY=14 TOP=2 THREADS=2 \
        > "$OUT/ex12.log" || fail "examples/12 failed"
    [ "$(grep -vc '^[#%]' "$OUT/ex12_top.csv")" = 2 ] || fail "examples/12: --top 2 did not write 2 boards"
    grep "\[sum\] best" "$OUT/ex12.log"
}

step_example_diver_reopen() {
    head -n 7 data/best_463.csv > "$OUT/ex11_in.csv"     # its first seven boards
    bash examples/11_diver_reopen.sh BOARDS="$OUT/ex11_in.csv" OUT="$OUT/ex11.csv" \
        SECONDS_PER_BOARD=1 THREADS=4 \
        > "$OUT/ex11.log" || { tail -5 "$OUT/ex11.log"; fail "examples/11 exited non-zero"; }
    n=$(grep -c . "$OUT/ex11.csv")
    [ "$n" = 7 ] || fail "examples/11 wrote $n rows for the first 7 boards of data/best_463.csv"
    nf=$(awk -F, '{print NF; exit}' "$OUT/ex11.csv")
    [ "$nf" = "514" ] || fail "examples/11 wrote $nf fields, want 514"
    python3 tools/E555_rank.py "$OUT/ex11.csv" --seed_file data/seed_Edge5.txt --csv \
        > "$OUT/ex11_rank.csv"
    worse=$(awk -F, 'NR>1 && $4<463' "$OUT/ex11_rank.csv" | head -1)
    [ -z "$worse" ] || fail "examples/11 returned a board below 463: $worse"
    grep -q " -> " "$OUT/ex11.log" || fail "examples/11 printed no before -> after table"
    [ -s "$OUT/ex11.diver.log" ] || fail "examples/11 wrote no diver log"
    if bash examples/11_diver_reopen.sh OUT="$OUT/ex11_bad.csv" PRIOR=1 > "$OUT/ex11_bad.log" 2>&1; then
        fail "examples/11 accepted an unknown setting"
    fi
    grep -q "unknown setting PRIOR" "$OUT/ex11_bad.log" || fail "examples/11 did not name the unknown setting"
    echo "ok: examples/11 re-dived the seven 463s, one row each, none worse; unknown settings refused"
}

# Two passes: one that unsets the outer rows, one that fills them back in. That
# is one complete GROUP, so the group prune at the end of the plan runs -- the
# part of this script that decides which board survives.
step_pipeline_topper_sweep() {
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (pip install ortools)"
        return 0
    fi
    # PRESET=closeT is the two-pass plan: a deep pass that may spend breaks,
    # then a LOCKED=0 pass that closes the group and triggers the prune.
    bash pipeline/topper_sweep.sh INPUT=data/board_example_462.csv \
        PRESET=closeT OUT="$PWD/$OUT/sweep/topped.csv" OUT_DIR="$OUT/sweep" \
        WORKERS=4 MAX_TIME=10 STALL_TIME=5 NUM_ROWS=1 BEAM=1 > "$OUT/sweep.log" \
        || { tail -5 "$OUT/sweep.log"; fail "topper_sweep.sh exited non-zero"; }
    final="$OUT/sweep/topped.csv"
    [ -s "$final" ] || { tail -5 "$OUT/sweep.log"; fail "topper_sweep.sh produced no final board"; }
    nf=$(awk -F, '!/^ *[#%]/{print NF; exit}' "$final")
    [ "$nf" = "514" ] || fail "topper_sweep.sh wrote $nf fields, want 514"
    grep -q "\[prune\]" "$OUT/sweep.log" || fail "the group prune never ran"
    echo "ok: two passes, one group prune, canonical board out"
}

# Builds the real chain database twice -- once per invocation. ANNEAL=1 is the
# only check anywhere that drives the beamer from a Stage A rotations file
# rather than --random_edges.
# STOP_ROW 10, which is the example's own default -- the check used to override
# it down to 4 and got a 29 MB CSV on the real seed for it. Nothing has gone
# extinct that shallow, so the stop-row beam is emitted in full; by row 10 it has
# thinned. Neither assertion below needs a surviving board (the example reports
# "no board survived" and exits 0), so depth costs the check nothing.
step_example_beamer() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    bash examples/01_beamer_quickstart.sh OUT_DIR="$OUT/ex01" BEAM_WIDTH=2000 \
        STOP_ROW=10 N_BOTTOMS=1 N_COLUMNS=1 THREADS=4 DB_FILE="$GATE_DB" \
        > "$OUT/ex01.log" \
        || { tail -5 "$OUT/ex01.log"; fail "examples/01 exited non-zero"; }
    grep -q "run summary" "$OUT/ex01.log" || fail "examples/01 printed no run summary"
    bash examples/01_beamer_quickstart.sh ANNEAL=1 \
        ROTATIONS="$OUT/ex01_rotations.csv" BORDERS=2 THREADS=4 \
        OUT_DIR="$OUT/ex01a" BEAM_WIDTH=2000 STOP_ROW=10 N_BOTTOMS=2 \
        N_COLUMNS=1 DB_FILE="$GATE_DB" > "$OUT/ex01a.log" \
        || { tail -5 "$OUT/ex01a.log"; fail "examples/01 ANNEAL=1 exited non-zero"; }
    [ -s "$OUT/ex01_rotations.csv" ] || fail "examples/01 ANNEAL=1 wrote no rotations file"
    grep -q "run summary" "$OUT/ex01a.log" || fail "examples/01 ANNEAL=1 printed no run summary"
    echo "ok: examples/01 completed a run both ways"
}

# The only check that runs a whole pipeline. It matters because stages 5..7 are
# reachable no other way: the runner has no stage selector, so the CP-SAT and
# backtracker stages sit behind two chain-database builds. Until that selector
# exists, SKIP_BEAMER=1 leaves the second half of this script unexercised.
# Stop row 10, not 6. --incomplete_top emits a sibling partial for every pair of
# the three segments, and at a shallow row nothing has gone extinct yet, so the
# stop-row beam is reported in full and the siblings multiply it: measured on
# this fixture, row 6 wrote 807 042 boards and 1.5 GB, enough to push
# E555_rank.py to 13.9 GB RSS and get it OOM-killed mid-gate. The same run at
# row 10 writes 1 136 boards and 2.2 MB in the same 5 s, because by then the
# beam has thinned. Depth is what bounds this output, not width or --top_bottoms
# (capping that to 2 changed nothing), and row 10 is also where the pipeline
# really operates.
step_pipeline_full() {
    if [ "${SKIP_BEAMER:-0}" = "1" ]; then echo "SKIPPED (SKIP_BEAMER=1)"; return 0; fi
    gate_db
    if ! python3 -c "import ortools" 2>/dev/null; then
        echo "SKIPPED: OR-Tools not installed (stages 5 and 6 would be skipped)"
        return 0
    fi
    bash pipeline/run_pipeline.sh RUN_DIR="$PWD/$OUT/pipeline" THREADS=4 \
        BORDERS=annealed ROUNDS=2 STEPS=250000 \
        `# 250000 is the annealer's floor, and it is where feasibility stops`\
        `# being a coin flip: 2x2000 found a border on one run and none on`\
        `# the next, while 250000 succeeded on every restart. 2 of them, 15 s` \
        BEAM_WIDTH=2000 BEAM_STOP_ROW=10 BEAM_MAX_PARTIALS=2 \
        BEAM_MAX_WALL=300 BEAM_COLUMNS=2 FIN_WIDTH=2000 FIN_STOP_ROW=11 \
        FIN_FROM=5 FIN_MAX_PARTIALS=2 FIN_MAX_WALL=300 \
        RH_WIDTH=5 RH_LINES=2 RH_WALL=60 \
        DB_FILE="$GATE_DB" \
        `# stage 6 was 474 s of a 620 s run: the ender solves once per break,`\
        `# so --time_limit is per solve and not per board. A small model and a`\
        `# short budget still exercise both of its modes.` \
        TOP_N=2 CPSAT_TIME=3 CPSAT_STALL=2 ENDER_REACH=1 ENDER_CHANGES=4 \
        BT_MISMATCH=60 BT_RESTARTS=2000 BT_TIME=15 > "$OUT/pipeline.log" \
        || { tail -20 "$OUT/pipeline.log"; fail "run_pipeline.sh exited non-zero"; }
    for stage in "STAGE 1/7" "STAGE 2/7" "STAGE 3/7" "STAGE 4/7" \
                 "STAGE 5/7" "STAGE 6/7" "STAGE 7/7"; do
        grep -q "$stage" "$OUT/pipeline.log" || fail "the run never reached $stage"
    done
    echo "ok: all seven stages ran to completion"
}

# Every example defaults its output into the current directory, so one missing
# environment variable above litters the working tree on an otherwise green run.
# bin/ and logs/ are exempt: check 1 rebuilds bin/ from scratch, and both
# topper_sweep.sh and the pipeline runners mkdir logs/ for their Slurm headers,
# so on a fresh clone those two appear legitimately.
# The farm's own bookkeeping. Every tool it drives is covered elsewhere; what is
# only here is how boards move between the pools -- and a slip there is silent,
# because a farm that loses or re-searches boards still looks like it is working.
step_farm_pools() {
    python3 - <<'EOF' || fail "run_farm.py board handling is wrong"
import importlib.util, os, subprocess, sys, tempfile
spec = importlib.util.spec_from_file_location("rf", "pipeline/run_farm.py")
rf = importlib.util.module_from_spec(spec); spec.loader.exec_module(rf)

d = tempfile.mkdtemp()
pool = os.path.join(d, "pool.csv")

# Comments are not boards, and a round trip must not invent or drop rows.
open(pool, "w").write("# a comment\n\nb1,1\nb2,2\nb3,3\n% another\n")
assert rf.read(pool) == ["b1,1", "b2,2", "b3,3"], rf.read(pool)

# take() is the whole graduation mechanism: what it takes must leave.
assert rf.take(pool, 2) == ["b1,1", "b2,2"]
assert rf.read(pool) == ["b3,3"], rf.read(pool)
assert rf.take(pool, 9) == ["b3,3"]              # asking for more than exists
assert rf.read(pool) == []
assert rf.take(os.path.join(d, "nope.csv"), 3) == []      # missing file

# Writes are atomic: no .tmp may survive a completed write.
rf.write(pool, ["x,1"])
assert not os.path.exists(pool + ".tmp")

# A canonical row: id, score, pos[256], rot[256], 999 for unplaced.
def board(ident, cells, spin=None):
    pos = ["999"] * 256
    for piece, cell in enumerate(cells):
        pos[piece] = str(cell)
    rot = ["0"] * 256
    if spin is not None:
        rot[spin] = "1"
    return ",".join([ident, "0"] + pos + rot)

full12 = board("rndb0l0_1", range(208))          # rows 0..12 complete
row11 = board("rndb0l0_2", range(192))           # the beam's usual shape
assert rf.closed_to(full12, 12) and rf.closed_to(full12, 11)
assert not rf.closed_to(row11, 12) and rf.closed_to(row11, 11)
assert rf.placed(full12) == 208 and rf.placed(row11) == 192

# spread() picks for variety, because every row-11 board scores the same and
# ranking cannot choose between them. Round-robin across configs, one board
# per distinct rows 0..7 floor -- the whole of the first topper's problem.
same_floor = board("rndb0l0_3", range(192), spin=200)   # differs above row 7
boards = [row11, same_floor, board("rndb0l1_1", range(1, 193)),
          board("rndb0l2_1", range(2, 194)), board("rndb0l3_1", range(3, 195))]
picked = rf.spread(boards, 4)
assert len(picked) == 4, picked                  # the twin floor is skipped
assert len({rf.board_id(b).rsplit("_", 1)[0] for b in picked}) == 4
assert len({rf.floor(b) for b in picked}) == 4

# The roundhouse appends _<line><tag><n>, so a spiral's parent is the board
# whose id is the longest prefix of its own. One that came back with fewer
# pieces than its parent must never displace it: measured, parents at 208
# came back at 169 and took four of six slots in the next stage.
spirals = [board("rndb0l0_1_0d0", range(208), spin=3),   # held its ground
           board("rndb0l0_1_0d1", range(169)),           # 39 pieces short
           board("rndb0l0_9_0d0", range(208))]           # not ours: no parent
kept = [rf.board_id(x) for x in rf.kept_spirals(spirals, [full12, row11])]
assert kept == ["rndb0l0_1_0d0", "rndb0l0_9_0d0"], kept

# The ender pass has to write to the file the caller named. It did not once:
# the result went to a scratch file, "1 endered" was logged, and good.csv stayed
# empty -- the boards were searched and then dropped. The output path is the
# positional argument just before the first flag, so the stub reads it there and
# records which profile the pass asked for.
calls = []
rf.sh = lambda *cmd: (calls.append(cmd[cmd.index("--profile") + 1]),
                      rf.write(cmd[cmd.index("--profile") - 1], ["z,1"]))[0] is None or 0
for deep, want in ((False, [rf.ENDER_PROFILE]), (True, [rf.ELITE_PROFILE])):
    del calls[:]
    out = os.path.join(d, "ender_out_%s.csv" % deep)
    got = rf.ender(d, ["a,1"], out, deep)
    assert calls == want, (deep, calls)
    assert os.path.exists(out) and got, (deep, out)

# An unknown setting must stop the run, not be ignored for two days.
r = subprocess.run([sys.executable, "pipeline/run_farm.py", "NO_SUCH=1"],
                   capture_output=True, text=True)
assert r.returncode != 0 and "unknown setting" in r.stderr, r
print("ok: files round-trip, take() slices, spread() varies, spirals guarded")
EOF
}

step_no_stray_output() {
    ls -A | grep -vxE 'bin|logs' > "$OUT/root_after.txt"
    stray=$(comm -13 "$OUT/root_before.txt" "$OUT/root_after.txt" | tr '\n' ' ')
    [ -z "${stray// /}" ] || fail "new entries in the repository root: $stray"
    echo "ok: the repository root is unchanged"
}

# =============================================================================
# Driver
# =============================================================================
SEL=()
case "${1:-}" in
    -h|--help) usage; exit 0 ;;
    --list)    list_steps; exit 0 ;;
esac
TAGGED=0
if [ "$#" -eq 0 ]; then
    for ((i = 1; i <= TOTAL; i++)); do [ "$(step_field $i 2)" = core ] && SEL+=("$i"); done
else
    for tok in "$@"; do
        case "$tok" in
            --all)
                for ((i = 1; i <= TOTAL; i++)); do SEL+=("$i"); done ;;
            [0-9]*-[0-9]*)
                lo="${tok%%-*}"; hi="${tok##*-}"
                [ "$lo" -ge 1 ] && [ "$hi" -le "$TOTAL" ] && [ "$lo" -le "$hi" ] \
                    || { echo "!!! range out of 1..$TOTAL: $tok"; exit 2; }
                for ((i = lo; i <= hi; i++)); do SEL+=("$i"); done ;;
            [0-9]*)
                [ "$tok" -ge 1 ] && [ "$tok" -le "$TOTAL" ] \
                    || { echo "!!! no check $tok (1..$TOTAL)"; exit 2; }
                SEL+=("$tok") ;;
            *)
                idx=$(index_of "$tok")
                if [ -n "$idx" ]; then SEL+=("$idx")
                else
                    mapfile -t tagged < <(steps_tagged "$tok")
                    [ "${#tagged[@]}" -gt 0 ] || { echo "!!! no check or tag named '$tok'"; usage; exit 2; }
                    SEL+=("${tagged[@]}"); TAGGED=1
                fi ;;
        esac
    done
fi
# A tag run builds first and checks the repository root last, as every run of
# the core set does.
if [ "$TAGGED" = 1 ]; then SEL+=("$(index_of compile)" "$(index_of no_stray_output)"); fi

# Canonical order, no repeats, whatever order the arguments came in: several
# checks only make sense in sequence -- no_stray_output has to be last of all,
# and compile first.
mapfile -t SEL < <(printf '%s\n' "${SEL[@]}" | sort -n -u)

rm -rf "$OUT" && mkdir -p "$OUT"
ls -A | grep -vxE 'bin|logs' > "$OUT/root_before.txt"   # for no_stray_output

echo "=== E555 release gate ==="
if [ "${#SEL[@]}" -eq "$TOTAL" ]; then
    echo "[cfg] all $TOTAL checks; about 4 min, plus ~7 min for the seven"\
         "database checks unless SKIP_BEAMER=1 (and ~2 min to build the database once)"
else
    echo "[cfg] ${#SEL[@]} of $TOTAL checks selected: ${SEL[*]}"
fi
if ! has_step 1; then
    for b in beamer finalizer roundhouse backtracker diver; do
        [ -x "bin/E555_$b" ] || { echo "!!! bin/E555_$b is missing: run make, or include check 1"; exit 1; }
    done
    echo "[cfg] check 1 not selected, using the binaries already in bin/"
fi

PASS=0
TIMES=()
for idx in "${SEL[@]}"; do
    name="$(step_field "$idx" 1)"
    STEP="$(step_field "$idx" 4)"
    echo ""
    echo "=== [test $idx/$TOTAL] $name -- $STEP ==="
    t0=$SECONDS
    b0=$DB_BUILD_S
    # Called bare, on purpose. Putting this in an `if`, a `&&` or a `|| fail`
    # would disable `set -e` for everything inside the function body, so a
    # failing tool would stop aborting and only the body's last command would
    # decide the result -- a gate that is green because it stopped checking.
    # Every check signals failure with an explicit `fail`, or by dying under -e.
    "step_$name"
    TIMES+=("$(printf '%3d  %-22s %4ds' "$idx" "$name" $((SECONDS - t0 - (DB_BUILD_S - b0))))")
    PASS=$((PASS + 1))
done

echo ""
echo "=== run summary ==="
if [ "${#TIMES[@]}" -gt 0 ]; then
    for t in "${TIMES[@]}"; do echo "[sum] $t"; done
fi
if [ "$DB_BUILD_S" -gt 0 ]; then
    printf '[sum]      %-22s %4ds (once per run, not counted above; DB_FILE=path keeps it)\n' \
        "chain database build" "$DB_BUILD_S"
fi
if [ "$PASS" -eq "$TOTAL" ]; then
    echo "[sum] all $TOTAL checks passed in ${SECONDS}s"
elif [ "$#" -eq 0 ]; then
    echo "[sum] the $PASS core checks passed in ${SECONDS}s -- the release gate is --all"
else
    echo "[sum] $PASS of $TOTAL checks passed in ${SECONDS}s -- PARTIAL RUN, not a full gate"
fi
