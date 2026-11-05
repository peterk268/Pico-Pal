/* sd_card.h
Copyright 2021 Carl John Kugler III

Licensed under the Apache License, Version 2.0 (the License); you may not use 
this file except in compliance with the License. You may obtain a copy of the 
License at

   http://www.apache.org/licenses/LICENSE-2.0 
Unless required by applicable law or agreed to in writing, software distributed 
under the License is distributed on an AS IS BASIS, WITHOUT WARRANTIES OR 
CONDITIONS OF ANY KIND, either express or implied. See the License for the 
specific language governing permissions and limitations under the License.
*/

// Note: The model used here is one FatFS per SD card. 
// Multiple partitions on a card are not supported.

#ifndef _SD_CARD_H_
#define _SD_CARD_H_

#include <stdint.h>
//
#include "hardware/gpio.h"
#include "pico/mutex.h"
//
#include "ff.h"
//
#include "spi.h"

#ifdef __cplusplus
extern "C" {
#endif

// "Class" representing SD Cards
typedef struct {
    const char *pcName;
    spi_t *spi;
    // Slave select is here in sd_card_t because multiple SDs can share an SPI
    uint8_t ss_gpio;                   // Slave select for this SD card
    bool use_card_detect;
    uint card_detect_gpio;    // Card detect; ignored if !use_card_detect
    uint card_detected_true;  // Varies with card socket; ignored if !use_card_detect
    // Drive strength levels for GPIO outputs.
    // enum gpio_drive_strength { GPIO_DRIVE_STRENGTH_2MA = 0, GPIO_DRIVE_STRENGTH_4MA = 1, GPIO_DRIVE_STRENGTH_8MA = 2,
    // GPIO_DRIVE_STRENGTH_12MA = 3 }
    bool set_drive_strength;
    enum gpio_drive_strength ss_gpio_drive_strength;

    // Following fields are used to keep track of the state of the card:
    int m_Status;                                    // Card status
    uint64_t sectors;                                // Assigned dynamically
    int card_type;                                   // Assigned dynamically
    mutex_t mutex;
    FATFS fatfs;
    bool mounted;
    // LOCAL CHANGE RP2350-GBC: sticky "the SPI bus failed during this
    // transaction" flag. Set by sd_spi_write()/sd_spi_transfer() when
    // spi_transfer() returns false, cleared by sd_spi_acquire() at the top of
    // each transaction. Needed because a byte read off a dead bus has no safe
    // substitute value: 0xFF makes sd_wait_ready() declare the card READY, and
    // 0x00 makes sd_cmd() read a failed command as R1 success. The flag is the
    // out-of-band signal those two use instead of guessing from the byte.
    bool spi_bus_error;
} sd_card_t;

#define SD_BLOCK_DEVICE_ERROR_NONE 0
#define SD_BLOCK_DEVICE_ERROR_WOULD_BLOCK -5001 /*!< operation would block */
#define SD_BLOCK_DEVICE_ERROR_UNSUPPORTED -5002 /*!< unsupported operation */
#define SD_BLOCK_DEVICE_ERROR_PARAMETER -5003   /*!< invalid parameter */
#define SD_BLOCK_DEVICE_ERROR_NO_INIT -5004     /*!< uninitialized */
#define SD_BLOCK_DEVICE_ERROR_NO_DEVICE -5005   /*!< device is missing or not connected */
#define SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED -5006 /*!< write protected */
#define SD_BLOCK_DEVICE_ERROR_UNUSABLE -5007    /*!< unusable card */
#define SD_BLOCK_DEVICE_ERROR_NO_RESPONSE -5008 /*!< No response from device */
#define SD_BLOCK_DEVICE_ERROR_CRC -5009    /*!< CRC error */
#define SD_BLOCK_DEVICE_ERROR_ERASE -5010 /*!< Erase error: reset/sequence */
#define SD_BLOCK_DEVICE_ERROR_WRITE -5011 /*!< SPI Write error: !SPI_DATA_ACCEPTED */

///* Disk Status Bits (DSTATUS) */
// See diskio.h.
//enum {
//    STA_NOINIT = 0x01, /* Drive not initialized */
//    STA_NODISK = 0x02, /* No medium in the drive */
//    STA_PROTECT = 0x04 /* Write protected */
//};

bool sd_init_driver();
int sd_init(sd_card_t *pSD);
// LOCAL CHANGE RP2350-GBC: drop the cached "initialized" state so the next
// f_mount()/disk_initialize() redoes the full card bring-up. See sd_card.c.
void sd_mark_uninitialized(sd_card_t *pSD);
int sd_write_blocks(sd_card_t *pSD, const uint8_t *buffer,
                    uint64_t ulSectorNumber, uint32_t blockCnt);
int sd_read_blocks(sd_card_t *pSD, uint8_t *buffer, uint64_t ulSectorNumber,
                   uint32_t ulSectorCount);
// LOCAL CHANGE RP2350-GBC: open-ended multi-block transfers for USB MSC. The
// CMD18/CMD25 stays open between calls and continues when the next call starts
// at the LBA the last one ended on; anything else closes it first, and so does
// every ordinary sd_* transaction. Close explicitly on host sync/eject/idle.
// See sd_card.c.
int sd_stream_read(sd_card_t *pSD, uint8_t *buffer, uint64_t lba, uint32_t count);
int sd_stream_write(sd_card_t *pSD, const uint8_t *buffer, uint64_t lba,
                    uint32_t count);
int sd_stream_close(sd_card_t *pSD);
bool sd_stream_is_open(sd_card_t *pSD);
bool sd_card_detect(sd_card_t *pSD);
uint64_t sd_sectors(sd_card_t *pSD);
// Poll the card until it reports ready (done programming) or timeout_ms elapses.
// Returns true if ready was confirmed. Call before cutting power after a write.
bool sd_card_wait_idle(sd_card_t *pSD, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif
/* [] END OF FILE */
