# Christmas 2026: playing with 29,280 centre-block partials

Work in progress; the full report follows at the end of the session.

- `best_465.csv`: 20 distinct complete boards with 465/480 edges (centre clue in place), from 6 partials.
- `solid_248.csv`: break-free fills with 248 of 256 pieces (exact CP-SAT maximum of each partial's holes).
- `frankenstein_455.csv`: the meet-in-the-middle board, rows 0..3 of one partial under rows 0..3 of another turned 180 degrees.
- `ceiling.py`: proven upper bound on the edges of any completion of a centre-block partial, and `--target T` joint proofs (or completions).
- `solid_cpsat.py`: exact maximum break-free fill of a region (CP-SAT; needs ortools).
- `frame_closures.py`: exact count of perfect frame closures of a partial's open border cells (stdlib).
- `mitm.py`: meet in the middle, disjoint bottoms paired into sandwich boards (stdlib).
