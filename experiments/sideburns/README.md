# Sideburns elites: post-processing tests (2026-12-28)

`REPORT.md`: what the dives, the reflow and the other tools add to the boards of
`pipeline/slurm_beamer_array.sh` (`--sideburns 3 --stop_row 10 --solid` fills), which
configurations deserve more, and how to process a large run's elites.

`centre_bound.py` (Python >= 3.9, `pip install ortools`): CP-SAT on the open centre block
(rows 11-15, cols 3-12; `--region` for another) with the rest of the board fixed. It improves
the board, proves it optimal for its body, or bounds it (`ceiling = 480 - body breaks - lb`);
`--parts 2` gives a fast, weaker bound, and `--target T` asks for T edges only. It adapts
`../christmas_2026/ceiling.py` to this geometry.

```bash
python3 experiments/sideburns_elite/centre_bound.py boards.csv bounds.csv --time 60 --boards better.csv
python3 experiments/sideburns_elite/centre_bound.py boards.csv bounds.csv --parts 2 --time 20
```
