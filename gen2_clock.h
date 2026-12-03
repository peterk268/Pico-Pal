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

static uint8_t gen2_wram1_read(struct gb_s *gb, uint16_t addr) {
    return gb->wram[0x1000u + (addr - WRAM_1_ADDR)];
}

/* Run the game's own FixTime and report the time it is currently DISPLAYING.
 *
 * This is what makes the sync automatic: the offsets are readable and the
 * registers are ours, so the displayed time is computable exactly -- there is
 * no need to ask the player what the game shows.
 *
 * `day` is the raw accumulator: the day counter for a vanilla cart, and the
 * input to the calendar walk for Prism. */
typedef struct { uint8_t sec, min, hour; uint32_t day; } gen2_shown_t;

static void gen2_clock_shown(struct gb_s *gb, const gen2_clock_t *blk,
                             gen2_shown_t *out) {
    const uint32_t r_day = (uint32_t)gb->rtc_real.reg.yday
                         | ((uint32_t)(gb->rtc_real.reg.high & 0x01) << 8);

    uint32_t s = (uint32_t)gen2_wram1_read(gb, blk->sec)  + gb->rtc_real.reg.sec;
    uint32_t c = (s >= 60u); s %= 60u;
    uint32_t m = (uint32_t)gen2_wram1_read(gb, blk->min)  + gb->rtc_real.reg.min + c;
    c = (m >= 60u); m %= 60u;
    uint32_t h = (uint32_t)gen2_wram1_read(gb, blk->hour) + gb->rtc_real.reg.hour + c;
    c = (h >= 24u); h %= 24u;

    out->sec  = (uint8_t)s;
    out->min  = (uint8_t)m;
    out->hour = (uint8_t)h;
    out->day  = (uint32_t)gen2_wram1_read(gb, blk->day) + r_day + c;
}

/* How far the game's clock may drift from the wall clock before it counts as a
 * broken offset. The rate is exact, so any real gap means a bad offset; this is
 * only slack for the read landing a moment either side of a second. */
#define GEN2_CLOCK_TOLERANCE_S 120u

/* The wall clock as broken-down fields, for free -- no I2C, no printf.
 *
 * gb_rtc_wall_now() returns what sd_wall_clock_unix() produced via mktime() on
 * the MCP7940N's LOCAL fields. There is no timezone on this target, so gmtime()
 * inverts that exactly and hands back the same local fields. */
static bool gen2_wall_tm(struct tm *out) {
    const uint32_t now = gb_rtc_wall_now();
    if (now == 0) return false;
    const time_t tt = (time_t)now;
    const struct tm *tp = gmtime(&tt);
    if (!tp) return false;
    *out = *tp;
    return true;
}

/* Is the game showing something other than the system clock? */
static bool gen2_clock_is_wrong(struct gb_s *gb, const gen2_clock_t *blk) {
    struct tm t;
    if (!gen2_wall_tm(&t)) return false;                    /* no reference */

    gen2_shown_t g;
    gen2_clock_shown(gb, blk, &g);

    /* Time of day, compared the short way round midnight. */
    const int32_t want = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    const int32_t have = g.hour * 3600 + g.min * 60 + g.sec;
    int32_t d = want - have;
    if (d < 0) d += 86400;
    if (d > 43200) d -= 86400;
    if (d < 0) d = -d;
    if ((uint32_t)d > GEN2_CLOCK_TOLERANCE_S) return true;

    if (blk->calendar) {
        /* Prism: walk the accumulator through the calendar exactly as the ROM
         * does at $351B and compare the real date. */
        int year  = gen2_wram1_read(gb, blk->year);
        int month = gen2_wram1_read(gb, blk->month);
        uint32_t rest = g.day;
        for (unsigned guard = 0; guard < 4096u; guard++) {
            const bool leap = (year != 100 && year != 200) && ((year & 3) == 0);
            static const uint8_t len[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
            uint32_t dim = len[month % 12];
            if (leap && (month % 12) == 1) dim = 29u;
            if (rest < dim) break;
            rest -= dim;
            if (++month >= 12) { month = 0; year++; }
        }
        return (year  != (t.tm_year + 1900) - GEN2_PRISM_YEAR_BASE)
            || (month != t.tm_mon)
            || (rest  != (uint32_t)(t.tm_mday - 1));
    }

    /* Vanilla has no date, only the weekday it derives as day % 7 (0 = Sunday);
     * tm_wday uses the same origin. Mask to 8 bits first -- vanilla FixTime
     * stores wCurDay with a plain `ld [wCurDay],a` and drops the high bit, and
     * 256 % 7 != 0 so an unmasked sum gives a different weekday. (Prism keeps
     * the full 16-bit value, which is why only this branch masks.) */
    return ((g.day & 0xFFu) % 7u) != (uint32_t)t.tm_wday;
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
    if (!gen2_wall_tm(&t)) return false;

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
/* Located once per ROM launch -- the scan is cheap but not free, and the poll
 * below runs forever. */
static gen2_clock_t g_gen2_blk;
static bool         g_gen2_ok = false;

/* ---- Settling fast, instead of on the next lazy poll --------------------
 *
 * The steady-state poll below deliberately runs slowly (5 s, two readings).
 * That is right for the case it exists for -- a save whose offset quietly went
 * bad -- and wrong for the two moments where the offset becomes live all at
 * once: a state load, and the player picking Continue. Both used to take up to
 * three poll intervals to show the right time, which reads as "the clock takes
 * a while to update" (it was instant back when sync_gb_rtc() jammed the wall
 * clock straight into the cartridge registers -- the thing that broke Prism and
 * Crystal, so it is not coming back).
 *
 * So the poll is ARMED at those moments and runs at GEN2_POLL_FAST_US until it
 * has settled. Two triggers, because the two moments look different:
 *
 *   - gen2_clock_arm(): an explicit event we can see from outside -- ROM
 *     launch, and a save state being restored (the state carries rtc_real, so
 *     the displayed time can move without wStart* changing at all).
 *   - the block watch: wStart* changing under us. The game itself never writes
 *     it during play -- FixTime only writes wCur* -- so a change means the save
 *     was just copied into WRAM (Continue) or the game re-based its own clock.
 *     There is no other signal for that moment; this is what the comment on
 *     gen2_clock_poll() means by "settles the moment the save is live".
 *
 * The watch is four WRAM byte reads (six on Prism) per frame, off an array
 * already in SRAM. */
#define GEN2_POLL_FAST_US 250000ull

static uint8_t  g_gen2_snap[6];
static bool     g_gen2_snap_ok = false;
static bool     g_gen2_fast    = false;

/* Snapshot the offset block so the watch has a baseline. Called after every
 * deliberate write to it as well, so our own sync never re-triggers. */
static void gen2_snap_take(struct gb_s *gb) {
    const gen2_clock_t *b = &g_gen2_blk;
    g_gen2_snap[0] = gen2_wram1_read(gb, b->day);
    g_gen2_snap[1] = gen2_wram1_read(gb, b->hour);
    g_gen2_snap[2] = gen2_wram1_read(gb, b->min);
    g_gen2_snap[3] = gen2_wram1_read(gb, b->sec);
    if (b->calendar) {
        g_gen2_snap[4] = gen2_wram1_read(gb, b->year);
        g_gen2_snap[5] = gen2_wram1_read(gb, b->month);
    }
    g_gen2_snap_ok = true;
}

static bool gen2_snap_changed(struct gb_s *gb) {
    const gen2_clock_t *b = &g_gen2_blk;
    if (!g_gen2_snap_ok) return true;
    return g_gen2_snap[0] != gen2_wram1_read(gb, b->day)
        || g_gen2_snap[1] != gen2_wram1_read(gb, b->hour)
        || g_gen2_snap[2] != gen2_wram1_read(gb, b->min)
        || g_gen2_snap[3] != gen2_wram1_read(gb, b->sec)
        || (b->calendar && (g_gen2_snap[4] != gen2_wram1_read(gb, b->year)
                         || g_gen2_snap[5] != gen2_wram1_read(gb, b->month)));
}

/* Poll on the next frame, and keep polling fast until the clock checks out.
 *
 * Safe to call when this is not a Gen 2 ROM -- the poll's own gates still hold
 * -- which is why the save-state path can call it unconditionally. */
static uint64_t g_gen2_next_us = 0;
static uint8_t  g_gen2_strikes = 0;

void gen2_clock_arm(void) {
    g_gen2_fast    = true;
    g_gen2_next_us = 0;   /* check on the next frame, not in 5 s */
    g_gen2_strikes = 0;
}

void gen2_clock_init(struct gb_s *gb) {
    g_gen2_ok      = gen2_clock_locate(gb, &g_gen2_blk);
    g_gen2_snap_ok = false;   /* new ROM: the old baseline means nothing */
    gen2_clock_arm();
    if (g_gen2_ok) {
        printf("[gen2] clock block @$%04X%s\n", g_gen2_blk.day,
               g_gen2_blk.calendar ? " (calendar)" : "");
    }
}

/* Only ever reached from gen2_clock_poll(), which has already established
 * g_gen2_ok -- so the block is located and there is no fallback to make. (It
 * used to re-locate here for the in-game menu row, which no longer exists.) */
static bool gen2_clock_sync(struct gb_s *gb) {
    const gen2_clock_t blk = g_gen2_blk;

    if (blk.calendar) return gen2_clock_sync_calendar(gb, &blk);

    const uint16_t day_addr = blk.day;
    /* The CACHED wall clock, deliberately, not sd_wall_clock_unix(): that is a
     * bounded but BLOCKING I2C transaction (up to 50 ms, ~3 frames) and this
     * runs from the frame loop -- the cost the comment on gen2_clock_poll()
     * below says was taken out.
     *
     * It also has to be the same source gen2_clock_is_wrong() used to trigger
     * us. When they differ the check and the repair disagree, and a failed I2C
     * read here returns 0 and bails while the cached clock keeps the check
     * firing -- a silent retry every poll interval, forever. */
    const uint32_t now = gb_rtc_wall_now();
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

/* Keep the game's clock on the system clock, with no menu item and nothing for
 * the player to do.
 *
 * Only a WRONG OFFSET can put these out of step. The rate is already exact --
 * rtc.h credits one cart second per real second, and a Settings clock edit moves
 * the registers, which carries the displayed time with it. So this fires for a
 * save whose offset was already bad (an old backup, a save from another device,
 * or one the game's own clock reset was used on) and is otherwise silent.
 *
 * WHY THIS POLLS INSTEAD OF CHECKING ONCE AT BOOT
 *
 * A boot-time check cannot work: at ROM launch the game has not copied its save
 * out of SRAM into WRAM yet -- that happens when the player picks Continue --
 * so the offsets are whatever the previous game left behind. The check has to
 * run after that, and there is no signal for it, so it runs on a timer and
 * settles the moment the save is live.
 *
 * It is genuinely costless: gb_rtc_wall_now() is the cached wall clock plus a
 * monotonic subtract, then a handful of WRAM byte reads and integer maths. No
 * I2C, no printf. (It originally called mcp7940n_get_tm() and that was NOT
 * costless -- a blocking I2C transaction plus a ~50-character printf, about a
 * quarter of a frame over UART every interval, and log spam with it.) */
#define GEN2_POLL_INTERVAL_US 5000000ull

void gen2_clock_poll(struct gb_s *gb) {
    if (!g_gen2_ok || !g_gen2_auto_clock) return;

    /* Only while the hardware RTC is actually driving the registers. Everything
     * below assumes the RATE is exact and so any gap must be a bad offset --
     * true only on the wall-clock path. With rtc_external clear the registers
     * run off emulated cycles, which drift in turbo and through SD reads, and
     * this would "repair" that drift by rewriting wStart* every couple of
     * minutes forever.
     *
     * NOT redundant with the wall-clock check inside gen2_clock_is_wrong():
     * sync_gb_rtc() refreshes the cached sample unconditionally (main.c), so
     * gb_rtc_wall_now() hands back a perfectly good time even for a cart whose
     * header has no timer bit -- which is exactly the case this guards. */
    if (!gb->rtc_external) return;

    /* A halted cartridge clock does not tick -- gb_rtc_advance_seconds()
     * returns early on bit 6 -- so the registers sit still while the wall clock
     * runs on. The gap that opens up is the HALT, not a bad offset, and
     * "repairing" it rewrites wStart* every couple of minutes for as long as
     * the halt lasts (and on Prism zeroes the cart registers each time). Gen 2
     * clears the bit on boot, so this only covers the window before it does. */
    if (gb->rtc_real.reg.high & 0x40) return;

    /* The offset block changing is the one signal that the save just became
     * live (Continue), so it is checked every frame rather than on the poll
     * interval -- waiting 5 s to notice would defeat the point of reacting. */
    if (gen2_snap_changed(gb)) {
        gen2_snap_take(gb);
        gen2_clock_arm();
    }

    const uint64_t now_us = time_us_64();
    if (now_us < g_gen2_next_us) return;
    g_gen2_next_us = now_us + (g_gen2_fast ? GEN2_POLL_FAST_US
                                           : GEN2_POLL_INTERVAL_US);

    if (!gen2_clock_is_wrong(gb, &g_gen2_blk)) {
        g_gen2_strikes = 0;
        g_gen2_fast    = false;   /* settled: back to the lazy cadence */
        return;
    }

    /* Two readings apart before acting. FixDays re-bases wStartDay against the
     * registers, and catching that mid-flight would read a half-updated pair.
     * Still two readings while armed -- only the gap between them shrinks, and
     * 250 ms is ~15 frames, far longer than the routine takes to finish. */
    if (++g_gen2_strikes < 2u) return;
    g_gen2_strikes = 0;

    /* Drop back to the lazy cadence whatever happened. A sync that FAILS (no
     * wall clock, or Prism's year out of range) must not leave the fast poll
     * spinning on a repair that cannot work. */
    g_gen2_fast = false;
    if (gen2_clock_sync(gb)) {
        /* We just wrote the block; re-baseline so the watch does not read our
         * own write as the game moving its clock. */
        gen2_snap_take(gb);
    }
}

#endif /* GEN2_CLOCK_H */
