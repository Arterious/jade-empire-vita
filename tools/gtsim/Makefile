# gtsim: host test of the GL thread (see harness.c). Needs a 32-bit gcc
# (gcc-multilib): the queue keeps addresses in 32-bit words, as on the Vita.
# make, then ./run.sh path/to/gltrace.txt
LOADER = ../../loader
CFLAGS = -m32 -O1 -g -Wall -Wno-unused-function -DGT_HOST -Iinclude -I$(LOADER)
SRC = harness.c $(LOADER)/glthread.c $(LOADER)/gl_wrap.c $(LOADER)/d3dq.c
DEPS = $(SRC) $(LOADER)/glthread.h $(LOADER)/gl_ids.h $(LOADER)/d3dq.h

all: gtsim gtsim-small

gtsim: $(DEPS)
	$(CC) $(CFLAGS) -o $@ $(SRC) -lpthread

# the same with a 64 KB queue: it wraps all the time, and big calls run on the game thread
gtsim-small: $(DEPS)
	$(CC) $(CFLAGS) -DGT_RING_SIZE=0x10000u -o $@ $(SRC) -lpthread

clean:
	rm -f gtsim gtsim-small
