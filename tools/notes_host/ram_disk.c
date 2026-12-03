// RAM-backed FatFs disk for the Notes host tests (tools/notes_host).
//
// The firmware's own FatFs (ext/FatFs_SPI/ff15, with the project's ffconf.h
// and the vendored creation-date delta) is compiled for the host and pointed
// at this 16 MB disk, so notes_fs.h runs against the real filesystem code.

#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "diskio.h"

#define RD_SECTOR   512u
#define RD_SECTORS  (16u * 1024u * 1024u / RD_SECTOR)

static unsigned char *s_disk;

// What get_fattime() reports, so tests can control FAT creation dates.
DWORD g_host_fattime = ((DWORD)(2026 - 1980) << 25) | (11u << 21) | (29u << 16) | (19u << 11) | (52u << 5);

void ram_disk_reset(void) {
    free(s_disk);
    s_disk = (unsigned char *)calloc(RD_SECTORS, RD_SECTOR);
}

DSTATUS disk_initialize(BYTE pdrv) { return (pdrv == 0 && s_disk) ? 0 : STA_NOINIT; }
DSTATUS disk_status(BYTE pdrv) { return (pdrv == 0 && s_disk) ? 0 : STA_NOINIT; }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv || !s_disk || sector + count > RD_SECTORS) return RES_PARERR;
    memcpy(buff, s_disk + (size_t)sector * RD_SECTOR, (size_t)count * RD_SECTOR);
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv || !s_disk || sector + count > RD_SECTORS) return RES_PARERR;
    memcpy(s_disk + (size_t)sector * RD_SECTOR, buff, (size_t)count * RD_SECTOR);
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (pdrv || !s_disk) return RES_NOTRDY;
    switch (cmd) {
    case CTRL_SYNC:        return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)buff = RD_SECTORS; return RES_OK;
    case GET_SECTOR_SIZE:  *(WORD *)buff = RD_SECTOR;   return RES_OK;
    case GET_BLOCK_SIZE:   *(DWORD *)buff = 1;          return RES_OK;
    default:               return RES_PARERR;
    }
}

DWORD get_fattime(void) { return g_host_fattime; }
