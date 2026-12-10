# User-space tools for the edu drivers. Build inside the lab VM (needs zlib):
#   make            # edu-compress
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wshadow -Wformat=2 -Werror \
           -I../kernel/include/uapi
LDLIBS  += -lz -lpthread

BINS := edu-compress

all: $(BINS)

$(BINS): %: %.o libedu.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

%.o: %.c libedu.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(BINS) *.o

.PHONY: all clean
