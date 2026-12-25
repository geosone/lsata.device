// SPDX-License-Identifier: GPL-2.0-only
/* This file is part of lide.device
 * Copyright (C) 2026 SpeedUP PPC 1200 project
 */
/**
 * AHCI transport. Takes the place of ata.c in AHCI builds and offers the same interface (ata.h),
 * so the device layer does not know the difference.
 *
 * One I/O task per port, one unit per port (disk or ATAPI device), one command slot, polled. Data moves by DMA, straight
 * into the caller's buffer where the controller can reach it and through a bounce buffer otherwise.
 * Nothing here is specific to one controller chip or bus; that part lives in the bus glue (ahci_bus_find).
 */
#include <devices/scsidisk.h>
#include <devices/timer.h>
#include <devices/trackdisk.h>
#include <proto/exec.h>
#include <exec/errors.h>
#include <exec/execbase.h>
#include <exec/memory.h>
#include <stdbool.h>

#include "debug.h"
#include "device.h"
#include "ata.h"
#include "atapi.h"
#include "scsi.h"
#include "string.h"
#include "sleep.h"

#define AHCI_SPIN_COUNT   2000                // Polls before the task starts sleeping between polls
#define AHCI_POLL_US      1000
#define AHCI_CMD_WAIT     (10 * 1000)         // In AHCI_POLL_US steps
#define AHCI_LINK_WAIT    (1 * 1000)
#define AHCI_STOP_WAIT    (1 * 1000)
#define AHCI_RESET_COUNT  1000000             // Register reads while the HBA reset bit is set

static inline ULONG swap32(ULONG v) {
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}

static inline ULONG reg_read(struct AHCIController *hba, volatile UBYTE *base, UWORD offset) {
    ULONG v = *(volatile ULONG *)(base + offset);
    return (hba->le) ? swap32(v) : v;
}

static inline void reg_write(struct AHCIController *hba, volatile UBYTE *base, UWORD offset, ULONG v) {
    *(volatile ULONG *)(base + offset) = (hba->le) ? swap32(v) : v;
}

// Structures in memory are little endian whatever the register path does
static inline void put_le32(UBYTE *p, ULONG v) {
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static inline ULONG get_le32(UBYTE *p) {
    return p[0] | (p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

/**
 * dma_begin / dma_end
 *
 * Tell the system that a device is about to read or write this memory behind the CPU's back
 * @returns false if the memory is not one contiguous block
 */
static bool dma_begin(struct ExecBase *SysBase, APTR addr, ULONG len, bool fromRam) {
    if (SysBase->LibNode.lib_Version < 37) return true;
    ULONG l = len;
    APTR phys = CachePreDMA(addr,&l,(fromRam) ? DMA_ReadFromRAM : 0);
    return (phys == addr && l == len);
}

static void dma_end(struct ExecBase *SysBase, APTR addr, ULONG len, bool fromRam) {
    if (SysBase->LibNode.lib_Version < 37) return;
    ULONG l = len;
    CachePostDMA(addr,&l,(fromRam) ? DMA_ReadFromRAM : 0);
}

/**
 * ahci_port_number
 *
 * @returns the port number of the n-th implemented port
 */
UBYTE ahci_port_number(struct AHCIController *hba, UBYTE index) {
    for (UBYTE p = 0; p < AHCI_MAX_PORTS; p++) {
        if (hba->portMask & (1UL << p)) {
            if (index == 0) return p;
            index--;
        }
    }
    return 0;
}

/**
 * ahci_hba_init
 *
 * Reset the controller, switch it to AHCI mode and find out which ports it has.
 * Done once, before the port tasks start. Interrupts stay off.
 * @returns false if the controller does not answer as expected
 */
bool ahci_hba_init(struct AHCIController *hba) {
    reg_write(hba,hba->regs,AHCI_GHC,AHCI_GHC_AE | AHCI_GHC_HR);

    ULONG tries = AHCI_RESET_COUNT;
    while (reg_read(hba,hba->regs,AHCI_GHC) & AHCI_GHC_HR) {
        if (--tries == 0) {
            Warn("AHCI: HBA reset timeout\n");
            return false;
        }
    }

    reg_write(hba,hba->regs,AHCI_GHC,AHCI_GHC_AE);
    if (!(reg_read(hba,hba->regs,AHCI_GHC) & AHCI_GHC_AE)) return false;

    hba->portMask = reg_read(hba,hba->regs,AHCI_PI);
    hba->numPorts = 0;
    for (UBYTE p = 0; p < AHCI_MAX_PORTS; p++) {
        if (hba->portMask & (1UL << p)) hba->numPorts++;
    }

    Info("AHCI: CAP %08lx, ports %08lx\n",reg_read(hba,hba->regs,AHCI_CAP),hba->portMask);
    return (hba->numPorts > 0);
}

/**
 * port_wait
 *
 * Poll a port register until (value & mask) == value wanted
 * @returns false on timeout
 */
static bool port_wait(struct IDEUnit *unit, UWORD offset, ULONG mask, ULONG value, ULONG tries) {
    struct AHCIPort *port = &unit->itask->ahci;

    for (UWORD i = 0; i < AHCI_SPIN_COUNT; i++) {
        if ((reg_read(port->hba,port->regs,offset) & mask) == value) return true;
    }
    while (tries--) {
        sleep_us(unit->itask->tr,AHCI_POLL_US);
        if ((reg_read(port->hba,port->regs,offset) & mask) == value) return true;
    }
    return false;
}

/**
 * port_stop / port_start
 *
 * Stop and start command processing. Stopping and starting again is also how a port
 * recovers after a task file error.
 */
static bool port_stop(struct IDEUnit *unit) {
    struct AHCIPort *port = &unit->itask->ahci;
    ULONG cmd = reg_read(port->hba,port->regs,AHCI_PxCMD);

    reg_write(port->hba,port->regs,AHCI_PxCMD,cmd & ~AHCI_PxCMD_ST);
    return port_wait(unit,AHCI_PxCMD,AHCI_PxCMD_CR,0,AHCI_STOP_WAIT);
}

static void port_start(struct IDEUnit *unit) {
    struct AHCIPort *port = &unit->itask->ahci;
    ULONG cmd = reg_read(port->hba,port->regs,AHCI_PxCMD) & ~AHCI_PxCMD_ST;

    reg_write(port->hba,port->regs,AHCI_PxSERR,0xFFFFFFFFUL);
    reg_write(port->hba,port->regs,AHCI_PxIS,0xFFFFFFFFUL);
    reg_write(port->hba,port->regs,AHCI_PxCMD,cmd | AHCI_PxCMD_FRE);
    reg_write(port->hba,port->regs,AHCI_PxCMD,cmd | AHCI_PxCMD_FRE | AHCI_PxCMD_ST);
}

/**
 * port_reset
 *
 * Reset the link (COMRESET) and start the port again. This is what gets a device back
 * that stays busy: the port cannot be started while the device is busy.
 * @returns false if the device did not come back
 */
static bool port_reset(struct IDEUnit *unit) {
    struct AHCIPort *port = &unit->itask->ahci;

    port_stop(unit);
    reg_write(port->hba,port->regs,AHCI_PxSCTL,1);
    sleep_us(unit->itask->tr,2000); // At least 1 ms
    reg_write(port->hba,port->regs,AHCI_PxSCTL,0);

    if (!port_wait(unit,AHCI_PxSSTS,0x0F,0x03,AHCI_LINK_WAIT)) return false;
    if (!port_wait(unit,AHCI_PxTFD,ata_flag_busy | ata_flag_drq,0,ATA_BSY_WAIT_COUNT)) return false;

    port_start(unit);
    return (reg_read(port->hba,port->regs,AHCI_PxCMD) & AHCI_PxCMD_ST) != 0;
}

/**
 * command_wait
 *
 * Wait for the command in slot 0. It is over when its bit in PxCI is clear, or when the
 * device reported an error - the bit then stays set until the port is stopped.
 * @returns false on timeout
 */
static bool command_wait(struct IDEUnit *unit, ULONG tries) {
    struct AHCIPort *port = &unit->itask->ahci;

    for (UWORD i = 0; i < AHCI_SPIN_COUNT; i++) {
        if (!(reg_read(port->hba,port->regs,AHCI_PxCI) & 1)) return true;
        if (reg_read(port->hba,port->regs,AHCI_PxIS) & AHCI_PxIS_TFES) return true;
    }
    while (tries--) {
        sleep_us(unit->itask->tr,AHCI_POLL_US);
        if (!(reg_read(port->hba,port->regs,AHCI_PxCI) & 1)) return true;
        if (reg_read(port->hba,port->regs,AHCI_PxIS) & AHCI_PxIS_TFES) return true;
    }
    return false;
}

/**
 * fis_begin
 *
 * Start a command: clear the command table and fill in the register FIS
 * @returns the FIS for the caller to complete
 */
static UBYTE *fis_begin(struct AHCIPort *port, UBYTE command) {
    UBYTE *fis = port->ctb;

    memset(port->ctb,0,AHCI_CTB_SIZE);
    fis[0] = 0x27;  // Register FIS, host to device
    fis[1] = 0x80;  // Command register update
    fis[2] = command;
    return fis;
}

/**
 * ahci_run
 *
 * Run the command prepared in the command table in slot 0 and wait for it.
 * After a failure the port has been stopped and started again and port->taskFile holds
 * the task file as the device left it.
 *
 * @param unit Pointer to an IDEUnit struct
 * @param flags Command header flags besides the FIS length
 * @param data Buffer the controller transfers to / from, NULL for a command without data
 * @param len Bytes to transfer, even
 * @param wait Time to wait for the command, in AHCI_POLL_US steps
 * @param actual Receives the byte count the controller reports
 * @returns 0, IOERR_UNITBUSY (device busy / timeout), TDERR_NotSpecified (the device reported an error)
 *          or IOERR_BADLENGTH (more than the command table can describe; nothing was sent)
 */
static BYTE ahci_run(struct IDEUnit *unit, ULONG flags, APTR data, ULONG len, ULONG wait, ULONG *actual) {
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;
    UBYTE *prd = port->ctb + AHCI_CTB_PRDT;
    BYTE error = 0;

    *actual = 0;

    if (reg_read(port->hba,port->regs,AHCI_PxTFD) & (ata_flag_busy | ata_flag_drq)) {
        port->taskFile = reg_read(port->hba,port->regs,AHCI_PxTFD);
        return IOERR_UNITBUSY;
    }

    if (data) {
        // One entry describes up to 4 MiB
        UBYTE *p   = data;
        ULONG left = len;
        ULONG n    = 0;

        if (len > AHCI_XFER_MAX) return IOERR_BADLENGTH;

        while (left > 0) {
            ULONG part = (left > AHCI_PRD_MAX) ? AHCI_PRD_MAX : left;
            put_le32(prd,(ULONG)p);
            put_le32(prd + 12,part - 1);
            prd  += 16;
            p    += part;
            left -= part;
            n++;
        }
        flags |= n << AHCI_HDR_PRD_SHIFT;
    }

    put_le32(port->clb,AHCI_HDR_FIS_LEN | flags);
    put_le32(port->clb + 4,0);
    put_le32(port->clb + 8,(ULONG)port->ctb);
    put_le32(port->clb + 12,0);

    // The controller reads the command list and table and writes the byte count and the received FIS:
    // push our writes out to memory first, then bracket the command as a transfer into memory
    dma_begin(SysBase,port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE,true);
    dma_end(SysBase,port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE,true);
    dma_begin(SysBase,port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE,false);

    reg_write(port->hba,port->regs,AHCI_PxIS,0xFFFFFFFFUL);
    reg_write(port->hba,port->regs,AHCI_PxCI,1);

    bool done = command_wait(unit,wait);

    dma_end(SysBase,port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE,false);

    ULONG tfd = reg_read(port->hba,port->regs,AHCI_PxTFD);

    if (!done) {
        error = IOERR_UNITBUSY;
    } else if ((tfd & (ata_flag_error | ata_flag_df)) || (reg_read(port->hba,port->regs,AHCI_PxIS) & AHCI_PxIS_TFES)) {
        error = TDERR_NotSpecified;
    } else {
        *actual = get_le32(port->clb + 4);
    }

    if (error) {
        // The port processes nothing more until it was stopped and started again
        port->taskFile = tfd;
        if (done) {
            port_stop(unit);
            port_start(unit);
        } else {
            // No answer: the device may be stuck busy
            port_reset(unit);
        }
    }

    return error;
}

/**
 * ahci_command
 *
 * Run one ATA command
 *
 * @param unit Pointer to an IDEUnit struct
 * @param command ATA command
 * @param lba LBA address
 * @param count Sector count
 * @param data Buffer the controller transfers to / from, NULL for a command without data
 * @param len Bytes to transfer
 * @param write Data goes to the device
 * @returns error
 */
static BYTE ahci_command(struct IDEUnit *unit, UBYTE command, uint64_t lba, UWORD count, APTR data, ULONG len, bool write) {
    struct AHCIPort *port = &unit->itask->ahci;
    UBYTE *fis = fis_begin(port,command);
    ULONG actual;

    fis[4]  = lba;
    fis[5]  = lba >> 8;
    fis[6]  = lba >> 16;
    fis[7]  = 0x40;  // LBA mode
    if (command == ATA_CMD_READ_DMA || command == ATA_CMD_WRITE_DMA) {
        fis[7] |= (lba >> 24) & 0x0F;
    } else {
        fis[8]  = lba >> 24;
        fis[9]  = lba >> 32;
        fis[10] = lba >> 40;
    }
    fis[12] = count;
    fis[13] = count >> 8;

    BYTE error = ahci_run(unit,(write) ? AHCI_HDR_WRITE : 0,data,len,AHCI_CMD_WAIT,&actual);

    if (error) {
        Warn("AHCI: command %02lx failed (%ld), task file %04lx\n",(ULONG)command,(LONG)error,port->taskFile);
        memset(unit->last_error,0,sizeof(unit->last_error));
        unit->last_error[0] = port->taskFile >> 8;
        unit->last_error[4] = port->taskFile;
    } else if (data && actual != len) {
        Warn("AHCI: command %02lx short transfer\n",(ULONG)command);
        error = TDERR_NotSpecified;
    }

    return error;
}

/**
 * ata_identify
 *
 * Send an IDENTIFY command to the device and place the results in the buffer
 * @param unit Pointer to an IDEUnit struct
 * @param buffer Pointer to the destination buffer
 * @return false on error
*/
bool ata_identify(struct IDEUnit *unit, UWORD *buffer)
{
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;

    dma_begin(SysBase,port->bounce,512,false);
    BYTE error = ahci_command(unit,ATA_CMD_IDENTIFY,0,0,port->bounce,512,false);
    dma_end(SysBase,port->bounce,512,false);

    if (error) return false;

    if (buffer) {
        // The data is a list of little endian words
        for (int i=0; i<256; i++) {
            buffer[i] = port->bounce[i * 2] | (port->bounce[(i * 2) + 1] << 8);
        }
    }

    return true;
}

/**
 * port_init
 *
 * Give the port its memory and wait for a device
 * @returns false if there is no usable device on the port
 */
static bool port_init(struct IDEUnit *unit) {
    struct ExecBase *SysBase = unit->SysBase;
    struct IOTask *itask = unit->itask;
    struct AHCIPort *port = &itask->ahci;
    struct AHCIController *hba = port->hba;

    port->portNum = ahci_port_number(hba,port->index);
    port->regs    = hba->regs + AHCI_PORT_BASE + ((UWORD)port->portNum * AHCI_PORT_SIZE);

    if (port->mem == NULL) {
        // One block: slack for the 1K alignment, then command list, received FIS area, command table
        port->mem    = AllocMem(AHCI_PORT_MEM + AHCI_CLB_SIZE,MEMF_PUBLIC|MEMF_CLEAR);
        port->bounce = AllocMem(AHCI_BOUNCE_SIZE,MEMF_PUBLIC);
        if (port->mem == NULL || port->bounce == NULL) return false;

        if (!hba->dma_ok(port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE) || !hba->dma_ok(port->bounce,AHCI_BOUNCE_SIZE)) {
            Warn("AHCI: no memory the controller can reach\n");
            return false;
        }

        port->clb = (UBYTE *)(((ULONG)port->mem + AHCI_CLB_SIZE - 1) & ~(ULONG)(AHCI_CLB_SIZE - 1));
        port->fis = port->clb + AHCI_CLB_SIZE;
        port->ctb = port->fis + AHCI_FIS_SIZE;
    }

    // Keep what else is in the command register, and ask for power and spin-up where the controller has those
    ULONG cmd = (reg_read(hba,port->regs,AHCI_PxCMD) & ~(AHCI_PxCMD_ST | AHCI_PxCMD_FRE)) | AHCI_PxCMD_POD | AHCI_PxCMD_SUD;

    reg_write(hba,port->regs,AHCI_PxIE,0);
    reg_write(hba,port->regs,AHCI_PxCMD,cmd);
    if (!port_wait(unit,AHCI_PxCMD,AHCI_PxCMD_CR | AHCI_PxCMD_FR,0,AHCI_STOP_WAIT)) return false;

    reg_write(hba,port->regs,AHCI_PxCLB,(ULONG)port->clb);
    reg_write(hba,port->regs,AHCI_PxCLBU,0);
    reg_write(hba,port->regs,AHCI_PxFB,(ULONG)port->fis);
    reg_write(hba,port->regs,AHCI_PxFBU,0);

    // Take FISes first, so the device's first one (signature, status) is not lost
    reg_write(hba,port->regs,AHCI_PxSERR,0xFFFFFFFFUL);
    reg_write(hba,port->regs,AHCI_PxCMD,cmd | AHCI_PxCMD_FRE);

    // Device present and link up, then not busy
    if (!port_wait(unit,AHCI_PxSSTS,0x0F,0x03,AHCI_LINK_WAIT)) return false;
    if (!port_wait(unit,AHCI_PxTFD,ata_flag_busy | ata_flag_drq,0,ATA_BSY_WAIT_COUNT)) return false;

    port_start(unit);
    return (reg_read(hba,port->regs,AHCI_PxCMD) & AHCI_PxCMD_ST) != 0;
}

/**
 * ahci_port_free
 *
 * Stop the port and give its memory back
 */
void ahci_port_free(struct IOTask *itask) {
    struct ExecBase *SysBase = itask->SysBase;
    struct AHCIPort *port = &itask->ahci;

    if (port->regs) {
        // The controller must be done with the memory before it goes back
        reg_write(port->hba,port->regs,AHCI_PxCMD,reg_read(port->hba,port->regs,AHCI_PxCMD) & ~(AHCI_PxCMD_ST | AHCI_PxCMD_FRE));
        for (ULONG tries = AHCI_RESET_COUNT; tries > 0; tries--) {
            if (!(reg_read(port->hba,port->regs,AHCI_PxCMD) & (AHCI_PxCMD_CR | AHCI_PxCMD_FR))) break;
        }
    }
    if (port->mem) FreeMem(port->mem,AHCI_PORT_MEM + AHCI_CLB_SIZE);
    if (port->bounce) FreeMem(port->bounce,AHCI_BOUNCE_SIZE);
    port->mem    = NULL;
    port->bounce = NULL;
}

/**
 * ata_init_unit
 *
 * Initialize a unit, check if it is there and responding
 * @param unit Pointer to an IDEUnit struct
 * @param base Unused, the port is known from the task
 * @returns false on error
*/
bool ata_init_unit(struct IDEUnit *unit, void *base) {
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;
    UWORD *buf;

    unit->cylinders           = 0;
    unit->heads               = 0;
    unit->sectorsPerTrack     = 0;
    unit->blockSize           = 0;
    unit->flags.present       = false;
    unit->flags.mediumPresent = false;
    unit->flags.xferMultiple  = false;
    unit->multipleCount       = 1;

    unit->flags.atapi         = false;

    if (!port_init(unit)) return false;

    if ((buf = AllocMem(512,MEMF_ANY|MEMF_CLEAR)) == NULL) { // Allocate buffer for IDENTIFY result
        return false;
    }

    ULONG sig = reg_read(port->hba,port->regs,AHCI_PxSIG);

    if (sig == AHCI_SIG_ATAPI) {
        if (atapi_init_unit(unit,buf)) unit->flags.present = true;
    } else if (sig != AHCI_SIG_ATA) {
        // Port multipliers and enclosure devices are not handled
        Info("INIT: port %ld, unsupported device signature %08lx\n",(ULONG)port->portNum,sig);
    } else if (ata_identify(unit,buf) == true) {
        Info("INIT: ATA Drive found!\n");

        unit->flags.lba           = (buf[ata_identify_capabilities] & ata_capability_lba) != 0;
        unit->blockSize           = 512;
        unit->logicalSectors      = (uint64_t)buf[ata_identify_logical_sectors+1] << 16 | buf[ata_identify_logical_sectors];
        unit->blockShift          = 0;
        unit->flags.mediumPresent = true;

        if (buf[ata_identify_features] & ata_feature_lba48) {
            unit->flags.lba48 = true;
            unit->logicalSectors = 0;
            unit->logicalSectors |= ((uint64_t)buf[ata_identify_lba48_sectors])   << 0;
            unit->logicalSectors |= ((uint64_t)buf[ata_identify_lba48_sectors+1]) << 16;
            unit->logicalSectors |= ((uint64_t)buf[ata_identify_lba48_sectors+2]) << 32;
        }

        // Same made-up geometry as on IDE
        if (unit->logicalSectors >= 267382800) {
            unit->heads           = 64;
            unit->sectorsPerTrack = 256;
            unit->cylinders       = unit->logicalSectors >> 14;
        } else {
            unit->heads           = 16;
            unit->sectorsPerTrack = 64;
            unit->cylinders       = (ULONG)unit->logicalSectors >> 10;
        }

        if (unit->flags.lba && unit->logicalSectors > 0 && unit->cylinders > 0) {
            unit->flags.present = true;
            Info("INIT: LBAs %ld Blocksize: %ld\n",(ULONG)unit->logicalSectors,unit->blockSize);
        } else {
            Warn("INIT: Error! ls %ld cyl %ld\n", (ULONG)unit->logicalSectors, unit->cylinders);
        }
    }

    if (unit->flags.present) {
        while ((unit->blockSize >> unit->blockShift) > 1) {
            unit->blockShift++;
        }
    }

    FreeMem(buf,512);
    return unit->flags.present;
}

/**
 * ata_readwrite
 *
 * Read or write blocks by DMA
 *
 * @param buffer Source / destination buffer
 * @param lba LBA Address
 * @param count Number of blocks to transfer
 * @param actual Receives the completed byte count, including on error
 * @param unit Pointer to the unit structure
 * @param dir Direction (read/write)
 * @returns error
 */
BYTE ata_readwrite(void *buffer, uint64_t lba, ULONG count, ULONG *actual, struct IDEUnit *unit, enum xfer_dir dir) {
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;
    bool write = (dir == WRITE);
    UBYTE command;
    BYTE error = 0;

    *actual = 0;

    if (unit->flags.lba48) {
        command = (write) ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT;
    } else {
        command = (write) ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA;
    }

    while (count > 0) {
        ULONG sectors = (count > MAX_TRANSFER_SECTORS) ? MAX_TRANSFER_SECTORS : count;
        ULONG len     = sectors << 9;
        // The controller needs an even address in memory it can reach, in one piece
        bool direct   = !((ULONG)buffer & 1) && port->hba->dma_ok(buffer,len);
        APTR data     = buffer;

        if (direct && !dma_begin(SysBase,buffer,len,write)) {
            dma_end(SysBase,buffer,len,write);
            direct = false;
        }

        if (!direct) {
            if (sectors > AHCI_BOUNCE_SECTORS) {
                sectors = AHCI_BOUNCE_SECTORS;
                len     = sectors << 9;
            }
            data = port->bounce;
            if (write) CopyMem(buffer,data,len);
            dma_begin(SysBase,data,len,write);
        }

        // A count of 0 means 256 sectors for the 28 bit commands
        error = ahci_command(unit,command,lba,(unit->flags.lba48) ? sectors : (sectors & 0xFF),data,len,write);

        dma_end(SysBase,data,len,write);

        if (error) break;

        if (!direct && !write) CopyMem(data,buffer,len);

        *actual += len;
        buffer  += len;
        lba     += sectors;
        count   -= sectors;
    }

    return error;
}

/**
 * atapi_check_signature
 *
 * @returns true if the device on the port announced itself as ATAPI
 */
bool atapi_check_signature(struct IDEUnit *unit) {
    struct AHCIPort *port = &unit->itask->ahci;

    return (reg_read(port->hba,port->regs,AHCI_PxSIG) == AHCI_SIG_ATAPI);
}

/**
 * atapi_dev_reset
 *
 * Reset the link to the device, the nearest thing to the DEVICE RESET command of the task file version
 */
void atapi_dev_reset(struct IDEUnit *unit) {
    Info("ATAPI: Resetting port\n");
    port_reset(unit);
}

/**
 * atapi_identify
 *
 * Send an "IDENTIFY PACKET DEVICE" command and read the results into a buffer
 *
 * @param unit Pointer to an IDEUnit struct
 * @param buffer Pointer to the destination buffer
 * @returns True on success, false on failure
*/
bool atapi_identify(struct IDEUnit *unit, UWORD *buffer) {
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;
    ULONG actual;

    fis_begin(port,ATAPI_CMD_IDENTIFY);

    dma_begin(SysBase,port->bounce,512,false);
    BYTE error = ahci_run(unit,0,port->bounce,512,AHCI_CMD_WAIT,&actual);
    dma_end(SysBase,port->bounce,512,false);

    if (error || actual != 512) {
        if (error == TDERR_NotSpecified) {
            memset(unit->last_error,0,sizeof(unit->last_error));
            unit->last_error[0] = port->taskFile >> 8;
            unit->last_error[4] = port->taskFile;
        }
        return false;
    }

    // Word 49 bit 8: DMA supported. Word 62 bit 15: direction wanted with every DMA command
    port->packetDma    = (port->bounce[(49 * 2) + 1] & 0x01) != 0;
    port->packetDmaDir = (port->bounce[(62 * 2) + 1] & 0x80) != 0;

    if (buffer) {
        for (int i=0; i<256; i++) {
            buffer[i] = port->bounce[i * 2] | (port->bounce[(i * 2) + 1] << 8);
        }
    }

    return true;
}

/**
 * atapi_packet
 *
 * Send a SCSICmd to an ATAPI device
 *
 * @param cmd Pointer to a SCSICmd struct
 * @param unit Pointer to the IDEUnit
 * @returns error, sense key returned in SenseData
*/
BYTE atapi_packet(struct SCSICmd *cmd, struct IDEUnit *unit) {
    struct ExecBase *SysBase = unit->SysBase;
    struct AHCIPort *port = &unit->itask->ahci;
    bool  write  = !(cmd->scsi_Flags & SCSIF_READ);
    ULONG len    = cmd->scsi_Length;
    ULONG xlen   = (len + 1) & ~1UL;     // The controller moves whole words
    APTR  data   = NULL;
    APTR  temp   = NULL;
    bool  direct = false;
    ULONG wait;
    ULONG actual;
    BYTE  ret;

    if (len > 0 && cmd->scsi_Data == NULL) return IOERR_BADADDRESS;

    if (cmd->scsi_CmdLength > 12 || cmd->scsi_CmdLength < 6) return IOERR_BADADDRESS;

    // A packet command cannot be split up, and this is what the command table can describe
    if (xlen > AHCI_XFER_MAX) return IOERR_BADLENGTH;

    // Longer timeout for long running commands
    switch (cmd->scsi_Command[0]) {
        case SCSI_CMD_FORMAT_UNIT:
        case SCSI_CMD_BLANK:
            wait = ATAPI_BSY_WAIT_LONG_S * (1000000UL / AHCI_POLL_US);
            break;
        case SCSI_CMD_SYNC_CACHE_10:
        case SCSI_CMD_CLOSE_TRACK_SESS:
        case SCSI_CMD_SEND_OPC_INFO:
        case SCSI_CMD_REPAIR_TRACK:
            wait = ATAPI_BSY_WAIT_MEDIUM_S * (1000000UL / AHCI_POLL_US);
            break;
        default:
            wait = ATAPI_BSY_WAIT_SHORT_S * (1000000UL / AHCI_POLL_US);
            break;
    }

    cmd->scsi_Actual = 0;

    if (len > 0) {
        direct = !((ULONG)cmd->scsi_Data & 1) && !(len & 1) && port->hba->dma_ok(cmd->scsi_Data,len);
        data   = cmd->scsi_Data;

        if (direct && !dma_begin(SysBase,data,len,write)) {
            dma_end(SysBase,data,len,write);
            direct = false;
        }

        if (!direct) {
            if (xlen <= AHCI_BOUNCE_SIZE) {
                data = port->bounce;
            } else {
                // A packet command cannot be split up, so this one needs a buffer of its own
                if ((temp = AllocMem(xlen,MEMF_PUBLIC)) == NULL) return TDERR_NoMem;
                if (!port->hba->dma_ok(temp,xlen)) {
                    FreeMem(temp,xlen);
                    return TDERR_NoMem;
                }
                data = temp;
            }
            if (write) CopyMem(cmd->scsi_Data,data,len);
            dma_begin(SysBase,data,xlen,write);
        }
    }

    UBYTE *fis = fis_begin(port,ATAPI_CMD_PACKET);
    if (len > 0 && port->packetDma) {
        fis[3] = ATAPI_FEATURE_DMA;
        if (port->packetDmaDir && !write) fis[3] |= ATAPI_FEATURE_DMADIR;
    }
    // Byte count limit, used by a device that moves the data by PIO
    fis[5] = (len > 65534) ? 0xFE : len;
    fis[6] = (len > 65534) ? 0xFF : len >> 8;

    // The device always takes 12 command bytes, shorter commands are padded with zeros
    CopyMem(cmd->scsi_Command,port->ctb + AHCI_CTB_ACMD,cmd->scsi_CmdLength);

    ret = ahci_run(unit,AHCI_HDR_ATAPI | ((write && len > 0) ? AHCI_HDR_WRITE : 0),data,xlen,wait,&actual);

    // Everything the transfer holds is released before the sense data is fetched: that runs through here again
    if (len > 0) {
        dma_end(SysBase,data,(direct) ? len : xlen,write);
        if (!direct && !write && ret == 0) CopyMem(data,cmd->scsi_Data,(actual < len) ? actual : len);
        if (temp) FreeMem(temp,xlen);

        if (!write && SysBase->LibNode.lib_Version > 36) {
            CacheClearE(cmd->scsi_Data,len,CACRF_ClearI);
        }
    }

    cmd->scsi_CmdActual = cmd->scsi_CmdLength;

    if (ret == 0) {
        // A device returning less than asked for is no error
        cmd->scsi_Actual = (actual < len) ? actual : len;
        cmd->scsi_Status = 0;
    } else if (ret == TDERR_NotSpecified) {
        UBYTE error    = port->taskFile >> 8;
        UBYTE senseKey = error >> 4;

        unit->last_error[0] = error;
        unit->last_error[1] = port->taskFile;
        unit->last_error[2] = port->fis[AHCI_RFIS_D2H + 12]; // Interrupt reason
        unit->last_error[3] = senseKey;
        Warn("ATAPI ERROR!\n");
        Warn("Sense Key: %02lx\n",(ULONG)senseKey);
        Warn("Error: %02lx\n",(ULONG)error);
        cmd->scsi_Status = 2;
        if (cmd->scsi_Flags & SCSIF_AUTOSENSE) {
            atapi_autosense(cmd,unit);
        }
        ret = HFERR_BadStatus;
    } else {
        // Busy or no answer in time
        Warn("ATAPI: command %02lx timeout\n",(ULONG)cmd->scsi_Command[0]);
        if (port->taskFile & ata_flag_error) {
            cmd->scsi_Status = 2;
            if (cmd->scsi_Flags & SCSIF_AUTOSENSE) fake_scsi_sense(cmd,0,0,ret);
        }
    }

    return ret;
}

/**
 * The remaining entry points of ata.h have no meaning on AHCI
 */
bool ata_select(struct IDEUnit *unit, UBYTE select, bool wait) {
    return false;
}

void ata_set_xfer(struct IDEUnit *unit, enum xfer method) {
}

BYTE ata_set_multiple(struct IDEUnit *unit, BYTE multiple) {
    return IOERR_NOCMD;
}

BYTE ata_set_pio(struct IDEUnit *unit, UBYTE pio) {
    return IOERR_NOCMD;
}

// ATA pass-through is not implemented on AHCI yet
BYTE scsi_ata_passthrough(struct IDEUnit *unit, struct SCSICmd *cmd) {
    return IOERR_NOCMD;
}

void ata_sense_desc(struct IDEUnit *unit, struct SCSI_ATA_DESC_RETURN *s, bool ck_cond) {
    memset(s, 0, sizeof(struct SCSI_ATA_DESC_RETURN));
    if (ck_cond) {
        s->senseKey = 0x01; // Recovered error
        s->ascq     = 0x1D; // ATA pass-through information available
    }
    s->responseCode     = 0x72;
    s->additional       = 0x0E;
    s->descriptorCode   = 0x09; // ATA Status return
    s->descriptorLength = 0x0C;
    s->error            = unit->last_error[0];
    s->status           = unit->last_error[4];
}
