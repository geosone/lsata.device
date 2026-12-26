// SPDX-License-Identifier: GPL-2.0-only
/* This file is part of lide.device
 * Copyright (C) 2026 SpeedUP PPC 1200 project
 */
/**
 * Bus glue: AHCI controller behind a Phase5 style PCI bridge (G-REX register layout), as the
 * SpeedUP PPC 1200 presents its PCIe devices in compatibility mode.
 *
 * Configuration space at 0xFFFC0000: one address bit of 13-17 selects the slot, bits 8-10 the function.
 * Bridge register at 0xFFFE0000: bit 1 set = memory window passed through without byte swap.
 * The BARs are left as the firmware assigned them. The controller reaches the card memory only.
 */
#include <exec/types.h>
#include <libraries/configvars.h>
#include <proto/exec.h>
#include <proto/expansion.h>
#include <stdbool.h>

#include "debug.h"
#include "ahci.h"

#define P5_MANUF_ID      0x2140
#define PCI_CONFIG_BASE  0xFFFC0000UL
#define PCI_BRIDGE_REG   0xFFFE0000UL
#define BRIDGE_PRESENT   (1UL<<25)
#define BRIDGE_NOSWAP    (1UL<<1)
#define BRIDGE_MBZ       0x7DFFFFDCUL  // Bits that read as zero on this bridge

#define PCI_ID           0x00
#define PCI_COMMAND      0x06
#define PCI_CLASS        0x08
#define PCI_HEADER       0x0D  // Registers are big endian numbers here: byte 2 of the longword at 0x0C
#define PCI_BAR5         0x24
#define PCI_CMD_MEMORY   (1<<1)
#define PCI_CMD_MASTER   (1<<2)
#define PCI_CLASS_AHCI   0x010601UL

#define CARD_MEM_START   0x40000000UL
#define CARD_MEM_END     0x80000000UL

static bool sup1200_dma_ok(APTR addr, ULONG len) {
    ULONG a = (ULONG)addr;
    return (a >= CARD_MEM_START && a < CARD_MEM_END && len <= (CARD_MEM_END - a));
}

/**
 * ahci_bus_find
 *
 * Look for an AHCI controller and fill in the bus dependent part of the controller struct
 * @param hba Pointer to the controller struct
 * @returns true if a usable controller was found
 */
bool ahci_bus_find(struct ExecBase *SysBase, struct Library *ExpansionBase, struct AHCIController *hba) {
    // Nothing decodes these addresses on a machine without such a card, so only touch them if one is there
    if (FindConfigDev(NULL,P5_MANUF_ID,-1) == NULL) {
        Info("AHCI: no accelerator with a PCI bridge found\n");
        return false;
    }

    ULONG bridge = *(volatile ULONG *)PCI_BRIDGE_REG;
    if (!(bridge & BRIDGE_PRESENT) || (bridge & BRIDGE_MBZ)) {
        Info("AHCI: no PCI bridge (%08lx)\n",bridge);
        return false;
    }

    for (UBYTE slot = 0; slot < 5; slot++) {
        for (UBYTE func = 0; func < 8; func++) {
            volatile UBYTE *cfg = (volatile UBYTE *)(PCI_CONFIG_BASE | (0x2000UL << slot) | ((ULONG)func << 8));

            if (*(volatile ULONG *)(cfg + PCI_ID) == 0xFFFFFFFFUL) {
                if (func == 0) break;
                continue;
            }

            if ((*(volatile ULONG *)(cfg + PCI_CLASS) >> 8) == PCI_CLASS_AHCI) {
                ULONG abar = *(volatile ULONG *)(cfg + PCI_BAR5) & ~0xFUL;

                if (abar == 0 || abar == 0xFFFFFFF0UL) {
                    Warn("AHCI: slot %ld function %ld has no address assigned\n",(ULONG)slot,(ULONG)func);
                    continue;
                }

                *(volatile UWORD *)(cfg + PCI_COMMAND) |= (PCI_CMD_MEMORY | PCI_CMD_MASTER);

                hba->regs   = (volatile UBYTE *)abar;
                hba->le     = (bridge & BRIDGE_NOSWAP) != 0;
                hba->dma_ok = sup1200_dma_ok;
                Info("AHCI: controller in slot %ld function %ld at %08lx\n",(ULONG)slot,(ULONG)func,abar);
                return true;
            }

            if (func == 0 && !(*(cfg + PCI_HEADER) & 0x80)) break; // Not a multi-function device
        }
    }
    Info("AHCI: no controller found\n");
    return false;
}
