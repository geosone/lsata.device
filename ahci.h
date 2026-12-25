// SPDX-License-Identifier: GPL-2.0-only
/* This file is part of lide.device
 * Copyright (C) 2026 SpeedUP PPC 1200 project
 */
#ifndef _AHCI_H
#define _AHCI_H

#include <exec/types.h>
#include <stdbool.h>

struct ExecBase;
struct Library;

#define AHCI_MAX_PORTS 32

// HBA registers
#define AHCI_CAP 0x00
#define AHCI_GHC 0x04
#define AHCI_IS  0x08
#define AHCI_PI  0x0C

#define AHCI_GHC_HR (1UL<<0)
#define AHCI_GHC_AE (1UL<<31)

// Port registers, relative to the port's register block
#define AHCI_PORT_BASE 0x100
#define AHCI_PORT_SIZE 0x80
#define AHCI_PxCLB  0x00
#define AHCI_PxCLBU 0x04
#define AHCI_PxFB   0x08
#define AHCI_PxFBU  0x0C
#define AHCI_PxIS   0x10
#define AHCI_PxIE   0x14
#define AHCI_PxCMD  0x18
#define AHCI_PxTFD  0x20
#define AHCI_PxSIG  0x24
#define AHCI_PxSSTS 0x28
#define AHCI_PxSCTL 0x2C
#define AHCI_PxSERR 0x30
#define AHCI_PxCI   0x38

#define AHCI_PxCMD_ST  (1UL<<0)
#define AHCI_PxCMD_FRE (1UL<<4)
#define AHCI_PxCMD_FR  (1UL<<14)
#define AHCI_PxCMD_CR  (1UL<<15)
#define AHCI_PxIS_TFES (1UL<<30)

#define AHCI_SIG_ATA   0x00000101UL
#define AHCI_SIG_ATAPI 0xEB140101UL

// Memory handed to the controller, per port
#define AHCI_CLB_SIZE    0x400   // Command list, 1K aligned
#define AHCI_FIS_SIZE    0x100   // Received FIS area, 256 byte aligned
#define AHCI_CTB_SIZE    0x100   // Command table: FIS, ATAPI command, one PRD entry
#define AHCI_PORT_MEM    (AHCI_CLB_SIZE + AHCI_FIS_SIZE + AHCI_CTB_SIZE)
#define AHCI_BOUNCE_SECTORS 64
#define AHCI_BOUNCE_SIZE (AHCI_BOUNCE_SECTORS * 512)

#define ATA_CMD_READ_DMA      0xC8
#define ATA_CMD_READ_DMA_EXT  0x25
#define ATA_CMD_WRITE_DMA     0xCA
#define ATA_CMD_WRITE_DMA_EXT 0x35

/**
 * One AHCI controller. Everything bus specific is filled in by the bus glue (ahci_bus_find):
 * where the registers are, their byte order as the CPU sees them, and which memory the controller can reach.
 */
struct AHCIController {
    volatile UBYTE *regs;                    // HBA register block (ABAR)
    bool  le;                                // Registers appear little endian to the CPU (no swap in the bus bridge)
    bool  (*dma_ok)(APTR addr, ULONG len);   // Can the controller reach this memory, bus address == CPU address?
    ULONG portMask;                          // Ports implemented
    UBYTE numPorts;
};

struct AHCIPort {
    struct AHCIController *hba;
    volatile UBYTE *regs;                    // This port's register block
    UBYTE  index;                            // n-th implemented port of the controller
    UBYTE  portNum;                          // Port number on the controller
    APTR   mem;                              // Allocation behind clb / fis / ctb
    UBYTE *clb;
    UBYTE *fis;
    UBYTE *ctb;
    UBYTE *bounce;                           // For buffers the controller cannot reach
};

bool ahci_bus_find(struct ExecBase *SysBase, struct Library *ExpansionBase, struct AHCIController *hba);
bool ahci_hba_init(struct AHCIController *hba);
UBYTE ahci_port_number(struct AHCIController *hba, UBYTE index);

struct IOTask;
void ahci_port_free(struct IOTask *itask);

#endif
