/*
 * lgbm_hooks.h -- the few names the beamer fork needs BEFORE lgbm_hooks.c is
 * included (the backtracker and the stop-row emission come earlier in
 * E555_beamer_lightGBM.c than the hooks file does). Everything else lives in
 * lgbm_hooks.c. Included once, right after E555_beamer.h.
 */
#ifndef LGBM_HOOKS_H
#define LGBM_HOOKS_H

#include <sys/stat.h>

#include "lgbm_model.h"

/* Set while the teacher's exhaustive search runs (lg_teach). The backtracker's
   stop row then hands each board to the teacher instead of the output, and its
   node counter enforces --learn_nodes. Written only from serial code, between
   searches; read by every search thread. */
static bool     g_lg_teacher  = false;
static uint64_t g_lg_node_cap = 0;
/* --learn_dir: the stop row reports which boards it queued for the dives. */
static bool     g_lg_learn    = false;

static void lg_teacher_board(const RowChoice *rows, const BeamEntry *t, int row);
static void lg_emitted(uint32_t keep_pos);

#endif /* LGBM_HOOKS_H */
