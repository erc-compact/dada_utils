# SPDX-License-Identifier: GPL-2.0-only
#
# Reader-parallel MPI rewrite of the MeerKAT data distribution.
# Requires an MPI compiler wrapper (OpenMPI), libconfig and libzstd.
# On OzSTAR/contra style clusters: module load gcc openmpi

MPICC ?= mpicc
C_STD := gnu17
INCLUDES := -I. -I./include
OPT ?= -O3 -g -march=native
override CFLAGS := $(OPT) -Wall -Wextra -std=$(C_STD) $(INCLUDES) -DXXH_INLINE_ALL
LIBS := -lconfig -lzstd -lm

PROG := distribute_new
OBJS := distribute_mpi.o config.o spead_io.o seekable_decompression.o zstdseek_decompress.o

.PHONY: all clean

all: $(PROG) toy_beamformer merge_filterbanks

$(PROG): $(OBJS)
	$(MPICC) $(CFLAGS) $^ $(LIBS) -o $@

# plain C, no MPI: DADA voltages (TAFTP) -> total-intensity filterbank
toy_beamformer: toy_beamformer.c
	$(CC) $(OPT) -Wall -Wextra -std=$(C_STD) $< -lm -o $@

# plain C, no MPI: per-bridge filterbanks -> one wide-band filterbank
merge_filterbanks: merge_filterbanks.c
	$(CC) $(OPT) -Wall -Wextra -std=$(C_STD) $< -lm -o $@

%.o: %.c include/distribute.h
	$(MPICC) $(CFLAGS) -c $< -o $@

clean:
	$(RM) $(OBJS) $(PROG) toy_beamformer merge_filterbanks
