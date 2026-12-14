# Assembler test project of tools/jagimport.py: rmac and rln with an include folder, a listing, a program for RAM
# (.cof) and one for the cartridge (.rom) made into a padded image with cat and truncate.
INC     = inc
ASFLAGS = -fb -4 -i$(INC)
RMAC    = rmac
RLN     = rln

.PHONY: all clean
all: demo.cof demo.j64

demo.o: demo.s $(INC)/hw.inc
	$(RMAC) $(ASFLAGS) -l demo.s -o $@

demo.cof: demo.o
	$(RLN) -a 4000 x x -rq -w -e -o $@ $<

demo.rom: demo.o
	$(RLN) -a 802000 x 4000 -rq -w -n -o $@ $<

demo.j64: demo.rom
	cat $(INC)/head.bin $< > $@
	truncate -s 64K $@

clean:
	rm -f demo.o demo.prn demo.cof demo.rom demo.j64
