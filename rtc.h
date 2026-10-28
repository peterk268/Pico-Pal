#include <time.h>
#include "pico/aon_timer.h"

// Example: Default value to indicate unset RTC
#define RTC_UNSET_VALUE 0

// Example: Default value to indicate unset RTC
// For pokemon silver this is the time since North American release date (Oct 14, 2000)
// plus a day - 10 minutes
// #warning "Make rtc a flash variable or idk store it in rtc"
#define RTC_DEFAULT_VALUE 767232000000 + 85800000

// Function to check if the RTC timer was set
bool is_rtc_set() {
    uint64_t rtc_time = powman_timer_get_ms();
    return (rtc_time != RTC_UNSET_VALUE);
}

// Function to initialize RTC timer if unset
void initialize_rtc(uint64_t initial_time) {
    if (!is_rtc_set()) {
        powman_timer_start();
        powman_timer_set_ms(initial_time);
    }
}


// Function to convert milliseconds to struct tm
void ms_to_struct_tm(uint64_t ms, struct tm *time_info) {
    time_t seconds = ms / 1000;
    gmtime_r(&seconds, time_info);
    // printf("Converted time: Year=%d, Mon=%d, Day=%d, Hour=%d, Min=%d, Sec=%d\n",
    //     time_info->tm_year + 1900, time_info->tm_mon + 1, time_info->tm_mday,
    //     time_info->tm_hour, time_info->tm_min, time_info->tm_sec);
}

// Function used after gameplay is done. Since rp2350 timer is not capable of understanding the frameskip feature??
// uint64_t gb_rtc_to_ms(const struct gb_s *gb) {
//     struct tm time_info = {0};

//     // Retrieve the RTC values from the Game Boy structure
//     time_info.tm_sec = gb->cart_rtc[0];
//     time_info.tm_min = gb->cart_rtc[1];
//     time_info.tm_hour = gb->cart_rtc[2];
//     time_info.tm_yday = (gb->cart_rtc[4] << 8) | gb->cart_rtc[3];

//     // Assume the year starts from 0 (tm_year should be relative to 1900)
//     // Customize if your system requires a specific base year
//     time_info.tm_year = 70; // 1970 as the Unix epoch
//     time_info.tm_mday = 1;  // Start day of the year

//     // Convert tm structure to time_t (seconds since the Unix epoch)
//     time_t seconds_since_epoch = mktime(&time_info);

//     if (seconds_since_epoch == -1) {
//         // Handle mktime failure
//         return 0;
//     }

//     // Convert seconds to milliseconds
//     return (uint64_t)seconds_since_epoch * 1000;
// }


// MARK: HARDWARE RTC
#define MCP7940N_I2C_ADDR 0x6F

#define MCP7940N_REG_SECONDS   0x00
#define MCP7940N_REG_MINUTES   0x01
#define MCP7940N_REG_HOURS     0x02
#define MCP7940N_REG_WEEKDAY   0x03
#define MCP7940N_REG_DATE      0x04
#define MCP7940N_REG_MONTH     0x05
#define MCP7940N_REG_YEAR      0x06
#define MCP7940N_REG_CONTROL   0x07
#define MCP7940N_REG_OSCTRIM   0x08

#define VBATEN_BIT   (1 << 3)
#define VBAT_BIT     (1 << 4) // set by hardware when running on VBAT

static inline uint8_t bcd_to_dec(uint8_t val) {
    return ((val >> 4) * 10) + (val & 0x0F);
}

static inline uint8_t dec_to_bcd(uint8_t val) {
    return ((val / 10) << 4) | (val % 10);
}

bool mcp7940n_write_register(i2c_inst_t *i2c, uint8_t reg, uint8_t data) {
    uint8_t buf[2] = {reg, data};
    return i2c_write_blocking(i2c, MCP7940N_I2C_ADDR, buf, 2, false) == 2;
}

bool mcp7940n_read_register(i2c_inst_t *i2c, uint8_t reg, uint8_t *data) {
    if (i2c_write_blocking(i2c, MCP7940N_I2C_ADDR, &reg, 1, true) != 1) return false;
    return i2c_read_blocking(i2c, MCP7940N_I2C_ADDR, data, 1, false) == 1;
}

// Enable VBAT (preserve other bits in RTCWKDAY)
bool mcp7940n_enable_vbat(i2c_inst_t *i2c) {
    uint8_t wkday;
    if (!mcp7940n_read_register(i2c, MCP7940N_REG_WEEKDAY, &wkday)) return false;
    wkday |= VBATEN_BIT;
    return mcp7940n_write_register(i2c, MCP7940N_REG_WEEKDAY, wkday);
}

// Check if VBATEN is set
bool mcp7940n_is_vbaten_enabled(i2c_inst_t *i2c, bool *out_enabled) {
    uint8_t wkday;
    if (!mcp7940n_read_register(i2c, MCP7940N_REG_WEEKDAY, &wkday)) return false;
    *out_enabled = !!(wkday & VBATEN_BIT);
    return true;
}

// Optional: check if the device currently reports it is on VBAT (bit set by hardware)
bool mcp7940n_is_running_on_vbat(i2c_inst_t *i2c, bool *out_on_vbat) {
    uint8_t wkday;
    if (!mcp7940n_read_register(i2c, MCP7940N_REG_WEEKDAY, &wkday)) return false;
    *out_on_vbat = !!(wkday & VBAT_BIT);
    return true;
}

#define MCP7940N_BIT_OSCON   (1 << 5)  // Oscillator running
#define MCP7940N_BIT_VBATEN  (1 << 3)  // Battery backup enabled

bool mcp7940n_time_is_valid(i2c_inst_t *i2c, bool *valid) {
    uint8_t wkday;
    if (!mcp7940n_read_register(i2c, MCP7940N_REG_WEEKDAY, &wkday)) {
        return false; // I2C failed
    }

    // If OSCON = 1 → time is valid (oscillator running)
    *valid = (wkday & MCP7940N_BIT_OSCON) != 0;
    return true;
}

bool mcp7940n_init(i2c_inst_t *i2c) {
    uint8_t seconds;
    if (!mcp7940n_read_register(i2c, MCP7940N_REG_SECONDS, &seconds)) return false;
    
    mcp7940n_enable_vbat(RTC_I2C_PORT);
    // Set ST (start oscillator) bit (bit 7)
    seconds |= 0x80;
    return mcp7940n_write_register(i2c, MCP7940N_REG_SECONDS, seconds);
}
typedef enum {
    RTC_SUNDAY    = 1,
    RTC_MONDAY    = 2,
    RTC_TUESDAY   = 3,
    RTC_WEDNESDAY = 4,
    RTC_THURSDAY  = 5,
    RTC_FRIDAY    = 6,
    RTC_SATURDAY  = 7
} rtc_weekday_t;

typedef struct {
    uint8_t seconds;
    uint8_t minutes;
    uint8_t hours;     // 24-hour
    rtc_weekday_t weekday;   // 1=Sunday, 7=Saturday
    uint8_t date;
    uint8_t month;
    uint8_t year;      // 0-99
} rtc_time_t;

rtc_time_t default_rtc = {
    .seconds = 0,
    .minutes = 0,
    .hours   = 0,
    .weekday = RTC_MONDAY,   // 2
    .date    = 3,
    .month   = 11,
    .year    = 25            // 2025 → stored as 25
};

bool mcp7940n_set_time(i2c_inst_t *i2c, rtc_time_t *t) {
    uint8_t buf[8];
    buf[0] = MCP7940N_REG_SECONDS;
    buf[1] = dec_to_bcd(t->seconds) | 0x80; // ST bit
    buf[2] = dec_to_bcd(t->minutes);
    buf[3] = dec_to_bcd(t->hours);
    buf[4] = dec_to_bcd(t->weekday);
    buf[5] = dec_to_bcd(t->date);
    buf[6] = dec_to_bcd(t->month);
    buf[7] = dec_to_bcd(t->year);
    
    bool success = i2c_write_blocking(i2c, MCP7940N_I2C_ADDR, buf, 8, false) == 8;
    mcp7940n_init(RTC_I2C_PORT);
    return success;
}

bool mcp7940n_set_time_if_unset(i2c_inst_t *i2c, rtc_time_t *t) {
    bool valid;
    if (!mcp7940n_time_is_valid(i2c, &valid)) return false;
    if (valid) return true; // Time is already valid, do nothing
    printf("RTC was unset, setting to default time\n");
    return mcp7940n_set_time(i2c, t);
}

void tm_to_rtc(const struct tm *tm_val, rtc_time_t *rtc) {
    rtc->seconds = tm_val->tm_sec;
    rtc->minutes = tm_val->tm_min;
    rtc->hours   = tm_val->tm_hour;
    rtc->date    = tm_val->tm_mday;
    rtc->month   = tm_val->tm_mon + 1;      // tm_mon: 0-11
    rtc->year    = tm_val->tm_year - 100;   // tm_year: since 1900, RTC uses 0-99
    rtc->weekday = (rtc_weekday_t)(tm_val->tm_wday + 1);   // tm 0..6 (Sun..Sat) -> RTC 1..7
}

bool mcp7940n_set_tm(i2c_inst_t *i2c, struct tm *in_tm) {
    rtc_time_t rtc_val;

    // Convert struct tm to RTC format
    tm_to_rtc(in_tm, &rtc_val);

    // Write to RTC
    if (!mcp7940n_set_time(i2c, &rtc_val)) {
        printf("Failed to set RTC time\n");
        return false;
    }
    return true;
}

bool mcp7940n_get_time(i2c_inst_t *i2c, rtc_time_t *t) {
    uint8_t buf[7];
    if (i2c_write_blocking(i2c, MCP7940N_I2C_ADDR, (uint8_t[]){MCP7940N_REG_SECONDS}, 1, true) != 1) return false;
    if (i2c_read_blocking(i2c, MCP7940N_I2C_ADDR, buf, 7, false) != 7) return false;

    t->seconds = bcd_to_dec(buf[0] & 0x7F);
    t->minutes = bcd_to_dec(buf[1]);
    t->hours   = bcd_to_dec(buf[2] & 0x3F);
    t->weekday = bcd_to_dec(buf[3] & 0x07);
    t->date    = bcd_to_dec(buf[4]);
    t->month   = bcd_to_dec(buf[5] & 0x1F);
    t->year    = bcd_to_dec(buf[6]);

    return true;
}

// Bounded-time variant of mcp7940n_get_time(): never blocks longer than
// ~timeout_us per I2C transfer, so a stuck / locked bus (slave holding SDA,
// glitch mid-transfer) can't wedge a caller that must keep making progress
// (e.g. the overnight alarm sleep loop). Returns false on timeout/NACK.
bool mcp7940n_get_time_to(i2c_inst_t *i2c, rtc_time_t *t, uint timeout_us) {
    uint8_t reg = MCP7940N_REG_SECONDS;
    uint8_t buf[7];
    if (i2c_write_timeout_us(i2c, MCP7940N_I2C_ADDR, &reg, 1, true, timeout_us) != 1) return false;
    if (i2c_read_timeout_us(i2c, MCP7940N_I2C_ADDR, buf, 7, false, timeout_us) != 7) return false;

    t->seconds = bcd_to_dec(buf[0] & 0x7F);
    t->minutes = bcd_to_dec(buf[1]);
    t->hours   = bcd_to_dec(buf[2] & 0x3F);
    t->weekday = bcd_to_dec(buf[3] & 0x07);
    t->date    = bcd_to_dec(buf[4]);
    t->month   = bcd_to_dec(buf[5] & 0x1F);
    t->year    = bcd_to_dec(buf[6]);

    return true;
}

// ── Battery-backed SRAM (0x20–0x5F, 64 bytes) ─────────────────────
// The MCP7940N keeps this SRAM alive on VBAT across a Vcc loss, so it's the
// ideal place to stash "an alarm is armed" state that must survive a brownout
// or a yanked-switch power cut. Bounded I2C so a stuck bus can't wedge callers.
#define MCP7940N_SRAM_BASE 0x20u
#define MCP7940N_SRAM_SIZE 0x40u   // 64 bytes

bool mcp7940n_sram_write(i2c_inst_t *i2c, uint8_t offset, const uint8_t *data, size_t len) {
    if (len == 0 || (size_t)offset + len > MCP7940N_SRAM_SIZE) return false;
    uint8_t buf[1 + MCP7940N_SRAM_SIZE];
    buf[0] = (uint8_t)(MCP7940N_SRAM_BASE + offset);
    for (size_t i = 0; i < len; i++) buf[1 + i] = data[i];
    int n = i2c_write_timeout_us(i2c, MCP7940N_I2C_ADDR, buf, (int)(len + 1), false, 50000u);
    return n == (int)(len + 1);
}

bool mcp7940n_sram_read(i2c_inst_t *i2c, uint8_t offset, uint8_t *data, size_t len) {
    if (len == 0 || (size_t)offset + len > MCP7940N_SRAM_SIZE) return false;
    uint8_t reg = (uint8_t)(MCP7940N_SRAM_BASE + offset);
    if (i2c_write_timeout_us(i2c, MCP7940N_I2C_ADDR, &reg, 1, true, 50000u) != 1) return false;
    int n = i2c_read_timeout_us(i2c, MCP7940N_I2C_ADDR, data, (int)len, false, 50000u);
    return n == (int)len;
}

// Function to convert rtc_time_t -> struct tm
void rtc_to_tm(const rtc_time_t *rtc, struct tm *out_tm) {
    out_tm->tm_sec  = rtc->seconds;
    out_tm->tm_min  = rtc->minutes;
    out_tm->tm_hour = rtc->hours;
    out_tm->tm_mday = rtc->date;
    out_tm->tm_mon  = rtc->month - 1;       // tm_mon: 0-11
    out_tm->tm_year = rtc->year + 100;      // tm_year: years since 1900
    out_tm->tm_wday = rtc->weekday - 1;     // RTC 1..7 -> tm 0..6 (mktime recomputes it anyway)
    /* Callers pass a bare stack struct, so this field arrives as garbage and
     * mktime() reads it: a positive value shifts the result by an hour. The
     * MCP7940N holds local time already, so there is no DST to apply. */
    out_tm->tm_isdst = 0;

    // Normalize and calculate tm_yday, etc.
    mktime(out_tm);
}

/* Wall clock as seconds since the Unix epoch, or 0 if the RTC could not be
 * read. Declared `extern` in sd.h and defined here because main.c includes
 * sd.h BEFORE rtc.h -- the same external-linkage-helper pattern esp_link.c
 * uses for gpio_write().
 *
 * It backs the timestamp in an MBC3 cartridge-clock save tail
 * (docs/cart-dumping.md 7.3.1). Returning 0 on a failed read is meaningful, not
 * a placeholder: every consumer of that field treats 0 as "no elapsed-time
 * correction", which is exactly right when we do not know what time it is.
 * Bounded read -- this can be called from the save path, which must not block.
 */
uint32_t sd_wall_clock_unix(void) {
    rtc_time_t now;
    if (!mcp7940n_get_time_to(RTC_I2C_PORT, &now, 50000u)) {
        return 0;
    }
    struct tm t;
    rtc_to_tm(&now, &t);
    time_t e = mktime(&t);
    if (e <= 0) {
        return 0;
    }
    return (uint32_t)e;
}

// Updated function
bool mcp7940n_get_tm(i2c_inst_t *i2c, struct tm *out_tm) {
    rtc_time_t now;
    if (!mcp7940n_get_time(i2c, &now)) {
        return false; // Failed to read RTC
    }

    // Convert RTC time to struct tm
    rtc_to_tm(&now, out_tm);

    // Optional: print for debugging
    printf("RTC Time: %04d-%02d-%02d %02d:%02d:%02d (Day of year: %d)\n",
           out_tm->tm_year + 1900,
           out_tm->tm_mon + 1,
           out_tm->tm_mday,
           out_tm->tm_hour,
           out_tm->tm_min,
           out_tm->tm_sec,
           out_tm->tm_yday);

    return true;
}

struct tm adjust_tm_for_gbc(const struct tm *input) {
    struct tm t = *input; // Copy original

    // Ensure tm_yday is valid
    if (t.tm_yday > 365) t.tm_yday = 0;

    // Day of year → GB RTC day counter (9-bit)
    uint16_t day_counter = t.tm_yday & 0x1FF;

    // Adjust weekday: GB RTC expects 0 = Saturday
    uint8_t weekday_gb = (day_counter + 6) % 7;
    t.tm_wday = weekday_gb;

    // Hours: ensure 24-hour mode
    t.tm_hour &= 0x3F;

    // Print the adjusted time for debugging
    printf("Adjusted TM: %04d-%02d-%02d %02d:%02d:%02d, yday=%d, wday=%d\n",
           t.tm_year + 1900,
           t.tm_mon + 1,
           t.tm_mday,
           t.tm_hour,
           t.tm_min,
           t.tm_sec,
           t.tm_yday,
           t.tm_wday);



    return t;
}


/* ===========================================================================
 * Cartridge clock (MBC3 carts with a timer: Pokemon G/S/C and its hacks, ...)
 *
 * The hardware RTC is the cartridge clock's METRONOME, not its value. Every
 * second of real time adds one second to the cart's registers; the registers
 * themselves keep the origin the game and its save file established, and the
 * game is free to write them (Gen 2's FixDays does, every time it re-bases).
 *
 * This is what SameBoy does -- GB_rtc_set_time() walks rtc_real forward from
 * last_rtc_second to the current host second -- and the reason NOT to just set
 * the registers to the wall clock is that games do not read them as a wall
 * clock. Gen 2 computes in-game time as (registers + wStart*), so an absolute
 * value displays the wall clock PLUS the player's baseline, and rewriting the
 * day counter out from under FixDays makes it re-base on every save.
 *
 * So: in-game time tracks real time exactly in RATE. To line the displayed
 * clock up with the wall clock the player sets it once in-game; after that it
 * cannot drift, because every second here is a real second -- in menus, in
 * turbo, through SD reads, and (via the .sav RTC tail) while powered off.
 *
 * Editing the clock in Settings moves the cart clock the same amount in EITHER
 * direction, so time can be scrubbed forward to reach night and then back
 * again. Backwards is not something a real cartridge can do, but the game
 * copes: Gen 2's FixTime is a modular ADD of the registers onto its own
 * baseline, so a smaller register value simply reads as an earlier time.
 *
 * Reading the MCP7940N is an I2C transaction, far too slow per frame, so the
 * wall clock is sampled every RTC_WALL_RESYNC_US and interpolated off the
 * monotonic timer in between.
 * =========================================================================== */

#define RTC_WALL_RESYNC_US 20000000ull   /* how stale a sample may get */
#define RTC_WALL_BACKSTEP  5u            /* backward jump that counts as an edit */

static uint32_t rtc_wall_base_unix = 0;  /* 0 = never sampled */
static uint64_t rtc_wall_base_us   = 0;
static uint32_t rtc_wall_last      = 0;  /* real second last credited to the cart */

/* Re-read the hardware clock. Only touches I2C when the cached sample has aged
 * out or was invalidated, so it is cheap to call often. */
static void gb_rtc_wall_sample(bool force) {
	const uint64_t now_us = time_us_64();
	if (!force && rtc_wall_base_unix != 0 &&
	    (now_us - rtc_wall_base_us) < RTC_WALL_RESYNC_US) {
		return;
	}
	const uint32_t t = sd_wall_clock_unix();
	if (t == 0) {
		/* Read failed. Keep interpolating off the last good sample rather
		 * than freezing or zeroing the cart clock. */
		return;
	}
	rtc_wall_base_unix = t;
	rtc_wall_base_us   = now_us;
	if (rtc_wall_last == 0) rtc_wall_last = t;   /* first sample: no catch-up */
}

/* The wall clock WITHOUT touching I2C: the last sample plus the monotonic timer.
 * 0 if the hardware clock has never been read.
 *
 * Exists so callers that run often can ask the time for free. Going through
 * mcp7940n_get_tm() instead costs a blocking I2C transaction AND a ~50-char
 * printf -- about a quarter of a frame over UART, which is fine once at boot
 * and not fine on a repeating check. */
uint32_t gb_rtc_wall_now(void) {
	if (rtc_wall_base_unix == 0) return 0;
	return rtc_wall_base_unix
	     + (uint32_t)((time_us_64() - rtc_wall_base_us) / 1000000ull);
}

/* Pick up a clock the user just edited in Settings, on the next frame rather
 * than up to RTC_WALL_RESYNC_US later.
 *
 * It re-reads immediately instead of only dropping the cache: gb_rtc_wall_apply()
 * no-ops while there is no sample, so clearing the cache alone left the cart
 * clock stalled until the 20 s battery/RTC timer happened to come round -- which
 * is the lag this exists to remove. The caller is sitting in a menu, so one
 * bounded I2C read here costs nothing.
 *
 * rtc_wall_last is deliberately left alone, so gb_rtc_wall_apply() sees the edit
 * as a jump and applies its forward/backward policy. */
void gb_rtc_wall_invalidate(void) {
	rtc_wall_base_unix = 0;
	gb_rtc_wall_sample(true);
}

/* Credit the cartridge clock with the real seconds that have passed since the
 * last call. Safe to call every frame: no I2C, just a 64-bit subtract. */
void gb_rtc_wall_apply(struct gb_s *gb) {
	if (!gb->rtc_external || rtc_wall_base_unix == 0) return;

	const uint64_t elapsed = (time_us_64() - rtc_wall_base_us) / 1000000ull;
	const uint32_t now = rtc_wall_base_unix + (uint32_t)elapsed;

	if (now > rtc_wall_last) {
		gb_rtc_advance_seconds(gb, now - rtc_wall_last);
		rtc_wall_last = now;
	} else if (rtc_wall_last - now > RTC_WALL_BACKSTEP) {
		/* System clock moved back by a real amount -- a deliberate Settings
		 * edit. Carry the cart clock back with it, so setting the time forward
		 * to reach night and then back again returns the game to where it was.
		 *
		 * Safe for Pokemon Gen 2: FixTime is (wStart* + registers) with modular
		 * carry, so a smaller register value just reads as an earlier time.
		 * Stalling until real time caught up was the alternative, and for a
		 * correction of any size that means effectively forever. */
		gb_rtc_rewind_seconds(gb, rtc_wall_last - now);
		rtc_wall_last = now;
	}
	/* Otherwise a sub-second wobble between interpolation and a fresh sample:
	 * ignore it, so the second is credited on the next pass instead of lost. */
}

/* Periodic entry point: force a fresh hardware read, then apply. */
void sync_gb_rtc(struct gb_s *gb) {
	gb_rtc_wall_sample(true);
	if (rtc_wall_base_unix == 0) {
		printf("Failed to read RTC\n");
		return;
	}
	gb_rtc_wall_apply(gb);
}

// Push MCP7940N wall-clock into the on-chip aon_timer so FatFs's
// get_fattime() returns real timestamps for SD card files.
bool sync_aon_from_mcp7940n(void) {
	rtc_time_t now;
	if (!mcp7940n_get_time(RTC_I2C_PORT, &now)) return false;
	struct tm t;
	rtc_to_tm(&now, &t);
	if (aon_timer_is_running()) {
		return aon_timer_set_time_calendar(&t);
	}
	return aon_timer_start_calendar(&t);
}

/* boot_stage.h's power-loss-proof copy of the boot stage: 2 bytes of RTC SRAM.
 * Bounded I2C only -- this runs inside every boot. */
#define BOOT_STAGE_SRAM_OFFSET 0x30u    /* alarm.h owns 0x00-0x0C (ALARM_ARM_SRAM_OFFSET) */
#define BOOT_STAGE_SRAM_MAGIC  0xB5u
#define BOOT_STAGE_I2C_TO_US   5000u

static bool s_boot_stage_rtc = false;   /* the last boot's record has been read */

/* Right after init_i2c(): did the last boot stop part-way and lose power? Only
 * fills g_boot_prev when scratch had nothing (a HANG/FAULT there is the same
 * boot, told better). Enables boot_stage_persist() for the rest of this boot. */
void boot_stage_load_persisted(void) {
	uint8_t reg = (uint8_t)(MCP7940N_SRAM_BASE + BOOT_STAGE_SRAM_OFFSET), rec[2];
	if (i2c_bounded_write_to(RTC_I2C_PORT, MCP7940N_I2C_ADDR, &reg, 1, true, BOOT_STAGE_I2C_TO_US) != 1 ||
	    i2c_bounded_read_to(RTC_I2C_PORT, MCP7940N_I2C_ADDR, rec, 2, false, BOOT_STAGE_I2C_TO_US) != 2)
		return;   // RTC not answering: scratch-only marks this boot
	s_boot_stage_rtc = true;
	if (g_boot_prev.kind == BOOT_PREV_CLEAN && rec[0] == BOOT_STAGE_SRAM_MAGIC &&
	    rec[1] != BS_NONE && rec[1] != BS_DISPATCH && rec[1] < BS_COUNT) {
		g_boot_prev.kind  = BOOT_PREV_CUT;
		g_boot_prev.stage = rec[1];
	}
}

/* Every mark is attempted, even after one fails. This used to give up for the
 * rest of the boot on the first failure, so a bus that died at one step pinned
 * the record there: every CUT at AUDIO_EN only ever said "the first write after
 * AUDIO_EN failed", never how far boot really got. A failure costs at most the
 * 5ms timeout plus a bus clear, and it is the bounded path, so a slave holding
 * the bus gets cleared (and recorded) here too. */
void boot_stage_persist(uint8_t stage) {
	if (!s_boot_stage_rtc) return;
	const uint8_t buf[3] = { (uint8_t)(MCP7940N_SRAM_BASE + BOOT_STAGE_SRAM_OFFSET),
	                         BOOT_STAGE_SRAM_MAGIC, stage };
	i2c_bounded_write_to(RTC_I2C_PORT, MCP7940N_I2C_ADDR, buf, 3, false, BOOT_STAGE_I2C_TO_US);
}

/* ===========================================================================
 * Alarm wake from fully off (BOARD_HAS_RTC_WAKE, board_rev.h)
 *
 * MFP -> NMOS inverter -> 3V3-enable OR gate, alongside PWR_HOLD and the switch.
 * Alarm 0 runs with ALMPOL = 0: MFP is released (pulled high) while idle and is
 * pulled LOW once ALM0IF sets; the inverter turns that low into a high OR input
 * and the rail comes up.
 *
 * ALM0IF is sticky until software writes ALM0WKDAY, so the RTC keeps the rail
 * up on its own until firmware clears it. That is used as a LATCH: a woken
 * session never clears it until the alarm is finished, so a crash or watchdog
 * reset mid-alarm keeps power and the boot path resumes -- exactly like a
 * switched-on board. The flip side is that every exit from a woken session must
 * drop the latch (rtc_wake_disarm) or the board cannot switch off.
 *
 * CONTROL.OUT must stay 1. With both alarms disabled the MFP is a general
 * purpose output driven by OUT, and OUT = 0 pulls MFP low = rail permanently on.
 * Its POR value is 1 and every CONTROL write here keeps it set.
 * =========================================================================== */
#define MCP7940N_REG_ALM0SEC   0x0A   /* ALM0MIN .. ALM0MTH follow at 0x0B..0x0F */
#define MCP7940N_REG_ALM0WKDAY 0x0D

#define MCP7940N_CTRL_OUT    (1u << 7)
#define MCP7940N_CTRL_SQWEN  (1u << 6)
#define MCP7940N_CTRL_ALM1EN (1u << 5)
#define MCP7940N_CTRL_ALM0EN (1u << 4)

#define MCP7940N_ALM_MSK_ALL (7u << 4)  /* match sec, min, hour, weekday, date, month */
#define MCP7940N_ALM_IF      (1u << 3)  /* ALMPOL (bit 7) stays 0 = assert LOW */

#define RTC_WAKE_ARMED  (1 << 0)        /* rtc_wake_state(): ALM0EN set */
#define RTC_WAKE_FIRED  (1 << 1)        /* rtc_wake_state(): ALM0IF set = MFP holding the rail */

#define RTC_WAKE_I2C_TO_US  50000u
#define RTC_WAKE_MIN_LEAD_S 120         /* refuse a wake closer than this: it could pass unseen */

/* Boots in a row with the switch OFF, i.e. boots the latch is keeping alive.
 * Kept in watchdog scratch: it survives the watchdog reset of a hung boot (the
 * latch never lets power drop) and real power loss wipes it. A woken session
 * that keeps dying before the alarm code can count its own retries would
 * otherwise reboot under the latch until the battery is flat -- or, if it hangs
 * somewhere unwatched, sit there until the battery is pulled. Past the cap the
 * very first I2C access of boot drops the latch instead. The alarm's own cap
 * (ALARM_RESUME_MAX_RETRIES, 3 attempts) fires first when boot gets that far. */
#define RTC_WAKE_BOOTS_SCRATCH 1        /* watchdog_hw->scratch[] index; [4..7] are the SDK's */
#define RTC_WAKE_BOOTS_MAGIC   0x52570000u
#define RTC_WAKE_MAX_BOOTS     3

static void rtc_wake_boots_reset(void) {
	watchdog_hw->scratch[RTC_WAKE_BOOTS_SCRATCH] = 0;
}

/* This boot was powered up by the RTC alarm, and the RTC is still latching the
 * rail. Set once at boot by rtc_wake_boot_check(), cleared when the latch drops. */
bool g_rtc_woke = false;

static bool rtc_wake_read(uint8_t reg, uint8_t *buf, size_t n) {
	if (i2c_write_timeout_us(RTC_I2C_PORT, MCP7940N_I2C_ADDR, &reg, 1, true, RTC_WAKE_I2C_TO_US) != 1) return false;
	return i2c_read_timeout_us(RTC_I2C_PORT, MCP7940N_I2C_ADDR, buf, (int)n, false, RTC_WAKE_I2C_TO_US) == (int)n;
}

static bool rtc_wake_write(uint8_t reg, const uint8_t *data, size_t n) {
	uint8_t buf[1 + 6];
	if (n > 6) return false;
	buf[0] = reg;
	for (size_t i = 0; i < n; i++) buf[1 + i] = data[i];
	return i2c_write_timeout_us(RTC_I2C_PORT, MCP7940N_I2C_ADDR, buf, (int)(n + 1), false,
	                            RTC_WAKE_I2C_TO_US) == (int)(n + 1);
}

/* RTC_WAKE_* bits, or -1 if the RTC could not be read. */
int rtc_wake_state(void) {
	uint8_t ctrl, wk;
	if (!rtc_wake_read(MCP7940N_REG_CONTROL, &ctrl, 1)) return -1;
	if (!rtc_wake_read(MCP7940N_REG_ALM0WKDAY, &wk, 1)) return -1;
	return ((ctrl & MCP7940N_CTRL_ALM0EN) ? RTC_WAKE_ARMED : 0) |
	       ((wk & MCP7940N_ALM_IF) ? RTC_WAKE_FIRED : 0);
}

/* Disable alarm 0 and clear its flag, which releases MFP and so drops the RTC's
 * hold on the rail. Retried, because a failure here leaves a board that cannot
 * power off. */
bool rtc_wake_disarm(void) {
	for (int attempt = 0; attempt < 3; attempt++) {
		uint8_t ctrl;
		if (!rtc_wake_read(MCP7940N_REG_CONTROL, &ctrl, 1)) continue;
		ctrl = (uint8_t)((ctrl & ~(MCP7940N_CTRL_ALM0EN | MCP7940N_CTRL_ALM1EN | MCP7940N_CTRL_SQWEN))
		                 | MCP7940N_CTRL_OUT);
		if (!rtc_wake_write(MCP7940N_REG_CONTROL, &ctrl, 1)) continue;
		const uint8_t wk = 0x01;   /* any write to ALM0WKDAY clears ALM0IF */
		if (!rtc_wake_write(MCP7940N_REG_ALM0WKDAY, &wk, 1)) continue;
		rtc_wake_boots_reset();
		return true;
	}
	return false;
}

/* Whole days from a to b, by calendar date. Both go through the same mktime()
 * at noon, so any TZ offset cancels. */
static long rtc_wake_days_between(const struct tm *a, const struct tm *b) {
	struct tm da = {0}, db = {0};
	da.tm_year = a->tm_year; da.tm_mon = a->tm_mon; da.tm_mday = a->tm_mday; da.tm_hour = 12;
	db.tm_year = b->tm_year; db.tm_mon = b->tm_mon; db.tm_mday = b->tm_mday; db.tm_hour = 12;
	return (long)((mktime(&db) - mktime(&da)) / 86400);
}

/* Program alarm 0 to power the board up at wake_epoch (same epoch scale as
 * rtc_to_tm + mktime). Returns true only if the registers read back as written
 * and the alarm is enabled -- a wake that silently didn't take would drop the
 * alarm on the floor, so callers treat false as "the RTC cannot wake us". */
bool rtc_wake_arm(uint32_t wake_epoch) {
	rtc_time_t now;
	if (!mcp7940n_get_time_to(RTC_I2C_PORT, &now, RTC_WAKE_I2C_TO_US)) return false;
	if (now.weekday < 1 || now.weekday > 7) return false;

	struct tm tm_now;
	rtc_to_tm(&now, &tm_now);
	const time_t now_epoch = mktime(&tm_now);
	if ((int64_t)wake_epoch - (int64_t)now_epoch < RTC_WAKE_MIN_LEAD_S) return false;

	const time_t w = (time_t)wake_epoch;
	struct tm tw;
	localtime_r(&w, &tw);   /* inverse of the mktime() that produced the epoch */

	/* The full-match mask includes the weekday, and RTCWKDAY is a free-running
	 * 1..7 counter whose meaning is ours to define. So derive the alarm weekday
	 * from the counter's CURRENT value plus the days until the wake, rather than
	 * from tm_wday -- whatever the counter means, this lands on the right day. */
	const long days = rtc_wake_days_between(&tm_now, &tw);
	if (days < 0 || days > 6) return false;
	const uint8_t wkday = (uint8_t)(((now.weekday - 1 + days) % 7) + 1);

	uint8_t regs[6];
	regs[0] = dec_to_bcd((uint8_t)tw.tm_sec);
	regs[1] = dec_to_bcd((uint8_t)tw.tm_min);
	regs[2] = dec_to_bcd((uint8_t)tw.tm_hour);            /* bit 6 clear = 24-hour, like RTCHOUR */
	regs[3] = (uint8_t)(MCP7940N_ALM_MSK_ALL | wkday);    /* ALMPOL 0; the write clears ALM0IF */
	regs[4] = dec_to_bcd((uint8_t)tw.tm_mday);
	regs[5] = dec_to_bcd((uint8_t)(tw.tm_mon + 1));

	/* Datasheet 5.4.1 order: alarm off, flag clear, match values, then enable. */
	if (!rtc_wake_disarm()) return false;
	if (!rtc_wake_write(MCP7940N_REG_ALM0SEC, regs, sizeof(regs))) return false;

	uint8_t ctrl;
	if (!rtc_wake_read(MCP7940N_REG_CONTROL, &ctrl, 1)) return false;
	ctrl = (uint8_t)((ctrl & ~(MCP7940N_CTRL_SQWEN | MCP7940N_CTRL_ALM1EN))
	                 | MCP7940N_CTRL_OUT | MCP7940N_CTRL_ALM0EN);
	if (!rtc_wake_write(MCP7940N_REG_CONTROL, &ctrl, 1)) return false;

	uint8_t chk[6], ctrl_chk;
	if (!rtc_wake_read(MCP7940N_REG_ALM0SEC, chk, sizeof(chk)) ||
	    !rtc_wake_read(MCP7940N_REG_CONTROL, &ctrl_chk, 1)) {
		rtc_wake_disarm();
		return false;
	}
	for (size_t i = 0; i < sizeof(regs); i++) {
		if (chk[i] != regs[i] || !(ctrl_chk & MCP7940N_CTRL_ALM0EN)) {
			rtc_wake_disarm();
			return false;
		}
	}
	printf("RTC wake armed: %04d-%02d-%02d %02d:%02d:%02d (wkday %u)\n",
	       tw.tm_year + 1900, tw.tm_mon + 1, tw.tm_mday, tw.tm_hour, tw.tm_min, tw.tm_sec, wkday);
	return true;
}

/* Early boot, right after I2C is up: did the RTC power us on? Only records it --
 * the latch is deliberately left holding the rail (see the block comment) until
 * the alarm session finishes -- unless boots under the latch keep failing (see
 * RTC_WAKE_MAX_BOOTS), and then it lets go right here. Also re-asserts the OUT
 * invariant. Needs setup_hold_power() first: GPIO_SW_OUT set up, PWR_HOLD low. */
void rtc_wake_boot_check(void) {
	// PWR_HOLD was just driven low, so running with the switch OFF means the RTC
	// is holding the rail. Counted before any I2C, so a bus that won't answer
	// still counts toward the cap.
	if (!gpio_get(GPIO_SW_OUT)) {
		const uint32_t v = watchdog_hw->scratch[RTC_WAKE_BOOTS_SCRATCH];
		const uint32_t n = (((v & 0xFFFF0000u) == RTC_WAKE_BOOTS_MAGIC) ? (v & 0xFFFFu) : 0u) + 1u;
		watchdog_hw->scratch[RTC_WAKE_BOOTS_SCRATCH] = RTC_WAKE_BOOTS_MAGIC | n;
		if (n > RTC_WAKE_MAX_BOOTS) {
			printf("=== BOOT: %u boots under the RTC latch, dropping it ===\n", (unsigned)n);
			// Only a FIRED alarm is the latch. One still waiting to fire isn't
			// holding anything, so it stays armed. Unreadable: try anyway.
			const int st = rtc_wake_state();
			if (st < 0 || (st & RTC_WAKE_FIRED)) rtc_wake_disarm();   // the rail drops here
			g_rtc_woke = false;
			return;
		}
	} else {
		rtc_wake_boots_reset();
	}

	uint8_t ctrl, wk;
	if (!rtc_wake_read(MCP7940N_REG_CONTROL, &ctrl, 1)) return;
	if (!(ctrl & MCP7940N_CTRL_OUT) || (ctrl & (MCP7940N_CTRL_SQWEN | MCP7940N_CTRL_ALM1EN))) {
		ctrl = (uint8_t)((ctrl & ~(MCP7940N_CTRL_SQWEN | MCP7940N_CTRL_ALM1EN)) | MCP7940N_CTRL_OUT);
		rtc_wake_write(MCP7940N_REG_CONTROL, &ctrl, 1);
	}
	if (!(ctrl & MCP7940N_CTRL_ALM0EN)) return;
	if (!rtc_wake_read(MCP7940N_REG_ALM0WKDAY, &wk, 1)) return;
	g_rtc_woke = (wk & MCP7940N_ALM_IF) != 0;
	if (g_rtc_woke) printf("=== BOOT: powered up by the RTC alarm ===\n");
}

/* For shutdown paths that are not alarm-aware (critical battery, the SD gate):
 * if the RTC is latching the rail, let go, or dropping PWR_HOLD cannot cut power.
 * Leaves an armed-but-not-yet-fired alarm alone. */
void rtc_wake_drop_latch(void) {
#if BOARD_HAS_RTC_WAKE
	const int st = rtc_wake_state();
	if (st > 0 && (st & RTC_WAKE_FIRED)) rtc_wake_disarm();
	g_rtc_woke = false;
#endif
}
