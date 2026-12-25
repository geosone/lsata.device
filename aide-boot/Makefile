INCLUDE=/opt/amiga/m68k-amigaos/ndk-include
AS=vasmm68k_mot
ASFLAGS=-Fbin -m68000 -I$(INCLUDE) -quiet -align
OBJDIR=obj

.PHONY: all clean

# The bootblock loads whatever driver sits at block 2, so the same disk can be made for another variant:
# make DEVICE=lsata.device ADF=lsata-boot.adf LABEL=lsata
DEVICE ?= AIDE-lide.device
ADF ?= aide-boot.adf
LABEL ?= lide
XDFTOOL ?= xdftool

SRCS = bootblock.S
OBJS = $(SRCS:%.S=$(OBJDIR)/%.o)

all: ${OBJDIR}/bootblock.o $(ADF)

clean:
	-rm -rf $(OBJDIR)

$(OBJDIR)/%.o: %.S
	@mkdir -p $(OBJDIR)
	$(AS) $(ASFLAGS) -o $@ $<

$(ADF):	$(OBJDIR)/bootblock.o ../$(BUILDDIR)/$(DEVICE)
	rm -f $@
	$(XDFTOOL)	$@ create + format $(LABEL) + boot write obj/bootblock.o + write ../$(BUILDDIR)/$(DEVICE) $(DEVICE)
	./patchdisk.py --device ../$(BUILDDIR)/$(DEVICE) --adf $@
