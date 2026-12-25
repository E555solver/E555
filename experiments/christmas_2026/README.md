# Christmas 2026: playing with 29,280 centre-block partials

The play report is `REPORT.md`. The inputs were the user's beamer partials
`beam_cb8s10b6w8k_Dec18.csv` and `beam_cb8s10b6w5k_Dec21.csv` (not in the repo); every
"Dec18/Dec21 line N" below and in the report is a line of those files.

Boards (canonical E555 CSV rows, any tool reads them):

- `best_465.csv`: 20 distinct complete boards with 465/480 edges, centre clue in place, from 6 partials.
- `solid_248.csv`: the 46 break-free boards with 248 of 256 pieces, one per partial that reaches 248 (the
  whole corpus was checked: no partial reaches 249), each the exact optimum of its holes.
- `frankenstein_455.csv`: the meet-in-the-middle board (two bottoms, one turned upside down), 455 edges.
- `partials_ranked.csv`: 1,924 partials worth a look (best known >= 462, a proven ceiling, or a 248),
  best first, with their proven ceilings, joint 466 verdicts and the 248 flag.

Tools (Python >= 3.9; `ceiling.py` and `solid_cpsat.py` need `pip install ortools`):

- `ceiling.py`: proven upper bound on the edges of any completion of a centre-block partial
  (`--grow D` frees the holes' halo too), and
  `--target T` joint proofs (or completions).
- `solid_cpsat.py`: exact maximum break-free fill of a region.
- `frame_closures.py`: exact count of perfect frame closures of a partial's open border cells.
- `mitm.py`: meet in the middle, disjoint bottoms paired into sandwich boards.
