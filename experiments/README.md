# Experiments

Ideas that were tried and measured, kept for reference. They are not part of the
toolchain: each folder builds with its own Makefile (`make ARCH=generic` inside
it), no check in `tests/run_tests.sh` covers them, and they may not keep up with
the current tools. Each folder's README.md has the details.

| folder | what it is | outcome |
|---|---|---|
| `datadriven/` | A fork of the Stage B beamer that learns where each piece tends to sit on an anchored board and adds that evidence to the beam's score. | Not merged into the beamer. One learned table (+0.24 nats a cell over chance) and the 282 row-11 boards found with it are in `example_run/`. |
| `soft/` | `E555_soft`: a board's free cells become (piece, spin) mixes, annealed with NLopt's L-BFGS until they settle into a real board. Needs NLopt. | On Stage B partials its boards come within 3.5 edges of the dives and are mostly different boards. Re-dived, they reach the dives' plateau but rarely pass it. |
| `sideburns_elite/` | Post-processing tests on the elites of `pipeline/slurm_beamer_array.sh`, and `centre_bound.py`, a CP-SAT bound on the open centre block (needs ortools). | The dives covered 58% of the fills (the script now gives them more time); a 247-piece fill is 13 times richer in 463s than a 246; reflowing dived boards beats reflowing 247 fills; no 466 or 249. |
