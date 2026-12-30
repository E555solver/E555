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
| `best_463.csv` | **38 full boards at 463/480.** Rows 1-7 come from the low-B Mahalanobis campaign, the rest from random-border beams, dived and re-opened with `E555_diver`. |
| `best_464.csv` | **136 full boards at 464/480.** Rows 1-3: random-border beams, two of them closed by `E555_ender.py`. Rows 4-8 (`cloud*`): a 24 h cloud campaign, finished with the distiller. Rows 9-136 (`exh_*`): beams that use up two inner colours, finished by the beamer's own dives. |
| `best_465.csv` | **16 full boards at 465/480.** Row 1: the first 463 with its top four rows re-dived. Rows 2-7 (`exh_*`): the same beams as the `exh_*` 464s. Rows 8-10 (`bc050_*`): a random-border beam. Rows 11-16 (`defaults*`, `j*`): the Slurm beamer loop, the `j222*` ones with `--exhaust_inner_color auto1`. |
| `best_466.csv` | **The record: a full board at 466/480** ([view it][view466]). From the Slurm beamer loop (`pipeline/slurm_beamer_array.sh`): the diver closed the holes of a 249-piece fill. It holds the centre clue, and its 14 breaks are all in rows 11-15. |
| `solid_249.csv` | **The record without breaks: 249 of the 256 pieces** ([view it][view249]). From the same border as the 466, which shares 248 cells with it; the 7 holes are in rows 11-14. |
| `solid_248.csv` | **250 boards with 248 pieces and no break**, most matched edges (field 2) first. All hold the centre clue, and no two share more than 16 cells. The `cb8*` ones come from `--center_block 8` beams, the rest from `--sideburns` beams, nearly all by the Slurm beamer loop. |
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

The two `view it` links open the board in the e2.bucas.name viewer; `python3
tools/E555_viewer.py FILE --url_bucas` makes one for any board, and
`python3 tools/E555_rank.py FILE` lists and sorts the boards of a file.

[view466]: https://e2.bucas.name/#puzzle=E555_466&board_w=16&board_h=16&board_edges=adcaadndadgdaejdaemeaeweaeveackeaeucafkeafkfaeifadseafvdadwfaacdcucanimugtiijrplmtiiwjrtvoqjkggnuhhrkgrhnirgiwuismswvqgmwtwqcactcjfampujiwqpplvritllrprtqjjpgtijhhstrpwhiqtpuoqkswmogtswwuhtcadufteauultqjiuvikjlsiirwosjpowikhpttgktksmtmjkqulmmruusokrhmwodadmejcalkwjiknkksvkiwhsqmgwoitlhhqispshsprpjvkplpivulkpkshlwoisdadocobawkhoniukvuhihwhugmtwtggmqppgsuuprlsukukligsukuoghmjuisrmdafsbveahnivujgnhpojhnpptmhngwrmpumwuuqusjmuktkjsimtoilijshirlpsfacleubaitjugkstosikpnsshhtnrghhmqngqigqmwvikjtwmjjjlrijhstrpphscafpbucajklusgjkiongskhotpqkhlspnhtlgsghvspstpwsjvtpilnvtjqlhtijfadtcpbalropjvrrngsvhulgqgquskwgtlgkgqwlptiqwpnttrjpngrrqqhgigjqdacgbqfaoosqrluosovllwooqtmwwlotghglwklhitrknnrtjjunrthjhwntjoowcafofwbastrwumvtvowmoluomivloqwignnqlvlnrmjvrmmmuommhmjonlwmorulfacrbidarkoivqrkwomquvsovrivwpvrnvkplklvjnskmqsnmrkqjomrwrqounjrcadndvcaoqhvrnlqmnpnspqnirlpvjhrknvjlgjnsnggsmvnkwnmmwpwqvlwjunvdaeuclbahmhllvwmpuovqvvulrnvhkqrvqtkjpgqgvppvhkvnoohpqmolgqqnvngeadvbeaahfaewfafobafvfabnfafqbafteabgbaepeabkbaeocabmbacqbabnbabdaab
[view249]: https://e2.bucas.name/#puzzle=E555_solid_249&board_w=16&board_h=16&board_edges=adcaadndadgdaejdaemeaeweaeveackeaeucafkeafkfaeifadseafvdadwfaacdcucanimugtiiaaaamtiiwjrtvoqjaaaauhhrkgrhaaaaiwuismswvqgmwtwqcactcjfampujiwqpaaaaitllrprtqjjpgtijhhstaaaagkttuoqkswmogtswwuhtcadufteauultqjiuvikjlsiirwosjpowikhpaaaatksmtmjkqulmmruusokrhmwodadmejcalkwjiknkksvkiwhsaaaaoitlhhqispshsprpjvkplpivulkpkshlwoisdadocobawkhoniukvuhihwhugmtwtggmqppgsuuprlsukukligsukuoghmjuisrmdafsbveahnivujgnhpojhnpptmhngwrmpumwuuqusjmuktkjsimtoilijshirlpsfacleubaitjugkstosikpnsshhtnrghhmqngqigqmwvikjtwmjjjlrijhstrpphscafpbucajklusgjkiongskhotpqkhlspnhtlgsghvspstpwsjvtpilnvtjqlhtijfadtcpbalropjvrrngsvhulgqgquskwgtlgkgqwlptiqwpnttrjpngrrqqhgigjqdacgbqfaoosqrluosovllwooqtmwwlotghglwklhitrknnrtjjunrthjhwntjoowcafofwbastrwumvtvowmoluomivloqwignnqlvlnrmjvrmmmuommhmjonlwmorulfacrbidarkoivqrkwomquvsovrivwpvrnvkplklvjnskmqsnmrkqjomrwrqounjrcadndvcaoqhvrnlqmnpnspqnirlpvjhrknvjlgjnsnggsmvnkwnmmwpwqvlwjunvdaeuclbahmhllvwmpuovqvvulrnvhkqrvqtkjpgqgvppvhkvnoohpqmolgqqnvngeadvbeaahfaewfafobafvfabnfafqbafteabgbaepeabkbaeocabmbacqbabnbabdaab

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
