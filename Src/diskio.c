/*-----------------------------------------------------------------------*/
/* MMC/SDC (in SPI mode) control module  (C)ChaN, 2007                   */
/*-----------------------------------------------------------------------*/
/* Only rcvr_spi(), xmit_spi(), disk_timerproc() and some macros         */
/* are platform dependent.                                               */
/*-----------------------------------------------------------------------*/

/*
 * This file was modified from a sample available from the FatFs
 * web site. It was modified to work with a STM32F103 (Bluepill) board.
 * For FatFs R0.13c
 */

#include "driver.h"

#if SDCARD_ENABLE

#include <stdint.h>
#include <stdbool.h>

#include "main.h"
#include "ff.h"

#if !SDCARD_SDIO

#include "diskio.h"
#include "sd_stats.h"

#include "grbl/state_machine.h"

#ifndef SDCARD_USE_DMA
#define SDCARD_USE_DMA 1
#endif

/* Definitions for MMC/SDC command */
#define CMD0    (0x40+0)    /* GO_IDLE_STATE */
#define CMD1    (0x40+1)    /* SEND_OP_COND */
#define CMD8    (0x40+8)    /* SEND_IF_COND */
#define CMD9    (0x40+9)    /* SEND_CSD */
#define CMD10    (0x40+10)    /* SEND_CID */
#define CMD12    (0x40+12)    /* STOP_TRANSMISSION */
#define CMD16    (0x40+16)    /* SET_BLOCKLEN */
#define CMD17    (0x40+17)    /* READ_SINGLE_BLOCK */
#define CMD18    (0x40+18)    /* READ_MULTIPLE_BLOCK */
#define CMD23    (0x40+23)    /* SET_BLOCK_COUNT */
#define CMD24    (0x40+24)    /* WRITE_BLOCK */
#define CMD25    (0x40+25)    /* WRITE_MULTIPLE_BLOCK */
#define CMD41    (0x40+41)    /* SEND_OP_COND (ACMD) */
#define CMD55    (0x40+55)    /* APP_CMD */
#define CMD58    (0x40+58)    /* READ_OCR */
#define CMD59    (0x40+59)    /* CRC_ON_OFF */

#define BOOL bool
#define TRUE true
#define FALSE false

#ifndef FATFS_SPI_PRESCALER
#define FATFS_SPI_PRESCALER SPI_BAUDRATEPRESCALER_16
#endif

/* Used when the card does not check transfers, and the slowest step after errors */
#define SAFE_SPI_PRESCALER SPI_BAUDRATEPRESCALER_16

#define TRANSFER_ATTEMPTS 4

static spi_slave_t dev = {
    .cs_pin = SD_CS_PIN,
    .cs_port = SD_CS_PORT,
    .f_clock = SPI_BAUDRATEPRESCALER_256
};

/* asserts the CS pin to the card */
static inline
void SELECT (void)
{
    spi_select(&dev);
}

/* de-asserts the CS pin to the card */
static inline
void DESELECT (void)
{
    spi_deselect(&dev);
}

/*--------------------------------------------------------------------------

   Module Private Functions

---------------------------------------------------------------------------*/

static volatile
DSTATUS Stat = STA_NOINIT;    /* Disk status */

static
BYTE CardType;            /* b0:MMC, b1:SDC, b2:Block addressing */

static
BYTE PowerFlag = 0;     /* indicates if "power" is on */

static
BOOL CrcOn = FALSE;     /* the card checks what it receives, and we check what it sends */

static
BOOL TimedOut;          /* the last transfer failed because the card did not answer: do not repeat it */

sd_stats_t sd_stats = {0};

/*-----------------------------------------------------------------------*/
/* Time. The SysTick interrupt is masked while the card is selected (see */
/* spi_bus_lock()), so the millisecond count stands still: use the cycle */
/* counter. It wraps after 23 seconds.                                   */
/*-----------------------------------------------------------------------*/

#define cycles() (DWT->CYCCNT)

static inline
BOOL expired (uint32_t start, uint32_t ms)
{
    return cycles() - start >= ms * (SystemCoreClock / 1000);
}

static
void note_wait (uint32_t start, uint32_t *longest_us)
{
    uint32_t us = (cycles() - start) / (SystemCoreClock / 1000000);

    if (us > *longest_us) *longest_us = us;
}

/*-----------------------------------------------------------------------*/
/* Checksums                                                             */
/*-----------------------------------------------------------------------*/

static
BYTE crc7 (const BYTE *data, UINT len)    /* with the end bit */
{
    BYTE crc = 0;

    while (len--) {
        BYTE d = *data++;
        for (UINT i = 8; i; i--) {
            crc <<= 1;
            if ((d ^ crc) & 0x80) crc ^= 0x09;
            d <<= 1;
        }
    }

    return (crc << 1) | 1;
}

static
WORD crc16 (const BYTE *data, UINT len)    /* CCITT, start value 0 */
{
    WORD crc = 0;

    while (len--) {
        crc = (WORD)((crc >> 8) | (crc << 8));
        crc ^= *data++;
        crc ^= (crc & 0xFF) >> 4;
        crc ^= (WORD)(crc << 12);
        crc ^= (WORD)((crc & 0xFF) << 5);
    }

    return crc;
}

/*-----------------------------------------------------------------------*/
/* Transmit a byte to MMC via SPI  (Platform dependent)                  */
/*-----------------------------------------------------------------------*/

#define xmit_spi(d) spi_put_byte(d)

/*-----------------------------------------------------------------------*/
/* Receive a byte from MMC via SPI  (Platform dependent)                 */
/*-----------------------------------------------------------------------*/

#define rcvr_spi() (BYTE)spi_get_byte()

#if !SDCARD_USE_DMA

static inline
void rcvr_spi_m (BYTE *dst)
{
    *dst = rcvr_spi();
}

#endif

/*-----------------------------------------------------------------------*/
/* Keep the step segment buffer filled: it lasts 150 ms, and a directory */
/* search or a slow card can take longer                                 */
/*-----------------------------------------------------------------------*/

static
void feed_motion (void)
{
    if(!sys.abort && (state_get() & (STATE_CYCLE|STATE_HOLD|STATE_SAFETY_DOOR|STATE_HOMING|STATE_SLEEP|STATE_JOG)))
        st_prep_buffer();
}

/*-----------------------------------------------------------------------*/
/* Wait for card ready                                                   */
/*-----------------------------------------------------------------------*/

static
BYTE wait_ready (void)
{
    BYTE res;
    uint32_t start = cycles();

    rcvr_spi();
    do {
        feed_motion();
        res = rcvr_spi();
    } while ((res != 0xFF) && !expired(start, 500));

    note_wait(start, &sd_stats.busy_us);
    if (res != 0xFF) TimedOut = TRUE;

    return res;
}

/*-----------------------------------------------------------------------*/
/* Send 80 or so clock transitions with CS and DI held high. This is     */
/* required after card power up to get it into SPI mode                  */
/*-----------------------------------------------------------------------*/
//static
void send_initial_clock_train(void)
{
    unsigned int i = 10;

    dev.f_clock = SPI_BAUDRATEPRESCALER_256;
    SELECT();

    /* Ensure CS is held high. */
    DESELECT();

    while(i--)
        xmit_spi(0xFF);

    i = 0xFF;
}

/*-----------------------------------------------------------------------*/
/* Power Control  (Platform dependent)                                   */
/*-----------------------------------------------------------------------*/
/* When the target system does not support socket power control, there   */
/* is nothing to do in these functions and chk_power always returns 1.   */

static
void power_on (void)
{
    /*
     * This doesn't really turn the power on, but initializes the
     * SSI port and pins needed to talk to the card.
     */

    spi_start(NULL);
    PowerFlag = 1;
}

// set the SSI speed to the max setting
static
void set_max_speed(void)
{
    dev.f_clock = ((CrcOn ? FATFS_SPI_PRESCALER : SAFE_SPI_PRESCALER) & SPI_BAUDRATEPRESCALER_256);
    sd_stats.prescaler = 2 << (dev.f_clock / SPI_CR1_BR_0);
}

/*-----------------------------------------------------------------------*/
/* After a failed transfer: count it, one step slower from here on.      */
/* The full speed is back when the card is mounted again.                */
/* Returns TRUE if the transfer is worth repeating.                      */
/*-----------------------------------------------------------------------*/

static
BOOL transfer_failed (void)
{
    sd_stats.errors++;

    if (dev.f_clock < SAFE_SPI_PRESCALER) {
        dev.f_clock += SPI_CR1_BR_0;
        sd_stats.prescaler = 2 << (dev.f_clock / SPI_CR1_BR_0);
    }

    return !TimedOut;
}

static
void power_off (void)
{
    PowerFlag = 0;
}

static
int chk_power(void)        /* Socket power state: 0=off, 1=on */
{
    return PowerFlag;
}

/*-----------------------------------------------------------------------*/
/* Receive a data packet from MMC                                        */
/*-----------------------------------------------------------------------*/

static
BOOL rcvr_datablock (
    BYTE *buff,            /* Data buffer to store received data */
    UINT btr            /* Byte count (must be even number) */
)
{
    BYTE token;
    WORD crc;
    uint32_t start = cycles();
#if SDCARD_USE_DMA
    BYTE *data = buff;
    UINT len = btr;
#endif

    do {                            /* Wait for data packet in timeout of 1000ms */
        feed_motion();
        token = rcvr_spi();
    } while ((token == 0xFF) && !expired(start, 1000));
    note_wait(start, &sd_stats.read_us);
    if(token == 0xFF) TimedOut = TRUE;
    if(token != 0xFE) return FALSE;    /* If not valid data token, retutn with error */

#if SDCARD_USE_DMA
    memset(buff, 0xFF, btr);
    spi_read((uint8_t *)buff, btr); /* Receive the data block into buffer */
#else
    do {                            /* Receive the data block into buffer */
        rcvr_spi_m(buff++);
        rcvr_spi_m(buff++);
    } while (btr -= 2);
#endif

    crc = (WORD)rcvr_spi() << 8;
    crc |= rcvr_spi();

#if SDCARD_USE_DMA
    if(CrcOn && crc != crc16(data, len)) return FALSE;
#endif

    return TRUE;                    /* Return with success */
}



/*-----------------------------------------------------------------------*/
/* Send a data packet to MMC                                             */
/*-----------------------------------------------------------------------*/

#if FF_FS_READONLY == 0
static
BOOL xmit_datablock (
    const BYTE *buff,    /* 512 byte data block to be transmitted */
    BYTE token            /* Data/Stop token */
)
{
    BYTE resp;
    WORD crc = token != 0xFD && CrcOn ? crc16(buff, 512) : 0xFFFF;

    if (wait_ready() != 0xFF) return FALSE;

    xmit_spi(token);                    /* Xmit data token */
    if (token != 0xFD) {    /* Is data token */
#if SDCARD_USE_DMA
        spi_write((uint8_t *)buff, 512); /* Xmit the 512 byte data block to MMC */
#else
        BYTE wc = 0;
        do {                            /* Xmit the 512 byte data block to MMC */
            xmit_spi(*buff++);
            xmit_spi(*buff++);
        } while (--wc);
#endif
        xmit_spi((BYTE)(crc >> 8));        /* CRC, ignored by the card if not turned on */
        xmit_spi((BYTE)crc);
        resp = rcvr_spi();                /* Reveive data response */
        if ((resp & 0x1F) != 0x05)        /* If not accepted, return with error */
            return FALSE;
    }

    return TRUE;
}
#endif /* _READONLY */



/*-----------------------------------------------------------------------*/
/* Send a command packet to MMC                                          */
/*-----------------------------------------------------------------------*/

static
BYTE send_cmd (
    BYTE cmd,        /* Command byte */
    DWORD arg        /* Argument */
)
{
    BYTE n, res;
    BYTE packet[5] = { cmd, (BYTE)(arg >> 24), (BYTE)(arg >> 16), (BYTE)(arg >> 8), (BYTE)arg };

    if (TimedOut || wait_ready() != 0xFF) return 0xFF;    /* one timeout is enough for a whole transfer */

    /* Send command packet */
    for (n = 0; n < sizeof(packet); n++)
        xmit_spi(packet[n]);
    xmit_spi(crc7(packet, sizeof(packet)));

    /* Receive command response */
    if (cmd == CMD12) rcvr_spi();        /* Skip a stuff byte when stop reading */
    n = 10;                                /* Wait for a valid response in timeout of 10 attempts */
    do
        res = rcvr_spi();
    while ((res & 0x80) && --n);

    return res;            /* Return with the response value */
}

/*-----------------------------------------------------------------------*
 * Send the special command used to terminate a multi-sector read.
 *
 * This is the only command which can be sent while the SDCard is sending
 * data. The SDCard spec indicates that the data transfer will stop 2 bytes
 * after the 6 byte CMD12 command is sent and that the card will then send
 * 0xFF for between 2 and 6 more bytes before the R1 response byte.  This
 * response will be followed by another 0xFF byte.  In testing, however, it
 * seems that some cards don't send the 2 to 6 0xFF bytes between the end of
 * data transmission and the response code.  This function, therefore, merely
 * reads 10 bytes and, if the last one read is 0xFF, returns the value of the
 * latest non-0xFF byte as the response code.
 *
 *-----------------------------------------------------------------------*/

static
BYTE send_cmd12 (void)
{
    BYTE n, res = 0xFF, val;

    /* For CMD12, we don't wait for the card to be idle before we send
     * the new command.
     */

    /* Send command packet - the argument for CMD12 is ignored. */
    xmit_spi(CMD12);
    xmit_spi(0);
    xmit_spi(0);
    xmit_spi(0);
    xmit_spi(0);
    xmit_spi(0x61);        /* CRC of CMD12, argument 0 */

    /* Read up to 10 bytes from the card, remembering the value read if it's
       not 0xFF */
    for(n = 0; n < 10; n++)
    {
        val = rcvr_spi();
        if(val != 0xFF)
        {
            res = val;
        }
    }

    return res;            /* Return with the response value */
}

/*--------------------------------------------------------------------------

   Public Functions

---------------------------------------------------------------------------*/


/*-----------------------------------------------------------------------*/
/* Initialize Disk Drive                                                 */
/*-----------------------------------------------------------------------*/

DSTATUS disk_initialize (
    BYTE drv        /* Physical drive nmuber (0) */
)
{
    BYTE n, ty, ocr[4];
    uint32_t start;


//  pinOut(7, 1);
    if (drv) return STA_NOINIT;            /* Supports only single drive */
    if (Stat & STA_NODISK) return Stat;    /* No card in the socket */

    power_on();                            /* Force socket power on */

    send_initial_clock_train();            /* Ensure the card is in SPI mode */

    SELECT();                /* CS = L */

    ty = 0;
    CrcOn = TimedOut = FALSE;
    if (send_cmd(CMD0, 0) == 1) {            /* Enter Idle state */
        start = cycles();                    /* Initialization timeout of 1000 msec */
        if (send_cmd(CMD8, 0x1AA) == 1) {    /* SDC Ver2+ */
            for (n = 0; n < 4; n++) ocr[n] = rcvr_spi();
            if (ocr[2] == 0x01 && ocr[3] == 0xAA) {    /* The card can work at vdd range of 2.7-3.6V */
                do {
                    if (send_cmd(CMD55, 0) <= 1 && send_cmd(CMD41, 1UL << 30) == 0)    break;    /* ACMD41 with HCS bit */
                } while (!expired(start, 1000));
                if (!expired(start, 1000) && send_cmd(CMD58, 0) == 0) {    /* Check CCS bit */
                    for (n = 0; n < 4; n++) ocr[n] = rcvr_spi();
                    ty = (ocr[0] & 0x40) ? 6 : 2;
                }
            }
        } else {                            /* SDC Ver1 or MMC */
            ty = (send_cmd(CMD55, 0) <= 1 && send_cmd(CMD41, 0) <= 1) ? 2 : 1;    /* SDC : MMC */
            do {
                if (ty == 2) {
                    if (send_cmd(CMD55, 0) <= 1 && send_cmd(CMD41, 0) == 0) break;    /* ACMD41 */
                } else {
                    if (send_cmd(CMD1, 0) == 0) break;                                /* CMD1 */
                }
            } while (!expired(start, 1000));
            if (expired(start, 1000) || send_cmd(CMD16, 512) != 0)    /* Select R/W block length */
                ty = 0;
        }
    }

    if (ty)
        CrcOn = SDCARD_USE_DMA && send_cmd(CMD59, 1) == 0;    /* CRC_ON: errors are noticed in both directions */

    CardType = ty;
    DESELECT();            /* CS = H */
    rcvr_spi();            /* Idle (Release DO) */

    if (ty) {            /* Initialization succeded */
        Stat &= ~STA_NOINIT;        /* Clear STA_NOINIT */
        memset(&sd_stats, 0, sizeof(sd_stats));
        sd_stats.crc = CrcOn;
        set_max_speed();
    } else {            /* Initialization failed */
        power_off();
    }

    return Stat;
}



/*-----------------------------------------------------------------------*/
/* Get Disk Status                                                       */
/*-----------------------------------------------------------------------*/

DSTATUS disk_status (
    BYTE drv        /* Physical drive nmuber (0) */
)
{
    if (drv) return STA_NOINIT;        /* Supports only single drive */
    return Stat;
}



/*-----------------------------------------------------------------------*/
/* Read Sector(s)                                                        */
/*-----------------------------------------------------------------------*/

static
BOOL read_sectors (BYTE *buff, DWORD sector, UINT count)
{
    TimedOut = FALSE;

    SELECT();            /* CS = L */
//  __HAL_SPI_ENABLE(&hspi1);

    if (count == 1) {    /* Single block read */
        if ((send_cmd(CMD17, sector) == 0)    /* READ_SINGLE_BLOCK */
            && rcvr_datablock(buff, 512))
            count = 0;
    }
    else {                /* Multiple block read */
        if (send_cmd(CMD18, sector) == 0) {    /* READ_MULTIPLE_BLOCK */
            do {
                if (!rcvr_datablock(buff, 512)) break;
                buff += 512;
            } while (--count);
            send_cmd12();                /* STOP_TRANSMISSION */
        }
    }

    DESELECT();            /* CS = H */
    rcvr_spi();            /* Idle (Release DO) */

    return count == 0;
}

DRESULT disk_read (
    BYTE drv,            /* Physical drive nmuber (0) */
    BYTE *buff,            /* Pointer to the data buffer to store read data */
    DWORD sector,        /* Start sector number (LBA) */
    UINT count            /* Sector count (1..255) */
)
{
    UINT attempts = TRANSFER_ATTEMPTS;

    if (drv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;

    if (!(CardType & 4)) sector *= 512;    /* Convert to byte address if needed */

    do {
        if (read_sectors(buff, sector, count)) return RES_OK;
    } while (transfer_failed() && --attempts);

    return RES_ERROR;
}



/*-----------------------------------------------------------------------*/
/* Write Sector(s)                                                       */
/*-----------------------------------------------------------------------*/

#if FF_FS_READONLY == 0
static
BOOL write_sectors (const BYTE *buff, DWORD sector, UINT count)
{
    TimedOut = FALSE;

    SELECT();            /* CS = L */
//  __HAL_SPI_ENABLE(&hspi1);

    if (count == 1) {    /* Single block write */
        if ((send_cmd(CMD24, sector) == 0)    /* WRITE_BLOCK */
            && xmit_datablock(buff, 0xFE))
            count = 0;
    }
    else {                /* Multiple block write */
        if (CardType & 2) {
            send_cmd(CMD55, 0); send_cmd(CMD23, count);    /* ACMD23 */
        }
        if (send_cmd(CMD25, sector) == 0) {    /* WRITE_MULTIPLE_BLOCK */
            do {
                if (!xmit_datablock(buff, 0xFC)) break;
                buff += 512;
            } while (--count);
            if (!xmit_datablock(0, 0xFD))    /* STOP_TRAN token */
                count = 1;
        }
    }

    DESELECT();            /* CS = H */
    rcvr_spi();            /* Idle (Release DO) */

    return count == 0;
}

DRESULT disk_write (
    BYTE drv,            /* Physical drive nmuber (0) */
    const BYTE *buff,    /* Pointer to the data to be written */
    DWORD sector,        /* Start sector number (LBA) */
    UINT count            /* Sector count (1..255) */
)
{
    UINT attempts = TRANSFER_ATTEMPTS;

    if (drv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;
    if (Stat & STA_PROTECT) return RES_WRPRT;

    if (!(CardType & 4)) sector *= 512;    /* Convert to byte address if needed */

    do {
        if (write_sectors(buff, sector, count)) return RES_OK;
    } while (transfer_failed() && --attempts);

    return RES_ERROR;
}
#endif /* _READONLY */

/*-----------------------------------------------------------------------*/
/* Miscellaneous Functions                                               */
/*-----------------------------------------------------------------------*/

DRESULT disk_ioctl (
    BYTE drv,        /* Physical drive nmuber (0) */
    BYTE ctrl,        /* Control code */
    void *buff        /* Buffer to send/receive control data */
)
{
    DRESULT res;
    BYTE n, csd[16], *ptr = buff;
    WORD csize;


    if (drv) return RES_PARERR;

    res = RES_ERROR;

    if (ctrl == CTRL_POWER) {
        switch (*ptr) {
        case 0:        /* Sub control code == 0 (POWER_OFF) */
            if (chk_power())
                power_off();        /* Power off */
            res = RES_OK;
            break;
        case 1:        /* Sub control code == 1 (POWER_ON) */
            power_on();                /* Power on */
            res = RES_OK;
            break;
        case 2:        /* Sub control code == 2 (POWER_GET) */
            *(ptr+1) = (BYTE)chk_power();
            res = RES_OK;
            break;
        default :
            res = RES_PARERR;
        }
    }
    else {
        if (Stat & STA_NOINIT) return RES_NOTRDY;

        TimedOut = FALSE;

        SELECT();        /* CS = L */
//      __HAL_SPI_ENABLE(&hspi1);

        switch (ctrl) {
        case GET_SECTOR_COUNT :    /* Get number of sectors on the disk (DWORD) */
            if ((send_cmd(CMD9, 0) == 0) && rcvr_datablock(csd, 16)) {
                if ((csd[0] >> 6) == 1) {    /* SDC ver 2.00 */
                    csize = csd[9] + ((WORD)csd[8] << 8) + 1;
                    *(DWORD*)buff = (DWORD)csize << 10;
                } else {                    /* MMC or SDC ver 1.XX */
                    n = (csd[5] & 15) + ((csd[10] & 128) >> 7) + ((csd[9] & 3) << 1) + 2;
                    csize = (csd[8] >> 6) + ((WORD)csd[7] << 2) + ((WORD)(csd[6] & 3) << 10) + 1;
                    *(DWORD*)buff = (DWORD)csize << (n - 9);
                }
                res = RES_OK;
            }
            break;

        case GET_SECTOR_SIZE :    /* Get sectors on the disk (WORD) */
            *(WORD*)buff = 512;
            res = RES_OK;
            break;

        case CTRL_SYNC :    /* Make sure that data has been written */
            if (wait_ready() == 0xFF)
                res = RES_OK;
            break;

        case MMC_GET_CSD :    /* Receive CSD as a data block (16 bytes) */
            if (send_cmd(CMD9, 0) == 0        /* READ_CSD */
                && rcvr_datablock(ptr, 16))
                res = RES_OK;
            break;

        case MMC_GET_CID :    /* Receive CID as a data block (16 bytes) */
            if (send_cmd(CMD10, 0) == 0        /* READ_CID */
                && rcvr_datablock(ptr, 16))
                res = RES_OK;
            break;

        case MMC_GET_OCR :    /* Receive OCR as an R3 resp (4 bytes) */
            if (send_cmd(CMD58, 0) == 0) {    /* READ_OCR */
                for (n = 0; n < 4; n++)
                    *ptr++ = rcvr_spi();
                res = RES_OK;
            }

//        case MMC_GET_TYPE :    /* Get card type flags (1 byte) */
//            *ptr = CardType;
//            res = RES_OK;
//            break;

        default:
            res = RES_PARERR;
        }

        DESELECT();            /* CS = H */
        rcvr_spi();            /* Idle (Release DO) */
    }

    return res;
}

#endif // SDCARD_SDIO

/*---------------------------------------------------------*/
/* User Provided Timer Function for FatFs module           */
/*---------------------------------------------------------*/
/* This is a real time clock service to be called from     */
/* FatFs module. Any valid time must be returned even if   */
/* the system does not support a real time clock.          */

DWORD get_fattime (void)
{
    struct tm time;
    DWORD dt = ((2007UL-1980) << 25) | // Year = 2007
                (6UL << 21) |          // Month = June
                (5UL << 16) |          // Day = 5
                (11U << 11) |          // Hour = 11
                (38U << 5) |           // Min = 38
                (0U >> 1);             // Sec = 0

    if(hal.rtc.get_datetime && hal.rtc.get_datetime(&time))
        dt = ((time.tm_year - 80) << 25) |
             ((time.tm_mon + 1) << 21) |
              (time.tm_mday << 16) |
              (time.tm_hour << 11) |
              (time.tm_min << 5) |
              (time.tm_sec >> 1);

    return dt;
}

#endif // SDCARD_ENABLE
