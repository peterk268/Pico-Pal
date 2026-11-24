/* Emerald's cartridge hardware: Flash 1M save chip and the Seiko S-3511A RTC
 * on the GPIO port. In-house code (GPLv3). See gba.h.
 *
 * Flash: the JEDEC-style command protocol at 0x0E000000 (AA/55 unlock at
 * 0x5555/0x2AAA, then 90 ID, F0 exit, 80+10 chip erase, 80+30 sector erase,
 * A0 program byte, B0 bank switch). Macronix MX29L010 IDs (C2 09), which the
 * game's agb_flash library detects as a 128 KB part. Operations finish at once.
 *
 * RTC: three pins on ROM 0x080000C4 (SCK bit 0, SIO bit 1, CS bit 2), 0xC6 =
 * direction, 0xC8 = "readable". The game sends command bytes MSB first
 * (0110 ccc r) and data LSB first. Time = the host clock plus an offset the
 * game can move by writing the date/time; never the other way round (the
 * "metronome" rule, docs/gba-emerald.md section 3).
 */
#include "gba.h"
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- flash */
uint8_t gba_flash_read(gba_t *g, uint32_t a) {
	a &= 0xFFFF;
	if (g->flash_ctl.id_mode && a < 2) {
		return a == 0 ? 0xC2 : 0x09;
	}
	return g->flash[(uint32_t) g->flash_ctl.bank * 0x10000u + a];
}

void gba_flash_write(gba_t *g, uint32_t a, uint8_t v) {
	gba_flash_t *f = &g->flash_ctl;
	a &= 0xFFFF;
	uint32_t base = (uint32_t) f->bank * 0x10000u;
	switch (f->state) {
	case 0:
		if (a == 0x5555 && v == 0xAA) {
			f->state = 1;
		} else if (v == 0xF0) {
			f->id_mode = 0;
		}
		return;
	case 1:
		f->state = (a == 0x2AAA && v == 0x55) ? 2 : 0;
		return;
	case 2:
		f->state = 0;
		if (f->erase_armed) {
			f->erase_armed = 0;
			if (a == 0x5555 && v == 0x10) {
				memset(g->flash, 0xFF, GBA_FLASH_SIZE);
				f->dirty = 1;
				return;
			}
			if (v == 0x30) {
				memset(g->flash + base + (a & 0xF000), 0xFF, 0x1000);
				f->dirty = 1;
				return;
			}
		}
		if (a != 0x5555) {
			return;
		}
		switch (v) {
		case 0x90: f->id_mode = 1; break;
		case 0xF0: f->id_mode = 0; break;
		case 0x80: f->erase_armed = 1; break;
		case 0xA0: f->state = 3; break;
		case 0xB0: f->state = 4; break;
		default: break;
		}
		return;
	case 3:
		g->flash[base + a] = v;
		f->dirty = 1;
		f->state = 0;
		return;
	case 4:
		if (a == 0) {
			f->bank = v & 1;
		}
		f->state = 0;
		return;
	default:
		f->state = 0;
		return;
	}
}

/* ---------------------------------------------------------------- RTC */
enum { RTC_CMD_RESET = 0, RTC_CMD_DATETIME = 2, RTC_CMD_IRQ = 3, RTC_CMD_STATUS = 4, RTC_CMD_TIME = 6 };

static uint8_t bcd(int v) { return (uint8_t) (((v / 10) << 4) | (v % 10)); }
static int from_bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0xF); }

static void rtc_fill_time(gba_t *g) {
	time_t t = (time_t) gba_host_unix_time() + (time_t) (int32_t) g->rtc.time_offset;
	struct tm tm;
	gmtime_r(&t, &tm);
	g->rtc.out[0] = bcd(tm.tm_year % 100);
	g->rtc.out[1] = bcd(tm.tm_mon + 1);
	g->rtc.out[2] = bcd(tm.tm_mday);
	g->rtc.out[3] = bcd(tm.tm_wday);
	g->rtc.out[4] = bcd(tm.tm_hour);
	g->rtc.out[5] = bcd(tm.tm_min);
	g->rtc.out[6] = bcd(tm.tm_sec);
}

/* timegm() without the libc dependency (newlib on the device has none):
 * days since 1970-01-01 from the civil date (Howard Hinnant's algorithm) */
static time_t utc_seconds(const struct tm *tm) {
	int y = tm->tm_year + 1900, m = tm->tm_mon + 1, d = tm->tm_mday;
	y -= m <= 2;
	int era = (y >= 0 ? y : y - 399) / 400;
	int yoe = y - era * 400;
	int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	int64_t days = (int64_t) era * 146097 + doe - 719468;
	return (time_t) (days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec);
}

/* the game wrote a date/time: keep the host clock, move the offset */
static void rtc_set_time(gba_t *g, const uint8_t *in, int full) {
	time_t host = (time_t) gba_host_unix_time();
	time_t cur = host + (time_t) (int32_t) g->rtc.time_offset;
	struct tm tm;
	gmtime_r(&cur, &tm);
	const uint8_t *hms = in;
	if (full) {
		tm.tm_year = from_bcd(in[0]) + 100;
		tm.tm_mon = from_bcd(in[1]) - 1;
		tm.tm_mday = from_bcd(in[2]);
		hms = in + 4;
	}
	tm.tm_hour = from_bcd(hms[0] & 0x3F);
	tm.tm_min = from_bcd(hms[1]);
	tm.tm_sec = from_bcd(hms[2]);
	time_t want = utc_seconds(&tm);
	g->rtc.time_offset = (uint32_t) (int32_t) (want - host);
}

/* ---------------------------------------------------------------- the .sav's RTC footer (gba.h) */
/* mGBA's GBASavedataRTCBuffer: time[7] BCD, control, lastLatch (uint64 LE).
 * Our clock is the host's plus an offset (the game sets the time), so the
 * footer holds the clock's reading and the host time it was taken at: their
 * difference is the offset, which keeps the clock running across sessions. */
static int bcd_in(uint8_t v, int lo, int hi) {
	if ((v & 0xF) > 9 || (v >> 4) > 9) return 0;
	int d = from_bcd(v);
	return d >= lo && d <= hi;
}

void gba_rtc_footer_save(const gba_t *g, uint8_t out[GBA_RTC_FOOTER_SIZE]) {
	const uint32_t host = gba_host_unix_time();
	time_t t = (time_t) host + (time_t) (int32_t) g->rtc.time_offset;
	struct tm tm;
	gmtime_r(&t, &tm);
	out[0] = bcd(tm.tm_year % 100);
	out[1] = bcd(tm.tm_mon + 1);
	out[2] = bcd(tm.tm_mday);
	out[3] = bcd(tm.tm_wday);
	out[4] = bcd(tm.tm_hour);
	out[5] = bcd(tm.tm_min);
	out[6] = bcd(tm.tm_sec);
	out[7] = g->rtc.status;
	for (int i = 0; i < 8; ++i) out[8 + i] = (uint8_t) ((uint64_t) host >> (8 * i));
}

int gba_rtc_footer_load(gba_t *g, const uint8_t in[GBA_RTC_FOOTER_SIZE]) {
	if (!bcd_in(in[0], 0, 99) || !bcd_in(in[1], 1, 12) || !bcd_in(in[2], 1, 31) || !bcd_in(in[3], 0, 6) ||
	    !bcd_in(in[4] & 0x3F, 0, 23) || !bcd_in(in[5], 0, 59) || !bcd_in(in[6], 0, 59)) {
		return -1;   /* not a clock (a plain 128 KB save, or something else after it) */
	}
	uint64_t latch = 0;
	for (int i = 7; i >= 0; --i) latch = (latch << 8) | in[8 + i];
	struct tm tm;
	memset(&tm, 0, sizeof tm);
	tm.tm_year = from_bcd(in[0]) + 100;
	tm.tm_mon = from_bcd(in[1]) - 1;
	tm.tm_mday = from_bcd(in[2]);
	tm.tm_hour = from_bcd(in[4] & 0x3F);
	tm.tm_min = from_bcd(in[5]);
	tm.tm_sec = from_bcd(in[6]);
	const int64_t off = (int64_t) utc_seconds(&tm) - (int64_t) latch;
	if (latch == 0 || latch > 0xFFFFFFFFull || off < INT32_MIN || off > INT32_MAX) return -1;
	g->rtc.time_offset = (uint32_t) (int32_t) off;
	g->rtc.status = in[7] & 0x7F;   /* never the power-loss flag: the game would say its battery ran dry */
	return 0;
}

static void rtc_byte(gba_t *g) {
	gba_rtc_t *r = &g->rtc;
	if (r->state == 1) { /* command byte, received LSB first: magic in the low nibble */
		uint8_t b = r->shift;
		if ((b & 0xF) != 0x6) {
			gba_host_log("RTC: bad command byte %02x\n", b);
			r->state = 0;
			return;
		}
		r->cmd = (b >> 4) & 7;
		int reading = b >> 7;
		r->out_pos = 0;
		r->byte_count = 0;
		switch (r->cmd) {
		case RTC_CMD_RESET:
			r->status = 0x40;
			r->time_offset = 0;
			r->state = 0;
			return;
		case RTC_CMD_DATETIME:
			rtc_fill_time(g);
			r->out_len = 7;
			break;
		case RTC_CMD_TIME:
			rtc_fill_time(g);
			memmove(r->out, r->out + 4, 3);
			r->out_len = 3;
			break;
		case RTC_CMD_STATUS:
			r->out[0] = r->status;
			r->out_len = 1;
			break;
		default:
			r->out_len = 0;
			break;
		}
		r->state = reading ? 2 : 3;
		return;
	}
	if (r->state == 3) { /* data byte written by the game */
		if (r->byte_count < sizeof(r->in)) {
			r->in[r->byte_count] = r->shift;
		}
		++r->byte_count;
		if (r->cmd == RTC_CMD_STATUS && r->byte_count == 1) {
			r->status = (uint8_t) ((r->in[0] & 0x6A) | (r->status & 0x80));
		} else if (r->cmd == RTC_CMD_DATETIME && r->byte_count == 7) {
			rtc_set_time(g, r->in, 1);
		} else if (r->cmd == RTC_CMD_TIME && r->byte_count == 3) {
			rtc_set_time(g, r->in, 0);
		}
	}
}

static void rtc_pins(gba_t *g) {
	gba_rtc_t *r = &g->rtc;
	uint8_t p = r->pins;
	int sck = p & 1, sio = (p >> 1) & 1, cs = (p >> 2) & 1;
	if (!cs) {
		r->state = 0;
		r->bits = 0;
		return;
	}
	if (r->state == 0) {
		/* CS rising starts a transfer with the command byte */
		r->state = 1;
		r->bits = 0;
		r->shift = 0;
		r->byte_count = 0;
		r->out_pos = 0;
		return;
	}
	if (!sck) {
		/* falling SCK: the game has put its next bit on SIO */
		if (r->state == 1 || r->state == 3) {
			int i = r->state == 1 ? 7 - r->bits : r->bits; /* command MSB first, data LSB first */
			r->shift = (uint8_t) ((r->shift & ~(1u << i)) | ((unsigned) sio << i));
		}
		return;
	}
	/* rising SCK: the bit is clocked */
	if (r->state == 2) {
		uint8_t byte = r->out_pos < r->out_len ? r->out[r->out_pos] : 0;
		int bit = (byte >> r->bits) & 1;
		r->pins = (uint8_t) ((r->pins & ~2u) | ((unsigned) bit << 1));
		if (++r->bits == 8) {
			r->bits = 0;
			++r->out_pos;
		}
		return;
	}
	if (++r->bits == 8) {
		/* the command byte arrives MSB first; rtc_byte() wants it bit-reversed
		 * (magic 0110 in the low nibble), the way the chip shifts it in */
		if (r->state == 1) {
			uint8_t b = r->shift, rev = 0;
			for (int i = 0; i < 8; ++i) {
				rev |= (uint8_t) (((b >> i) & 1) << (7 - i));
			}
			r->shift = rev;
		}
		rtc_byte(g);
		r->bits = 0;
		r->shift = 0;
	}
}

int gba_gpio_write(gba_t *g, uint32_t a, uint16_t v) {
	uint32_t off = a & 0x1FFFFFF;
	gba_rtc_t *r = &g->rtc;
	switch (off) {
	case 0xC4: {
		uint8_t old_sck = r->pins & 1, old_cs = (r->pins >> 2) & 1;
		r->pins = (uint8_t) ((r->pins & ~r->dir) | (v & r->dir & 0xF));
		uint8_t sck = r->pins & 1, cs = (r->pins >> 2) & 1;
		if (cs != old_cs || sck != old_sck) {
			rtc_pins(g);
		}
		return 1;
	}
	case 0xC6:
		r->dir = (uint8_t) (v & 0xF);
		return 1;
	case 0xC8:
		r->readable = (uint8_t) (v & 1);
		return 1;
	default:
		return 0;
	}
}

int gba_gpio_read(gba_t *g, uint32_t a, uint16_t *out) {
	gba_rtc_t *r = &g->rtc;
	if (!r->readable) {
		return 0;
	}
	switch (a & 0x1FFFFFF) {
	case 0xC4: *out = r->pins & 0xF; return 1;
	case 0xC6: *out = r->dir; return 1;
	case 0xC8: *out = r->readable; return 1;
	default: return 0;
	}
}
