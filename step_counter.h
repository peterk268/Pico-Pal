#ifndef STEP_COUNTER_H
#define STEP_COUNTER_H

/* ============================================================
 * Daily step counter (built on the IMU hardware pedometer, see imu.h).
 *
 * The LSM6DSO counts steps itself; we just sample its running 16-bit counter,
 * accumulate deltas into a software daily total, roll the total over at local
 * midnight (date change via the on-chip AON timer, which main.c seeds from the
 * MCP7940N RTC at boot), and persist to a tiny steps.bin so it survives a
 * power-off — the IMU zeroes its count when the 3V3 rail drops (see
 * [[project_power_hold]]).
 *
 * Counting is ALWAYS on (enabled at boot); the total is displayed only in the
 * top bar, which update_status_label() (sd.h) alternates every few seconds
 * between "time + battery" and "N steps" — so it shows on the home screen, ROM
 * selector, in-game menu, and Music now-playing without any per-screen work.
 *
 * I2C is barely touched: sampling is throttled to STEP_SAMPLE_MIN_US, and each
 * sample is a single bank-switched 2-byte IMU read — the date check is a free
 * on-chip AON register read, never an RTC bus transaction. SD is written ONLY
 * at the shutdown paths (panel already torn down) so we never trigger the SD-op
 * display glitch ([[project_shutdown_lcd_sd_xip]]) mid-gameplay.
 *
 * Requires (include AFTER these): settings.h (SETTINGS_DIR), sd.h (sd_card_t,
 * ensure_settings_dir), rtc.h (pico/aon_timer.h), imu.h (imu_pedo_read_raw).
 * g_step_total_today / g_step_ready live in global.h (needed before sd.h).
 * ============================================================ */

#define STEP_FILE_PATH        SETTINGS_DIR "/steps.bin"
#define STEP_MAGIC            0x50455453u   /* 'STEP' (LE) */

/* Sample the HW counter at most this often. Keeps the shown total fresh and the
 * 16-bit HW counter far from wrapping (65535 steps in 15 s is impossible), while
 * costing one tiny I2C read per window. */
#ifndef STEP_SAMPLE_MIN_US
#define STEP_SAMPLE_MIN_US    (5ULL * 1000000ULL)
#endif

typedef struct {
    uint32_t magic;
    uint32_t count;   /* steps so far on the {year,mon,mday} below */
    uint16_t year;    /* struct tm tm_year (years since 1900) */
    uint8_t  mon;     /* struct tm tm_mon  (0..11) */
    uint8_t  mday;    /* struct tm tm_mday (1..31) */
} step_file_t;

/* --- runtime state (the two shared globals are defined in global.h) --- */
static uint16_t s_step_last_hw        = 0;       /* last raw HW counter read */
static bool     s_step_hw_seeded      = false;   /* baseline established? */
static uint16_t s_step_cur_year       = 0xFFFF;  /* day the total belongs to */
static uint8_t  s_step_cur_mon        = 0xFF;
static uint8_t  s_step_cur_mday       = 0xFF;
static uint64_t s_step_next_sample_us = 0;

/* Read today's date from the on-chip AON timer — a register read, no I2C. The
 * AON timer is seeded from the MCP7940N at boot (sync_aon_from_mcp7940n in
 * main.c) and re-synced whenever the user edits the time, so it carries the
 * same wall-clock FatFs uses for SD file timestamps. Returns false if the AON
 * timer isn't running (RTC was unreadable at boot); the caller then leaves the
 * day identity untouched. Keyed on Y/M/D (tm_yday is not guaranteed populated). */
static inline bool step_get_today(uint16_t *year, uint8_t *mon, uint8_t *mday) {
    struct tm t;
    if (!aon_timer_get_time_calendar(&t)) return false;
    *year = (uint16_t)t.tm_year;
    *mon  = (uint8_t)t.tm_mon;
    *mday = (uint8_t)t.tm_mday;
    return true;
}

/* Sample the pedometer now (unthrottled). Accumulates the HW delta into the
 * daily total and resets it at a date rollover. Cheap but call via
 * step_counter_tick() in hot paths; call directly right before a shutdown save
 * so the persisted total is exact at power-off. */
void step_counter_sample(void) {
    uint16_t hw;
    if (!imu_pedo_read_raw(&hw)) return;   /* pedometer not up yet */

    /* First read establishes the HW baseline — the software total (loaded from
     * SD) is the source of truth, so we don't fold in the pre-existing HW value. */
    if (!s_step_hw_seeded) { s_step_last_hw = hw; s_step_hw_seeded = true; }
    uint16_t delta = (uint16_t)(hw - s_step_last_hw);   /* wrap-safe (uint16 math) */
    s_step_last_hw = hw;

    /* Midnight rollover: a new date starts a fresh daily total. The delta
     * straddling midnight is tiny; fold it into the new day. AON read = cheap
     * on-chip registers, so no throttling needed beyond the sample throttle. */
    uint16_t y; uint8_t mo, d;
    if (step_get_today(&y, &mo, &d)) {
        if (y != s_step_cur_year || mo != s_step_cur_mon || d != s_step_cur_mday) {
            g_step_total_today = 0;
            s_step_cur_year = y; s_step_cur_mon = mo; s_step_cur_mday = d;
        }
    }

    g_step_total_today += delta;
    g_step_ready = true;

#if IMU_PEDO_DEBUG
    { int16_t ax = 0, ay = 0, az = 0; imu_read_accel_raw(&ax, &ay, &az);
      long m2 = (long)ax*ax + (long)ay*ay + (long)az*az;
      printf("[PEDO] sample: raw_hw=%u delta=%u total_today=%lu | accel x=%d y=%d z=%d mag2=%ld\n",
             (unsigned)hw, (unsigned)delta, (unsigned long)g_step_total_today, ax, ay, az, m2); }
#endif
}

/* Throttled sampler for hot paths (called from update_status_label). Samples at
 * most once per STEP_SAMPLE_MIN_US. */
void step_counter_tick(void) {
    uint64_t now = time_us_64();
    if (now < s_step_next_sample_us) return;
    s_step_next_sample_us = now + STEP_SAMPLE_MIN_US;
    step_counter_sample();
}

/* Boot: start the hardware pedometer and resume today's total from steps.bin.
 * Call once after the RTC is set and the SD card is usable. Safe if either the
 * IMU or SD is absent (total simply starts at 0). */
void step_counter_load(void) {
    imu_pedo_ensure_ready();   /* begin counting in HW from now (lazy/idempotent) */

    uint16_t y = 0; uint8_t mo = 0, d = 0;
    bool have_today = step_get_today(&y, &mo, &d);
    if (have_today) { s_step_cur_year = y; s_step_cur_mon = mo; s_step_cur_mday = d; }

    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) return;

    step_file_t f = {0};
    FIL fil; UINT br = 0;
    if (f_open(&fil, STEP_FILE_PATH, FA_READ) == FR_OK) {
        f_read(&fil, &f, sizeof(f), &br);
        f_close(&fil);
        /* Resume only if the stored day matches today; otherwise it's a new day
         * (or the RTC is unreadable) and we start fresh at 0. */
        if (br == sizeof(f) && f.magic == STEP_MAGIC && have_today &&
            f.year == y && f.mon == mo && f.mday == d) {
            g_step_total_today = f.count;
        }
    }
    f_unmount(pSD->pcName);
}

/* Persist the current daily total. Cheap; intended for the shutdown paths
 * (power-off / battery-die) where the panel is already down. Does NOT tear down
 * the display itself, so do not call it while core1 is scanning out a live frame
 * (SD traffic there causes white-line glitches). */
void step_counter_save(void) {
    if (!g_step_ready) return;   /* never sampled -> nothing meaningful to store */

    step_file_t f = {
        .magic = STEP_MAGIC,
        .count = g_step_total_today,
        .year  = s_step_cur_year,
        .mon   = s_step_cur_mon,
        .mday  = s_step_cur_mday,
    };

    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) return;
    if (!ensure_settings_dir()) { f_unmount(pSD->pcName); return; }

    FIL fil; UINT bw = 0;
    if (f_open(&fil, STEP_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        f_write(&fil, &f, sizeof(f), &bw);
        f_close(&fil);
    }
    f_unmount(pSD->pcName);
}

#endif /* STEP_COUNTER_H */
