# A small C program for the 68000 in the classic layout: startup in rmac, C with an m68k gcc, linked by rln.
# Test project of tools/jagimport.py (the import must read it, build it and find the float in physics.c).
CC      = m68k-elf-gcc
CFLAGS  = -m68000 -O2 -Wall -DSTEPS=$(STEPS)
STEPS  ?= 200
RMAC    = rmac
RLN     = rln
OBJS    = startup.o game.o world.o physics.o

.PHONY: all clean
all: cgame.cof

%.o: %.c game.h
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.s
	$(RMAC) -fb -4 $< -o $@

cgame.cof: $(OBJS)
	$(RLN) -a 4000 x x -rq -w -e -o $@ $(OBJS)

clean:
	rm -f *.o cgame.cof
