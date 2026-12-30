# Sideburns boards: post-processing tests and a region bound

`REPORT.md` (tests of 2026-12-28): what the dives, the reflow and the other tools add to the
boards of `pipeline/slurm_beamer_array.sh` (`--sideburns 3 --stop_row 10 --solid` fills),
which fills and configurations deserve more, and how to process a large run's boards.

`centre_bound.py` (Python >= 3.9, `pip install ortools`): CP-SAT on a region of each board
(default the open block, rows 11-15 x cols 3-12; `--region box:R0-R1,C0-C1`, `--region auto`
or `--holes FILE` for another), the rest fixed. It improves the board, proves it optimal for
its body, or bounds it (`ceiling = 480 - body breaks - lb`). `--parts 2` gives a fast, weaker
bound; `--target T` asks for T edges only, and `--split` asks it once per left/right split of
the allowed breaks. Partial boards work too. It generalises `../christmas_2026/ceiling.py`.

```bash
python3 experiments/sideburns/centre_bound.py boards.csv bounds.csv --time 60 --boards better.csv
python3 experiments/sideburns/centre_bound.py t465.csv b466.csv --target 466 --split --time 60
```
