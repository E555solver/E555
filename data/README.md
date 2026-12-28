# E555 data files

Files are grouped by role: **seeds** (piece sets), **boards** (canonical board
CSVs), **borders** (Stage A output), and **holes** (movable-cell masks).

| file | what it is |
|---|---|
| **seeds** | |
| `seed_Edge5.txt` | The canonical 256-piece seed: one line per piece, four edge colors `top right bottom left` (0 = frame gray, 1-5 = frame-interface colors, 6-22 = inner colors). Pieces 0-59 are the 4 corners + 56 edges. Everything real runs on this seed. |
| `synth_seed.txt` | A **synthetic, solvable-by-construction** piece set in the same format. Exists so the pipeline can be tested against a known answer. |
| **boards** | |
| `board_example_462.csv` | A real 462/480 board from a long Stage B + Stage C campaign -- the standard guinea pig for the tail tools and the viewer. |
| `best_463.csv` | **38 full boards at 463/480**, as a gallery. The first 7 come from the low-B Mahalanobis campaign; the other 31 from random-edge beams (`--exhaust_border_color`, centre clue at (7,7), `--backtrack_row 4..7 --stop_row 10 --backtrack_min_col 5`), dived and re-opened with `E555_diver`. Ids read `rnd<seed>_w<width>_bt<row>_<config>_<row>`. `python3 tools/E555_rank.py data/best_463.csv` sorts them by compactness. |
| `best_464.csv` | **136 full boards at 464/480**. Rows 1-3 come from the same random-edge runs: one dived straight from a row-10 partial, two 463s closed by `E555_ender.py` (its redive and its swap step; id suffix `_ender`). Rows 4-8 (ids `cloud20261028_*`) come from the 24 h cloud campaign `20261028-2026` (results branch `agent_runs`): row-11 partials from `--random_edges` beams with no end dives (seeds 218, 234, 236, 239) or from `E565_FixCorners23.csv.gz`, finished and probed by the distiller. None of them shares more than 10 cells with any board of `best_463.csv` or `best_464.csv`. Rows 9-136 (ids `exh_s10_bt6_c5_rndb<bottom>l<left>_464`, `_b` where two runs drew the same id) come straight out of the beamer: `--random_edges --exhaust_border_color` beams with two used-up inner colours (`--exhaust_inner_color 2`, the `--blackwood` marks c14 c22), the centre clue, `--stop_row 10 --backtrack_row 6 --backtrack_min_col 5`, width 60,000, finished by the beamer's own `--end_dive`/`--end_polish`; each keeps its bottom 10-11 rows and left 5-7 columns clean (breaks in the top-right block), and three carry a break on the frame. Siblings of one configuration aside (124 families; boards of different families share at most 54 cells), none shares more than 16 cells with an older board here or in `best_463.csv`. |
| `best_465.csv` | **11 boards at 465/480**, the best so far. Row 1: the first board of `best_463.csv` with rows 12-15 re-dived (`E555_ender.py` redive; `E555_diver --end_dive 50000 --end_polish 50000`). 28 cells differ from the 463, all in rows 12-15. Rows 2-7 (ids `exh_s10_bt6_c5_*_465`) come from the same used-up-colour beams as rows 9-136 of `best_464.csv`, dived by the beamer itself; all keep the bottom 10 rows clean. Rows 8-10 (`bc050_*`) come from another random-edge beam (stop row 11, backtrack row 5). Row 11 (`defaults20261228_rndb1l4_465`) comes from `pipeline/slurm_beamer_array.sh` with the beamer's 2026-12-28 defaults: a solid fill of a `--sideburns 3,6` board, dived by `E555_diver --end_dive 2000` and raised from 464 by its `--local_search all` walk; its breaks are all in rows 11-15, and it shares at most 9 cells with any board of `best_463.csv`, `best_464.csv` or this file. `python3 tools/E555_rank.py data/best_465.csv --sort breaks,span` puts the most compact first. |
| `solid_248.csv` | **38 partial boards with 248 pieces placed and no break**, the solid-piece record (248 of 256), each with the centre clue on its cell; field 2 is the matched-edge score (448-450), best first. They come from 29,280 `--center_block 8` partials of `--random_edges` beams (most with `--exhaust_border_color`; `--stop_row 10 --backtrack_row 6`, width 5,000 or 8,000; ids `cb8s10b6w<width>k_<run>_rndb<bottom>l<left>`), played with over Christmas 2026: one board per configuration, any two sharing at most 16 cells (near twins, 210+ shared cells, dropped with `E555_rank.py --sort score --max_agree 0.5`). 37 (`_s248`) are the most break-free pieces their partial holds with its 216 placed pieces kept, solved exactly with CP-SAT over the whole corpus: 46 partials reach 248, proved optimal, and none 249. One (`_reflow_s248`) comes from `E555_reflow --time_limit 10 --clue_center` on a dived 464 board: it moved two placed pieces of a partial that holds at most 247 with its own pieces kept. `python3 tools/E555_rank.py data/solid_248.csv` lists them. |
| `board_partial_row12.csv` | A genuine **Stage B beam output** on `seed_Edge5` (id `r0c669`, from the low-B Mahalanobis campaign): rows 0-12 filled, rows 13-15 still open, the bottom 12 rows already clean. The realistic input for the Stage C tools, which expect a partial. Field 2 here is the beamer's solution **index**, not the edge score (see the convention below). |
| `E565_lowB_baseline.csv` | 255 Stage B partials grown to row 12 (208 placed cells), some carrying clue pieces: the default corpus of `examples/08_distiller_quickstart.sh` and the distiller's gate check. |
| `E565_FixCorners23.csv.gz` | 64,324 Stage B partials grown to row 11 (192 placed cells; 30,565 unique): the corpus the distiller's screen was calibrated on. |
| `synth_solution_480.csv` | The known 480/480 solution of the synthetic set, as a canonical board row. Used by `tests/run_tests.sh` as the finalizer regression: the finalizer must rediscover it from a partial locked at row 10. |
| **borders** (Stage A output, feed to the beamer as its rotations CSV) | |
| `borders_annealed_fix12.csv` | A best-found Stage A annealer run with fixed corners (modes 1 and 2): border arrangements (`id, 256 spins`) with `#` comments carrying the per-side Euler-trail scores. The kind of file `bash examples/01_beamer_quickstart.sh ANNEAL=1` produces and the beamer reads. |
| **holes** (16x16 0/1 masks; `1` marks cells `--holes` may reopen; `#` comments allowed; first data line is row 0, the bottom) | |
| `holes_open_border_TBLR.csv` | Opens the whole border (Top, Bottom, Left, Right) and its adjacent ring. |
| `holes_open_border_TRL.csv` | Opens the Top, Right and Left borders plus adjacent corners. |
| `holes_open_border_TR.csv` | Opens the Top and Right borders plus adjacent corners. |
| `holes_open_TR3_frontier.csv` | Opens the top 3 rows, the right 3 columns and the box rows 10-15 x cols 8-15, for `E555_backtracker --order frontier`; the header gives the layers and the commands. |
| `holes_halo3.csv` | Opens rows 0-2 and 13-15 and columns 0-2 and 13-15: a ring three cells wide around the 10 x 10 core rows 3-12 x cols 3-12. Lifted from HALO=3 row-12 L-band boards (69 placed cells lifted, 100 kept, 156 searched), it lost to plain dives; `pipeline/run_halo.sh` no longer lifts it (pipeline/README.md, "Earlier settings"). Any `--holes` tool takes it. |
| `holes_halo2.csv` | Opens rows 0-1 and 14-15 and columns 0-1 and 14-15: a ring two cells wide around the 12 x 12 core rows 2-13 x cols 2-13. Lifted from HALO=2 row-12 L-band boards (50 placed cells lifted, 132 kept, 124 searched), it lost to plain dives on 371 of 405; no longer used by `pipeline/run_halo.sh`. |

## Board CSV convention (used across the whole toolkit)

```
config_id , score , pos[0..255] , rot[0..255]        (514 fields)
```

- `pos[p] = row*16 + col` of piece `p`; row 0 is the **bottom**, row 15 the
  top; `999` = unplaced.
- `rot[p]` is 0..3 counter-clockwise quarter-turns.
- `score` = matched internal edges (0..480). Stage B writes its solution
  index in this slot instead; every reader takes the last 512 fields as
  `pos`+`rot` and treats the leading fields as metadata, so both variants --
  and the older 515-field layout -- load everywhere.
- Lines starting with `#` (or `%`) are comments.

`python3 tools/E555_rank.py FILE --out OUT.csv --rescore` rewrites any legacy
file into this canonical form, recomputing the score from the seed.
