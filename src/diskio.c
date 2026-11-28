/*
 * diskio.c - sterownik karty SD dla Petit FatFs (R0.03)
 * Programowy SPI na pinach:
 *   SCK  = PB5
 *   MOSI = PE0
 *   MISO = PE1
 *   CS   = PE2
 */
#ifndef F_CPU
#define F_CPU 16000000UL
#endif

#include <avr/io.h>
#include <util/delay.h>
#include "diskio.h"

#define SCK_H()   (PORTB |=  (1 << PB5))
#define SCK_L()   (PORTB &= ~(1 << PB5))
#define MOSI_H()  (PORTE |=  (1 << PE0))
#define MOSI_L()  (PORTE &= ~(1 << PE0))
#define MISO_IN() (PINE & (1 << PE1))
#define CS_H()    (PORTE |=  (1 << PE2))
#define CS_L()    (PORTE &= ~(1 << PE2))

#define INIT_PORT() do { \
    DDRB |= (1 << PB5); \
    DDRE |= (1 << PE0) | (1 << PE2); \
    DDRE &= ~(1 << PE1); \
    SCK_L(); CS_H(); } while (0)

/* komendy karty */
#define CMD0    (0x40 + 0)
#define CMD1    (0x40 + 1)
#define CMD8    (0x40 + 8)
#define CMD16   (0x40 + 16)
#define CMD17   (0x40 + 17)
#define CMD24   (0x40 + 24)
#define CMD55   (0x40 + 55)
#define CMD58   (0x40 + 58)
#define ACMD41  (0xC0 + 41)

/* typy kart */
#define CT_MMC    0x01
#define CT_SD1    0x02
#define CT_SD2    0x04
#define CT_BLOCK  0x08

static BYTE CardType;
static BYTE LastWriteStatus;

/* jeden bajt przez programowy SPI (tryb 0), ok. 300 kHz - bezpieczne dla inicjalizacji */
static BYTE spi_xfer(BYTE d)
{
    BYTE r = 0;

    for (BYTE i = 0; i < 8; i++)
    {
        if (d & 0x80) MOSI_H(); else MOSI_L();
        d <<= 1;

        SCK_H();
        _delay_us(1);
        r <<= 1;
        if (MISO_IN()) r |= 1;
        SCK_L();
        _delay_us(1);
    }
    return r;
}

#define xmit_spi(d) spi_xfer(d)
#define rcv_spi()   spi_xfer(0xFF)

static void release_spi(void)
{
    CS_H();
    rcv_spi();
}

static BYTE send_cmd(BYTE cmd, DWORD arg)
{
    BYTE n, res;

    if (cmd & 0x80)                  /* ACMDn = CMD55 + CMDn */
    {
        cmd &= 0x7F;
        res = send_cmd(CMD55, 0);
        if (res > 1) return res;
    }

    CS_H(); rcv_spi();
    CS_L(); rcv_spi();

    xmit_spi(cmd);
    xmit_spi((BYTE)(arg >> 24));
    xmit_spi((BYTE)(arg >> 16));
    xmit_spi((BYTE)(arg >> 8));
    xmit_spi((BYTE)arg);

    n = 0x01;
    if (cmd == CMD0) n = 0x95;       /* poprawne CRC dla CMD0 */
    if (cmd == CMD8) n = 0x87;       /* poprawne CRC dla CMD8(0x1AA) */
    xmit_spi(n);

    n = 10;
    do { res = rcv_spi(); } while ((res & 0x80) && --n);

    return res;
}

DSTATUS disk_initialize(void)
{
    BYTE n, cmd, ty, ocr[4];
    UINT tmr;

    INIT_PORT();
    CS_H();
    for (n = 10; n; n--) rcv_spi();              /* 80 taktow zegara */

    ty = 0;
    if (send_cmd(CMD0, 0) == 1)                  /* karta w stanie idle */
    {
        if (send_cmd(CMD8, 0x1AA) == 1)          /* SD v2 */
        {
            for (n = 0; n < 4; n++) ocr[n] = rcv_spi();
            if (ocr[2] == 0x01 && ocr[3] == 0xAA)
            {
                for (tmr = 1000; tmr; tmr--)
                {
                    if (send_cmd(ACMD41, 1UL << 30) == 0) break;
                    _delay_ms(1);
                }
                if (tmr && send_cmd(CMD58, 0) == 0)
                {
                    for (n = 0; n < 4; n++) ocr[n] = rcv_spi();
                    ty = (ocr[0] & 0x40) ? (CT_SD2 | CT_BLOCK) : CT_SD2;
                }
            }
        }
        else                                     /* SD v1 lub MMC */
        {
            if (send_cmd(ACMD41, 0) <= 1) { ty = CT_SD1; cmd = ACMD41; }
            else                          { ty = CT_MMC; cmd = CMD1; }

            for (tmr = 1000; tmr; tmr--)
            {
                if (send_cmd(cmd, 0) == 0) break;
                _delay_ms(1);
            }
            if (!tmr || send_cmd(CMD16, 512) != 0) ty = 0;
        }
    }

    CardType = ty;
    release_spi();

    return ty ? 0 : STA_NOINIT;
}

DRESULT disk_readp(BYTE *buff, DWORD sector, UINT ofs, UINT count)
{
    DRESULT res = RES_ERROR;
    BYTE rc;
    UINT bc;

    if (!(CardType & CT_BLOCK)) sector *= 512;

    if (send_cmd(CMD17, sector) == 0)
    {
        bc = 40000;
        do { rc = rcv_spi(); } while (rc == 0xFF && --bc);

        if (rc == 0xFE)                          /* nadszedl pakiet danych */
        {
            bc = 514 - ofs - count;

            if (ofs) { do rcv_spi(); while (--ofs); }

            do
            {
                BYTE b = rcv_spi();
                if (buff) *buff++ = b;
            } while (--count);

            do rcv_spi(); while (--bc);          /* reszta sektora + CRC */
            res = RES_OK;
        }
    }

    release_spi();
    return res;
}

DRESULT disk_writep(const BYTE *buff, DWORD sc)
{
    DRESULT res = RES_ERROR;
    UINT bc;
    BYTE rc;
    static UINT wc;

    if (buff)                                    /* wysylanie danych */
    {
        bc = (UINT)sc;
        while (bc && wc)
        {
            xmit_spi(*buff++);
            wc--; bc--;
        }
        res = RES_OK;
    }
    else
    {
        if (sc)                                  /* start zapisu sektora */
        {
            LastWriteStatus = 0;
            if (!(CardType & CT_BLOCK)) sc *= 512;
            if (send_cmd(CMD24, sc) == 0)
            {
                xmit_spi(0xFF);
                xmit_spi(0xFE);                  /* naglowek bloku danych */
                wc = 512;
                res = RES_OK;
            }
            else
            {
                release_spi();
            }
        }
        else                                     /* koniec zapisu sektora */
        {
            while (wc--) xmit_spi(0);            /* reszta sektora zerami */
            xmit_spi(0xFF);                       /* CRC; ignorowany przez wiekszosc kart */
            xmit_spi(0xFF);

            bc = 8;
            do { rc = rcv_spi(); } while (rc == 0xFF && --bc);
            LastWriteStatus = rc;
            if ((rc & 0x1F) == 0x05)              /* karta przyjela dane */
            {
                for (bc = 5000; bc; bc--)
                {
                    if (rcv_spi() == 0xFF)
                    {
                        res = RES_OK;
                        break;
                    }
                    _delay_us(100);
                }
                if (!bc) LastWriteStatus = 0xFE;
            }
            release_spi();
        }
    }

    return res;
}

/* diagnostyka: wysyla sam CMD0 i zwraca odpowiedz karty (001 = karta odpowiada, 255 = cisza) */
BYTE sd_debug_cmd0(void)
{
    BYTE n, r;

    INIT_PORT();
    CS_H();
    for (n = 10; n; n--) rcv_spi();
    r = send_cmd(CMD0, 0);
    release_spi();
    return r;
}

/* test petli: zworka PE0 (MOSI) z PE1 (MISO), modul SD odlaczony -> oczekiwane 085 */
BYTE sd_debug_loop(void)
{
    INIT_PORT();
    return spi_xfer(0x55);
}

BYTE sd_debug_write_status(void)
{
    return LastWriteStatus;
}