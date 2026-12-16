# E555 LightGBM beamer -- an experiment, built apart from the repo's Makefile.
#
#   make [ARCH=generic|v2|v3|native] [OPT=-O2] [CC=clang]
#   make upstream          also build bin/E555_beamer_upstream (check.sh's reference)
#   make clean
#
# Flags mirror the repo root Makefile, so bin/E555_beamer_lightGBM is the same
# build as bin/E555_beamer but for the fork and its two companions. ARCH=native
# is the default there and here; ARCH=generic is what a container wants.
#
# The shared sources are COMPILED, not copied and not modified: the fork links
# the same src/B_beam/E555_database.c and src/C_tail/E555_dive.c translation
# units bin/E555_beamer links. lgbm_hooks.c is not compiled on its own: the fork
# #includes it (it needs the beamer's statics). lgbm_model.c is plain C99 with
# no E555 dependency.
#
# The reference: bin/E555_beamer_upstream is src/B_beam/E555_beamer.c as it
# was at BASE, the commit the fork was copied from, built against the CURRENT
# shared sources. check.sh runs both with the new flags off and compares the
# outputs byte for byte. When the fork is rebased onto a newer upstream beamer,
# BASE moves with it.

ifeq ($(origin CC),default)
CC := gcc
endif

ARCH ?= native
OPT  ?= -O3

ARCHFLAGS_native  := -march=native
ARCHFLAGS_v3      := -march=x86-64-v3 -mtune=native
ARCHFLAGS_v2      := -march=x86-64-v2 -mtune=native
ARCHFLAGS_generic :=

ifeq ($(filter $(ARCH),native v3 v2 generic),)
$(error unknown ARCH '$(ARCH)': use native, v3, v2, generic, or set ARCHFLAGS)
endif
ARCHFLAGS ?= $(ARCHFLAGS_$(ARCH))

B    := ../../src/B_beam
C    := ../../src/C_tail
BASE := 2b8f2ec

CFLAGS = -Wall -Wextra $(OPT) $(ARCHFLAGS) -fopenmp -I$(B)
LDLIBS = -lm

SHARED := $(B)/E555_database.c $(C)/E555_dive.c
SHARED_H := $(B)/E555_database.h $(B)/E555_beamer.h $(C)/E555_dive.h

.PHONY: all upstream clean FORCE
all: bin/E555_beamer_lightGBM
upstream: bin/E555_beamer_upstream

bin:
	mkdir -p bin

# Without this, `make ARCH=x` straight after `make` is a silent no-op.
STAMP := bin/.buildflags
$(STAMP): FORCE | bin
	@echo '$(CC) $(CFLAGS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS)' > $@
FORCE:

bin/E555_beamer_lightGBM: E555_beamer_lightGBM.c lgbm_hooks.c lgbm_hooks.h lgbm_model.c lgbm_model.h \
                          $(SHARED) $(SHARED_H) $(STAMP) | bin
	$(CC) $(CFLAGS) $(SHARED) lgbm_model.c E555_beamer_lightGBM.c -o $@ $(LDLIBS)

bin/upstream_$(BASE).c: | bin
	git show $(BASE):src/B_beam/E555_beamer.c > $@

bin/E555_beamer_upstream: bin/upstream_$(BASE).c $(SHARED) $(SHARED_H) $(STAMP) | bin
	$(CC) $(CFLAGS) $(SHARED) bin/upstream_$(BASE).c -o $@ $(LDLIBS)

clean:
	rm -rf bin
