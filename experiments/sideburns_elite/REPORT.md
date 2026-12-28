# Post-processing the elites of `slurm_beamer_array.sh` (2026-12-28)

Input: one 5.5 h run of `pipeline/slurm_beamer_array.sh` on 4 threads (beamer defaults of
2026-12-28): 5 rounds, 84,741 fills with 246+ break-free pieces, 137 complete boards >= 463
(one 465) and 9 break-free boards with 248 pieces. Tests: about one hour on 4 threads. Times
below are from this machine; only their ratios matter.

**Geometry.** Rows 0-10 and the sideburn columns 0-2 and 13-15 are clean; nearly every break
lies in the 50-cell centre block (rows 11-15, cols 3-12) or on its rim, and so do the 8 empty
cells of the 248s.

## 1. The dives covered 58% of the fills

The dive step stopped on its wall time in every round: 48,868 of 84,741 fills dived. Fills are
written configuration by configuration, so the last configurations of each round were never
dived: 33 of 65 configurations dived in full, and all 137 elites come from them.

Dive settings on 1,616 fresh fills (3 configurations), each the same input:

| diver (always `--solid 500 --end_dive 2000`) | s/fill | >= 461 | >= 462 | >= 463 |
|---|---|---|---|---|
| `--end_polish 10000 --polish_top 32 --emit_score 461` (the run) | 0.126 | 195 | 37 | 3 |
| the same with `--polish_top 8` | 0.125 | **221** | **46** | 3 |
| `--end_polish 2000` | 0.027 | 81 | 16 | 1 |
| `--end_polish 2000 --emit_score 459` | 0.025 | 82 | 17 | 1 |
| `--emit_score 455` (every board polished) | -- | 194 | 38 | 3 |

- Polish is 98% of the dive time. Its rounds are shared by the walks, so 4 walks
  (`--polish_top 8`) cost the same as 16 and go further.
- `--emit_score` gates stage 2 (best >= S-4) and polish (>= S-6). Polishing everything (455)
  found nothing more, so 461 loses nothing.
- Per second of dive, a cheap polish finds twice as many 462s, but a fill costs the beam far
  more than its dive: per hour of the whole round, the full polish on every fill gives about
  twice as many (a beam hour yields about 20k fills either way).

**Changed in the script:** steps 2-3 get half the beam time (was a quarter), the dive 3/4 of it
(22.5 min per hour of beam, enough for the run's 20k fills at its 0.056 s/fill),
`--polish_top 8`, and the reflow also takes the boards step 2 kept (below). Expected: about
1.7 times the fills dived, plus the polish gain, for rounds 1.2 times longer.

## 2. The reflow

| reflow input (`--clue_center --ties 1`) | per board | reached 248 |
|---|---|---|
| 1,394 fills of 247 (the run's logs) | 1.7 s | 6 |
| 20 fresh fills of 247 | 2 s / 10 s / 10 s with twins | 0 / 0 / 0 |
| 64 fresh fills of 246 | 2 s | 0 (2 reach 247) |
| the 40 best dived boards (463-465) | 5 s | **1** |

More time and twins do not raise a 247 fill. The dived boards are better inputs: their
pieces have been moved around the block by the dives. The new 248 is a sibling of the 465
(`j0t0r2_rndb1l4_s247_s247_3f8_1`).

## 3. Other tools on the elites

- **The 8 boards at 464-465, 10 s each:** `--reopen auto`, `--reopen box:11-15,3-12` and
  `--local_search all` each raised one 464 to 465. In all three cases that 465 is the
  run's 465 cell for cell: siblings fall into the same optimum. The other boards did not move.
- **249:** `E555_topper.py --solid --halo 1 --solid_min 249` proves "none" for all nine 248s
  (32-36 open cells, under 0.5 s each). With `--halo 2` (58-67 cells) it is open after 18 s.
- **466, exactly** (`centre_bound.py`, this folder): on the 465, "the centre block with at most
  14 breaks?" is still open after 45 s on 4 workers. The strip bound (two 5x5 halves, each
  solved alone) proves a ceiling of 471 in 20-30 s: valid, too weak to filter.
- **The topper** on the 50-cell block stalls after 33 s without a change, with or without
  `--pull_to 15,7-8`. The block is too large for it in seconds; `--pull_to` needs smaller
  `--holes` (untested).

## 4. Which configurations deserve more

- **A 247-piece fill is 13 times richer:** 1.7% of the fills, 18% of the elites (25 of 137):
  about 31 elites per 1,000 dived 247 fills, against 2.3 per 1,000 246 fills.
- **Per configuration, elites follow the fill count** (rank correlation 0.62). Beyond it the
  configurations hardly differ: chi-square 44 on 32 degrees of freedom against a Poisson
  rate, and the left-column rank `l0`..`l4` changes nothing (2.3-3.3 per 1,000 fills). A
  configuration that writes many fills deserves its dives; no other early sign stood out.
- **Families are diverse:** elites of one configuration share 1-2 bottom rows (29 pairs share
  6), almost never a sideburn (8 of 385 pairs); elites of different bottoms share no row. The
  one super-family, `j0t0r2_rndb1l4`, gave the 465, the 464 that falls into it and the new 248.

## 5. Adapting the tools to these elites (ranked)

1. **Dive the 247 fills harder (script):** a second diver call on the 247+ fills only, e.g.
   `--end_dive 10000 --end_polish 20000 --polish_top 8`; at 13 times the yield they are
   worth 5 times the time.
2. **Keep the 247+ fills** (1.7% of the fills, about 150 KB a round gzipped) in the round
   folder, so the best inputs can be redived later.
3. **Rank/distiller:** a family key (`j<job>t<task>r<round>_rndb<b>l<l>`, the id up to the
   second `_`) to keep a few elites per family when many task files are merged.
4. **centre_bound.py:** the pool-sharing split of `christmas_2026/ceiling.py` (two halves
   sharing the 50 pieces, budgets split a + b = 14) for the 466 question; it settled
   tight splits there in seconds.
5. **Topper `--pull_to`:** herd the breaks to the top centre over a smaller box (rows 13-15),
   then `E555_diver --reopen box:12-15,5-10`: a compact damage blob is easier to re-dive.
6. **Reflow:** on complete boards, `--holes` defaulting to the centre block for this geometry.
7. **Ender:** low priority. On polished boards its windows never gained (PROJECT_E555.md 9.3).

## 6. Processing a large run's elites

From the E555 checkout, with `RUN` the run's `slurm_<job>` folder:

```bash
# 1. merge, drop exact repeats, best first
python3 tools/E555_rank.py $RUN/task*/best_dived.csv --unique --sort score,solid,clean --out all.csv --quiet
python3 tools/E555_rank.py $RUN/task*/best_solid.csv --unique --sort solid,score,clean --out solid.csv --quiet
# 2. split by score
awk -F, '$2+0 >= 465' all.csv > t465.csv; awk -F, '$2+0 == 464' all.csv > t464.csv
# 3. 464+: re-dive and walk, never worse (one board at a time, its own clock)
bash examples/11_diver_reopen.sh BOARDS=$PWD/t465.csv OUT=$PWD/t465_re.csv SECONDS_PER_BOARD=120 THREADS=4
bash examples/11_diver_reopen.sh BOARDS=$PWD/t464.csv OUT=$PWD/t464_re.csv SECONDS_PER_BOARD=30 THREADS=4
# 4. 248s from the elites, and the 249 proof for every 248
bin/E555_reflow data/seed_Edge5.txt t464.csv refl.csv --clue_center --no_twins --ties 1 --time_limit 5 --max_empty 8
python3 src/C_tail/E555_topper.py data/seed_Edge5.txt solid.csv p249.csv --solid --halo 1 --solid_min 249 --time_limit 20 --threads 4
# 5. the 466 question for the 465s, up to 10 minutes each
python3 experiments/sideburns_elite/centre_bound.py t465.csv b466.csv --target 466 --time 600 --boards found466.csv
```

- The 463s have already had their polish and walk in the run. More time on them is the least
  productive spend, so leave them for a later reflow or bound pass.
- Shard with `--start_row/--num_rows` (diver, topper, reflow), one Slurm array task per
  slice, 4 threads each.
- Expect siblings to converge: after step 3, run `--unique` again.
- A 466 or a 249 would come first from the 465s (step 5), then from `--halo 2` on the 248s
  with `--time_limit 600`.
