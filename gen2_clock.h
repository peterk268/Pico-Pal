#ifndef GEN2_CLOCK_H
#define GEN2_CLOCK_H

/* ===========================================================================
 * Gen 2 in-game clock sync (Pokemon Gold/Silver/Crystal and the hacks built on
 * them) -- line the game's DISPLAYED clock up with the system clock.
 *
 * Without this the only way to move a Gen 2 game's clock is its own reset
 * sequence, which on Gold/Silver demands a password derived from the trainer ID
 * and name, and which some hacks gate behind an in-game item.
 *
 * WHY FIRMWARE CANNOT JUST SET THE TIME
 *
 * The cartridge RTC registers are a free-running counter. rtc.h drives them off
 * the MCP7940N (one real second = one cart second), but the time the game SHOWS
 * is not the registers -- home/time.asm's FixTime computes
 *
 *     wCur* = wStart* + hRTC*
 *
 * where wStart* is an offset the game stored the last time its clock was set.
 * So the registers control the RATE and wStart* controls the OFFSET; moving the
 * displayed time means writing wStart*. (Writing an absolute time into the
 * registers instead does not work -- see the comment block in rtc.h.)
 *
 * FINDING wStart* WITHOUT A PER-ROM ADDRESS TABLE
 *
 * Every Gen 2 game and hack shares FixTime, whose HOURS step compiles to
 *
 *     ld c,a ; ld a,[wStartHour] ; adc c ; sub 24 ; jr nc,+2 ; add 24
 *     4F       FA nn nn            89      D6 18    30 02     C6 18
 *
 * The literal 24 survives recompilation. The seconds and minutes steps do NOT
 * and must not be matched on: Prism emits those as `ld b,60 / sub b`, vanilla
 * pokecrystal as `sub 60`. The other three fields are contiguous around the
 * hour -- wStartDay, wStartHour, wStartMinute, wStartSecond in that order.
 *
 * Verified against eight ROMs; exactly one match each, all four fields present
 * in the routine, every address different (which is why this is a signature
 * scan and not a lookup table):
 *
 *     Crystal / Ancient Sapphire / Crystal Clear   $D4B6
 *     B&W3 Genesis                                 $D4B9
 *     Orange                                       $D4BA
 *     Ambrosia                                     $D4C1
 *     Silver                                       $D1DC
 *     Prism                                        $DFE8
 *
 * FixTime is a home-bank routine -- all eight anchors sat below $4000 -- so
 * only the fixed bank is scanned and the search costs nothing.
 * =========================================================================== */

/* PRISM AND ITS CALENDAR
 *
 * Vanilla Gen 2 has no date, only a day counter and a weekday. Prism replaced
 * that with a real calendar, so its offset block is SIX bytes, not four:
 *
 *     $DFE8 day  $DFE9 hour  $DFEA minute  $DFEB second
 *     $DFEC year  $DFED month
 *
 * FixTime accumulates (wStartDay + RTC day) into bc, then walks it through
 * month lengths ($357C normal, $3588 leap) carrying into month then year,
 * writing year/month/day-of-month to $D4C9/$D4CA/$D4CB. Writing only the first
 * four bytes fixes the time and leaves the date wherever the save had it.
 *
 * Decoded from the ROM:
 *   - year is YEARS SINCE 2000. The leap test at $3594 rejects 100 and 200 and
 *     otherwise takes year & 3, i.e. 2000 leap, 2100 and 2200 not -- which only
 *     works on a 2000 base.
 *   - month is 0-based (the loop wraps at `cp 12`).
 *   - the day remainder is 0-based: the display at 0x55cc does `ld a,[$D4CB]`
 *     then `inc a`.
 *
 * Seven of the eight ROMs checked use the plain four-byte block and are left
 * on that path; only Prism matches the extended signature.
 */

/* 0 is never a valid wStartDay address, so it doubles as "not a Gen 2 ROM". */
#define GEN2_CLOCK_NONE 0u

/* Prism's calendar year base, from the leap-year test at $3594. */
#define GEN2_PRISM_YEAR_BASE 2000

typedef struct {
    uint16_t day;     /* wStartDay   */
    uint16_t hour;    /* wStartHour  */
    uint16_t min;     /* wStartMinute */
    uint16_t sec;     /* wStartSecond */
    uint16_t year;    /* calendar only: years since 2000 */
    uint16_t month;   /* calendar only: 0-based month    */
    bool     calendar;
} gen2_clock_t;

/* Gen 2 keeps its day counter under 140 (FixDays reduces modulo it) and derives
 * the weekday as day % 7 with 0 = Sunday. 140 is a multiple of 7, so wrapping
 * there preserves the weekday. */
#define GEN2_DAY_MODULUS 140u

/* 1970-01-01 was a Thursday, so days-since-epoch + 4 puts the residue on the
 * Sunday-origin weekday Gen 2 expects. */
#define GEN2_EPOCH_WEEKDAY_BIAS 4u

/* Locate the game's clock offset block. Returns false if this is not a Gen 2
 * ROM, or if the signature is ambiguous. */
static bool gen2_clock_locate(struct gb_s *gb, gen2_clock_t *out) {
    if (!gb || !gb->gb_rom_read || !out) return false;

    static const uint8_t tail[7] = { 0x89, 0xD6, 0x18, 0x30, 0x02, 0xC6, 0x18 };
    uint16_t found   = GEN2_CLOCK_NONE;
    uint32_t found_a = 0;
    unsigned matches = 0;

    for (uint32_t a = 0; a + 11u <= 0x4000u; a++) {
        /* Cheap rejects first: this runs over the whole fixed bank. */
        if (gb->gb_rom_read(gb, a) != 0x4F) continue;       /* ld c,a      */
        if (gb->gb_rom_read(gb, a + 1u) != 0xFA) continue;  /* ld a,[nn]   */

        unsigned k = 0;
        while (k < 7u && gb->gb_rom_read(gb, a + 4u + k) == tail[k]) k++;
        if (k != 7u) continue;

        const uint16_t hour = (uint16_t)gb->gb_rom_read(gb, a + 2u)
                            | ((uint16_t)gb->gb_rom_read(gb, a + 3u) << 8);

        /* All four fields must land inside banked WRAM: day is one below the
         * hour and second two above, so clamp the hour to leave room. */
        if (hour < 0xD001u || hour > 0xDFFDu) continue;

        matches++;
        found   = (uint16_t)(hour - 1u);
        found_a = a;
    }

    /* Every ROM checked matched exactly once. Two matches means the signature
     * is not identifying THIS rom, and guessing would write garbage into a
     * save file -- refuse instead. */
    if (matches != 1u) return false;

    out->day      = found;
    out->hour     = (uint16_t)(found + 1u);
    out->min      = (uint16_t)(found + 2u);
    out->sec      = (uint16_t)(found + 3u);
    out->year     = 0;
    out->month    = 0;
    out->calendar = false;

    /* Does the day step feed a calendar? Prism's reads the accumulated day into
     * bc and then pulls a start year and month out of two more variables:
     *
     *   FA dl dh   ld a,[wStartDay]
     *   89 4F      adc c ; ld c,a
     *   88 91 47   adc b ; sub c ; ld b,a      <- 16-bit day in bc
     *   FA yl yh   ld a,[wStartYear]  ; 57 ld d,a
     *   FA ml mh   ld a,[wStartMonth] ; 5F ld e,a
     *
     * Anchored on the `89 4F 88 91 47` core, which is the part that cannot be
     * coincidence. Searched only just past the hour step, where it must live. */
    static const uint8_t cal[5] = { 0x89, 0x4F, 0x88, 0x91, 0x47 };
    for (uint32_t p = found_a + 8u; p + 13u <= found_a + 96u && p + 13u <= 0x4000u; p++) {
        unsigned k = 0;
        while (k < 5u && gb->gb_rom_read(gb, p + k) == cal[k]) k++;
        if (k != 5u) continue;
        if (gb->gb_rom_read(gb, p + 5u)  != 0xFA) continue;
        if (gb->gb_rom_read(gb, p + 8u)  != 0x57) continue;   /* ld d,a */
        if (gb->gb_rom_read(gb, p + 9u)  != 0xFA) continue;
        if (gb->gb_rom_read(gb, p + 12u) != 0x5F) continue;   /* ld e,a */

        const uint16_t y = (uint16_t)gb->gb_rom_read(gb, p + 6u)
                         | ((uint16_t)gb->gb_rom_read(gb, p + 7u) << 8);
        const uint16_t m = (uint16_t)gb->gb_rom_read(gb, p + 10u)
                         | ((uint16_t)gb->gb_rom_read(gb, p + 11u) << 8);
        if (y < WRAM_1_ADDR || y > 0xDFFFu) continue;
        if (m < WRAM_1_ADDR || m > 0xDFFFu) continue;

        out->year     = y;
        out->month    = m;
        out->calendar = true;
        break;
    }
    return true;
}

/* True when the loaded cart is a Gen 2 game whose clock this can sync. Used to
 * decide whether the menu row appears at all, so the action can never run
 * against a ROM it does not recognise. */
static bool gen2_clock_available(struct gb_s *gb) {
    gen2_clock_t blk;
    return gen2_clock_locate(gb, &blk);
}

/* Write one byte of WRAM bank 1.
 *
 * Deliberately NOT through __gb_write(): Gen 2 switches SVBK constantly (every
 * ROM checked does it hundreds of times), so whichever bank happens to be live
 * when the menu opens is unpredictable, while pokecrystal puts wStart* in
 * WRAMX BANK[1] unconditionally.
 *
 * The index matches the core's own convention, wramBankOffset = 0xD000 -
 * (bank << 12). It is also exactly the index the core uses for $D000-$DFFF in
 * non-CGB mode, so this is correct for DMG-mode Gold/Silver too. */
static void gen2_wram1_write(struct gb_s *gb, uint16_t addr, uint8_t val) {
    gb->wram[0x1000u + (addr - WRAM_1_ADDR)] = val;
}

/* Calendar variant (Prism): set the whole date, not just the time.
 *
 * The cartridge registers are zeroed first. That is not cosmetic -- the day
 * accumulator is a real 16-bit sum, bc = RTC_day + wStartDay, so it can never
 * come out SMALLER than the RTC day counter. With the counter already past 255
 * no value of the one-byte wStartDay could bring the date back, and it would
 * sit months ahead. Starting the counter from zero makes bc exactly wStartDay.
 *
 * Zeroing the time as well removes every carry between the fields, so each
 * offset is just the wall-clock field and there is no borrow to reason about.
 * The registers are ours (rtc.h drives them) and they resume ticking from zero
 * immediately, which is what the game's own clock reset would do anyway. */
static bool gen2_clock_sync_calendar(struct gb_s *gb, const gen2_clock_t *blk) {
    struct tm t;
    if (!mcp7940n_get_tm(RTC_I2C_PORT, &t)) return false;

    /* Keep the halt and day-overflow flags; zero the counter itself. */
    gb->rtc_real.reg.sec  = 0;
    gb->rtc_real.reg.min  = 0;
    gb->rtc_real.reg.hour = 0;
    gb->rtc_real.reg.yday = 0;
    gb->rtc_real.reg.high &= 0xC0u;
    gb->rtc_latched = gb->rtc_real;

    const int year = (t.tm_year + 1900) - GEN2_PRISM_YEAR_BASE;
    if (year < 0 || year > 255) return false;

    gen2_wram1_write(gb, blk->sec,   (uint8_t)t.tm_sec);
    gen2_wram1_write(gb, blk->min,   (uint8_t)t.tm_min);
    gen2_wram1_write(gb, blk->hour,  (uint8_t)t.tm_hour);
    /* Day remainder is 0-based (the display does `inc a`), so the Nth of the
     * month is N-1 days past the start of it. */
    gen2_wram1_write(gb, blk->day,   (uint8_t)(t.tm_mday - 1));
    gen2_wram1_write(gb, blk->year,  (uint8_t)year);
    gen2_wram1_write(gb, blk->month, (uint8_t)t.tm_mon);   /* already 0-based */

    printf("[gen2] calendar synced: %04d-%02d-%02d %02d:%02d:%02d "
           "(day@$%04X year@$%04X month@$%04X)\n",
           t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
           t.tm_hour, t.tm_min, t.tm_sec,
           blk->day, blk->year, blk->month);
    return true;
}

/* Point the game's clock at the system clock. Returns false and touches nothing
 * if the ROM is not recognised or the hardware RTC cannot be read. */
static bool gen2_clock_sync(struct gb_s *gb) {
    gen2_clock_t blk;
    if (!gen2_clock_locate(gb, &blk)) return false;

    if (blk.calendar) return gen2_clock_sync_calendar(gb, &blk);

    const uint16_t day_addr = blk.day;
    const uint32_t now = sd_wall_clock_unix();
    if (now == 0) return false;          /* no wall clock to sync to */

    /* What the game should end up showing. */
    const uint32_t tod    = now % 86400u;
    const uint32_t t_sec  = tod % 60u;
    const uint32_t t_min  = (tod / 60u) % 60u;
    const uint32_t t_hour = tod / 3600u;
    const uint32_t t_day  = ((now / 86400u) + GEN2_EPOCH_WEEKDAY_BIAS)
                            % GEN2_DAY_MODULUS;

    /* Where the cartridge counter currently stands. */
    const uint32_t r_day  = (uint32_t)gb->rtc_real.reg.yday
                          | ((uint32_t)(gb->rtc_real.reg.high & 0x01) << 8);
    const uint32_t r_hour = gb->rtc_real.reg.hour;
    const uint32_t r_min  = gb->rtc_real.reg.min;
    const uint32_t r_sec  = gb->rtc_real.reg.sec;

    /* FixTime adds wStart* to the registers field by field with carry, which is
     * plain mixed-radix addition -- so the offset is just (target - registers)
     * worked in seconds and split back out. wStartDay is one byte, so the whole
     * thing is modulo 256 days. */
    const uint64_t MOD    = 256ull * 86400ull;
    const uint64_t target = (uint64_t)t_day * 86400ull
                          + t_hour * 3600u + t_min * 60u + t_sec;
    const uint64_t cur    = ((uint64_t)r_day * 86400ull
                          + r_hour * 3600u + r_min * 60u + r_sec) % MOD;

    uint64_t diff = (target + MOD - cur) % MOD;

    const uint8_t o_sec  = (uint8_t)(diff % 60u); diff /= 60u;
    const uint8_t o_min  = (uint8_t)(diff % 60u); diff /= 60u;
    const uint8_t o_hour = (uint8_t)(diff % 24u); diff /= 24u;
    const uint8_t o_day  = (uint8_t)(diff & 0xFFu);

    gen2_wram1_write(gb, day_addr,      o_day);
    gen2_wram1_write(gb, day_addr + 1u, o_hour);
    gen2_wram1_write(gb, day_addr + 2u, o_min);
    gen2_wram1_write(gb, day_addr + 3u, o_sec);

    printf("[gen2] clock synced: wStart@$%04X = %u/%02u:%02u:%02u "
           "(target day %lu %02lu:%02lu:%02lu)\n",
           day_addr, o_day, o_hour, o_min, o_sec,
           (unsigned long)t_day, (unsigned long)t_hour,
           (unsigned long)t_min, (unsigned long)t_sec);
    return true;
}

#endif /* GEN2_CLOCK_H */
