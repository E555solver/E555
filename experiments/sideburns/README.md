# Sideburns boards: post-processing and a region bound

The boards of `pipeline/slurm_beamer_array.sh` (`--sideburns 3 --stop_row 10 --solid`) are
clean in rows 0-10 and in columns 0-2 and 13-15. Their breaks sit mostly in the open block,
rows 11-15 x columns 3-12.

## centre_bound.py

CP-SAT on a region of each board, the rest fixed (Python >= 3.9, `pip install ortools`). It
finds a better board, proves the board optimal for its body, or bounds every completion:
`ceiling = 480 - body breaks - lb`. Partial boards work too.

```bash
python3 experiments/sideburns/centre_bound.py boards.csv bounds.csv --time 60 --boards better.csv
```

| option | meaning |
|---|---|
| `--region box:R0-R1,C0-C1` | the region (default `box:11-15,3-12`, the open block) |
| `--region auto --halo D` | each board's broken and empty cells, plus D rings of neighbours |
| `--holes FILE` | a 16x16 0/1 mask, first line = row 0 |
| `--parts N` | a fast, weaker bound: N column strips, each solved alone |
| `--target T` | one question, "a board of T edges?": FOUND, BELOW (a proof) or OPEN |
| `--split` | with `--target`: one question per left/right share of the allowed breaks |
| `--time S`, `--workers N` | per question (default 60 s, 4 workers) |
| `--boards FILE` | where the better boards go |

Output rows: `id,score,body_breaks,cells,region_breaks,lb,status,ceiling,seconds`.

## Processing a run

From the E555 checkout, with `RUN` set to the run's `slurm_<job>` folder:

| step | time per board | output |
|---|---|---|
| 1. merge, de-duplicate, rank; split by score | -- | `all.csv`, `solid.csv`, `t465.csv`, `t464.csv` |
| 2. re-dive the 464+ (never worse) | 120 s (465), 30 s (464) | `t465_re.csv`, `t464_re.csv` |
| 3. reflow the 464+ for 248-piece boards | 5 s | `refl.csv` |
| 4. look for a 249 around every 248 | under 1 s | `p249.csv` (empty if none) |
| 5. look for a 466 | up to 10 min | `b466.csv`, `found466.csv` |

```bash
# 1
python3 tools/E555_rank.py $RUN/task*/best_dived.csv --unique --sort score,solid,clean \
    --out all.csv --quiet
python3 tools/E555_rank.py $RUN/task*/best_solid.csv --unique --sort solid,score,clean \
    --out solid.csv --quiet
awk -F, '$2+0 >= 465' all.csv > t465.csv
awk -F, '$2+0 == 464' all.csv > t464.csv
# 2 (then --unique again: siblings converge)
bash examples/11_diver_reopen.sh BOARDS=$PWD/t465.csv OUT=$PWD/t465_re.csv \
    SECONDS_PER_BOARD=120 THREADS=4
bash examples/11_diver_reopen.sh BOARDS=$PWD/t464.csv OUT=$PWD/t464_re.csv \
    SECONDS_PER_BOARD=30 THREADS=4
# 3
cat t465.csv t464.csv > t464plus.csv
bin/E555_reflow data/seed_Edge5.txt t464plus.csv refl.csv --clue_center --no_twins --ties 1 \
    --time_limit 5 --max_empty 8 --threads 4
# 4
cat solid.csv refl.csv > all248.csv
python3 src/C_tail/E555_topper.py data/seed_Edge5.txt all248.csv p249.csv \
    --solid --halo 1 --solid_min 249 --time_limit 20 --threads 4
# 5
python3 experiments/sideburns/centre_bound.py t465.csv b466.csv --target 466 \
    --time 600 --boards found466.csv
```

Spend the time on the 465s first, then the 464s, then the 248s (`--halo 2 --time_limit 600`).
For a big file, `split -d -n l/10 t464.csv shard_` and give each shard its own job.
