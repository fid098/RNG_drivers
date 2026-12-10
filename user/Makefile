# User-space tools for the edu drivers. Build inside the lab VM (needs zlib):
#   make            # edu-compress, edu-bench, edu-test
#   make check      # build + run the TAP test suite (root, inside the VM)
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -Werror \
           -I../kernel/include/uapi
LDLIBS  += -lz -lpthread

BINS := edu-compress edu-bench edu-test

all: $(BINS)

$(BINS): %: %.o libedu.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c libedu.h
	$(CC) $(CFLAGS) -c -o $@ $<

check: edu-test
	./edu-test

clean:
	rm -f $(BINS) *.o

.PHONY: all check clean
