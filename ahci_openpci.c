// SPDX-License-Identifier: GPL-2.0-only
/* This file is part of lide.device
 * Copyright (C) 2026 SpeedUP PPC 1200 project
 */
/**
 * Bus glue: AHCI controller on a PCI bus, found through openpci.library.
 *
 * The library has scanned the bus and assigned the addresses; this file only asks it for a device of the AHCI
 * class, switches memory access and bus mastering on and fills in the bus dependent part of the controller
 * struct. No bridge or configuration space address is known here.
 *
 * openpci.library has to be there when the driver starts: in a ROM it must be started before this driver, from
 * disk it is opened from LIBS:. It stays open as long as the driver lives.
 *
 * Two things the library cannot be asked for and that are decided here:
 *  - whether the bus hands the registers over as little endian numbers: read from the controller's version
 *    register, which is 0001xxxx by definition
 *  - which memory the controller reaches for DMA: on a bridge of the Phase5 G-REX kind (SpeedUP PPC 1200 in
 *    compatibility mode) only the memory of the card, 40000000-7FFFFFFF, at its own address; on other buses
 *    the driver assumes all memory - not tried on any
 */
#include <exec/types.h>
#include <proto/exec.h>
#include <stdbool.h>

#include <libraries/openpci.h>
#include <proto/openpci.h>

#include "debug.h"
#include "ahci.h"

#define OPENPCI_VERSION  2
#define PCI_CLASS_AHCI   0x010601UL
#define PCI_CMD          0x04
#define PCI_CMD_MEMORY   (1<<1)
#define AHCI_VS          0x10      // Version register: major in the upper word, 0001 for every AHCI 1.x
#define AHCI_BAR         5

#define CARD_MEM_START   0x40000000UL
#define CARD_MEM_END     0x80000000UL

static bool card_memory_only(APTR addr, ULONG len) {
    ULONG a = (ULONG)addr;
    return (a >= CARD_MEM_START && a < CARD_MEM_END && len <= (CARD_MEM_END - a));
}

static bool all_memory(APTR addr, ULONG len) {
    return true;
}

/**
 * ahci_bus_find
 *
 * Look for an AHCI controller and fill in the bus dependent part of the controller struct
 * @param hba Pointer to the controller struct
 * @returns true if a usable controller was found
 */
bool ahci_bus_find(struct ExecBase *SysBase, struct Library *ExpansionBase, struct AHCIController *hba) {
    struct Library *OpenPciBase = OpenLibrary("openpci.library",OPENPCI_VERSION);
    struct pci_dev *dev = NULL;

    if (OpenPciBase == NULL) {
        Info("AHCI: no openpci.library\n");
        return false;
    }

    while ((dev = pci_find_class(PCI_CLASS_AHCI,dev)) != NULL) {
        ULONG abar = dev->base_address[AHCI_BAR] & ~0xFUL;
        ULONG slot = PCI_SLOT(dev->devfn), func = PCI_FUNC(dev->devfn);
        (void)slot; (void)func;     // Only used by the messages, which a release build drops

        if (abar == 0 || abar == 0xFFFFFFF0UL) {
            Warn("AHCI: slot %ld function %ld has no address assigned\n",slot,func);
            continue;
        }

        pci_write_config_word(PCI_CMD,pci_read_config_word(PCI_CMD,dev) | PCI_CMD_MEMORY,dev);
        if (!pci_set_master(dev)) {
            Warn("AHCI: slot %ld function %ld cannot be a bus master\n",slot,func);
            continue;
        }

        ULONG vs = *(volatile ULONG *)(abar + AHCI_VS);
        if ((vs >> 16) == 0x0001) {
            hba->le = false;
        } else if ((((vs & 0xFF) << 8) | ((vs >> 8) & 0xFF)) == 0x0001) {
            hba->le = true;
        } else {
            Warn("AHCI: slot %ld function %ld: no AHCI version at %08lx (%08lx)\n",slot,func,abar,vs);
            continue;
        }

        hba->regs   = (volatile UBYTE *)abar;
        hba->dma_ok = (pci_bus() & (GrexA1200Bus | GrexA4000Bus)) ? card_memory_only : all_memory;
        Info("AHCI: controller in slot %ld function %ld at %08lx\n",slot,func,abar);
        return true;    // The library stays open: the device belongs to this driver now
    }

    Info("AHCI: no controller found\n");
    CloseLibrary(OpenPciBase);
    return false;
}
