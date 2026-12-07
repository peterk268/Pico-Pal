// ===================================================================
// Bus-tolerant f_read, shared by every decoder read path (the dr_mp3/
// dr_wav/dr_flac callbacks in mp3.h and the m4a.h packet reads). A
// transient SPI error (rare CRC hiccup at 24MHz) used to return br=0
// with the FRESULT ignored, and the decoders treat 0 bytes as EOF —
// the track silently ended. The SD driver already retries at block
// level; this adds one seek-back retry across the full read. A
// repeated hard failure still returns 0 so the playback loop advances
// instead of hanging. Outside the ENABLE_SDCARD gate: mp3.h/m4a.h are
// included unconditionally and only need ff.h (via sdcard.h).
// ===================================================================
static UINT fatfs_read_retry(FIL *f, void *dst, UINT len) {
    UINT br = 0;
    FSIZE_t pos = f_tell(f);
    FRESULT fr = f_read(f, dst, len, &br);
    if (fr == FR_OK) return br;
    printf("E f_read err %d @%lu len %u -> seek-back retry\n",
           fr, (unsigned long)pos, (unsigned)len);
    br = 0;
    if (f_lseek(f, pos) != FR_OK) return 0;
    if (f_read(f, dst, len, &br) != FR_OK) return 0;
    return br;
}

#if ENABLE_SDCARD
#include <ctype.h>
#include <stddef.h>   // offsetof (tolerant system-settings read)
/**
 * Load a save file from the SD card
 */

#define MAX_FILES 9

// The ROM picker's "Play Cartridge" row (ENABLE_CART_PORT): row 0 of page 1,
// ahead of every ROM. It travels through the page array like any other entry,
// so paging, the cursor and the redraw need no second list -- the leading \x01
// is what keeps it from ever being mistaken for a path (no filename starts with
// a control byte), and what the label is drawn without.
#define ROM_ROW_PLAY_CART "\x01" "Play Cartridge"
static inline bool rom_row_is_cart(const char *row) { return row && row[0] == '\x01'; }

static lv_obj_t *rom_list;
static uint16_t num_page = 0;
static uint16_t num_file = 0;
static char (*filename)[256] = NULL;
static uint16_t selected = 0;

static bool sd_filename_init(void) {
    if (filename) return true;
    filename = (char (*)[256])malloc(MAX_FILES * 256);
    if (!filename) {
        printf("filename malloc fail\n");
        return false;
    }
    memset(filename, 0, MAX_FILES * 256);
    return true;
}

uint16_t sd_prev_lcd_led_duty_cycle;

void set_sd_busy(bool is_sd_busy) {
    // Atomic read current state
    bool cur = __atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE);
    if (cur == is_sd_busy) {
        return; // No change
    }

    // Publish new state
    __atomic_store_n(&sd_busy, is_sd_busy, __ATOMIC_RELEASE);
   
    // Wake core1 from parked state regardless so it can observe the new state immediately
#if ENABLE_DOORBELL
    // Doorbell can be unclaimed during deep sleep transitions.
    if (doorbell_setup && g_core1_db != 0xFF) {
        multicore_doorbell_set_other_core(g_core1_db);
    }
#endif
    // Sometimes just one send event isn't enought to wake core1 from wfe.. zzz
    __sev(); __sev();

    if (sd_busy) {
        // Keep the backlight on for an image-holding freeze (see lcd_keep_alive).
        if (!lcd_keep_alive) {
            sd_prev_lcd_led_duty_cycle = lcd_led_duty_cycle;
            // LCD LED off
            decrease_lcd_brightness(MAX_BRIGHTNESS);
            // sleep_ms(20);
        }
    } else {
        sleep_ms(20); // waiting the 16.7ms to let a frame be output to the lcd.
        if (!lcd_keep_alive)
            increase_lcd_brightness(sd_prev_lcd_led_duty_cycle);
    }
}


// Call right before release_power() at the end of a save->power-off sequence.
// Confirms the SD card finished its internal programming/FTL commit so cutting
// Vcc doesn't corrupt the FAT (the slow-card-until-First-Aid symptom). Poll the
// card via CMD13; if it doesn't report ready in time, fall back to a fixed
// delay. A small unconditional margin covers post-busy FTL housekeeping that the
// SPI busy line doesn't expose. Safe to call after f_unmount: the card stays
// initialized and, in power-off paths, the LCD is held off so SPI0 is free.
void sd_settle_for_power_off(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    if (sd_card_wait_idle(pSD, 500)) {
        sleep_ms(15);   // small FTL-commit margin beyond the busy line
    } else {
        printf("W SD not idle before power off; using fallback delay\n");
        sleep_ms(100);  // fallback if the card never reported ready
    }
}

// ============================================================================
// Mount the card, recovering a wedged one instead of losing the whole boot.
//
// ROOT CAUSE this exists for (UART-confirmed 2026-08-21): an RX FIFO overrun
// (`ror=1`) during the launcher's bg.png read times out spi_transfer while the
// card is mid-way through streaming a 512-byte block. The card keeps clocking
// out the rest of that block, so every command after it lands in the data
// stream -- "No response CMD:17" x4, then "Illegal command CMD:17 response
// 0x5". spi_recover_after_timeout() fixes the RP2350's DMA channels but NOTHING
// resynchronized the CARD, and sd_init() is a no-op once it has succeeded --
// so the card stayed dead for the REST OF THE BOOT. That is the "default
// wallpaper + No games found + Photos says no SD card" report: one dropped byte
// took out every SD consumer until the next reboot.
//
// The driver now marks the card uninitialized when a read exhausts its retries
// on the bus (sd_card.c). This is the other half: force that re-init between
// attempts and give the card a moment, so the next f_mount() does the full
// CMD0/CMD8/ACMD41 bring-up -- exactly what the reboot was doing by hand.
//
// `who` names the caller in the log. Returns true if the volume is mounted.
// ============================================================================
#ifndef SD_MOUNT_ATTEMPTS
#define SD_MOUNT_ATTEMPTS 3
#endif

static bool sd_mount_retry(const char *who) {
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = FR_DISK_ERR;
    for (int attempt = 1; attempt <= SD_MOUNT_ATTEMPTS; attempt++) {
        fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
        if (FR_OK == fr) {
            if (attempt > 1) printf("[sd] %s: mounted on attempt %d\n", who, attempt);
            return true;
        }
        printf("[sd] %s: f_mount -> %s (%d), attempt %d/%d\n",
               who, FRESULT_str(fr), fr, attempt, SD_MOUNT_ATTEMPTS);
        if (attempt == SD_MOUNT_ATTEMPTS) break;
        // Full bring-up next time round, plus a short settle: a card that was
        // interrupted mid-block needs the bus quiet before CMD0 will take.
        sd_mark_uninitialized(pSD);
        watchdog_update();
        sleep_ms(30 * attempt);
        watchdog_update();
    }
    printf("[sd] %s: mount FAILED after %d attempts (%s)\n",
           who, SD_MOUNT_ATTEMPTS, FRESULT_str(fr));
    return false;
}

typedef enum {
    SAVE_BATTERY,   // .sav
    SAVE_STATE,     // .sta
    SAVE_SCREENSHOT // .png
} save_type_t;

/**
 * Build a full save path for a ROM, supporting battery saves, states, and screenshots.
 *
 * @param rom_filename  The ROM filename
 * @param type          The type of save
 * @param slot          For battery: battery slot (0=default save.sav)
 *                      For state/screenshot: state/screenshot number
 * @param out_path      Buffer to store the resulting full path
 * @param out_path_size Size of out_path buffer
 * @return 0 on success, non-zero on error
 */
/* THE save-folder naming rule, in one place.
 *
 * Keep [A-Za-z0-9_-], turn every other BYTE into '_'. Byte-wise is deliberate:
 * a filename is UTF-8 here (FF_LFN_UNICODE 2), so an accented character is two
 * bytes and becomes two underscores. Ugly, but the only property that actually
 * matters is that it is DETERMINISTIC and that everyone agrees on it --
 * the cartridge dumper builds a save folder with this same rule on the ESP side,
 * and if the two ever disagree, dumped saves land in a folder the emulator never
 * opens (docs/cart-dumping.md §8.2).
 *
 * Factored out of build_save_path() so there is exactly one copy on this chip.
 */
static void sd_sanitise_name(const char *in, char *out, size_t out_size) {
    size_t o = 0;
    if (!out || out_size == 0) return;
    while (in && *in && o + 1 < out_size) {
        const char c = *in++;
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-';
        out[o++] = keep ? c : '_';
    }
    out[o] = '\0';
}

/* THE ROM-FILENAME naming rule, which is NOT the folder rule above.
 *
 * A save FOLDER has to survive being compared byte-for-byte by two different
 * chips, so it is deliberately reduced to [A-Za-z0-9_-]. A ROM FILE has no such
 * requirement -- it is only ever opened by path -- so there is no reason to turn
 * "POKEMON RED" into "POKEMON_RED" on the card. Spaces are perfectly legal in a
 * FAT long filename, every other ROM on the card has them, and a dump that comes
 * off looking like a filename nobody would have typed is the thing this fixes.
 *
 * What still gets replaced is only what a filesystem genuinely cannot take:
 * control bytes and the nine characters FAT reserves. Bytes >= 0x80 pass through
 * untouched -- both FatFs ends are UTF-8 (FF_LFN_UNICODE 2 / CONFIG_FATFS_API_
 * ENCODING_UTF_8), so an accented release name survives the round trip.
 *
 * '.' is replaced even though FAT allows it: the extension is split with
 * strrchr(), so an embedded dot in a base name is a hazard for no gain.
 *
 * Trailing spaces and dots are TRIMMED, not replaced -- FAT cannot store a name
 * ending in either, and a cartridge header pads its 16-byte title with spaces.
 *
 * The pair is the contract: the ROM is named with THIS rule, its save folder is
 * sd_sanitise_name() of that name. build_save_path() below is what enforces it,
 * and the cartridge dumper mirrors both (docs/cart-dumping.md 8.2).
 */
static void sd_pretty_name(const char *in, char *out, size_t out_size) {
    size_t o = 0;
    if (!out || out_size == 0) return;
    while (in && *in && o + 1 < out_size) {
        const unsigned char c = (unsigned char)*in++;
        const bool illegal = (c < 0x20) || c == 0x7F ||
                             c == '"' || c == '*' || c == '/' || c == ':' ||
                             c == '<' || c == '>' || c == '?' || c == '\\' ||
                             c == '|' || c == '.';
        out[o++] = illegal ? '_' : (char)c;
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = '\0';
}

/* Save FOLDER to use instead of the one the ROM's filename names, for the
 * battery save and save states only. Empty = the normal rule.
 *
 * Set by Play Cartridge's "Run cart save on its own" (cart_app.h), which plays
 * the cartridge's save WITHOUT touching the SD playthrough of the same game. It
 * has to cover the states as well as the .sav: a state carries its own copy of
 * cart RAM, so one written into the SD folder would bring the cartridge's save
 * back over the SD one the next time it is loaded. Screenshots are not
 * playthrough state and stay with the game.
 *
 * Cleared at the top of every load_cart_rom_file(), so it can only ever apply
 * to the session that set it. */
static char g_save_dir_override[256] = "";

/* ---- Sleep backup ---------------------------------------------------------
 *
 * Sleep is a pause, not a save. It still has to put the game on the card --
 * the device can crash, be reset, or lose its battery while asleep, and cart
 * RAM does not survive any of those -- but writing it over save.sav/state0.sta
 * made "Exit Game w/o Save" after a nap a lie: the nap had already saved.
 *
 * So sleep writes BESIDE the real files, while g_save_to_sleep_backup steers
 * build_save_path():
 *   save.sav    -> sleep.sav
 *   state0.sta  -> sleep.sta
 * Then, in RAM, g_sleep_backup_sav / _sta say "this session has one".
 *   - Any real save (Save Game, Select+B, Exit & Save, Restart, switch-off,
 *     low battery) writes the real file, then deletes the backup.
 *   - Exit Game w/o Save deletes the backup, so the card is as it was before.
 *   - The session never comes back (crash, reset, dead battery): the backup is
 *     still on the card, and the next load of that game promotes it over the
 *     real file before anything reads a save (sleep_backup_promote, from
 *     load_cart_rom_file). That is the "set in stone".
 * Play Cartridge sessions keep the old commit-on-sleep (in_game_menu.h): their
 * save also lives on the cartridge, which is written from the real .sav. */
static bool g_save_to_sleep_backup = false;
static bool g_sleep_backup_sav = false;
static bool g_sleep_backup_sta = false;

/* The rest of what a switch-off while PLAYING leaves: the picker's frame and
 * the resume pointer (+ its tilt) on that game. Sleep moves neither -- Exit w/o
 * Save must find them as they were -- so the nap writes them beside the real
 * ones too:
 *   <dir>/last_exit.rgb565        -> <dir>/sleep_exit.rgb565
 *   system.bin's resume pointer   -> SLEEP_NAP_MARK_PATH (tilt byte + ROM name)
 * The mark goes down LAST, so it means the nap's files are all on the card.
 * The discard deletes both. A mark still there at boot is a nap the session
 * never came back from (switched off asleep): sleep_nap_adopt() makes it the
 * resume game, and sleep_backup_promote() moves its frame with its state. */
#define ROM_SELECTOR_BG_NAME "last_exit.rgb565"
#define SLEEP_EXIT_BG_NAME   "sleep_exit.rgb565"
#define SLEEP_NAP_MARK_PATH  SETTINGS_DIR "/sleep_nap.bin"

int build_save_path(const char *rom_filename, save_type_t type, int slot, char *out_path, size_t out_path_size) {
    static char folder[256];
    static char folder_name[256];

    // Key the save folder off the ROM's BASENAME, not its full relative path, so
    // a game's saves don't depend on where the ROM lives. "GBC/Pokemon.gb" and a
    // root "Pokemon.gb" both map to "Pokemon" — moving a ROM root<->GBC/ keeps its
    // save, and same-named copies share one. (Root ROMs are unchanged: a root
    // file's basename IS its filename, so existing saves keep their folders.)
    // Without this, sanitizing the '/' produced "GBC_Pokemon" — a separate, ugly
    // folder whose only payoff (distinct saves for same-named ROMs) the picker
    // can't even surface, since it shows the basename for both.
    const char *base = basename_from_path(rom_filename);

    // Copy ROM basename and strip extension
    strncpy(folder_name, base, sizeof(folder_name));
    folder_name[sizeof(folder_name)-1] = 0;
    char *dot = strrchr(folder_name, '.');
    if(dot) *dot = 0;

	static char safe_name[256];
	if ((type == SAVE_BATTERY || type == SAVE_STATE) && g_save_dir_override[0]) {
		snprintf(safe_name, sizeof(safe_name), "%s", g_save_dir_override);
	} else {
		sd_sanitise_name(folder_name, safe_name, sizeof(safe_name));
	}
	printf("Creating folder: %s/Saves/%s\n", emu_dir(), safe_name);


    // Build folder path: <system dir>/Saves/<game> (emu_core.h)
    snprintf(folder, sizeof(folder), "%s/Saves/%s", emu_dir(), safe_name);

	char saves_dir[24];
	snprintf(saves_dir, sizeof(saves_dir), "%s/Saves", emu_dir());
	f_mkdir(emu_dir());
	f_mkdir(saves_dir);
    // Make sure folder exists
    FRESULT fr = f_mkdir(folder);
    if(fr != FR_OK && fr != FR_EXIST) {
        printf("E f_mkdir error: %d\n", fr);
        return fr;
    }

    // Build file path based on type
    switch(type) {
        case SAVE_BATTERY:
            if (g_save_to_sleep_backup)
                snprintf(out_path, out_path_size, "%s/sleep.sav", folder);
            else if(slot <= 0)
                snprintf(out_path, out_path_size, "%s/save.sav", folder);
            else
                snprintf(out_path, out_path_size, "%s/save%d.sav", folder, slot);
            break;
        case SAVE_STATE:
            if (g_save_to_sleep_backup && slot == 0)
                snprintf(out_path, out_path_size, "%s/sleep.sta", folder);
            else
                snprintf(out_path, out_path_size, "%s/state%d.sta", folder, slot);
            break;
        case SAVE_SCREENSHOT:
            snprintf(out_path, out_path_size, "%s/screenshot%d.png", folder, slot);
            break;
        default:
            return -1;
    }

    return 0;
}

/**
 * Build save path using ROM filename and battery slot stored in flash
 */
int build_save_path_from_flash(save_type_t type, char *out_path, size_t out_path_size, int override_slot) {
    char rom_filename[FILENAME_MAX_LEN];
    uint8_t battery_slot, save_state_slot;

    if(!read_rom_settings(rom_filename, sizeof(rom_filename), &battery_slot, &save_state_slot, false)) {
        printf("E: No valid flash settings found\n");
        return -1;
    }

    // For SAVE_BATTERY, use the flash battery_slot as the "slot" parameter
    // we can override it if needed by passing override_slot >= 0
    int effective_slot = override_slot < 0 ? ((type == SAVE_BATTERY) ? battery_slot : save_state_slot) : override_slot;

    return build_save_path(rom_filename, type, effective_slot, out_path, out_path_size);
}


/* ---- MBC3 cartridge clock in the .sav (docs/cart-dumping.md 7.3.1) --------
 *
 * Pokemon Gold/Silver/Crystal and friends carry a real-time clock. The emulator
 * models it (gb->rtc_real / gb->rtc_latched) and save STATES already carry it,
 * but the .sav did not: gb_get_save_size_s() returns the cart RAM size, and
 * write_cart_ram_file() opens FA_CREATE_ALWAYS and writes exactly that many
 * bytes -- so any clock tail on the file was truncated away the first time the
 * console saved. A save imported from a desktop emulator, or dumped off a real
 * cartridge, lost its clock on the first in-game save.
 */

#define GB_RTC_TAIL_BYTES 48u

/* Wall clock, seconds since the Unix epoch, 0 if unknown. Defined in rtc.h,
 * which main.c includes AFTER this file -- same external-linkage pattern as
 * esp_link.c's gpio_write(). */
extern uint32_t sd_wall_clock_unix(void);

/* Drops rtc.h's cached wall-clock sample so a clock the user just edited
 * reaches a running cartridge on the next frame instead of up to 20 s later.
 * Same forward-declaration pattern as sd_wall_clock_unix() above. */
extern void gb_rtc_wall_invalidate(void);

/* Ask gen2_clock.h to re-check the in-game clock on the next frame instead of
 * on its lazy 5 s poll. A restored save state swaps BOTH the cartridge
 * registers and WRAM at once, so the time the game shows can jump by however
 * long ago the state was written -- the player should not watch a wrong clock
 * for two poll intervals afterwards. No-op on anything that is not a Gen 2 ROM.
 * Same forward-declaration pattern as the two above (gen2_clock.h is included
 * after this file in main.c). */
extern void gen2_clock_arm(void);

/* Only cartridge types 0x0F (MBC3+TIMER+BATTERY, no RAM) and 0x10 (+RAM) have
 * a clock.
 *
 * This deliberately is NOT `gb->mbc == 3`: the emulator's tick runs for any
 * MBC3, so keying off that would append a 48-byte tail to every ordinary MBC3
 * save. Desktop emulators size the RAM from the header and would read that
 * tail as trailing garbage. */
static bool gb_cart_has_rtc(struct gb_s *gb) {
    if (!gb || gb->mbc != 3 || !gb->gb_rom_read) return false;
    const uint8_t type = gb->gb_rom_read(gb, 0x0147);
    return type == 0x0F || type == 0x10;
}

/* The 48-byte layout every desktop emulator agrees on, and byte-for-byte what
 * the cartridge dumper writes (rtc_tail_build() in esp_link_cart.c): ten 32-bit
 * little-endian words -- the five live registers, then the five latched ones,
 * each value in its word's LOW byte -- followed by a 64-bit Unix timestamp.
 *
 * Agreement with the dumper is the whole point. A save read off a real cart has
 * to load here, and one written here has to go back onto the cart. */
static void gb_rtc_tail_build(struct gb_s *gb, uint8_t out[GB_RTC_TAIL_BYTES]) {
    memset(out, 0, GB_RTC_TAIL_BYTES);
    for (unsigned i = 0; i < 5; i++) {
        out[i * 4]      = gb->rtc_real.bytes[i];
        out[20 + i * 4] = gb->rtc_latched.bytes[i];
    }
    /* Writing a SANE timestamp matters: emulators that read this file compute
     * elapsed time as (now - this), so a stale or zero value makes them jump
     * the in-game clock by years. 0 is the agreed "don't correct" value and is
     * what a failed RTC read yields. */
    const uint32_t t = sd_wall_clock_unix();
    out[40] = (uint8_t)(t      );
    out[41] = (uint8_t)(t >>  8);
    out[42] = (uint8_t)(t >> 16);
    out[43] = (uint8_t)(t >> 24);
}

/* Add `secs` of real elapsed time to the cartridge clock, the way the clock in
 * a real cartridge keeps running while the console is off.
 *
 * Bails out rather than guessing on anything unusual: a HALTED clock does not
 * tick on real hardware either, and out-of-range fields (the MBC3 registers are
 * 6/6/5 bits, so a game can leave 60-63 in `sec`) mean the save is already in a
 * state this arithmetic would only make stranger. */
/* The arithmetic, on a bare register set: gb_rtc_advance() below runs it on the
 * emulator's live clock, and Play Cartridge (cart_app.h) on a save file's clock
 * block, which it has to bring up to now before the cartridge is given it.
 * Returns false where it deliberately leaves the registers alone. */
static bool gb_rtc_regs_advance(union cart_rtc *r, uint32_t secs) {
    if (secs == 0)            return false;
    if (r->reg.high & 0x40)   return false;   /* halt bit set: a real cart is stopped */
    if (r->reg.sec  > 59 || r->reg.min > 59 || r->reg.hour > 23) return false;

    uint32_t days = (uint32_t)r->reg.yday | ((uint32_t)(r->reg.high & 0x01) << 8);
    uint64_t total = ((((uint64_t)days * 24u + r->reg.hour) * 60u)
                      + r->reg.min) * 60u + r->reg.sec;
    total += secs;

    const uint32_t nsec  = (uint32_t)(total % 60u); total /= 60u;
    const uint32_t nmin  = (uint32_t)(total % 60u); total /= 60u;
    const uint32_t nhour = (uint32_t)(total % 24u); total /= 24u;
    uint64_t ndays = total;

    r->reg.sec  = (uint8_t)nsec;
    r->reg.min  = (uint8_t)nmin;
    r->reg.hour = (uint8_t)nhour;

    /* The day counter is 9 bits. Past 511 a real MBC3 sets the sticky overflow
     * bit and wraps -- games read that bit to notice the clock ran away. */
    if (ndays > 511u) {
        r->reg.high |= 0x80;
        ndays &= 511u;
    }
    r->reg.yday = (uint8_t)(ndays & 0xFFu);
    r->reg.high = (uint8_t)((r->reg.high & ~0x01u) | ((ndays >> 8) & 0x01u));
    return true;
}

static void gb_rtc_advance(struct gb_s *gb, uint32_t secs) {
    /* Keep the latched set in step. Games latch before every read, so this is
     * belt-and-braces -- but the alternative is that anything reading before
     * its first latch sees the pre-power-off time. */
    if (gb_rtc_regs_advance(&gb->rtc_real, secs)) gb->rtc_latched = gb->rtc_real;
}

/* Restore the clock from a tail read off the card. */
static void gb_rtc_tail_load(struct gb_s *gb, const uint8_t in[GB_RTC_TAIL_BYTES]) {
    for (unsigned i = 0; i < 5; i++) {
        gb->rtc_real.bytes[i]    = in[i * 4];
        gb->rtc_latched.bytes[i] = in[20 + i * 4];
    }

#if GB_RTC_APPLY_ELAPSED
    const uint32_t saved = (uint32_t)in[40]        | ((uint32_t)in[41] <<  8) |
                          ((uint32_t)in[42] << 16) | ((uint32_t)in[43] << 24);
    const uint32_t now   = sd_wall_clock_unix();
    /* Forward only, and only when BOTH ends are known. Never run the cartridge
     * clock backwards: Pokemon Gold/Silver punish a clock that moves back (the
     * daily-event lockout), so a console RTC that is unset, or a save written on
     * a machine whose clock was ahead of ours, must be left alone rather than
     * "corrected". Skipping costs the player nothing; guessing costs them a
     * week of in-game time. */
    if (saved != 0 && now != 0 && now > saved) {
        gb_rtc_advance(gb, now - saved);
    }
#endif
}

#if ENABLE_SRAM_AUTOSAVE
// ===========================================================================
// Battery-save (.sav) auto-save during gameplay — crash insurance.
//
// Modelled on what real emulators do, after a first attempt built on a wrong
// premise (details below, so nobody rebuilds it):
//
//   SameBoy (SDL/main.c, vblank callback) samples ONE dirty bit every 15 frames
//   and saves when the previous window was dirty and the current one is clean —
//   i.e. when the game's writes have STOPPED:
//       if (battery_dirty && !GB_get_battery_dirty(gb)) GB_save_battery(...);
//       battery_dirty = GB_get_battery_dirty(gb); GB_clear_battery_dirty(gb);
//   mGBA does the same with a frame-age threshold (GBSramClean -> mSavedataClean).
//   RetroArch's autosave thread memcmp's the save against a shadow copy and
//   writes only when they differ, on a fixed interval.
//
// NONE of them look at the MBC RAM-enable gate. The first version of this code
// did, on the theory that games close the gate only after committing a save.
// Hardware disproved it: Pokémon Orange closes the gate EVERY FRAME, because
// games bracket all SRAM access that way, not just saves. Don't reintroduce it.
//
// The second wrong idea was writing only the dirty 512B sectors. Measured on
// this hardware, a flush costs 26-82ms almost regardless of payload (512B took
// 82ms; 4.5KB took 35ms) — mount/open/close/unmount plus the card's small-write
// latency are the whole cost. So we write cart RAM whole, like everyone else,
// and spend the effort on NOT WRITING AT ALL:
//
//   * quiescence  — writes happened, then stopped (SameBoy's edge)
//   * dedupe      — memcmp against a shadow of what's on the card (RetroArch's)
//   * rate limit  — floor between flushes, since ours costs frames and theirs
//                   costs microseconds (mGBA mmaps the file; RetroArch has a
//                   background thread; we block the emulation loop on core0)
//
// Two deliberate differences from write_cart_ram_file() below:
//   * FA_OPEN_ALWAYS, not FA_CREATE_ALWAYS. CREATE_ALWAYS truncates first, so a
//     crash mid-write would destroy the save we already had — the exact thing
//     this feature exists to prevent.
//   * No shutdown_lcd/start_lcd: the panel runs off DPI, nCS is parked high and
//     FatFs re-claims the SPI pins per acquire, so the screen stays live.
//     SRAM_AUTOSAVE_LCD_TEARDOWN=1 restores the teardown if that ever glitches.
// ===========================================================================

static char     g_sav_path[PATH_MAX_LEN];
static bool     g_sav_path_valid = false;
static uint8_t *g_sav_shadow = NULL;        // copy of what is ON THE CARD
static uint32_t g_sav_shadow_size = 0;      // bytes g_sav_shadow holds
static bool     g_sav_shadow_valid = false; // true = shadow provably matches the file
static bool     g_sav_shadow_tried = false; // don't retry a failed alloc every tick
static uint32_t g_sram_flush_ms = 0;        // last flush (ms since boot)
static bool     g_sram_was_dirty = false;   // previous sample window had writes
// Latches the "writes stopped" edge. SameBoy acts on that edge immediately, but
// our flush can be blocked by the rate limiter — without a latch the edge would
// be lost and the save would wait for the staleness ceiling instead of going out
// as soon as the floor expires.
static bool     g_sram_ready = false;
static uint32_t g_sram_first_ms = 0;        // when the current dirty run started
static bool     g_sram_pending = false;     // unsaved writes outstanding

// Lazy allocation (PSRAM), as big as the cart-RAM block. Regrown when a later
// game has a bigger block (a 64 KB cart after a 32 KB one, same boot). If it
// fails we simply run without dedupe: correctness is unaffected, only the
// flush count.
static inline void sram_shadow_alloc_once(void) {
    if (g_sav_shadow && g_sav_shadow_size >= g_cart_ram_size) return;
    if (g_sav_shadow) {
        psram_free(g_sav_shadow);
        g_sav_shadow = NULL;
        g_sav_shadow_size = 0;
        g_sav_shadow_tried = false;
    }
    if (g_sav_shadow_tried) return;
    g_sav_shadow_tried = true;
    g_sav_shadow = (uint8_t *)psram_malloc(g_cart_ram_size);
    if (g_sav_shadow) g_sav_shadow_size = g_cart_ram_size;
}

// Assert "shadow == what is on the card". Only legal right after the WHOLE file
// has been written or read.
static inline void sram_shadow_sync_all(void) {
    sram_shadow_alloc_once();
    if (!g_sav_shadow) { g_sav_shadow_valid = false; return; }
    memcpy(g_sav_shadow, ram, g_cart_ram_size);
    g_sav_shadow_valid = true;
}

// Everything outstanding is on the card. Called by the full-file paths (menu
// save, power-off save, .sav load), so the shadow is known good afterwards.
static inline void sram_autosave_mark_clean(void) {
    sram_shadow_sync_all();
    g_sram_pending   = false;
    g_sram_was_dirty = false;
    g_sram_ready     = false;
    g_sram_touched   = false;
}

// Call on every ROM (re)load, BEFORE the load itself: loading a .sav validates
// the shadow, so resetting afterwards would throw that away. A save-state resume
// leaves the shadow invalid on purpose — cart RAM then does NOT match the .sav,
// so the first flush must write regardless of what the stale shadow says.
static inline void sram_autosave_reset(void) {
    g_sav_path_valid   = false;
    g_sav_shadow_valid = false;
    g_sram_flush_ms    = 0;
    g_sram_pending     = false;
    g_sram_was_dirty   = false;
    g_sram_ready       = false;
    g_sram_touched     = false;
}

/**
 * Resolve + cache the .sav path once, at ROM load time.
 *
 * build_save_path_from_flash() costs a flash settings read plus three f_mkdir
 * directory walks — measured at ~41ms, which is MORE than the data write. Doing
 * it lazily meant the session's first flush paid it mid-gameplay. Called from
 * the load path instead, where the screen is already mid-transition.
 */
static void sram_autosave_prepare(void) {
    if (g_sav_path_valid) return;
    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) return;
    if (build_save_path_from_flash(SAVE_BATTERY, g_sav_path, PATH_MAX_LEN, -1) == 0)
        g_sav_path_valid = true;
    f_unmount(pSD->pcName);
}

/**
 * Write cart RAM to the .sav in one shot. Returns true on success.
 */
static bool sram_autosave_flush(struct gb_s *gb) {
    size_t save_size = 0;
    gb_get_save_size_s(gb, &save_size);
    // A type-0x0F cart has no RAM and a save that is nothing but the clock.
    const bool rtc_tail = gb_cart_has_rtc(gb);
    if (save_size == 0 && !rtc_tail) return true;
    // A block smaller than the save (its big alloc failed) must not write a
    // truncated file over a whole one.
    if (save_size > g_cart_ram_size) return false;

#if SRAM_AUTOSAVE_LCD_TEARDOWN
    shutdown_lcd(false, false);
#endif
#if SRAM_AUTOSAVE_DEBUG
    // Split timing: a total alone can't tell you whether to optimise the data
    // path or the file-system overhead, and here it is overwhelmingly the latter.
    const uint32_t t0 = time_us_32();
    uint32_t t_mount = 0, t_open = 0, t_write = 0, t_close = 0;
#endif

    bool ok = false;
    FIL fil;
    bool file_opened = false;

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
#if SRAM_AUTOSAVE_DEBUG
    t_mount = time_us_32() - t0;
#endif
    if (fr != FR_OK) {
        printf("E sram_autosave f_mount: %s (%d)\n", FRESULT_str(fr), fr);
#if SRAM_AUTOSAVE_LCD_TEARDOWN
        start_lcd(false, false);
#endif
        return false;
    }

    // The path costs a flash settings read plus three f_mkdir directory walks —
    // more than the data write — so resolve it once per ROM session.
    if (!g_sav_path_valid) {
        if (build_save_path_from_flash(SAVE_BATTERY, g_sav_path, PATH_MAX_LEN, -1) != 0) {
            printf("E sram_autosave build_save_path failed\n");
            goto cleanup;
        }
        g_sav_path_valid = true;
    }

#if SRAM_AUTOSAVE_DEBUG
    const uint32_t t_open0 = time_us_32();
#endif
    fr = f_open(&fil, g_sav_path, FA_OPEN_ALWAYS | FA_WRITE);
#if SRAM_AUTOSAVE_DEBUG
    t_open = time_us_32() - t_open0;
#endif
    if (fr != FR_OK) {
        printf("E sram_autosave f_open(%s): %s (%d)\n", g_sav_path, FRESULT_str(fr), fr);
        goto cleanup;
    }
    file_opened = true;

#if SRAM_AUTOSAVE_DEBUG
    const uint32_t t_write0 = time_us_32();
#endif
    size_t written = 0;
    while (written < save_size) {
        UINT chunk = (UINT)((save_size - written) > 4096 ? 4096 : (save_size - written));
        UINT bw = 0;
        fr = f_write(&fil, (const uint8_t *)ram + written, chunk, &bw);
        if (fr != FR_OK || bw != chunk) {
            printf("E sram_autosave f_write: %s (%d)\n", FRESULT_str(fr), fr);
            goto cleanup;
        }
        written += bw;
        watchdog_update();
    }
#if SRAM_AUTOSAVE_DEBUG
    t_write = time_us_32() - t_write0;
#endif

    // The cartridge clock goes after the RAM. This path opens FA_OPEN_ALWAYS
    // (no truncate), so an existing tail would SURVIVE a flush rather than be
    // destroyed — but it would then be stale, holding whatever time the last
    // full write saw. Rewriting it here keeps the file self-consistent, and at
    // 48 bytes it is free: a flush costs 26-82ms almost regardless of payload.
    //
    // Caveat worth knowing if this feature is ever turned on: the dedupe shadow
    // covers `ram` only, so a session where the clock advances but cart RAM
    // never changes produces no flush at all and the tail stays stale until the
    // next real write or the power-off save. That is the right trade — the
    // whole point here is NOT writing — but it does mean the tail is only as
    // fresh as the last RAM change.
    if (rtc_tail) {
        uint8_t tail[GB_RTC_TAIL_BYTES];
        gb_rtc_tail_build(gb, tail);
        UINT bw = 0;
        fr = f_write(&fil, tail, sizeof(tail), &bw);
        if (fr != FR_OK || bw != sizeof(tail)) {
            printf("E sram_autosave f_write RTC tail: %s (%d)\n", FRESULT_str(fr), fr);
            goto cleanup;
        }
    }

    ok = true;
    sram_shadow_sync_all();   // whole file just written: shadow == card

cleanup:
#if SRAM_AUTOSAVE_DEBUG
    { const uint32_t t_close0 = time_us_32();
#endif
    if (file_opened) {
        FRESULT fr2 = f_close(&fil);   // commits the dir entry + FAT
        if (fr2 != FR_OK) printf("E sram_autosave f_close: %s (%d)\n", FRESULT_str(fr2), fr2);
    }
    f_unmount(pSD->pcName);
#if SRAM_AUTOSAVE_DEBUG
    t_close = time_us_32() - t_close0; }
#endif

#if SRAM_AUTOSAVE_LCD_TEARDOWN
    start_lcd(false, false);
#endif
#if SRAM_AUTOSAVE_DEBUG
    printf("I sram_autosave %u bytes in %u us (mount %u, open %u, write %u, close+unmount %u)%s\n",
           (unsigned)save_size, (unsigned)(time_us_32() - t0),
           (unsigned)t_mount, (unsigned)t_open, (unsigned)t_write, (unsigned)t_close,
           ok ? "" : " FAILED");
#endif
    return ok;
}

/**
 * Interval tick. Call once per frame; it only does real work every
 * SRAM_AUTOSAVE_SAMPLE_FRAMES frames, mirroring SameBoy's vblank counter.
 *
 * @param allowed  false to defer (menu open, etc.)
 */
static void sram_autosave_tick(struct gb_s *gb, bool allowed) {
    static uint32_t frame_ctr = 0;
    if (++frame_ctr < SRAM_AUTOSAVE_SAMPLE_FRAMES) return;
    frame_ctr = 0;

    const uint32_t now = to_ms_since_boot(get_absolute_time());

    // Sample-and-clear, exactly SameBoy's battery_dirty handshake.
    const bool dirty_now = g_sram_touched;
    g_sram_touched = false;
    if (dirty_now && !g_sram_pending) {
        g_sram_pending  = true;
        g_sram_first_ms = now;
    }

    // Writes stopped => the game's save routine finished. New writes disarm it
    // again, so a multi-window save burst is flushed once, at the end.
    if (g_sram_was_dirty && !dirty_now) g_sram_ready = true;
    else if (dirty_now)                 g_sram_ready = false;
    g_sram_was_dirty = dirty_now;

    if (!g_sram_pending || !allowed) return;

    // The staleness ceiling covers games that never go quiet (cart RAM used as
    // scratch), which would otherwise never produce the edge above.
    const bool stale = (now - g_sram_first_ms) >= SRAM_AUTOSAVE_MAX_STALE_MS;
    if (!g_sram_ready && !stale) return;

    // Floor between flushes. Ours blocks the emulation loop for tens of ms, so
    // unlike a desktop emulator we cannot just write whenever we feel like it.
    if (g_sram_flush_ms && (now - g_sram_flush_ms) < SRAM_AUTOSAVE_MIN_GAP_MS) return;

    // Dedupe LAST, right before committing: a game that rewrote cart RAM with
    // the same bytes is not a save, and this is what keeps a scribbling game
    // from costing a single SD transaction.
    //
    // Compare only the cart's real save size, not the whole 32KB block. The
    // compare is SRAM vs PSRAM and it is NOT free — measured ~2.7ms for 32KB —
    // so an 8KB cart was paying 4x more than it needed to. Bytes past save_size
    // are never written by the game and never reach the file.
    size_t cmp_size = 0;
    gb_get_save_size_s(gb, &cmp_size);
    if (cmp_size > g_cart_ram_size) cmp_size = g_cart_ram_size;
    if (g_sav_shadow && g_sav_shadow_valid && cmp_size &&
        memcmp((const uint8_t *)ram, g_sav_shadow, cmp_size) == 0) {
#if SRAM_AUTOSAVE_DEBUG
        printf("I sram_autosave: unchanged, no SD write\n");
#endif
        g_sram_pending = false;
        g_sram_ready   = false;
        return;
    }

#if SRAM_AUTOSAVE_DEBUG
    printf("I sram_autosave: flush (%s)\n", g_sram_ready ? "writes stopped" : "stale");
#endif
    if (sram_autosave_flush(gb)) {
        g_sram_pending = false;
        g_sram_ready   = false;
    }
    g_sram_flush_ms = now;
}
#endif // ENABLE_SRAM_AUTOSAVE


#if ENABLE_CART_PORT
/* ---- Naming a dumped cartridge (docs/cart-dumping.md 8.2) -----------------
 *
 * The dumper writes under a name derived from the cartridge header, then the
 * console renames to the canonical release name once the ROM's CRC32 is known.
 *
 * It has to be that way round. Measured against a 4350-entry header dump of the
 * No-Intro set, 36% of releases cannot be told apart by their header at all --
 * Rev 0 and Rev 1 of a game normally carry byte-identical headers, and
 * "POKEMON RED" alone maps to two different releases. CRC32 over the whole ROM
 * is the only thing that separates them, and it is not known until the ROM has
 * been read. The compensation is that a match also proves the dump is
 * byte-identical to the canonical release.
 */
#include "cart_name_db_packed.h"   /* build dir: inc/cart_name_db.h packed (tools/pack_cart_name_db.py) */

/* Binary search the generated table. NULL = nothing matched, which is the
 * normal answer for homebrew, a bad dump, or a repro cart -- the caller keeps
 * the header-derived name and says nothing alarming.
 * The names are stored compressed, so a match is decoded into one static
 * buffer: valid until the next call. Callers that look the same CRC up again
 * while holding a result (cart_rename_to_canonical) just get the same bytes
 * written over themselves. */
static const char *cart_name_lookup(uint32_t crc) {
    static char name[CART_NAME_MAX + 1];
    uint32_t lo = 0, hi = CART_NAME_DB_COUNT;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const uint32_t c = cart_name_crc[mid];
        if (c == crc) {
            cart_name_decode(cart_name_off[mid], name, sizeof name);
            return name;
        }
        if (c < crc)  lo = mid + 1u;
        else          hi = mid;
    }
    return NULL;
}

/* Rename a finished dump to its canonical name: the ROM file AND its save
 * folder, which must move together or the save is orphaned -- the console finds
 * a save by sanitising the ROM's FILENAME (see sd_sanitise_name).
 *
 * Returns true if a rename happened. Call with the card mounted and the ESP's
 * lease already given back. Best-effort throughout: a dump under the header
 * name is a perfectly good outcome, so every failure here leaves the files
 * exactly as the dumper wrote them rather than half-renamed.
 */
static bool cart_rename_to_canonical(uint32_t crc, const char *cur_name,
                                     const char *ext) {
    const char *pretty = cart_name_lookup(crc);
    if (!pretty || !cur_name || !ext) return false;
    if (strcmp(pretty, cur_name) == 0) return false;      /* already right */

    /* Sized to what these paths can actually reach -- "GBC/Saves/" plus a name
     * the generator caps at ~160 bytes -- rather than PATH_MAX_LEN (512). Two
     * of those plus the sanitised pair would be 1.3 KB on an 8 KB stack for no
     * reason. See [[feedback_big_buffers_heap]]. */
    #define CART_RENAME_PATH_MAX 224
    char from[CART_RENAME_PATH_MAX], to[CART_RENAME_PATH_MAX];
    char safe_old[CART_RENAME_PATH_MAX], safe_new[CART_RENAME_PATH_MAX];

    /* ROM first. If this fails there is nothing to undo; if it succeeds and the
     * folder rename then fails, the save folder still matches the OLD name and
     * the game loads with no save -- so the folder is moved FIRST instead. */
    sd_sanitise_name(cur_name, safe_old, sizeof(safe_old));
    sd_sanitise_name(pretty,   safe_new, sizeof(safe_new));

    bool moved_dir = false;
    if (strcmp(safe_old, safe_new) != 0) {
        snprintf(from, sizeof(from), "GBC/Saves/%s", safe_old);
        snprintf(to,   sizeof(to),   "GBC/Saves/%s", safe_new);
        FRESULT fr = f_rename(from, to);
        /* FR_NO_FILE just means this cart had no save to dump. */
        moved_dir = (fr == FR_OK);
        if (fr == FR_EXIST) {
            /* The release name already HAS a save folder: the game has been
             * played under it (Play Cartridge, an earlier dump). That folder is
             * the playthrough, so it stays, and the header-named one is left
             * exactly where it is -- nothing merged, nothing deleted. Treating
             * this as a failure blocked the ROM rename for good: once both
             * folders existed, every later dump of the cart stayed under its
             * header name ("PM_CRYSTAL") and the index followed it there. */
            printf("I cart rename: %s already exists -- keeping it; %s is left "
                   "as it is\n", to, from);
        } else if (fr != FR_OK && fr != FR_NO_FILE && fr != FR_NO_PATH) {
            printf("E cart rename saves %s -> %s: %s (%d)\n",
                   from, to, FRESULT_str(fr), fr);
            return false;
        }
    }

    snprintf(from, sizeof(from), "GBC/%s.%s", cur_name, ext);
    snprintf(to,   sizeof(to),   "GBC/%s.%s", pretty,   ext);
    FRESULT fr = f_rename(from, to);
    if (fr != FR_OK) {
        printf("E cart rename rom %s -> %s: %s (%d)\n",
               from, to, FRESULT_str(fr), fr);
        /* Put the save folder back, or the ROM keeps its old name while its
         * save sits under the new one -- worse than never having tried. */
        if (moved_dir) {
            snprintf(from, sizeof(from), "GBC/Saves/%s", safe_new);
            snprintf(to,   sizeof(to),   "GBC/Saves/%s", safe_old);
            f_rename(from, to);
        }
        return false;
    }
    printf("I cart identified by CRC32 %08lX: \"%s\"\n", (unsigned long)crc, pretty);
    return true;
}
#endif /* ENABLE_CART_PORT */

/* Delete this session's sleep backup (see g_save_to_sleep_backup): the real
 * file was just written, or Exit w/o Save is throwing the nap away. Only what
 * the session actually has is touched, so this costs nothing when there was no
 * sleep. LCD contract as the save functions: hold_sd_busy leaves it down. */
static void sleep_backup_discard(bool sav, bool sta, bool hold_sd_busy) {
    sav = sav && g_sleep_backup_sav;
    sta = sta && g_sleep_backup_sta;
    if (!sav && !sta) return;

    shutdown_lcd(false, false);
    sd_card_t *pSD = sd_get_by_num(0);
    char *path = (char *)malloc(PATH_MAX_LEN);
    if (path && f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
        g_save_to_sleep_backup = true;
        if (sav && build_save_path_from_flash(SAVE_BATTERY, path, PATH_MAX_LEN, -1) == 0)
            printf("I sleep backup %s: %s\n", path, f_unlink(path) == FR_OK ? "deleted" : "not there");
        if (sta && build_save_path_from_flash(SAVE_STATE, path, PATH_MAX_LEN, 0) == 0)
            printf("I sleep backup %s: %s\n", path, f_unlink(path) == FR_OK ? "deleted" : "not there");
        g_save_to_sleep_backup = false;
        if (sta) {
            // The nap's frame and mark go with its state (SLEEP_NAP_MARK_PATH).
            snprintf(path, PATH_MAX_LEN, "%s/%s", emu_dir(), SLEEP_EXIT_BG_NAME);
            f_unlink(path);
            f_unlink(SLEEP_NAP_MARK_PATH);
        }
        f_unmount(pSD->pcName);
    }
    free(path);
    if (sav) g_sleep_backup_sav = false;
    if (sta) g_sleep_backup_sta = false;
    if (!hold_sd_busy) start_lcd(false, false);
}

// <dir>/sleep_exit.rgb565 -> <dir>/last_exit.rgb565, in the current system's
// folder. Both buffers PATH_MAX_LEN. A wrong-sized one was cut short: dropped.
static void sleep_frame_promote(char *from, char *to) {
    static FILINFO fi;
    watchdog_update();
    snprintf(from, PATH_MAX_LEN, "%s/%s", emu_dir(), SLEEP_EXIT_BG_NAME);
    snprintf(to, PATH_MAX_LEN, "%s/%s", emu_dir(), ROM_SELECTOR_BG_NAME);
    if (f_stat(from, &fi) != FR_OK) return;   // none, or already promoted
    if (fi.fsize != (FSIZE_t)EMU_FB_W * EMU_FB_H * sizeof(uint16_t)) {
        f_unlink(from);
        return;
    }
    f_unlink(to);
    const FRESULT fr = f_rename(from, to);
    printf("%s sleep frame promoted: %s -> %s (%s)\n",
           fr == FR_OK ? "I" : "E", from, to, FRESULT_str(fr));
}

/* A sleep backup still on the card means the session that wrote it never came
 * back to save or discard it: it becomes the real save. Called by
 * load_cart_rom_file() with the card mounted, BEFORE anything reads a save --
 * the games loop's state0/.sav load and Play Cartridge's card-vs-cartridge
 * compare both see the promoted file.
 *
 * A zero-length backup is a write the power cut short (FatFs only records the
 * size on close), so it is dropped rather than promoted over a good save. */
static void sleep_backup_promote(const char *rom_filename) {
    g_sleep_backup_sav = false;   // a new session owns no backup yet
    g_sleep_backup_sta = false;

    static FILINFO fno;
    char *from = (char *)malloc(2 * PATH_MAX_LEN);
    if (!from) return;
    char *to = from + PATH_MAX_LEN;
    bool sta_promoted = false;

    for (int i = 0; i < 2; i++) {
        // Each pass is several card ops; at boot the watchdog is 750 ms.
        watchdog_update();
        const save_type_t t = i ? SAVE_STATE : SAVE_BATTERY;
        g_save_to_sleep_backup = true;
        const int r1 = build_save_path(rom_filename, t, 0, from, PATH_MAX_LEN);
        g_save_to_sleep_backup = false;
        const int r2 = build_save_path(rom_filename, t, 0, to, PATH_MAX_LEN);
        if (r1 != 0 || r2 != 0) continue;
        if (f_stat(from, &fno) != FR_OK) continue;   // the normal case: none

        if (fno.fsize == 0) {
            f_unlink(from);
            printf("W sleep backup %s was empty (cut short) -- dropped\n", from);
            continue;
        }
        f_unlink(to);
        const FRESULT fr = f_rename(from, to);
        printf("%s sleep backup promoted: %s -> %s (%s)\n",
               fr == FR_OK ? "I" : "E", from, to, FRESULT_str(fr));
        if (fr == FR_OK && t == SAVE_STATE) sta_promoted = true;
    }

    // The nap's picker frame goes with its state -- for the resume game only:
    // the picker shows the frame Start = Resume jumps to.
    if (sta_promoted && last_filename_raw && strcmp(rom_filename, last_filename_raw) == 0)
        sleep_frame_promote(from, to);
    free(from);
}

void read_cart_ram_file(struct gb_s *gb, bool hold_sd_busy) {

	size_t save_size;
	UINT br;

    gb_get_save_size_s(gb, &save_size);
	/* Cartridge type 0x0F is MBC3+TIMER+BATTERY with NO cart RAM at all: its
	 * entire save is the 48-byte clock. Gating purely on save_size skipped it,
	 * so those carts silently started from a dead clock every boot. */
	const bool rtc_tail = gb_cart_has_rtc(gb);
	if(save_size>0 || rtc_tail) {
        shutdown_lcd(false, false);

		sd_card_t *pSD=sd_get_by_num(0);
		FRESULT fr=f_mount(&pSD->fatfs,pSD->pcName,1);
		if (FR_OK!=fr) {
			printf("E f_mount error: %s (%d)\n",FRESULT_str(fr),fr);
			return;
		}

		char *save_path = (char *)malloc(PATH_MAX_LEN);
        if (!save_path) {
            printf("E malloc save_path failed\n");
            return; // or handle error
        }

        int rc = build_save_path_from_flash(SAVE_BATTERY, save_path, PATH_MAX_LEN, -1);
        if (rc != 0) {
            printf("E build_save_path_from_flash(SAVE_BATTERY) failed\n");
            free(save_path);
            return;
        }

		FIL fil;
		fr=f_open(&fil,save_path,FA_READ);
		if (fr==FR_OK) {
			/* Read the FILE size, not the CART size, and a .sav is allowed to be
			 * bigger than the cart RAM: an MBC3 save carries a 48-byte RTC block
			 * after the RAM (docs/cart-dumping.md 7.3), and other tools append
			 * their own tails. Unclamped this wrote past `ram` -- a heap smash
			 * 48 bytes long on any 32 KB-SRAM game with an RTC. Clamp to both
			 * the cart's save size and the block we actually own
			 * (g_cart_ram_size, from gb_alloc_ram). */
			FSIZE_t fsz = f_size(&fil);
			UINT to_read = (fsz > (FSIZE_t)save_size) ? (UINT)save_size : (UINT)fsz;
			if (to_read > g_cart_ram_size) to_read = g_cart_ram_size;
			if (to_read) f_read(&fil,ram,to_read,&br);

			/* The clock sits AFTER the RAM. Seek explicitly rather than reading
			 * on from where the RAM read stopped -- to_read is clamped twice
			 * above, so the file position is not reliably at save_size. */
			if (rtc_tail && fsz >= (FSIZE_t)save_size + GB_RTC_TAIL_BYTES) {
				uint8_t tail[GB_RTC_TAIL_BYTES];
				if (f_lseek(&fil, (FSIZE_t)save_size) == FR_OK &&
				    f_read(&fil, tail, sizeof(tail), &br) == FR_OK &&
				    br == sizeof(tail)) {
					gb_rtc_tail_load(gb, tail);
					printf("I cart RTC restored from .sav\n");
				}
			}
		} else {
			printf("E f_open(%s) error: %s (%d)\n",save_path,FRESULT_str(fr),fr);
		}
		
		fr=f_close(&fil);
		if(fr!=FR_OK) {
			printf("E f_close error: %s (%d)\n", FRESULT_str(fr), fr);
		}
		f_unmount(pSD->pcName);	

		if (!hold_sd_busy) start_lcd(false, false);
#if ENABLE_SRAM_AUTOSAVE
		// Cart RAM now mirrors the file — nothing outstanding to flush.
		sram_autosave_mark_clean();
#endif
		printf("I read_cart_ram_file(%s) COMPLETE (%lu bytes)\n",save_path,save_size);
        free(save_path);
	} else {
        if (!hold_sd_busy) start_lcd(false, false);
    }
}

/**
 * Write a save file to the SD card. The body of write_cart_ram_file() below,
 * minus the panel restart; returns true only when the whole file landed.
 *
 * noinline so its FIL (~560 bytes with FF_FS_TINY 0) is off the stack before
 * the cartridge write-back runs -- that is reached from inside the in-game menu,
 * which is already deep on an 8 KB core stack.
 */
static __attribute__((noinline)) bool write_cart_ram_file_sd(struct gb_s *gb) {
	size_t save_size = 0;
	UINT bw = 0;
	FRESULT fr = FR_INT_ERR;
	sd_card_t *pSD = NULL;
	FIL fil;
	bool file_opened = false;
	char *save_path = NULL;
	bool success = false;

    gb_get_save_size_s(gb, &save_size);
	/* A type-0x0F cart has no RAM and a save that is nothing but the clock, so
	 * "no RAM" is not "nothing to save" (see read_cart_ram_file). */
	const bool rtc_tail = gb_cart_has_rtc(gb);
	if (save_size == 0 && !rtc_tail) {
        return false;
    }
	/* The file is written straight out of `ram`, so a save bigger than the
	 * block would send whatever memory follows it -- the Japanese Crystal
	 * (64 KB) bug, which wedged the card mid multi-block write. Only reachable
	 * now if the big block's alloc failed; refuse rather than truncate a whole
	 * .sav on the card. */
	if (save_size > g_cart_ram_size) {
		printf("E write_cart_ram_file: %lu KB save, only %lu KB of cart RAM -- not written\n",
		       (unsigned long)(save_size / 1024u), (unsigned long)(g_cart_ram_size / 1024u));
		return false;
	}

    shutdown_lcd(false, false);

	pSD = sd_get_by_num(0);
	fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
	if (FR_OK != fr) {
		printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
		goto cleanup;
	}

	save_path = (char *)malloc(PATH_MAX_LEN);
    if (!save_path) {
        printf("E malloc save_path failed\n");
        goto cleanup;
    }

    if (build_save_path_from_flash(SAVE_BATTERY, save_path, PATH_MAX_LEN, -1) != 0) {
        printf("E build_save_path_from_flash(SAVE_BATTERY) failed\n");
        goto cleanup;
    }

	fr = f_open(&fil, save_path, FA_CREATE_ALWAYS | FA_WRITE);
	if (fr != FR_OK) {
		printf("E f_open(%s) error: %s (%d)\n", save_path, FRESULT_str(fr), fr);
		goto cleanup;
	}
	file_opened = true;

	size_t written = 0;
	while (written < save_size) {
		UINT chunk = (UINT)((save_size - written) > 4096 ? 4096 : (save_size - written));
		fr = f_write(&fil, (const uint8_t *)ram + written, chunk, &bw);
		if (fr != FR_OK || bw != chunk) {
			break;
		}
		written += bw;
		watchdog_update();
	}
	if (fr != FR_OK || written != save_size) {
		printf("E f_write(%s) error: %s (%d), bw=%u\n",
               save_path, FRESULT_str(fr), fr, (unsigned)bw);
		goto cleanup;
	}

	/* Append the cartridge clock. FA_CREATE_ALWAYS truncated the file above, so
	 * without this the tail on an imported or dumped save is destroyed by the
	 * first console save -- which was the bug. */
	if (rtc_tail) {
		uint8_t tail[GB_RTC_TAIL_BYTES];
		gb_rtc_tail_build(gb, tail);
		fr = f_write(&fil, tail, sizeof(tail), &bw);
		if (fr != FR_OK || bw != sizeof(tail)) {
			printf("E f_write(%s) RTC tail: %s (%d), bw=%u\n",
			       save_path, FRESULT_str(fr), fr, (unsigned)bw);
			goto cleanup;
		}
	}

	success = true;
	printf("I write_cart_ram_file(%s) COMPLETE (%lu bytes)\n", save_path, save_size);
#if ENABLE_SRAM_AUTOSAVE
	// The whole file is now on the card, so nothing is outstanding for the
	// incremental auto-save (menu save / power-off save / low-battery save all
	// land here).
	sram_autosave_mark_clean();
#endif

cleanup:
	if (file_opened) {
		FRESULT fr2 = f_close(&fil);
		if (fr2 != FR_OK) {
			printf("E f_close error: %s (%d)\n", FRESULT_str(fr2), fr2);
		}
	}

	if (pSD) {
		f_unmount(pSD->pcName);
	}

    if (save_path) {
        free(save_path);
    }

    return success;
}

void write_cart_ram_file(struct gb_s *gb, bool hold_sd_busy) {
	const bool saved = write_cart_ram_file_sd(gb);

#if ENABLE_CART_PORT
	// Play Cartridge: in a cartridge session every save goes back onto the
	// cartridge too. Hooked HERE rather than at the call sites because every
	// path funnels through this function -- Save Game, Select+B, Exit Game &
	// Save, Restart Game, sleep (menu, idle check-in, pocket), the switch-off
	// and the low-battery shutdown -- and "wherever the game is saved" must not
	// depend on each of them remembering to ask.
	//
	// Only once the card copy is down: the cartridge is written FROM that file.
	// The panel is still off here, which the SD lease needs (it hands the SPI
	// bus to the co-processor), and the card is left unmounted as before.
	// A no-op outside a cartridge session.
	if (saved) cart_play_write_back();
#endif

    if (!hold_sd_busy) {
        start_lcd(false, false);
    }
}

// ============================================================
// Peanut-GB Save State Serialization (SAFE: no function ptrs)
// ============================================================

#ifndef SAVE_STATE_MAGIC
#define SAVE_STATE_MAGIC 0x50504753u  // 'PPGS' (PicoPal GB Save) - pick anything
#endif

// v1 -> v2 appended the APU snapshot (gb_save_state_t::apu) to the END of the
// payload. Because it is strictly appended, a v1 file's bytes still map onto
// the front of the current struct, so v1 states remain loadable (see the
// version handling in read_cart_save_state); they just carry no audio state.
#ifndef SAVE_STATE_VERSION
#define SAVE_STATE_VERSION 2u
#endif

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t payload_size;   // sizeof(gb_save_state_t)
    uint32_t crc32;          // optional; 0 if unused
} save_state_header_t;

// NOTE: This struct ONLY contains deterministic emulation state.
//       No callbacks, no front-end pointers, no bitfields.
typedef struct {
    struct cpu_registers_s cpu_reg;
    struct count_s         counter;

    uint16_t selected_rom_bank;
    uint8_t  cart_ram_bank;
    uint8_t  enable_cart_ram;
    uint8_t  cart_mode_select;

    union cart_rtc rtc_latched;
    union cart_rtc rtc_real;

    uint8_t wram[WRAM_SIZE];
    uint8_t vram[VRAM_SIZE];
    uint8_t oam[OAM_SIZE];
    uint8_t hram_io[HRAM_IO_SIZE];

    uint8_t gb_ime;
    uint8_t gb_halt;

    uint8_t ram[32768];

#if WALNUT_FULL_GBC_SUPPORT
    struct {
        uint8_t  cgbMode;
        uint8_t  doubleSpeed;
        uint8_t  doubleSpeedPrep;
        uint8_t  wramBank;
        uint16_t wramBankOffset;
        uint8_t  vramBank;
        uint16_t vramBankOffset;

        uint16_t fixPalette[0x40];
        uint8_t  OAMPalette[0x40];
        uint8_t  BGPalette[0x40];
        uint8_t  OAMPaletteID;
        uint8_t  BGPaletteID;
        uint8_t  OAMPaletteInc;
        uint8_t  BGPaletteInc;

        uint8_t  dmaActive;
        uint8_t  dmaMode;
        uint8_t  dmaSize;
        uint16_t dmaSource;
        uint16_t dmaDest;
    } cgb;
#endif

    // --- v2 additions. KEEP APPENDED AT THE END --------------------------
    // Anything added here must go after every v1 field: the v1 compat path in
    // read_cart_save_state() works by reading a short payload into the front of
    // this struct, which only holds while the older layout stays a prefix of
    // the current one. Inserting a field above instead of appending here will
    // silently misinterpret every existing .sta.
    //
    // The APU keeps its synthesis state in minigb_apu.c statics that hram_io
    // never sees (0xFF10..0xFF3F route to audio_read/audio_write), so without
    // this a load leaves the previous session's channels playing.
    minigb_apu_state_t apu;
} gb_save_state_t;

// Size of the v1 payload = everything up to the appended v2 block. Used to
// recognise and accept pre-v2 files.
#define GB_SAVE_STATE_V1_SIZE ((uint32_t)offsetof(gb_save_state_t, apu))


// ------------------------------------------------------------
// Optional CRC32 (FatFS-safe). If you don't want CRC, keep it
// but return 0 and skip validation.
// ------------------------------------------------------------
static uint32_t crc32_ieee(const void *data, size_t len) {
    // Small, straightforward CRC32 (IEEE 802.3). If you want to save flash,
    // you can remove CRC usage by always returning 0.
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}


// ============================================================
// WRITE SAVE STATE
// ============================================================
void write_cart_save_state(struct gb_s *gb, bool hold_sd_busy, int override_slot) {
    if (!gb) return;

    shutdown_lcd(false, false);

    UINT bw = 0;
    FRESULT fr = FR_OK;

    sd_card_t *pSD = NULL;
    FIL fil;
    bool file_opened = false;

    char *save_path = NULL;

    gb_save_state_t *s = NULL;
    save_state_header_t hdr;

    save_path = (char *)malloc(PATH_MAX_LEN);
    if (!save_path) {
        printf("E malloc save_path failed\n");
        goto cleanup;
    }

    pSD = sd_get_by_num(0);
    fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        goto cleanup;
    }

    if (build_save_path_from_flash(SAVE_STATE, save_path, PATH_MAX_LEN, override_slot) != 0) {
        printf("E build_save_path_from_flash(SAVE_STATE) failed\n");
        goto cleanup;
    }

    // Allocate payload (avoid stack blow-up)
    s = (gb_save_state_t *)malloc(sizeof(*s));
    if (!s) {
        printf("E malloc failed for save state payload (%u bytes)\n", (unsigned)sizeof(*s));
        goto cleanup;
    }
    memset(s, 0, sizeof(*s));

    // Build payload
    s->cpu_reg = gb->cpu_reg;
    s->counter = gb->counter;

    s->selected_rom_bank = gb->selected_rom_bank;
    s->cart_ram_bank     = gb->cart_ram_bank;
    s->enable_cart_ram   = gb->enable_cart_ram;
    s->cart_mode_select  = gb->cart_mode_select;

    s->rtc_latched = gb->rtc_latched;
    s->rtc_real    = gb->rtc_real;

    s->gb_ime  = gb->gb_ime;
    s->gb_halt = gb->gb_halt;

    memcpy(s->ram, ram, sizeof(s->ram));

    memcpy(s->wram,    gb->wram,    WRAM_SIZE);
    memcpy(s->vram,    gb->vram,    VRAM_SIZE);
    memcpy(s->oam,     gb->oam,     OAM_SIZE);
    memcpy(s->hram_io, gb->hram_io, HRAM_IO_SIZE);

#if WALNUT_FULL_GBC_SUPPORT
    s->cgb.cgbMode         = gb->cgb.cgbMode;
    s->cgb.doubleSpeed     = gb->cgb.doubleSpeed;
    s->cgb.doubleSpeedPrep = gb->cgb.doubleSpeedPrep;
    s->cgb.wramBank        = gb->cgb.wramBank;
    s->cgb.wramBankOffset  = gb->cgb.wramBankOffset;
    s->cgb.vramBank        = gb->cgb.vramBank;
    s->cgb.vramBankOffset  = gb->cgb.vramBankOffset;

    memcpy(s->cgb.fixPalette, gb->cgb.fixPalette, sizeof(s->cgb.fixPalette));
    memcpy(s->cgb.OAMPalette, gb->cgb.OAMPalette, sizeof(s->cgb.OAMPalette));
    memcpy(s->cgb.BGPalette,  gb->cgb.BGPalette,  sizeof(s->cgb.BGPalette));

    s->cgb.OAMPaletteID  = gb->cgb.OAMPaletteID;
    s->cgb.BGPaletteID   = gb->cgb.BGPaletteID;
    s->cgb.OAMPaletteInc = gb->cgb.OAMPaletteInc;
    s->cgb.BGPaletteInc  = gb->cgb.BGPaletteInc;

    s->cgb.dmaActive = gb->cgb.dmaActive;
    s->cgb.dmaMode   = gb->cgb.dmaMode;
    s->cgb.dmaSize   = gb->cgb.dmaSize;
    s->cgb.dmaSource = gb->cgb.dmaSource;
    s->cgb.dmaDest   = gb->cgb.dmaDest;
#endif

#if ENABLE_SOUND
    // Channel timers / envelopes / length counters / wave RAM / LFSR / frame
    // sequencer phase. Tagged with the synthesis engine that wrote it so the
    // other engine's build refuses it instead of loading garbage.
    audio_save_state(&s->apu);
#endif
    // End build payload

    hdr.magic        = SAVE_STATE_MAGIC;
    hdr.version      = SAVE_STATE_VERSION;
    hdr.payload_size = (uint32_t)sizeof(*s);
    hdr.crc32        = 0; // or: crc32_ieee(s, sizeof(*s));

    fr = f_open(&fil, save_path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) {
        printf("E f_open(%s) error: %s (%d)\n", save_path, FRESULT_str(fr), fr);
        goto cleanup;
    }
    file_opened = true;

    // Write header
    fr = f_write(&fil, &hdr, sizeof(hdr), &bw);
    if (fr != FR_OK || bw != sizeof(hdr)) {
        printf("E f_write(hdr) error: %s (%d), bw=%u\n", FRESULT_str(fr), fr, (unsigned)bw);
        goto cleanup;
    }

    // Write payload
    size_t written = 0;
    while (written < sizeof(*s)) {
        UINT chunk = (UINT)(((sizeof(*s) - written) > 4096) ? 4096 : (sizeof(*s) - written));
        fr = f_write(&fil, ((const uint8_t *)s) + written, chunk, &bw);
        if (fr != FR_OK || bw != chunk) {
            break;
        }
        written += bw;
        watchdog_update();
    }
    if (fr != FR_OK || written != sizeof(*s)) {
        printf("E f_write(state) error: %s (%d), bw=%u\n", FRESULT_str(fr), fr, (unsigned)bw);
        goto cleanup;
    }

    // 64/128 KB carts: the struct holds the first 32 KB of cart RAM and the
    // rest follows the payload. Appended, so the payload and its version are
    // unchanged and a reader that stops at the payload never sees it.
    if (g_cart_ram_size > sizeof(s->ram)) {
        const size_t extra = g_cart_ram_size - sizeof(s->ram);
        written = 0;
        while (written < extra) {
            UINT chunk = (UINT)(((extra - written) > 4096) ? 4096 : (extra - written));
            fr = f_write(&fil, ram + sizeof(s->ram) + written, chunk, &bw);
            if (fr != FR_OK || bw != chunk) {
                break;
            }
            written += bw;
            watchdog_update();
        }
        if (fr != FR_OK || written != extra) {
            printf("E f_write(state upper cart RAM) error: %s (%d), bw=%u\n",
                   FRESULT_str(fr), fr, (unsigned)bw);
            goto cleanup;
        }
    }

    fr = f_close(&fil);
    file_opened = false;
    if (fr != FR_OK) {
        printf("E f_close error: %s (%d)\n", FRESULT_str(fr), fr);
        // continue cleanup anyway
    }

    printf("I write_cart_save_state(%s) COMPLETE (%u bytes payload)\n",
           save_path, (unsigned)sizeof(*s));

cleanup:
    if (file_opened) {
        FRESULT fr2 = f_close(&fil);
        if (fr2 != FR_OK) {
            printf("E f_close (cleanup) error: %s (%d)\n", FRESULT_str(fr2), fr2);
        }
    }

    if (pSD) {
        f_unmount(pSD->pcName);
    }

    if (s) free(s);

    if (save_path) {
        free(save_path);
        save_path = NULL;
    }


    if (!hold_sd_busy) start_lcd(false, false);
}

// Cart RAM past the first 32 KB, from the .sav: for a state written before a
// 64/128 KB cart had its whole block, which carries only the first 32 KB. The
// card is already mounted. A missing or short .sav leaves the rest as it was.
static void sav_upper_cart_ram_read(void) {
    char *path = (char *)malloc(PATH_MAX_LEN);
    FIL *f = (FIL *)malloc(sizeof(FIL));   // the caller's FIL is still open
    UINT br = 0;
    if (path && f &&
        build_save_path_from_flash(SAVE_BATTERY, path, PATH_MAX_LEN, -1) == 0 &&
        f_open(f, path, FA_READ) == FR_OK) {
        if (f_lseek(f, GB_CART_RAM_ALLOC) == FR_OK)
            f_read(f, ram + GB_CART_RAM_ALLOC, g_cart_ram_size - GB_CART_RAM_ALLOC, &br);
        f_close(f);
    }
    printf("I save state has no upper cart RAM -- %u bytes of it from the .sav\n",
           (unsigned)br);
    free(f);
    free(path);
}

// ============================================================
// READ SAVE STATE
// Returns true if state loaded, false if missing/invalid.
// ============================================================
bool read_cart_save_state(struct gb_s *gb, int override_slot, bool hold_sd_busy) {
    if (!gb) return false;

    shutdown_lcd(false, false);

    UINT br = 0;
    FRESULT fr = FR_INT_ERR;
    FIL fil;
    save_state_header_t hdr;
    char *save_path = NULL;
    gb_save_state_t *s = NULL;
    sd_card_t *pSD = NULL;
    bool file_opened = false;
    bool success = false;

    save_path = (char *)malloc(PATH_MAX_LEN);
    if (!save_path) {
        printf("E malloc save_path failed\n");
        goto cleanup;
    }

    pSD = sd_get_by_num(0);
    fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        goto cleanup;
    }

    if (build_save_path_from_flash(SAVE_STATE, save_path, PATH_MAX_LEN, override_slot) != 0) {
        printf("E build_save_path_from_flash(SAVE_STATE) failed\n");
        goto cleanup;
    }

    fr = f_open(&fil, save_path, FA_READ);
    if (fr != FR_OK) {
        printf("I no save state (%s): %s (%d)\n", save_path, FRESULT_str(fr), fr);
        goto cleanup;
    }
    file_opened = true;

    fr = f_read(&fil, &hdr, sizeof(hdr), &br);
    if (fr != FR_OK || br != sizeof(hdr)) {
        printf("E f_read(hdr) error: %s (%d), br=%u\n", FRESULT_str(fr), fr, (unsigned)br);
        goto cleanup;
    }

    if (hdr.magic != SAVE_STATE_MAGIC) {
        printf("E save state magic mismatch: 0x%08lx\n", (unsigned long)hdr.magic);
        goto cleanup;
    }

    // v2 appended the APU snapshot to the end of the payload, so a v1 file is
    // still a valid prefix of the current struct: read its shorter payload into
    // the front and leave the appended block zeroed. Anything older/newer than
    // the range we know about is refused.
    if (hdr.version > SAVE_STATE_VERSION || hdr.version == 0) {
        printf("E save state version unsupported: file=%lu newest known=%u\n",
               (unsigned long)hdr.version, (unsigned)SAVE_STATE_VERSION);
        goto cleanup;
    }

    const uint32_t expect_size = (hdr.version >= 2u)
                                     ? (uint32_t)sizeof(gb_save_state_t)
                                     : GB_SAVE_STATE_V1_SIZE;

    if (hdr.payload_size != expect_size) {
        printf("E save state size mismatch: file=%lu expected=%lu (v%lu)\n",
               (unsigned long)hdr.payload_size, (unsigned long)expect_size,
               (unsigned long)hdr.version);
        goto cleanup;
    }

    s = (gb_save_state_t *)malloc(sizeof(*s));
    if (!s) {
        printf("E malloc failed for save state (%u bytes)\n", (unsigned)sizeof(*s));
        goto cleanup;
    }
    // Zero first: on a v1 file the appended block is never read from disk, and
    // the APU restore below must see an empty (id == 0) snapshot, not heap junk.
    memset(s, 0, sizeof(*s));

    size_t read_total = 0;
    while (read_total < expect_size) {
        UINT chunk = (UINT)(((expect_size - read_total) > 4096) ? 4096 : (expect_size - read_total));
        fr = f_read(&fil, ((uint8_t *)s) + read_total, chunk, &br);
        if (fr != FR_OK || br != chunk) {
            break;
        }
        read_total += br;
        watchdog_update();
    }
    if (fr != FR_OK || read_total != expect_size) {
        printf("E f_read(state) error: %s (%d), br=%u\n", FRESULT_str(fr), fr, (unsigned)br);
        goto cleanup;
    }

    if (hdr.crc32 != 0) {
        // CRC covers exactly the bytes the file carries, not the zero-padded tail.
        uint32_t crc = crc32_ieee(s, expect_size);
        if (crc != hdr.crc32) {
            printf("E save state CRC mismatch: file=0x%08lx calc=0x%08lx\n",
                   (unsigned long)hdr.crc32, (unsigned long)crc);
            goto cleanup;
        }
    }

    // ---- APPLY RESTORE ----
    memcpy(gb->wram,    s->wram,    WRAM_SIZE);
    memcpy(gb->vram,    s->vram,    VRAM_SIZE);
    memcpy(gb->oam,     s->oam,     OAM_SIZE);
    memcpy(gb->hram_io, s->hram_io, HRAM_IO_SIZE);

    memcpy(ram, s->ram, sizeof(s->ram));
    // 64/128 KB carts: the rest of cart RAM follows the payload (see the
    // write). A state from before that has none, so take it from the .sav.
    if (g_cart_ram_size > sizeof(s->ram)) {
        const UINT extra = (UINT)(g_cart_ram_size - sizeof(s->ram));
        UINT got = 0;
        fr = f_read(&fil, ram + sizeof(s->ram), extra, &got);
        if (fr != FR_OK || got != extra) sav_upper_cart_ram_read();
    }

    gb->cpu_reg = s->cpu_reg;
    gb->counter = s->counter;

    gb->selected_rom_bank = s->selected_rom_bank;
    gb->cart_ram_bank     = s->cart_ram_bank;
    gb->enable_cart_ram   = s->enable_cart_ram;
    gb->cart_mode_select  = s->cart_mode_select;

    gb->rtc_latched = s->rtc_latched;
    gb->rtc_real    = s->rtc_real;

    gb->gb_ime  = s->gb_ime;
    gb->gb_halt = s->gb_halt;

    // display.bg_palette / sp_palette are the DECODED form of BGP/OBP0/OBP1 and
    // are only ever written by __gb_write's 0xFF47..0xFF49 cases. Restoring
    // hram_io wholesale skips that decode, so a loaded state kept whatever
    // gb_reset() left behind (BGP=0xFC -> almost everything dark) until the game
    // next wrote a palette register — the classic "load a DMG save state, colours
    // are wrong, they fix themselves on the next level" bug. Re-derive them from
    // the bytes we just restored; no save-state format change needed since
    // hram_io already carries the registers.
    gb->display.bg_palette[0] =  gb->hram_io[IO_BGP]        & 0x03;
    gb->display.bg_palette[1] = (gb->hram_io[IO_BGP]  >> 2) & 0x03;
    gb->display.bg_palette[2] = (gb->hram_io[IO_BGP]  >> 4) & 0x03;
    gb->display.bg_palette[3] = (gb->hram_io[IO_BGP]  >> 6) & 0x03;

    gb->display.sp_palette[0] =  gb->hram_io[IO_OBP0]       & 0x03;
    gb->display.sp_palette[1] = (gb->hram_io[IO_OBP0] >> 2) & 0x03;
    gb->display.sp_palette[2] = (gb->hram_io[IO_OBP0] >> 4) & 0x03;
    gb->display.sp_palette[3] = (gb->hram_io[IO_OBP0] >> 6) & 0x03;

    gb->display.sp_palette[4] =  gb->hram_io[IO_OBP1]       & 0x03;
    gb->display.sp_palette[5] = (gb->hram_io[IO_OBP1] >> 2) & 0x03;
    gb->display.sp_palette[6] = (gb->hram_io[IO_OBP1] >> 4) & 0x03;
    gb->display.sp_palette[7] = (gb->hram_io[IO_OBP1] >> 6) & 0x03;

#if WALNUT_FULL_GBC_SUPPORT
    gb->cgb.cgbMode          = s->cgb.cgbMode;
    gb->cgb.doubleSpeed      = s->cgb.doubleSpeed;
    gb->cgb.doubleSpeedPrep  = s->cgb.doubleSpeedPrep;
    gb->cgb.wramBank         = s->cgb.wramBank;
    gb->cgb.wramBankOffset   = s->cgb.wramBankOffset;
    gb->cgb.vramBank         = s->cgb.vramBank;
    gb->cgb.vramBankOffset   = s->cgb.vramBankOffset;

    memcpy(gb->cgb.fixPalette,  s->cgb.fixPalette,  sizeof(s->cgb.fixPalette));
    memcpy(gb->cgb.OAMPalette,  s->cgb.OAMPalette,  sizeof(s->cgb.OAMPalette));
    memcpy(gb->cgb.BGPalette,   s->cgb.BGPalette,   sizeof(s->cgb.BGPalette));

    gb->cgb.OAMPaletteID    = s->cgb.OAMPaletteID;
    gb->cgb.BGPaletteID     = s->cgb.BGPaletteID;
    gb->cgb.OAMPaletteInc   = s->cgb.OAMPaletteInc;
    gb->cgb.BGPaletteInc    = s->cgb.BGPaletteInc;
    gb->cgb.paletteDirtyMask = ~0ull;
    gb->cgb.paletteEpoch++;

    gb->cgb.dmaActive       = s->cgb.dmaActive;
    gb->cgb.dmaMode         = s->cgb.dmaMode;
    gb->cgb.dmaSize         = s->cgb.dmaSize;
    gb->cgb.dmaSource       = s->cgb.dmaSource;
    gb->cgb.dmaDest         = s->cgb.dmaDest;
#endif

#if ENABLE_SOUND
    // No usable snapshot (pre-v2 file, or one written by the other synthesis
    // engine) -> reset the APU rather than leaving it alone. Leaving it alone
    // means the channels from before the load keep running: the old track
    // audibly bleeds through until the game next writes a sound register.
    // Post-boot defaults are silent-until-written, which is the lesser evil.
    if (!audio_load_state(&s->apu)) {
        if (s->apu.id != MINIGB_APU_STATE_ID_NONE) {
            printf("I save state APU snapshot not usable (id=0x%08lx) - resetting APU\n",
                   (unsigned long)s->apu.id);
        }
        audio_init();
    }
#endif
    // The state carried its own rtc_real/rtc_latched, so the in-game clock just
    // moved back to whenever it was written. Re-check it now rather than on the
    // next lazy poll.
    gen2_clock_arm();

    // ---- END APPLY RESTORE ----

    success = true;
    printf("I read_cart_save_state(%s) COMPLETE (%u bytes payload)\n",
           save_path, (unsigned)sizeof(*s));

cleanup:
    if (file_opened) {
        f_close(&fil);
    }
    if (pSD) f_unmount(pSD->pcName);

    if (s) free(s);
    if (save_path) { free(save_path); save_path = NULL; }

    if (!hold_sd_busy) start_lcd(false, false);

    return success;
}

// ============================================================
// DOES A SAVE STATE CARRY THE SAVE IT WOULD BE LOADED OVER?
//
// A state is the whole machine INCLUDING its own copy of cart RAM, so loading
// one replaces the battery save that the launch just resolved. Auto Load State
// is safe on the premise that the two agree -- and they do whenever they were
// written together (switch-off, Exit & Save, sleep).
//
// Play Cartridge adds a way for them not to: "Keep cartridge save" puts the
// cartridge's save where the SD one was, while the auto-state beside it is still
// the SD playthrough. Resuming that would quietly throw away the save the user
// had just picked. So a cartridge launch resumes its auto-state only when this
// returns true (main.c) -- the premise, checked instead of assumed.
//
// Reads the state's header and its `ram` field only, never the whole state.
// Leaves the card unmounted and the panel off, the way the load that follows
// expects to find them.
// ============================================================
bool save_state_matches_sav(struct gb_s *gb, int slot) {
    if (!gb) return false;

    size_t save_size = 0;
    gb_get_save_size_s(gb, &save_size);
    if (save_size > sizeof(((gb_save_state_t *)0)->ram))
        save_size = sizeof(((gb_save_state_t *)0)->ram);
    // MBC2 cells are four bits wide; the high nibble is whatever the bus held.
    const uint8_t mask = (gb->mbc == 2) ? 0x0F : 0xFF;

    shutdown_lcd(false, false);

    bool same = false;
    sd_card_t *pSD = sd_get_by_num(0);
    // Two FILs (~560 bytes each) and two paths: heap, not an 8 KB stack.
    FIL *f = (FIL *)malloc(2 * sizeof(FIL));
    char *path = (char *)malloc(2 * PATH_MAX_LEN);
    uint8_t *buf = (uint8_t *)malloc(2 * 1024);
    char *st_path = NULL, *sv_path = NULL;
    bool open_st = false, open_sv = false;
    save_state_header_t hdr;
    UINT br = 0;

    if (!f || !path || !buf) goto done;
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) goto done;

    st_path = path;
    sv_path = path + PATH_MAX_LEN;
    if (build_save_path_from_flash(SAVE_STATE, st_path, PATH_MAX_LEN, slot) != 0 ||
        build_save_path_from_flash(SAVE_BATTERY, sv_path, PATH_MAX_LEN, -1) != 0) goto unmount;

    if (f_open(&f[0], st_path, FA_READ) != FR_OK) goto unmount;   // no state: nothing to resume
    open_st = true;
    // The same acceptance test read_cart_save_state() applies, so this never
    // vouches for a file the loader would then refuse.
    if (f_read(&f[0], &hdr, sizeof(hdr), &br) != FR_OK || br != sizeof(hdr) ||
        hdr.magic != SAVE_STATE_MAGIC || hdr.version == 0 ||
        hdr.version > SAVE_STATE_VERSION ||
        hdr.payload_size != ((hdr.version >= 2u) ? (uint32_t)sizeof(gb_save_state_t)
                                                 : GB_SAVE_STATE_V1_SIZE)) goto unmount;
    // `ram` sits at the same offset in v1 and v2 -- v2 only appended the APU.
    if (f_lseek(&f[0], (FSIZE_t)sizeof(hdr) + offsetof(gb_save_state_t, ram)) != FR_OK) goto unmount;

    if (f_open(&f[1], sv_path, FA_READ) != FR_OK) goto unmount;
    open_sv = true;

    same = true;
    for (size_t off = 0; same && off < save_size; ) {
        const UINT n = (UINT)((save_size - off) > 1024 ? 1024 : (save_size - off));
        UINT na = 0, nb = 0;
        if (f_read(&f[0], buf, n, &na) != FR_OK || f_read(&f[1], buf + 1024, n, &nb) != FR_OK ||
            na != n || nb != n) {
            same = false;
            break;
        }
        for (UINT i = 0; i < n; i++) {
            if ((buf[i] ^ buf[1024 + i]) & mask) { same = false; break; }
        }
        off += n;
        watchdog_update();
    }
    printf("I auto-state vs %s: %s\n", sv_path,
           same ? "same save, resuming it" : "DIFFERENT save, booting from the .sav");

unmount:
    if (open_st) f_close(&f[0]);
    if (open_sv) f_close(&f[1]);
    f_unmount(pSD->pcName);
done:
    free(buf);
    free(path);
    free(f);
    return same;
}

// ------------------------------------------------------------
// Small helpers: big-endian write, CRC32, Adler32
// ------------------------------------------------------------
static void be32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)((v >> 24) & 0xFF);
    out[1] = (uint8_t)((v >> 16) & 0xFF);
    out[2] = (uint8_t)((v >>  8) & 0xFF);
    out[3] = (uint8_t)((v >>  0) & 0xFF);
}

static uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t*)data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

// Adler32 for zlib stream trailer
static void adler32_update(uint32_t *a, uint32_t *b, const uint8_t *data, size_t len) {
    // Adler32 mod prime 65521
    const uint32_t MOD = 65521u;
    uint32_t aa = *a;
    uint32_t bb = *b;
    while (len--) {
        aa += *data++;
        if (aa >= MOD) aa -= MOD;
        bb += aa;
        bb %= MOD;
    }
    *a = aa;
    *b = bb;
}

// ------------------------------------------------------------
// Convert RGB565 -> RGB888 (nice expansion)
// ------------------------------------------------------------
static inline void rgb565_to_rgb888(uint16_t p, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint8_t r5 = (p >> 11) & 0x1F;
    uint8_t g6 = (p >>  5) & 0x3F;
    uint8_t b5 = (p >>  0) & 0x1F;

    // Expand to 8-bit: replicate MSBs
    *r = (r5 << 3) | (r5 >> 2);
    *g = (g6 << 2) | (g6 >> 4);
    *b = (b5 << 3) | (b5 >> 2);
}

// ------------------------------------------------------------
// Build screenshot path using ROM filename stored in flash
// (uses your existing read_rom_settings + build_save_path)
// ------------------------------------------------------------
static int build_screenshot_path_from_flash(int screenshot_num, char *out_path, size_t out_path_size) {
    char rom_filename[FILENAME_MAX_LEN];
    uint8_t battery_slot, save_state_slot;

    if (!read_rom_settings(rom_filename, sizeof(rom_filename), &battery_slot, &save_state_slot, false)) {
        printf("E: No valid flash settings found\n");
        return -1;
    }

    // screenshot_num is the slot for screenshotN.png
    return build_save_path(rom_filename, SAVE_SCREENSHOT, screenshot_num, out_path, out_path_size);
}

// ------------------------------------------------------------
// Sector-aligned write sink
//
// The PNG is emitted in small pieces (a 481-byte scanline, a 5-byte deflate
// block header, a 4-byte CRC...). Handing those straight to f_write is the slow
// way to fill a card: FatFs only takes its multi-sector fast path when the write
// is >= 512 bytes AND the file position is already sector-aligned, which a
// 481-byte row never is. Everything therefore dribbled through the file's single
// sector cache and left as ~136 separate CMD24 single-block transactions, each
// paying its own command + busy-wait + CMD13 status round trip.
//
// So we accumulate into a multiple-of-512 buffer and only ever hand f_write
// whole sectors. That keeps fptr aligned on every call, so FatFs issues one
// disk_write() per flush and the driver turns it into a single CMD25 multi-block
// burst. Only the final short tail is written unaligned.
// ------------------------------------------------------------
typedef struct {
    FIL      *fil;
    uint8_t  *buf;   // NULL => pass through straight to f_write
    uint32_t  cap;   // multiple of 512
    uint32_t  len;
} png_wsink_t;

static FRESULT png_wsink_raw_write(FIL *fil, const void *buf, UINT len) {
    UINT bw = 0;
    FRESULT fr = f_write(fil, buf, len, &bw);
    if (fr != FR_OK) return fr;
    if (bw != len)   return FR_DISK_ERR;
    return FR_OK;
}

// final=false flushes only whole sectors (keeps the file position aligned);
// final=true flushes the remaining tail as well.
static FRESULT png_wsink_flush(png_wsink_t *s, bool final) {
    if (!s->buf || s->len == 0) return FR_OK;

    uint32_t n = final ? s->len : (s->len & ~511u);
    if (n == 0) return FR_OK;

    FRESULT fr = png_wsink_raw_write(s->fil, s->buf, n);
    if (fr != FR_OK) return fr;

    s->len -= n;
    if (s->len) memmove(s->buf, s->buf + n, s->len);   // carry the partial sector
    return FR_OK;
}

static FRESULT write_bytes(png_wsink_t *s, const void *buf, UINT len) {
    if (!s->buf) return png_wsink_raw_write(s->fil, buf, len);   // no staging buffer

    const uint8_t *p = (const uint8_t *)buf;
    while (len) {
        if (s->len == s->cap) {
            FRESULT fr = png_wsink_flush(s, false);
            if (fr != FR_OK) return fr;
            // cap is a multiple of 512 and the flush left < 512 behind, so this
            // always frees space -- no chance of spinning here.
        }
        uint32_t n = s->cap - s->len;
        if (n > len) n = len;
        memcpy(s->buf + s->len, p, n);
        s->len += n;
        p      += n;
        len    -= n;
    }
    return FR_OK;
}

static FRESULT write_png_chunk_begin(png_wsink_t *s, const char type[4], uint32_t data_len, uint32_t *crc_io) {
    uint8_t len_be[4];
    be32(len_be, data_len);

    FRESULT fr = write_bytes(s, len_be, 4);
    if (fr != FR_OK) return fr;

    fr = write_bytes(s, type, 4);
    if (fr != FR_OK) return fr;

    // CRC starts over type+data
    uint32_t crc = 0;
    crc = crc32_update(crc, type, 4);
    *crc_io = crc;
    return FR_OK;
}

static FRESULT write_png_chunk_data(png_wsink_t *s, const void *data, uint32_t len, uint32_t *crc_io) {
    FRESULT fr = write_bytes(s, data, (UINT)len);
    if (fr != FR_OK) return fr;

    *crc_io = crc32_update(*crc_io, data, len);
    return FR_OK;
}

static FRESULT write_png_chunk_end(png_wsink_t *s, uint32_t crc) {
    uint8_t crc_be[4];
    be32(crc_be, crc);
    return write_bytes(s, crc_be, 4);
}

// Parse "screenshotN.png" (case-insensitive) -> N, or -1 if it isn't one.
static int screenshot_index_from_name(const char *name) {
    static const char pfx[] = "screenshot";
    if (!name) return -1;

    size_t i = 0;
    for (; pfx[i]; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != pfx[i]) return -1;
    }

    if (name[i] < '0' || name[i] > '9') return -1;
    long n = 0;
    while (name[i] >= '0' && name[i] <= '9') {
        n = n * 10 + (name[i++] - '0');
        if (n > 1000000L) return -1;   // absurd index; ignore the file
    }

    static const char ext[] = ".png";
    for (size_t e = 0; e < 4; e++) {
        char c = name[i + e];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != ext[e]) return -1;
    }
    return name[i + 4] == '\0' ? (int)n : -1;
}

// Highest index the used-bitmap can track; past that we just append after the max.
#define SCREENSHOT_SCAN_MAX 1024

// Returns true and sets *out_num to the first available screenshot index.
// Also hands back the save folder (no trailing slash) so the caller doesn't have
// to rebuild it -- see the cost note below.
// Returns false if it couldn't find one (or an unexpected FS error happened).
//
// This walks the game's save folder ONCE. It used to probe screenshot0, 1, 2...
// with f_stat until one was missing, but every probe first called
// build_screenshot_path_from_flash(), i.e. a full mount + open + read of the ROM
// settings file plus three f_mkdir calls -- ~5 SD ops per screenshot already on
// the card. A game with a couple dozen shots blew the 2s watchdog before it ever
// reached a free index and the console rebooted mid-capture.
static bool screenshot_find_free_num(int *out_num, char *out_folder, size_t out_folder_sz) {
    if (!out_num) return false;

    bool ok = false;
    bool dir_open = false;

    // Heap allocate these instead of stack (DIR/FILINFO are large with LFN on)
    DIR     *dir  = (DIR *)malloc(sizeof(DIR));
    FILINFO *fno  = (FILINFO *)malloc(sizeof(FILINFO));
    char    *path = (char *)malloc(PATH_MAX_LEN);
    uint8_t *used = (uint8_t *)calloc(SCREENSHOT_SCAN_MAX / 8, 1);

    if (!dir || !fno || !path || !used) {
        printf("E malloc failed (dir=%p fno=%p path=%p used=%p)\n", dir, fno, path, used);
        goto cleanup;
    }

    // One settings read + one mkdir pass; index 0 is just a throwaway to get the
    // folder, which we recover by trimming the filename off.
    if (build_screenshot_path_from_flash(0, path, PATH_MAX_LEN) != 0) {
        goto cleanup;
    }
    char *slash = strrchr(path, '/');
    if (!slash) goto cleanup;
    *slash = '\0';

    FRESULT fr = f_opendir(dir, path);
    if (fr != FR_OK) {
        printf("E f_opendir(%s) error: %s (%d)\n", path, FRESULT_str(fr), fr);
        goto cleanup;
    }
    dir_open = true;

    int max_seen = -1;
    for (;;) {
        fr = f_readdir(dir, fno);
        if (fr != FR_OK) {
            printf("E f_readdir(%s) error: %s (%d)\n", path, FRESULT_str(fr), fr);
            goto cleanup;
        }
        if (fno->fname[0] == 0) break;          // end of directory
        if (fno->fattrib & AM_DIR) continue;
        watchdog_update();                       // cheap insurance on huge folders

        int n = screenshot_index_from_name((const char *)fno->fname);
        if (n < 0) continue;
        if (n > max_seen) max_seen = n;
        if (n < SCREENSHOT_SCAN_MAX) used[n >> 3] |= (uint8_t)(1u << (n & 7));
    }

    *out_num = max_seen + 1;                     // fallback if 0..MAX-1 are all taken
    for (int n = 0; n < SCREENSHOT_SCAN_MAX; n++) {
        if (!(used[n >> 3] & (1u << (n & 7)))) { *out_num = n; break; }
    }
    if (out_folder && out_folder_sz) {
        strncpy(out_folder, path, out_folder_sz - 1);
        out_folder[out_folder_sz - 1] = '\0';
    }
    ok = true;

cleanup:
    if (dir_open) f_closedir(dir);
    free(used);
    free(path);
    free(fno);
    free(dir);
    return ok;
}

// ------------------------------------------------------------
// Palette (color type 3) support for the screenshot writer.
//
// A GBC frame can only ever hold a few dozen distinct colors (8 BG + 8 OBJ
// palettes of 4), so an indexed PNG stores one byte per pixel instead of three:
// 160x144 goes from ~69KB to ~23KB, which is a third of the SD traffic to write
// AND to read back in the Photos app. Anything with more than 256 colors (a
// future camera accessory, say) simply falls back to the truecolor path.
// ------------------------------------------------------------
#define SCREENSHOT_MAX_PAL 256

// Collect the distinct RGB565 values in the frame, ascending. Returns the entry
// count, or -1 if the image needs more than 256 colors / the scratch bitmap
// wouldn't allocate -- either way the caller falls back to truecolor.
// Reads the frame on screen through gpu.h's frame view (fb_view_*), so it works
// for the 160x144 RGB frames and the Master System's indexed ones alike.
static int screenshot_build_palette(int w, int h, uint16_t *rowpix, uint16_t *pal565) {
    // 64Ki 1-bit flags = 8KB, so "have I seen this color" is O(1) instead of a
    // linear rescan of the palette for all 23040 pixels.
    uint32_t *seen = (uint32_t *)calloc(65536u / 32u, sizeof(uint32_t));
    if (!seen) return -1;

    int n = 0;
    for (int y = 0; y < h; y++) {
        fb_view_row(y, rowpix);
        for (int x = 0; x < w; x++) {
            uint16_t v = unwarm_rgb565(rowpix[x]);
            uint32_t word = (uint32_t)v >> 5, bit = 1u << (v & 31);
            if (seen[word] & bit) continue;
            seen[word] |= bit;
            if (++n > SCREENSHOT_MAX_PAL) { free(seen); return -1; }
        }
    }

    // Emit ascending so the row encoder can binary-search for an index.
    int k = 0;
    for (uint32_t v = 0; v < 65536u && k < n; v++) {
        if (seen[v >> 5] & (1u << (v & 31))) pal565[k++] = (uint16_t)v;
    }
    free(seen);
    return n;
}

// The palette is sorted and was built from these exact pixels, so this always hits.
static inline uint8_t screenshot_pal_index(const uint16_t *pal, int n, uint16_t v) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (pal[mid] == v) return (uint8_t)mid;
        if (pal[mid] <  v) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

// ------------------------------------------------------------
// Main: Write screenshot PNG of the game frame on screen, at the system's own
// resolution (160x144; Master System 256x192 / 256x224; GBA 240x160, or
// 240x216 for an Emerald overworld frame in the 10:9 view).
// ------------------------------------------------------------
bool write_screenshot_png_from_fb(int screenshot_num,
                                  bool hold_sd_busy)
{
    if (fb_view_w() <= 0 || fb_view_h() <= 0) return false;

    shutdown_lcd(false, false);
    // The size once the panel is parked: the GBA's frame height varies (plain
    // 160 / tall 216) and core1 may flip frames until shutdown_lcd stops it
    // (the Tilt Left+A gesture shoots mid-game).
    const int img_w = fb_view_w(), img_h = fb_view_h();

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        if (!hold_sd_busy) start_lcd(false, false);
        return false;
    }

    bool ok = false;
    FIL fil;
    bool fil_open = false;

    // ----------------------------
    // Heap allocations
    // ----------------------------
    // Palette first: its 8KB of scratch is freed before we take the staging
    // buffer below, so the two don't stack up in the heap at the same time.
    uint16_t *rowpix = (uint16_t *)malloc((size_t)img_w * sizeof(uint16_t));
    uint16_t *pal565 = (uint16_t *)malloc(SCREENSHOT_MAX_PAL * sizeof(uint16_t));
    int  pal_n   = (pal565 && rowpix) ? screenshot_build_palette(img_w, img_h, rowpix, pal565) : -1;
    bool indexed = (pal_n > 0);

    char    *path  = (char *)malloc(PATH_MAX_LEN);
    uint8_t *ihdr  = (uint8_t *)malloc(13);
    const uint32_t row_bytes = indexed ? (1 + (uint32_t)img_w) : (1 + (3 * (uint32_t)img_w));
    uint8_t *rowbuf = (uint8_t *)malloc(row_bytes);

    // Staging buffer for the sector-aligned sink. Bigger = fewer, longer CMD25
    // bursts; take what we can get and fall back to unbuffered (still correct,
    // just back to the old single-block speed) if the heap is too tight.
    png_wsink_t sink = { .fil = &fil, .buf = NULL, .cap = 0, .len = 0 };
    static const uint32_t sink_sizes[] = { 8192, 4096, 1024 };
    for (size_t i = 0; i < count_of(sink_sizes); i++) {
        sink.buf = (uint8_t *)malloc(sink_sizes[i]);
        if (sink.buf) { sink.cap = sink_sizes[i]; break; }
    }
    if (!sink.buf) printf("W screenshot sink unbuffered (low heap)\n");

    if (!path || !ihdr || !rowbuf || !rowpix) {
        printf("E malloc failed (path=%p ihdr=%p rowbuf=%p rowpix=%p)\n", path, ihdr, rowbuf, rowpix);
        goto cleanup;
    }

    int use_num = screenshot_num;

    if (use_num < 0) {
        // The scan already read the ROM settings and made the folder, so it hands
        // the folder back in `path` and we just append the filename -- no second
        // build_screenshot_path_from_flash() (mount + settings read + 3x mkdir).
        if (!screenshot_find_free_num(&use_num, path, PATH_MAX_LEN)) {
            printf("E could not find free screenshot number\n");
            goto cleanup;
        }
        size_t flen = strlen(path);
        snprintf(path + flen, PATH_MAX_LEN - flen, "/screenshot%d.png", use_num);
    } else if (build_screenshot_path_from_flash(use_num, path, PATH_MAX_LEN) != 0) {
        printf("E build_screenshot_path_from_flash failed\n");
        goto cleanup;
    }

    fr = f_open(&fil, path, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) {
        printf("E f_open(%s) error: %s (%d)\n", path, FRESULT_str(fr), fr);
        goto cleanup;
    }
    fil_open = true;

    // ----------------------------
    // PNG signature
    // ----------------------------
    static const uint8_t png_sig[8] = { 137,80,78,71,13,10,26,10 };
    fr = write_bytes(&sink, png_sig, 8);
    if (fr != FR_OK) goto fail;

    // ----------------------------
    // IHDR chunk (13 bytes)
    // ----------------------------
    // width, height
    be32(&ihdr[0],  (uint32_t)img_w);
    be32(&ihdr[4],  (uint32_t)img_h);
    ihdr[8]  = 8;  // bit depth
    ihdr[9]  = indexed ? 3 : 2;  // color type: palette, or truecolor RGB
    ihdr[10] = 0;  // compression
    ihdr[11] = 0;  // filter
    ihdr[12] = 0;  // interlace

    {
        uint32_t crc = 0;
        fr = write_png_chunk_begin(&sink, "IHDR", 13, &crc);
        if (fr != FR_OK) goto fail;
        fr = write_png_chunk_data(&sink, ihdr, 13, &crc);
        if (fr != FR_OK) goto fail;
        fr = write_png_chunk_end(&sink, crc);
        if (fr != FR_OK) goto fail;
    }

    // ----------------------------
    // PLTE chunk (indexed only) -- must precede IDAT
    // ----------------------------
    if (indexed) {
        uint32_t crc = 0;
        fr = write_png_chunk_begin(&sink, "PLTE", (uint32_t)pal_n * 3, &crc);
        if (fr != FR_OK) goto fail;
        for (int i = 0; i < pal_n; i++) {
            uint8_t e[3];
            rgb565_to_rgb888(pal565[i], &e[0], &e[1], &e[2]);
            fr = write_png_chunk_data(&sink, e, 3, &crc);
            if (fr != FR_OK) goto fail;
        }
        fr = write_png_chunk_end(&sink, crc);
        if (fr != FR_OK) goto fail;
    }

    // ----------------------------
    // IDAT chunk: zlib stream w/ stored blocks
    // ----------------------------
    const uint32_t raw_bytes = row_bytes * (uint32_t)img_h;
    const uint32_t max_block = 65535u;

    // number of stored blocks needed
    uint32_t blocks = (raw_bytes + max_block - 1) / max_block;

    // zlib stream size: header(2) + blocks*(5) + raw_bytes + adler(4)
    uint32_t idat_data_len = 2 + blocks * 5 + raw_bytes + 4;

    uint32_t idat_crc = 0;
    fr = write_png_chunk_begin(&sink, "IDAT", idat_data_len, &idat_crc);
    if (fr != FR_OK) goto fail;

    // zlib header: CMF/FLG (stored blocks friendly)
    {
        uint8_t zhdr[2] = { 0x78, 0x01 };
        fr = write_png_chunk_data(&sink, zhdr, 2, &idat_crc);
        if (fr != FR_OK) goto fail;
    }

    // Adler32 over the *raw* (uncompressed) scanline bytes
    uint32_t adler_a = 1;
    uint32_t adler_b = 0;

    // Stream raw bytes with stored blocks
    uint32_t remaining = raw_bytes;
    uint32_t raw_pos = 0; // counts how many raw bytes we've emitted (for block boundaries)

    for (uint32_t bi = 0; bi < blocks; bi++) {
        uint32_t block_len = (remaining > max_block) ? max_block : remaining;
        remaining -= block_len;

        // Stored block header:
        // 1 byte: BFINAL(1) + BTYPE(2) -> for stored: BTYPE=00
        // then LEN (2 LE), NLEN (2 LE)
        uint8_t bhdr[5];
        uint8_t bfinal = (bi == (blocks - 1)) ? 1 : 0;
        bhdr[0] = (uint8_t)(bfinal); // BTYPE=00, so just BFINAL in bit0

        uint16_t LEN  = (uint16_t)block_len;
        uint16_t NLEN = (uint16_t)~LEN;

        bhdr[1] = (uint8_t)(LEN & 0xFF);
        bhdr[2] = (uint8_t)((LEN >> 8) & 0xFF);
        bhdr[3] = (uint8_t)(NLEN & 0xFF);
        bhdr[4] = (uint8_t)((NLEN >> 8) & 0xFF);

        fr = write_png_chunk_data(&sink, bhdr, 5, &idat_crc);
        if (fr != FR_OK) goto fail;

        // Now emit block_len raw bytes.
        // Our raw data is scanlines, so we generate by rows and slice as needed.
        uint32_t block_left = block_len;

        while (block_left > 0) {
            // Determine which row we're in and offset within that row
            uint32_t row_index = raw_pos / row_bytes;
            uint32_t row_off   = raw_pos % row_bytes;

            // Build row buffer if we are at row start
            if (row_off == 0) {
                rowbuf[0] = 0; // filter type 0
                // unwarm: strip the night blue-light shift so the saved PNG
                // is the game's real colors, not the panel's night look.
                fb_view_row((int)row_index, rowpix);
                if (indexed) {
                    for (uint32_t x = 0; x < (uint32_t)img_w; x++) {
                        rowbuf[1 + x] = screenshot_pal_index(
                            pal565, pal_n, unwarm_rgb565(rowpix[x]));
                    }
                } else {
                    for (uint32_t x = 0; x < (uint32_t)img_w; x++) {
                        uint8_t r, g, b;
                        rgb565_to_rgb888(unwarm_rgb565(rowpix[x]), &r, &g, &b);
                        rowbuf[1 + 3*x + 0] = r;
                        rowbuf[1 + 3*x + 1] = g;
                        rowbuf[1 + 3*x + 2] = b;
                    }
                }
            }

            // Emit as much as we can from current row
            uint32_t can = row_bytes - row_off;
            if (can > block_left) can = block_left;

            // Update Adler32 with the raw bytes we are emitting
            adler32_update(&adler_a, &adler_b, &rowbuf[row_off], can);

            fr = write_png_chunk_data(&sink, &rowbuf[row_off], can, &idat_crc);
            if (fr != FR_OK) goto fail;

            raw_pos    += can;
            block_left -= can;
        }
    }

    // Write Adler32 (big-endian) at end of zlib stream
    {
        uint32_t adler = (adler_b << 16) | adler_a;
        uint8_t adler_be[4];
        be32(adler_be, adler);
        fr = write_png_chunk_data(&sink, adler_be, 4, &idat_crc);
        if (fr != FR_OK) goto fail;
    }

    fr = write_png_chunk_end(&sink, idat_crc);
    if (fr != FR_OK) goto fail;

    // ----------------------------
    // IEND chunk
    // ----------------------------
    {
        uint32_t crc = 0;
        fr = write_png_chunk_begin(&sink, "IEND", 0, &crc);
        if (fr != FR_OK) goto fail;
        fr = write_png_chunk_end(&sink, crc);
        if (fr != FR_OK) goto fail;
    }

    // Push the trailing partial sector out before the file is closed.
    fr = png_wsink_flush(&sink, true);
    if (fr != FR_OK) goto fail;

    ok = true;
    goto cleanup;

fail:
    printf("E screenshot write failed: %s (%d)\n", FRESULT_str(fr), fr);

cleanup:
    if (fil_open) {
        FRESULT fr2 = f_close(&fil);
        if (fr2 != FR_OK) {
            printf("E f_close error: %s (%d)\n", FRESULT_str(fr2), fr2);
        }
    }

    f_unmount(pSD->pcName);
    if (!hold_sd_busy) start_lcd(false, false);

    if (ok) {
        printf("I screenshot saved: %s (%dx%d, %s)\n", path ? path : "(null)",
               img_w, img_h,
               indexed ? "indexed" : "truecolor");
    }

    free(rowpix);
    free(pal565);
    free(sink.buf);
    free(rowbuf);
    free(ihdr);
    free(path);

    return ok;
}

// ------------------------------------------------------------
// Raw RGB565 dump of the current game framebuffer, used as the
// rom-selector background. Single fixed file — overwritten each
// time the player auto-saves on exit/power-off so the launcher
// always shows the most recent paused frame (matches the
// Start = resume behavior).
// ------------------------------------------------------------
// Lives in the system's own folder: <dir>/last_exit.rgb565 (emu_core.h), or
// <dir>/sleep_exit.rgb565 for a nap (ROM_SELECTOR_BG_NAME, near the top).

// The backdrop is always 160x144. A wider frame (Master System) is scaled down
// to the full width at its own aspect (256x192 -> 160x120) and letterboxed.
bool write_last_exit_screen_rgb565(bool hold_sd_busy) {
    if (fb_view_w() <= 0 || fb_view_h() <= 0) return false;

    shutdown_lcd(false, false);
    // The size once the panel is parked (see write_screenshot_png_from_fb).
    const int src_w = fb_view_w(), src_h = fb_view_h();

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E last_exit f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        if (!hold_sd_busy) start_lcd(false, false);
        return false;
    }

    char *path = (char *)malloc(PATH_MAX_LEN);
    if (!path) {
        printf("E last_exit malloc path failed\n");
        f_unmount(pSD->pcName);
        if (!hold_sd_busy) start_lcd(false, false);
        return false;
    }
    snprintf(path, PATH_MAX_LEN, "%s/%s/%s", pSD->pcName, emu_dir(),
             g_save_to_sleep_backup ? SLEEP_EXIT_BG_NAME : ROM_SELECTOR_BG_NAME);

    // Output geometry: full width, height at the source's aspect, centred.
    int out_h = (src_h * EMU_FB_W) / src_w;
    if (out_h > EMU_FB_H) out_h = EMU_FB_H;
    const int voff = (EMU_FB_H - out_h) / 2;
    // 12 output rows per f_write (3840 B), built from the frame view.
    enum { LE_ROWS = 12 };
    uint16_t *rowpix = (uint16_t *)malloc((size_t)src_w * sizeof(uint16_t));
    uint16_t *chunkbuf = (uint16_t *)malloc((size_t)LE_ROWS * EMU_FB_W * sizeof(uint16_t));

    bool ok = false;
    FIL fil;
    fr = (rowpix && chunkbuf) ? f_open(&fil, path, FA_CREATE_ALWAYS | FA_WRITE) : FR_NOT_ENOUGH_CORE;
    if (fr == FR_OK) {
        const size_t total = (size_t)EMU_FB_W * (size_t)EMU_FB_H * sizeof(uint16_t);
        size_t written = 0;
        for (int y0 = 0; y0 < EMU_FB_H && fr == FR_OK; y0 += LE_ROWS) {
            const int rows = (EMU_FB_H - y0) < LE_ROWS ? (EMU_FB_H - y0) : LE_ROWS;
            for (int r = 0; r < rows; r++) {
                uint16_t *dst = chunkbuf + (size_t)r * EMU_FB_W;
                const int oy = y0 + r - voff;
                if (oy < 0 || oy >= out_h) {
                    memset(dst, 0, EMU_FB_W * sizeof(uint16_t));
                    continue;
                }
                fb_view_row((oy * src_h) / out_h, rowpix);
                for (int x = 0; x < EMU_FB_W; x++) dst[x] = rowpix[(x * src_w) / EMU_FB_W];
            }
            const UINT chunk = (UINT)((size_t)rows * EMU_FB_W * sizeof(uint16_t));
            UINT bw = 0;
            fr = f_write(&fil, chunkbuf, chunk, &bw);
            if (fr != FR_OK || bw != chunk) break;
            written += bw;
            watchdog_update();
        }
        f_close(&fil);
        ok = (fr == FR_OK && written == total);
        if (ok) printf("I last_exit rgb565 saved: %s\n", path);
        else    printf("E last_exit rgb565 write failed: %s (%d) bw_total=%u\n",
                       FRESULT_str(fr), fr, (unsigned)written);
    } else {
        printf("E last_exit f_open(%s): %s (%d)\n", path, FRESULT_str(fr), fr);
    }

    free(rowpix);
    free(chunkbuf);
    free(path);
    f_unmount(pSD->pcName);
    if (!hold_sd_busy) start_lcd(false, false);
    return ok;
}

// Take the CARD through init again after a bus fault.
//
// spi_recover_after_timeout() (spi.c) fixes the BUS -- it kills the DMA channels,
// drops the stale completion IRQ and drains the RX FIFO -- but it deliberately
// stops there, and nothing re-inits the card. That gap is why one lost byte
// killed the whole session: the byte desyncs the card mid-multi-block-read, so
// the CMD12 that ends the read gets no response, and from there every command
// cascades (CRC errors on CMD13 -> "Card ECC Failed" -> "Card is Locked" ->
// f_mount failures -> "W SD not idle before power off") until a power cycle.
//
// Re-init is the documented cure: CMD0 puts the card back in SPI idle from ANY
// state, which is exactly what a desynced card needs. Caller must have unmounted
// first -- FatFs caches the volume, so a stale mount would keep handing out the
// pre-fault state.
static bool sd_bus_recover(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    if (!pSD) return false;

    printf("I sd_bus_recover: re-initializing the card\n");

    for (int attempt = 1; attempt <= 3; ++attempt) {
        // sd_init() early-outs unless STA_NOINIT is set ("already initialized"),
        // so the flag has to be re-asserted before EVERY attempt, not just once.
        pSD->m_Status |= STA_NOINIT;
        pSD->spi_bus_error = false;

        watchdog_update();          // re-init is CMD0 + ACMD41 polling: not instant
        int st = sd_init(pSD);      // drops to 400kHz, then back to baud_rate
        if (!(st & STA_NOINIT)) {
            printf("I sd_bus_recover: card back after %d attempt(s)\n", attempt);
            return true;
        }
        printf("W sd_bus_recover: attempt %d failed (status 0x%02x)\n", attempt, st);
        sleep_ms(20);
    }

    printf("E sd_bus_recover: card did not come back -- power cycle needed\n");
    return false;
}

/**
 * Load a .gb rom file in flash from the SD card.
 *
 * Returns TRUE only when the WHOLE file reached PSRAM. Every failure path
 * returns false with `rom` freed + NULL, the file closed and the volume
 * unmounted, so the caller can recover instead of running a hole.
 *
 * Callers MUST check this. It used to be void, and the read loop `break`ed out
 * on an f_read error and then fell straight through to "ROM loaded successfully"
 * / "COMPLETE" -- so a single lost byte mid-load booted a TRUNCATED ROM (observed:
 * 1245184 of 2097152 bytes, then INVALID OPCODE at 007C) and went on to touch the
 * save files for that corrupted session. A short read is a hard failure, never a
 * successful load of fewer bytes.
 */
#define ERASE_SIZE   (64 * 1024)    // 4 KB minimum erase size (SDK requirement)
#define PAGE_SIZE    (4 * 1024)    // 4 KB program page
#define BLOCK_SIZE   (64 * 1024)   // SD read buffer size (big enough but not too big)


// Set to 0 to load repro dumps exactly as they came off the cartridge.
#ifndef REPRO_DEPATCH_BATTERYLESS
#define REPRO_DEPATCH_BATTERYLESS 1
#endif

// ---------------------------------------------------------------------------
// Batteryless reproduction cartridges
// ---------------------------------------------------------------------------
// A repro with no battery cannot hold a save in SRAM, so the flashing tool
// injects its own scheme: the game still saves to SRAM through the stock MBC
// unlock (which is left untouched), and injected code mirrors SRAM into the
// cartridge's own flash chip, then copies it back at boot. The copier runs from
// WRAM because a NOR part cannot be read while it is being programmed.
//
// That boot copy is DESTRUCTIVE under emulation. The ROM window is decoded as
// MBC registers (see __gb_write in walnut_cgb.h), so the cart's flash does not
// exist here -- the copier reads whatever the ROM image holds at those banks,
// which on a dumped cart is usually erased 0xFF, and writes it over all four
// SRAM banks. It runs AFTER the .sav has been loaded, so every launch silently
// destroys the save and the game reports the file as destroyed. That, not the
// flash mirror, is the reason saving "doesn't work" on such a dump.
//
// The fix is three bytes: NOP the boot stub's call into WRAM. The rest of the
// stub still runs, so the ROM bank and hLoadedROMBank are left exactly as the
// patcher intended before it jumps to the game's real entry point -- which is
// why this is preferred over restoring the original entry vector, where we
// would have to reproduce that setup ourselves.
//
// The save MIRROR is deliberately left alone. It is a separate hook, it has not
// been shown to misbehave, and pre-emptively neutering code that may not need it
// is how a second bug gets introduced. If a cart turns out to hang on save, that
// is the next thing to disable -- not this one.
//
// There are THREE injected hooks, not one, and a cart has one family or the
// other:
//
//   A. the MBC SRAM unlock was OVERWRITTEN by a call to a flash handler
//      (the Pokemon Red repro). Restoring the five stock bytes is an EXACT
//      repair -- the original opcodes are known, so no reference ROM is needed.
//   B. a boot stub copies the save out of flash INTO SRAM at power-on. Under
//      emulation it reads erased 0xFF and wipes the .sav that was just loaded.
//   C. the save MIRROR writes SRAM back to flash after each save, then polls a
//      status that never changes -- the freeze.
//
// B and C are neutered rather than repaired: the patcher injected them into
// space the original ROM left empty, so there is nothing to restore to.
//
// This is a straight port of tools/repro_analyze.py --depatch, which produced
// ROMs that were CONFIRMED SAVING in an emulator on both bench carts (Pokemon
// Yellow and Pokemon Red repros, 2026-09-19). Keep the two in step -- the
// Python side is where the rules were measured and where a new cart should be
// tried first. Full write-up and the measurements: docs/cart-batteryless-saves.md.

#define REPRO_BANK          0x4000u
#define REPRO_MAX_PATCHES   24
#define REPRO_MAX_DRIVERS   4

typedef struct {
    uint32_t    off;
    uint8_t     len;            // 3 (NOP a call) or 5 (restore the unlock)
    uint8_t     was[5];
    uint8_t     now[5];
    const char *why;
} repro_patch_t;

// ld a,$0A / ld [$0000],a -- the stock MBC SRAM unlock.
static const uint8_t REPRO_SRAM_ENABLE[5] = { 0x3E, 0x0A, 0xEA, 0x00, 0x00 };

static inline uint32_t repro_bank_of(uint32_t off) { return off / REPRO_BANK; }

static inline bool repro_is_flash_addr(uint16_t a) {
    return a == 0x0AAAu || a == 0x0555u || a == 0x5555u || a == 0x2AAAu;
}

// Do these bytes drive a NOR flash chip? Used on the block a routine copies
// into WRAM, which is what proves the destination is a flash driver.
static bool repro_block_is_flashy(const uint8_t *blk, uint32_t len) {
    if (len < 3) return false;
    for (uint32_t i = 0; i + 2 < len; i++) {
        const uint8_t op = blk[i];
        if (op == 0x21 || op == 0xEA || op == 0x11 || op == 0x01) {
            if (repro_is_flash_addr((uint16_t)(blk[i + 1] | (blk[i + 2] << 8)))) return true;
        }
    }
    static const uint8_t cmds[6] = { 0xAA, 0x55, 0xA0, 0x30, 0x80, 0xF0 };
    int seen = 0;
    for (int c = 0; c < 6; c++) {
        for (uint32_t i = 0; i + 1 < len; i++) {
            if (blk[i] == 0x3E && blk[i + 1] == cmds[c]) { seen++; break; }
        }
    }
    return seen >= 2;
}

// WRAM addresses that injected code demonstrably installs a FLASH driver at.
//
// Do NOT pattern-match the call site -- every cheap rule was measured on the
// bench carts and failed. Sweeping bank 0 for `call` into $C000-$DFFF finds 17
// sites on the Yellow repro and 10 on the CLEAN ROM; the mirror's prologue
// `ldh a,[$FFB8] / push af` is the stock bank-save idiom (51 occurrences in
// clean Yellow); banks carrying NOR command addresses include banks 6 and 14 of
// the clean ROM; and the copy trio below, alone, is 42 vs 36.
//
// Prove the TARGET instead, by what gets installed there. A flash driver must
// be copied into RAM before it can run -- a NOR part cannot be read while it is
// being programmed, which is the whole reason these carts have a WRAM driver --
// so follow the copy to its source and ask whether those bytes drive flash.
// Measured: 6 hits on the Yellow repro, all $DF20, and ZERO on the clean ROM.
//
// The sweeps below are split into a per-offset test plus a loop, so that
// repro_scan_patches() can run every test in ONE pass over the image. That is
// the whole reason for the split: the image lives in PSRAM, each full sweep of
// a 1 MB dump cost ~100 ms of cache misses on hardware (measured 2026-09-25),
// and the scan used to make four of them. The rules themselves are unchanged.

// One offset of repro_proven_drivers(). Caller guarantees off + 9 < size.
static inline void repro_driver_at(const uint8_t *img, uint32_t size, uint32_t off,
                                   uint16_t *out, int *n, int max) {
    if (img[off] != 0x21 || img[off + 3] != 0x11 || img[off + 6] != 0x01) return;
    const uint16_t hl = (uint16_t)(img[off + 1] | (img[off + 2] << 8));
    const uint16_t de = (uint16_t)(img[off + 4] | (img[off + 5] << 8));
    const uint16_t ln = (uint16_t)(img[off + 7] | (img[off + 8] << 8));
    if (ln == 0 || ln > 0x2000) return;

    // Either register can hold the destination; both orders appear.
    for (int k = 0; k < 2; k++) {
        const uint16_t dst = k ? de : hl;
        const uint16_t src = k ? hl : de;
        if (dst < 0xC000u || dst >= 0xE000u) continue;
        if (src < REPRO_BANK || src >= 0x8000u) continue;
        const uint32_t src_off = repro_bank_of(off) * REPRO_BANK + (src - REPRO_BANK);
        if ((uint64_t)src_off + ln > (uint64_t)size) continue;
        if (!repro_block_is_flashy(img + src_off, ln)) continue;
        bool dup = false;
        for (int j = 0; j < *n; j++) if (out[j] == dst) dup = true;
        if (!dup && *n < max) out[(*n)++] = dst;
    }
}

static int repro_proven_drivers(const uint8_t *img, uint32_t size,
                                uint16_t *out, int max) {
    int n = 0;
    if (size < 10) return 0;
    for (uint32_t off = 0; off + 9 < size; off++) {
        repro_driver_at(img, size, off, out, &n, max);
        if ((off & 0xFFFFu) == 0) watchdog_update();   // a 2 MB sweep outlasts the dog
    }
    return n;
}

// Does anything here copy a ROM window into cart SRAM? That is the batteryless
// boot copier, and it is half of the identification gate.
// One offset of repro_has_save_copier(). Caller guarantees off + 9 < size.
static inline bool repro_copier_at(const uint8_t *img, uint32_t off) {
    if (img[off] != 0x21 || img[off + 3] != 0x11 ||
        img[off + 4] != 0x00 || img[off + 5] != 0xA0 || img[off + 6] != 0x01) return false;
    const uint16_t src = (uint16_t)(img[off + 1] | (img[off + 2] << 8));
    const uint16_t ln  = (uint16_t)(img[off + 7] | (img[off + 8] << 8));
    return src >= REPRO_BANK && (ln == 0x2000 || ln == 0x1000 || ln == 0x4000);
}

static bool repro_has_save_copier(const uint8_t *img, uint32_t size) {
    if (size < 10) return false;
    for (uint32_t off = 0; off + 9 < size; off++) {
        if (repro_copier_at(img, off)) return true;
        if ((off & 0xFFFFu) == 0) watchdog_update();
    }
    return false;
}

// The boot stub's call to the save copier -- failure mode B, and the one that
// eats your save SILENTLY instead of hanging.
//
// TWO SHAPES, and only the first was handled until the Red repro was
// re-examined on hardware 2026-09-22.
//
//   1. The copier is installed in WRAM and called there ($C000-$DFFF). That is
//      the Yellow repro, and the shape this was originally validated on.
//   2. THE COPIER IS NOT IN WRAM AT ALL. Red's runs straight out of ROM bank
//      0x30 -- the stub does `ld a,$30 / ld [$2000],a / call $7C00`. Looking
//      only into WRAM walked straight past it, so a de-patched Red dump kept a
//      live boot restore: every launch copied the cartridge's blank flash save
//      region over cart SRAM before the game ran, wiping whatever the emulator
//      had just loaded from the .sav. Saving appeared to work and a relaunch
//      showed no save at all. The Yellow result did not generalise, and "both
//      carts are the same patcher relocated" was wrong in exactly this detail.
//
// A ROM-bank select must come FIRST: the two together make a trampoline, and
// either alone is too common to patch a ROM on. For shape 2 that select is also
// what makes the target RESOLVABLE, and this is the ONLY place a call from bank
// 0 into $4000-$7FFF may be resolved at all -- the stub pages the bank in three
// bytes earlier, so which bank is mapped is a static fact HERE and a runtime
// fact everywhere else (which is why repro_scan_patches() refuses to guess it).
// Even so the target must PROVE itself by holding a ROM->SRAM copy trio: a bank
// select followed by a call is not, on its own, evidence of anything.
//
// The scan STOPS at the stub's terminating jp/ret -- without that bound a fixed
// window runs off the end of the stub into whatever the patcher put next, which
// on the Yellow repro is the save mirror. That bound also makes this idempotent.
// Both facts were caught by the offline harness; keep them.
static bool repro_find_boot_restore(const uint8_t *img, uint32_t size, uint32_t *off_out) {
    if (size < 0x8000) return false;
    if (img[0x100] != 0x00 || img[0x101] != 0xC3) return false;
    const uint32_t stub = (uint32_t)(img[0x102] | (img[0x103] << 8));
    if (stub >= REPRO_BANK) return false;

    uint32_t end = stub + 0x40;
    if (end > size) end = size;

    bool     banked     = false;
    bool     bank_known = false;
    uint32_t bank       = 0;      // what `ld [$2000],a` last committed
    bool     has_a      = false;
    uint8_t  pending_a  = 0;      // the operand of the last `ld a,n`

    for (uint32_t i = stub; i + 2 < end; i++) {
        if (img[i] == 0xC3 || img[i] == 0xC9) break;        // end of the stub
        if (img[i] == 0x3E) {                                // ld a,n
            pending_a = img[i + 1];
            has_a = true;
            i++;                    // skip the operand: an immediate that reads
            continue;               // as 0xCD is not a call
        }
        if (img[i] == 0xEA && img[i + 1] == 0x00 &&
            (img[i + 2] == 0x20 || img[i + 2] == 0x21)) {
            banked = true;                                   // ld [$2000|$2100],a
            if (has_a) { bank = pending_a; bank_known = true; }
            continue;
        }
        if (!banked || img[i] != 0xCD) continue;
        const uint16_t tgt = (uint16_t)(img[i + 1] | (img[i + 2] << 8));

        // Shape 1: the WRAM-resident copier.
        if (tgt >= 0xC000u && tgt < 0xE000u) { *off_out = i; return true; }

        // Shape 2: the copier sitting in the bank the stub just paged in.
        if (bank_known && tgt >= REPRO_BANK && tgt < 0x8000u) {
            const uint64_t dst = (uint64_t)bank * REPRO_BANK + (tgt - REPRO_BANK);
            if (dst + 10 > (uint64_t)size) continue;
            // BOUND THE WINDOW AT THE ROUTINE'S OWN ret/jp. A flat 256 bytes
            // runs off the end of the called routine into whatever the patcher
            // put next in that bank -- and on the Yellow repro what comes next
            // IS the real copier, so an unbounded window matched `call $7C00`
            // (the harmless WRAM installer, 26 bytes ending in C9) instead of
            // the `call $C000` three bytes later that is the actual boot
            // restore. Patching that would have neutered the install and left
            // the restore LIVE. Same overrun that bit the stub scan once
            // already, same fix. Caught by re-running the harness on Yellow --
            // do not skip that ROM when touching this.
            uint32_t win = 0;
            while (win < 256u && dst + win < (uint64_t)size) {
                const uint8_t op = img[dst + win];
                if (op == 0xC9 || op == 0xC3) break;    // end of the routine
                win++;
            }
            if (repro_has_save_copier(img + dst, win)) { *off_out = i; return true; }
        }
    }
    return false;
}

// Family A at one offset: nop / call nn / nop over a handler that performs the
// SRAM unlock it displaced. Fills *p and returns true on a hit. Caller
// guarantees off + 5 < size.
static inline bool repro_unlock_at(const uint8_t *img, uint32_t size, uint32_t off,
                                   repro_patch_t *p) {
    if (img[off] != 0x00 || img[off + 1] != 0xCD || img[off + 4] != 0x00) return false;
    const uint16_t tgt = (uint16_t)(img[off + 2] | (img[off + 3] << 8));
    if (tgt >= 0x8000u) return false;

    // A call FROM bank 0 INTO the banked window is unresolvable -- which
    // bank is paged in is a runtime fact, so resolving it against the call
    // site's own bank lands somewhere unrelated in $0000-$3FFF. Never patch
    // on a guess.
    //
    // Not hypothetical: de-patching writes `00 00 00` over the mirror's
    // calls, and on the Red repro those NOPs abut `CD 19 00 / CD 00 6n`,
    // MANUFACTURING six `00 CD 00 6n 00` shapes in bank 0 that were not in
    // the dump. One, $6500, mis-resolved onto a real SRAM unlock at
    // 0x002500, and a second pass "restored" 4 bytes over live game code.
    if (repro_bank_of(off) == 0 && tgt >= REPRO_BANK) return false;

    const uint32_t dst = (tgt < REPRO_BANK)
                       ? (uint32_t)tgt
                       : repro_bank_of(off) * REPRO_BANK + (tgt - REPRO_BANK);
    if ((uint64_t)dst + 256 > (uint64_t)size) return false;

    // The giveaway, and on the Red repro the ONLY signal that fires: the
    // handler performs the very SRAM unlock it displaced. It has to -- the
    // patch overwrote the game's copy, so the handler is the only place
    // left to do it. Red's handler drives flash INDIRECTLY, through a bank 0
    // mirror, so its first 256 bytes hold no flash address and no command
    // byte at all. Measured: 1 hit on the Red repro, 0 on clean Red, 0 on
    // both Yellows.
    bool has_unlock = false;
    for (uint32_t i = dst; i + 5 <= dst + 256 && !has_unlock; i++) {
        if (memcmp(img + i, REPRO_SRAM_ENABLE, 5) == 0) has_unlock = true;
    }
    if (!has_unlock) return false;

    p->off = off;
    p->len = 5;
    memcpy(p->was, img + off, 5);
    memcpy(p->now, REPRO_SRAM_ENABLE, 5);
    p->why = "SRAM unlock restored";
    return true;
}

// Families B/C at one offset: a call to a proven flash driver. Caller
// guarantees off + 2 < size.
static inline bool repro_drv_call_at(const uint8_t *img, uint32_t off,
                                     const uint16_t *drv, int ndrv,
                                     bool boot, uint32_t boot_off, repro_patch_t *p) {
    if (img[off] != 0xCD) return false;
    const uint16_t tgt = (uint16_t)(img[off + 1] | (img[off + 2] << 8));
    bool is_drv = false;
    for (int j = 0; j < ndrv; j++) if (drv[j] == tgt) is_drv = true;
    if (!is_drv) return false;
    p->off = off;
    p->len = 3;
    memcpy(p->was, img + off, 3);
    p->now[0] = p->now[1] = p->now[2] = 0x00;
    p->why = (boot && off == boot_off) ? "boot restore neutered"
           : (off < REPRO_BANK)        ? "save mirror neutered"
                                       : "firmware flash step neutered";
    return true;
}

// Calls into WRAM ($C000-$DFFF) remembered by the single sweep, so families B/C
// -- which need the driver list the SAME sweep is still building -- do not
// have to read the image a second time. Every proven driver is in WRAM
// (repro_driver_at), so this is a superset of their call sites. A few dozen
// per ROM in practice; past this many, B/C fall back to their own sweep.
#define REPRO_MAX_WRAM_CALLS 1024u

// Build the full patch list. Returns the number of patches, 0 if this image is
// not an identifiable patched repro (or is one that has already been done).
//
// ONE sweep of the image (see repro_driver_at) runs the driver proof, the
// copier test, family A and the WRAM-call census together; the results are
// identical to running them one after another, which tools/test_depatch.sh
// checks against the Python reference.
static int repro_scan_patches(const uint8_t *img, uint32_t size,
                              repro_patch_t *out, int max) {
    if (!img || size < 0x8000 || max <= 0) return 0;

    uint16_t drv[REPRO_MAX_DRIVERS];
    int      ndrv   = 0;
    bool     copier = false;
    uint32_t boot_off = 0;
    const bool boot   = repro_find_boot_restore(img, size, &boot_off);

    uint32_t *wcall  = (uint32_t *)malloc(REPRO_MAX_WRAM_CALLS * sizeof(uint32_t));
    uint32_t  nwcall = 0;
    bool      wcall_all = (wcall != NULL);   // false = census incomplete

    int n = 0;

    // ---- family A: restore the SRAM unlock the patcher overwrote ------------
    // The replacement is byte-for-byte the same length: nop / call nn / nop.
    // Family A patches land in out[] in offset order ahead of B/C, as before.
    for (uint32_t off = 0; off + 2 < size; off++) {
        if (off + 9 < size) {
            repro_driver_at(img, size, off, drv, &ndrv, REPRO_MAX_DRIVERS);
            if (!copier && repro_copier_at(img, off)) copier = true;
        }
        if (off + 5 < size && n < max && repro_unlock_at(img, size, off, &out[n])) n++;
        if (wcall_all && img[off] == 0xCD && img[off + 2] >= 0xC0 && img[off + 2] < 0xE0) {
            if (nwcall < REPRO_MAX_WRAM_CALLS) wcall[nwcall++] = off;
            else wcall_all = false;
        }
        if ((off & 0xFFFFu) == 0) watchdog_update();   // a 2 MB sweep outlasts the dog
    }
    const int family_a = n;

    // ---- families B and C: kill every call to a proven flash driver ---------
    // The WHOLE ROM, not just bank 0, and that is not belt-and-braces. On both
    // bench carts four of the five per-step routines in the firmware bank are
    // pure installers, but the first one ALSO CALLS THE DRIVER ITSELF (Yellow
    // 0x102107, Red 0x0C2107). Sweeping bank 0 alone leaves that reachable and
    // the cart still hangs on save.
    if (ndrv > 0) {
        if (wcall_all) {
            for (uint32_t i = 0; i < nwcall && n < max; i++) {
                if (repro_drv_call_at(img, wcall[i], drv, ndrv, boot, boot_off, &out[n])) n++;
            }
        } else {
            for (uint32_t off = 0; off + 2 < size && n < max; off++) {
                if (repro_drv_call_at(img, off, drv, ndrv, boot, boot_off, &out[n])) n++;
                if ((off & 0xFFFFu) == 0) watchdog_update();
            }
        }
    }
    free(wcall);

    // The bounded stub scan is the authority on the boot call and is the half of
    // this that has been proven on hardware. If the driver rule missed it (its
    // target need not be a proven driver), take it anyway.
    if (boot && n < max) {
        bool already = false;
        for (int j = 0; j < n; j++) if (out[j].off == boot_off) already = true;
        if (!already) {
            out[n].off = boot_off;
            out[n].len = 3;
            memcpy(out[n].was, img + boot_off, 3);
            out[n].now[0] = out[n].now[1] = out[n].now[2] = 0x00;
            out[n].why = "boot restore neutered";
            n++;
        }
    }

    // The gate. Patch only an IDENTIFIED repro: every rule above is safe in that
    // context and reckless outside it. An already-patched image still has its
    // copier and its driver installers, so it identifies, finds nothing to do,
    // and returns 0 -- which is the right answer, not a refusal.
    if (family_a == 0 && !(copier && (boot || ndrv > 0))) return 0;

    // Sort by offset so the log reads in file order.
    for (int i = 1; i < n; i++) {
        repro_patch_t t = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].off > t.off) { out[j + 1] = out[j]; j--; }
        out[j + 1] = t;
    }
    return n;
}

// Patch a ROM image in memory. The file on the card is NOT touched -- this is
// the load-time safety net for dumps made before the card-side patcher existed,
// and for ROMs that came from somewhere else.
static bool repro_depatch_batteryless(uint8_t *img, uint32_t size) {
    repro_patch_t p[REPRO_MAX_PATCHES];
    const int n = repro_scan_patches(img, size, p, REPRO_MAX_PATCHES);
    if (n <= 0) return false;

    for (int i = 0; i < n; i++) memcpy(img + p[i].off, p[i].now, p[i].len);

    printf("I repro: patched repro detected -- %d hook(s) neutered in memory "
           "(first at 0x%06lX, %s). The .sav file is now authoritative.\n",
           n, (unsigned long)p[0].off, p[0].why);
    return true;
}

// ---------------------------------------------------------------------------
// De-patching a ROM ON THE CARD, so the dump is portable
// ---------------------------------------------------------------------------
// A patched file runs anywhere -- OpenEmu, mGBA, a real flash cart -- which an
// in-memory patch does not. It has to be the file, because NOTHING emulates
// this hardware: OpenEmu runs GB/GBC on Gambatte, which has no flash or
// unlicensed mapper support; SameBoy has none; the one attempt upstream
// (mGBA PR #2582) was GBA-only and was closed unmerged; and the GBX footer
// cannot even describe the cart (its flags are battery/rumble/timer).
//
// The patch is ~20 bytes, so this does NOT rewrite the ROM. It seeks to each
// hook and writes 3-5 bytes. A 2 MB rewrite would need watchdog nursing, a temp
// file and a rename dance; this needs none of that and finishes in milliseconds.
//
// THERE IS NO UNDO FILE, AND THAT IS DELIBERATE. This used to write a .rpx
// sidecar next to every de-patched dump holding the original bytes and CRC32,
// written BEFORE the patch so a power cut could only ever leave a record of a
// change that had not happened. Nothing ever read it: the undo is to put the
// cartridge back in with this switch off and dump it again, because the
// patched original is still on the cart. Two files per dump for an undo nobody
// performs is clutter, so only the log records what moved now.
#ifndef REPRO_DEPATCH_ON_DUMP
#define REPRO_DEPATCH_ON_DUMP 1
#endif

// Where the old .rpx sidecars live, kept ONLY so the cart app can delete one it
// finds beside a dump it is replacing (cart_rm_dump). Nothing writes them any
// more. Swapping the extension rather than appending is why the stale files are
// named "NAME.rpx" and not "NAME.gbc.rpx" -- the ROM picker globs "*.gb*", and
// an appended form would have matched that glob.
static void repro_sidecar_path(const char *rom_path, char *out, size_t out_size) {
    snprintf(out, out_size, "%s", rom_path);
    char *dot = strrchr(out, '.');
    const char *slash = strrchr(out, '/');
    if (dot && (!slash || dot > slash)) *dot = '\0';
    const size_t len = strlen(out);
    snprintf(out + len, (out_size > len) ? out_size - len : 0, ".rpx");
}

// Returns true only if the file was actually patched. Assumes the card is
// already mounted -- the dump flow calls this with the bus reclaimed.
static bool repro_depatch_image(const char *rom_path, uint32_t orig_crc,
                                const uint8_t *img, uint32_t size);

// Scan the ROM file for save hooks and neuter them in place. Loads the whole
// image to do it; repro_depatch_image() is the same for a caller that already
// holds the file in memory (cart_rom_finish reads it once for everything).
static bool repro_depatch_file(const char *rom_path, uint32_t orig_crc) {
    FIL f;
    if (f_open(&f, rom_path, FA_READ) != FR_OK) {
        printf("[repro] cannot open %s to check it for save patches\n", rom_path);
        return false;
    }
    const uint32_t size = f_size(&f);
    if (size < 0x8000u) { f_close(&f); return false; }

    uint8_t *img = (uint8_t *)malloc(size);
    if (!img) {
        // Not fatal: the dump itself is fine, it just stays unpatched. The
        // load-time patcher still covers running it on this console.
        printf("[repro] no heap for a %lu byte image -- skipping the de-patch\n",
               (unsigned long)size);
        f_close(&f);
        return false;
    }

    uint32_t got = 0;
    while (got < size) {
        UINT br = 0;
        const UINT want = (size - got > 32768u) ? 32768u : (UINT)(size - got);
        if (f_read(&f, img + got, want, &br) != FR_OK || br == 0) break;
        got += br;
        watchdog_update();
    }
    f_close(&f);
    if (got != size) {
        printf("[repro] short read (%lu/%lu) -- skipping the de-patch\n",
               (unsigned long)got, (unsigned long)size);
        free(img);
        return false;
    }
    const bool done = repro_depatch_image(rom_path, orig_crc, img, size);
    free(img);
    return done;
}

// The de-patch proper, on an image of the file already in memory. `img` must
// be the file's current bytes: the patches are found in it and then written to
// the FILE at the same offsets.
static bool repro_depatch_image(const char *rom_path, uint32_t orig_crc,
                                const uint8_t *img, uint32_t size) {
    FIL f;
    if (size < 0x8000u) return false;
    repro_patch_t p[REPRO_MAX_PATCHES];
    const uint32_t t_scan = to_ms_since_boot(get_absolute_time());
    const int n = repro_scan_patches(img, size, p, REPRO_MAX_PATCHES);
    printf("[repro] scan %lu ms\n",
           (unsigned long)(to_ms_since_boot(get_absolute_time()) - t_scan));
    if (n <= 0) {
        printf("[repro] %s needs no save patches (not a patched repro, or "
               "already done)\n", rom_path);
        return false;
    }

    // NO SIDECAR. This used to write a .rpx next to the ROM holding the
    // original bytes and CRC32, so the de-patch could be undone -- and refused
    // to patch at all if that file could not be written. It is gone because it
    // was clutter on the card for an undo nobody performs: the patched original
    // is still on the CARTRIDGE, so "undo" is re-dumping it with
    // REPRO_DEPATCH_ON_DUMP off, and the bytes and offsets are printed below
    // anyway. Nothing reads .rpx -- there was never a reader.
    // ---- the ROM itself ----
    if (f_open(&f, rom_path, FA_WRITE) != FR_OK) {
        printf("[repro] %s could not be opened for writing -- the dump is "
               "unchanged\n", rom_path);
        return false;
    }
    int done = 0;
    for (int i = 0; i < n; i++) {
        UINT bw = 0;
        if (f_lseek(&f, p[i].off) != FR_OK) break;
        if (f_write(&f, p[i].now, p[i].len, &bw) != FR_OK || bw != p[i].len) break;
        done++;
    }
    f_sync(&f);
    f_close(&f);

    if (done != n) {
        // The offsets and both byte strings are in the log above, which is the
        // only record there is now -- but the dump is also reproducible: put
        // the cart back in with REPRO_DEPATCH_ON_DUMP off.
        printf("[repro] PARTIAL: %d of %d patches written to %s. Re-dump the "
               "cartridge rather than using this file.\n", done, n, rom_path);
        return false;
    }

    printf("[repro] de-patched %s on the card: %d hook(s), original crc32 "
           "%08lX\n", rom_path, n, (unsigned long)orig_crc);
    for (int i = 0; i < n; i++) {
        printf("[repro]   0x%06lX  %s  %02X..  ->  %02X..\n",
               (unsigned long)p[i].off, p[i].why, p[i].was[0], p[i].now[0]);
    }
    printf("[repro] this ROM now saves to an ordinary .sav in any emulator. Do "
           "NOT flash it back to a batteryless cart -- with the mirror dead it "
           "would keep no save at all.\n");
    return true;
}

// Set by load_cart_rom_file() when the ROM isn't on the card at all (deleted or
// moved since it was last played), as opposed to a card that failed to read it.
// Only the first means the resume pointer is dead -- see rom_resume_forget().
static bool g_rom_load_missing = false;

// Set by load_cart_rom_file() when it turned the file down on purpose (not a
// read error): a short reason for the picker's bottom bar. NULL otherwise.
static const char *g_rom_load_why = NULL;
// A launch that failed after the picker let it go (GBA's first-launch setup:
// "Not a clean dump", ...): the picker shows it on that row when it's back.
static const char *g_rom_session_why = NULL;

#if ENABLE_GBA
// gba_load.h (included later, from gba_bench.h): the GBA launch checks.
bool gba_launch_check(FIL *rom, const char **why);
#endif

// Size of the ROM image in `rom` (load_cart_rom_file). The buffer itself is
// ROM_TAIL_PAD bytes longer, filled with 0xFF: the Game Gear core maps a
// partial last 16 KB bank whole, so it may read that far past the end.
static uint32_t g_rom_size = 0;
#define ROM_TAIL_PAD 0x4000u

bool GAME_RAM_FUNC(load_cart_rom_file)(const char *filename, bool hold_sd_busy) {
    while(led_ramp_done == false) sleep_ms(1); // Wait for LED fade-in to complete
    g_rom_load_missing = false;
    g_rom_load_why = NULL;

    // A new ROM is a new session: whatever the last one redirected its saves to,
    // or wrote them back to, stops here. Play Cartridge sets its session up
    // AFTER this returns, so it is the only thing that can start one.
    g_save_dir_override[0] = '\0';
#if ENABLE_CART_PORT
    cart_play_session_end();
#endif

    // We're committed to this ROM now — the prefetched picker list (if any) is no
    // longer needed, so free its ~1 MB PSRAM block before the ROM malloc below.
    // `filename` is the caller's own buffer (page array / last_filename_raw), not
    // a pointer into g_rom_list, so this can't invalidate it. No-op (and no SD
    // touch) when nothing was prefetched, e.g. the boot-shortcut / resume paths.
    rom_prefetch_discard();

    shutdown_lcd(false, false);

    // Don't touch again please..
    memset(front_fb->data, 0, sizeof(front_fb->data));
    memset(write_fb->data, 0, sizeof(write_fb->data));
    // memset(spare_fb->data, 0, sizeof(spare_fb->data));
    // sleep_ms(10); // wait for core1 to render black screen, 8.33ms refresh time
    
    FRESULT fr;
    FIL fil;
    UINT br;
    sd_card_t *pSD = sd_get_by_num(0);

    // Every early return below brings the panel back, like the short-read abort
    // further down: the callers (picker, battery resume) stay up and report into
    // it. Returning with the panel shut down left the picker running blind --
    // which read as a crash when START resumed a game that had been deleted.
    // Mount SD card
    fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        start_lcd(false, false);
        return false;
    }

    fr = f_open(&fil, filename, FA_READ);
    if (fr != FR_OK) {
        printf("E f_open(%s) error: %s (%d)\n", filename, FRESULT_str(fr), fr);
        g_rom_load_missing = (fr == FR_NO_FILE || fr == FR_NO_PATH);
        f_unmount(pSD->pcName);
        start_lcd(false, false);
        return false;
    }

    // GBA (Pokemon Emerald US only, docs/gba-emerald.md §17): no ROM buffer --
    // the session loads the image and the ROM chunks itself (gba_load.h). Here
    // only the cheap checks, while the picker can still say what's wrong.
    if (emu_sys_from_path(filename) == EMU_SYS_GBA) {
        const char *why = "GBA not in this build";
#if ENABLE_GBA
        const bool ok = gba_launch_check(&fil, &why);
#else
        const bool ok = false;
#endif
        f_close(&fil);
        if (ok) {
            // The same "set in stone" as every other system (below): a nap the
            // last session never came back from (switched off asleep, crash,
            // dead battery) left sleep.sav/sleep.sta, and they become the real
            // save before the session reads one. The save paths need GBA's
            // folder, hence g_emu_sys first.
            g_emu_sys = EMU_SYS_GBA;
            sleep_backup_promote(filename);
        }
        f_unmount(pSD->pcName);
        if (!ok) {
            g_rom_load_why = why;
            start_lcd(false, false);
            return false;
        }
        g_rom_size = 0;
        g_emu_sys = EMU_SYS_GBA;
        save_rom_settings(filename, 0, 1);
        strncpy(active_rom_filename, filename, FILENAME_MAX_LEN - 1);
        active_rom_filename[FILENAME_MAX_LEN - 1] = '\0';
        if (!hold_sd_busy) start_lcd(false, false);
        return true;
    }

	watchdog_disable();

    // Get file size
    uint32_t rom_size = f_size(&fil);
    printf("I ROM size = %lu bytes\n", rom_size);

    uint32_t ints;

#if ENABLE_PSRAM && !ROM_FLASH
    rom = (uint8_t*) malloc(rom_size + ROM_TAIL_PAD);
    if (!rom) {
        printf("Big block built in allocation failed\n");
        f_close(&fil);
        f_unmount(pSD->pcName);
        start_lcd(false, false);
        watchdog_enable(WATCHDOG_TIMEOUT_MS, true);   // re-arm: we disabled it above
        return false;
    }
    printf("\nAllocated %u bytes using built-in PSRAM allocator\n", (unsigned)rom_size);
    memory_stats();

    // NOTE: reading straight into `rom` (PSRAM) is safe. The SRAM staging that
    // keeps the SD's RX DMA off the QMI bus lives in the DRIVER now -- see the
    // spi_rx_bounce comment in ext/FatFs_SPI/sd_driver/spi.c. It was briefly done
    // here instead, but every SD read in the firmware funnels through the same
    // 512-byte sd_spi_transfer(), so one buffer down there covers save states,
    // cart RAM, background images and ID3 tags too, and nothing new can miss it.
#else
    // // Round erase size up to nearest 4 KB
    uint32_t erase_size = (rom_size + ERASE_SIZE - 1) & ~(ERASE_SIZE - 1);
    // Erase flash region up front
    ints = save_and_disable_interrupts();
    flash_range_erase(FLASH_TARGET_OFFSET, erase_size);
    restore_interrupts(ints);
    printf("I Erased %lu KB flash\n", erase_size / 1024);
    // Allocate buffer (not on stack)
    static uint8_t *buffer = NULL;
    if (!buffer) {
        buffer = malloc(BLOCK_SIZE);
        if (!buffer) {
            printf("E malloc failed\n");
            f_close(&fil);
            f_unmount(pSD->pcName);
            return;
        }
    }
#endif

#if ENABLE_PSRAM && !ROM_FLASH
    // --- Load ROM into PSRAM ---
    // Latch power + arm the watchdog for the (up to ~5 s) read. We read in
    // BLOCK_SIZE chunks specifically so we can, per chunk: (1) pet the watchdog
    // so the long read can't trip it, and (2) poll the power switch — because
    // with power latched the switch can't cut Vcc on its own, so we give it a
    // software outlet here (tear down + power off) instead of the user seeing a
    // frozen, seemingly-bricked device while a big ROM loads. Batched 64 KB
    // reads are ~as fast as one big read (the SD block transfers dominate;
    // per-f_read overhead is negligible). Power is intentionally LEFT latched on
    // success and handed straight to gameplay (main.c re-holds + re-arms).
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    // Timed so the cost of the driver's SRAM staging (spi_rx_bounce, one memcpy
    // per 512-byte sector) is a measured number rather than an assumption.
    const uint32_t load_start_ms = to_ms_since_boot(get_absolute_time());
#if SD_PROFILE
    sd_prof_reset();   // a whole ROM load is the cleanest sample we get
#endif

    // Let the SD RX DMA write straight into PSRAM for this read, skipping the driver's
    // SRAM staging + memcpy (measured 55.5us of a 280us block -- 20% of the load).
    // Safe HERE and basically nowhere else: we are inside shutdown_lcd(), so core1 is
    // parked and scanvideo_timing_enable(false) has stopped the scanline DMA -- and DMA
    // arbitration against those HIGH_PRIORITY channels was the actual root cause of the
    // `ror=1` overruns that staging was (ineffectively) added to fix. See the comment on
    // spi_direct_psram_rx in spi.c.
    // Cleared IMMEDIATELY after the loop, before any of the failure/return handling, so
    // no exit path can leak it into the launcher or Photos, which run with video LIVE.
    spi_set_direct_psram_rx(true);

    uint32_t total_bytes = 0;
    bool read_failed = false;
    while (total_bytes < rom_size) {
        uint32_t remaining = rom_size - total_bytes;
        UINT want = (remaining > BLOCK_SIZE) ? (UINT)BLOCK_SIZE : (UINT)remaining;
        fr = f_read(&fil, rom + total_bytes, want, &br);
        if (fr != FR_OK) {
            printf("E f_read error: %s (%d) at offset %lu of %lu\n",
                   FRESULT_str(fr), fr, total_bytes, rom_size);
            read_failed = true;
            break;
        }
        // A short chunk before EOF means the file ended early or the layer below
        // gave up mid-request: either way the ROM has a hole. Only the FINAL
        // chunk is allowed to be short, and only by landing exactly on rom_size.
        if (br == 0) {
            printf("E f_read hit EOF at %lu, expected %lu\n", total_bytes, rom_size);
            read_failed = true;
            break;
        }
        total_bytes += br;

#if ROM_LOAD_FAULT_INJECT
        // See ROM_LOAD_FAULT_INJECT in settings.h. Deliberately leaves
        // read_failed FALSE and just stops: this is the SILENT truncation, the
        // shape that used to reach "ROM loaded successfully". The only thing
        // standing between it and a booted hole is the total_bytes != rom_size
        // check after the loop -- which is exactly what we're here to test.
        if (total_bytes >= (uint32_t)((uint64_t)rom_size * ROM_LOAD_FAULT_AT_PCT / 100u)) {
            printf("W ROM_LOAD_FAULT_INJECT: truncating at %lu of %lu bytes\n",
                   total_bytes, rom_size);
            break;
        }
#endif

        watchdog_update();
        // Power-off outlet mid-load: switch is off, so close the read-only ROM
        // handle, persist the step total (light power-off — the only thing worth
        // writing here), settle, then drop the latch (Vcc falls) and reboot as a
        // fallback if it somehow doesn't.
        if (!gpio_read(GPIO_SW_OUT)) {
            // Drop the direct-to-PSRAM lease before the shutdown writes below. They are
            // still inside the safe window (video is down) and this path ends in a
            // reboot, so this is belt-and-braces -- but it keeps "cleared on every exit"
            // literally true rather than true-by-argument.
            spi_set_direct_psram_rx(false);
            f_close(&fil);
            f_unmount(pSD->pcName);
            step_counter_sample();
            step_counter_save();
#if ENABLE_ESP
            bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
            sd_settle_for_power_off();
            release_power();
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);
        }
    }

    // Back to SRAM staging for everybody else. MUST be before the abort path below and
    // before every return from here on -- the launcher background, save states, Photos
    // and the ID3 scratch all stage PSRAM reads while scanvideo is LIVE, and running
    // those unstaged is exactly the `ror=1` overrun this flag is fenced against.
    spi_set_direct_psram_rx(false);

    // ABORT on anything less than the whole file. Running a partially-filled
    // buffer is what turned a single lost byte into "game launches, screen stays
    // black, INVALID OPCODE" -- and then wrote save files for that session. Free
    // the buffer so the retry (or the next app) gets its PSRAM back, and leave
    // the card unmounted; sd_bus_recover() below re-inits it if the bus faulted.
    if (read_failed || total_bytes != rom_size) {
        printf("E ROM load FAILED: got %lu of %lu bytes (%s) -- launch aborted\n",
               total_bytes, rom_size,
               read_failed ? "read error" : "short read");
        f_close(&fil);
        f_unmount(pSD->pcName);
        free(rom);
        rom = NULL;
        // The lost byte desyncs the card mid-multi-block-read, so everything
        // after this fails (CMD12 no-response -> CRC -> ECC -> mount failures)
        // until the card is taken through init again.
        sd_bus_recover();
        start_lcd(false, false);   // panel + core1 back, so the caller can report
        watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
        return false;
    }

    {
        const uint32_t ms = to_ms_since_boot(get_absolute_time()) - load_start_ms;
        printf("ROM loaded successfully. Size = %lu bytes (%.2f KB) in %lu ms (%.2f KB/s)\n",
               total_bytes, total_bytes / 1024.0, (unsigned long)ms,
               ms ? (total_bytes / 1024.0) * 1000.0 / (double)ms : 0.0);
#if SD_PROFILE
        sd_prof_report("ROM load", ms);
#endif
    }

#if DEBUG_PSRAM
    // --- Verification phase ---
    printf("Verifying PSRAM contents...\n");

    // Rewind file
    f_lseek(&fil, 0);

    // FIXED 2026-09-14: this was `uint8_t verify_buf[BLOCK_SIZE]` -- a 64 KB array on an
    // 8 KB stack. GCC reserves the whole frame at function ENTRY, so merely calling
    // load_cart_rom_file() with DEBUG_PSRAM=1 smashed the stack before a single line of
    // it ran: you saw "LOADING" and then a reset, with "I ROM size =" never printed.
    // DEBUG_PSRAM had been unusable for as long as the stacks have been 8 KB.
    // See the project rule: big buffers go on the HEAP, never the stack.
    //
    // The buffer MUST land in SRAM or the test is worthless -- a PSRAM-resident compare
    // buffer would be checking PSRAM against PSRAM and could agree while both are wrong.
    // 4 KB is small enough to fit the SRAM hole at this point in the boot (~8 KB) and is
    // just the f_read chunk size; it has nothing to do with the SD block size.
    #define PSRAM_VERIFY_CHUNK 4096u
    uint8_t *verify_buf = (uint8_t *)malloc(PSRAM_VERIFY_CHUNK);
    if (!verify_buf) {
        printf("E verify: could not allocate %u-byte compare buffer -- SKIPPING\n",
               (unsigned)PSRAM_VERIFY_CHUNK);
        goto verify_done;
    }
    if (((uintptr_t)verify_buf >> 24) != 0x20u) {
        printf("W verify: compare buffer landed at %p (NOT SRAM) -- this test is "
               "comparing PSRAM against PSRAM and cannot be trusted\n", (void *)verify_buf);
    }

    uint32_t verify_offset = 0;
    bool mismatch_found = false;

    for (;;) {
        fr = f_read(&fil, verify_buf, PSRAM_VERIFY_CHUNK, &br);
        if (fr != FR_OK) {
            printf("E verify read error: %s (%d)\n", FRESULT_str(fr), fr);
            mismatch_found = true;
            break;
        }
        if (br == 0) break; // EOF
        watchdog_update();   // watchdog is armed across the load; feed it here too

        for (size_t i = 0; i < br; i++) {
            if (rom[verify_offset + i] != verify_buf[i]) {
                printf("First real mismatch at offset 0x%08lX: PSRAM=%02X SD=%02X\n",
                    verify_offset + i, rom[verify_offset + i], verify_buf[i]);
                mismatch_found = true;
                break;
            }
        }

        verify_offset += br;
        if (mismatch_found) break;   // stop at the FIRST bad chunk -- the message says
                                     // "first mismatch", so don't keep scanning and
                                     // print it once per bad chunk.
    }

    free(verify_buf);

    if (!mismatch_found) {
        printf("✅ Verification successful: %lu bytes of PSRAM match the SD file\n",
               (unsigned long)verify_offset);
    } else {
        printf("❌ Verification FAILED after %lu bytes.\n", (unsigned long)verify_offset);
    }
verify_done:
    ;
#endif
#else
    // Stream ROM file into flash
    uint32_t flash_target_offset = FLASH_TARGET_OFFSET;
    for (;;) {
		#warning "DMA/FLASH/RESOURCE CONTENTION WITH SD AND SCANVIDEO, SLEEPING FIXES"
		// sleep_ms(1);
        fr = f_read(&fil, buffer, BLOCK_SIZE, &br);
        if (fr != FR_OK) {
            printf("E f_read error: %s (%d)\n", FRESULT_str(fr), fr);
            break;
        }
        if (br == 0) break; // EOF

        // Program flash in 256-byte pages
        for (uint32_t i = 0; i < br; i += PAGE_SIZE) {
            uint32_t write_len = (br - i >= PAGE_SIZE) ? PAGE_SIZE : (br - i);

            ints = save_and_disable_interrupts();
            flash_range_program(flash_target_offset + i, buffer + i, write_len);
            restore_interrupts(ints);
        }

        flash_target_offset += br;
    }
#endif

    f_close(&fil);
    // A sleep backup a previous session never came back for becomes the real
    // save now, while the card is still mounted and before anything reads one
    // (sleep_backup_promote). Save paths need the ROM's system folder, so the
    // system is set here (and again, unchanged, below).
    g_emu_sys = emu_sys_from_path(filename);
    sleep_backup_promote(filename);
    f_unmount(pSD->pcName);

#if ENABLE_PSRAM && !ROM_FLASH && REPRO_DEPATCH_BATTERYLESS
    // AFTER the DEBUG_PSRAM verify on purpose: that compares PSRAM against the
    // file on the card, so patching first would report a mismatch on a ROM that
    // loaded perfectly.
    repro_depatch_batteryless(rom, rom_size);
#endif

    // we start save state with 1 so that we can use 0 as the auto save
    // we use 0 for the battery save slot because it will just save as save.sav to be known as the primary save file
    // save_rom_settings() WRITES a small settings file. It runs with power still
    // latched from the read above, so a switch-off during its write can't
    // instant-cut Vcc mid-write (the only real corruption window in this path);
    // the gameplay loop catches the switch-off next and powers off cleanly with
    // a settle. Power is intentionally LEFT latched here -> handed to gameplay.
#if ENABLE_PSRAM && !ROM_FLASH
    memset(rom + rom_size, 0xFF, ROM_TAIL_PAD);
#endif
    g_rom_size = rom_size;
    // The ROM's system decides its core and where every save path built from
    // here on goes (emu_dir()): Game Gear for .gg, Master System for .sms,
    // NES for .nes, GB otherwise.
    g_emu_sys = emu_sys_from_path(filename);
	save_rom_settings(filename, 0, 1);
    // Record the loaded ROM as the active one, but do NOT advance the resume
    // pointer (last_filename_raw) here -- that only moves when a resumable
    // auto-state is written, so exiting a freshly-opened ROM without saving
    // leaves "Start = Resume" pointing at the previously-saved game.
    strncpy(active_rom_filename, filename, FILENAME_MAX_LEN - 1);
    active_rom_filename[FILENAME_MAX_LEN - 1] = '\0';

    watchdog_update();   // feed the (armed) dog across the LCD restart
    if (!hold_sd_busy) start_lcd(false, false);
	watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    printf("I load_cart_rom_file(%s) COMPLETE (%lu bytes written)\n", filename, rom_size);
    return true;
}

// True only for ".gb" / ".gbc" (case-insensitive). The f_findfirst "*.gb*" glob
// is a coarse pre-filter that also matches ".gba" (Game Boy Advance, which this
// emulator can't run) and things like "name.gbc.bak", so we verify the real
// trailing extension here — the same "check the extension in code, don't trust
// the glob" approach the music scanner uses for audio files.
static bool has_gb_extension(const char *name) {
    size_t len = strlen(name);
    if (len >= 4) {   // ".gbc"
        const char *e = name + len - 4;
        if (e[0] == '.' && tolower((unsigned char)e[1]) == 'g' &&
            tolower((unsigned char)e[2]) == 'b' && tolower((unsigned char)e[3]) == 'c')
            return true;
    }
    if (len >= 3) {   // ".gb" (exactly — ".gba" fails because e[0] wouldn't be '.')
        const char *e = name + len - 3;
        if (e[0] == '.' && tolower((unsigned char)e[1]) == 'g' &&
            tolower((unsigned char)e[2]) == 'b')
            return true;
    }
    return false;
}

// ===================================================================
// Background ROM-list prefetch (home-screen preload)
//
// Mirror of the music playlist prefetch ([[project_playlist_prefetch]]) but for
// the .gb/.gbc browser. The launcher builds the FULL alphabetical ROM list in
// PSRAM while the user idles on the home screen, so the picker opens sorted and
// instant even for huge libraries — the old picker re-walked the FatFs stream
// per page and showed files in raw directory order (no sort possible on a
// streamed read). The scan is incremental (rom_prefetch_step processes a bounded
// number of entries per call) so the launcher carousel stays smooth, and it owns
// its own SD mount only for the active-scan window. NO display_freeze around the
// sort (deliberate — matches the music prefetch's bare qsort, which ships fine).
//
// On exit the launcher keeps the result for Games via
// rom_prefetch_finalize_for_games(), or frees the ~1 MB block via
// rom_prefetch_discard() (any other app / shutdown). The 1 MB is also freed at
// the top of load_cart_rom_file() so the big ROM malloc has the PSRAM back.
// ===================================================================
// True only for ".gg" (case-insensitive): Game Gear ROMs.
static bool has_gg_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 3) return false;
    const char *e = name + len - 3;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 'g' &&
           tolower((unsigned char)e[2]) == 'g';
}

// True only for ".sms" (case-insensitive): Master System ROMs.
static bool has_sms_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *e = name + len - 4;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 's' &&
           tolower((unsigned char)e[2]) == 'm' && tolower((unsigned char)e[3]) == 's';
}

// True only for ".nes" (case-insensitive): NES ROMs (iNES).
static bool has_nes_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *e = name + len - 4;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 'n' &&
           tolower((unsigned char)e[2]) == 'e' && tolower((unsigned char)e[3]) == 's';
}

// True only for ".gba" (case-insensitive): GBA ROMs. Listed only in builds
// with the GBA loader (ENABLE_GBA: docs/gba-emerald.md §17).
static bool has_gba_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *e = name + len - 4;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 'g' &&
           tolower((unsigned char)e[2]) == 'b' && tolower((unsigned char)e[3]) == 'a';
}

#define ROM_PF_MAX_FILES  4096                 // cap (deliberately NOT MP3_MAX_TRACKS)
#define ROM_PF_PATH_LEN   256                  // "GBC/<name>" relative path

static char (*g_rom_list)[ROM_PF_PATH_LEN] = NULL;  // sorted PSRAM list
static int   g_rom_count = 0;
static bool  g_rom_list_prefetched = false;    // true once built + sorted + safe to slice

typedef enum {
    ROM_PF_IDLE = 0,    // nothing started / nothing allocated
    ROM_PF_SCAN_ROOT,   // reading .gb* entries from the card root
    ROM_PF_SCAN_GBC,    // reading .gb* entries from the GBC/ folder
    ROM_PF_SCAN_GG,     // reading .gg entries from the GG/ folder (Game Gear)
    ROM_PF_SCAN_SMS,    // reading .sms entries from the SMS/ folder (Master System)
    ROM_PF_SCAN_NES,    // reading .nes entries from the NES/ folder
    ROM_PF_SCAN_GBA,    // reading .gba entries from the GBA/ folder (ENABLE_GBA builds only)
    ROM_PF_SORT,        // alphabetical sort (single step)
    ROM_PF_DONE,        // ready; g_rom_list_prefetched set if any ROMs found
    ROM_PF_FAILED,      // mount/alloc/opendir failed — fall back to live scan
} rom_prefetch_phase_t;

static rom_prefetch_phase_t g_rpf_phase = ROM_PF_IDLE;
static DIR  g_rpf_dir;
static bool g_rpf_dir_open = false;
static bool g_rpf_mounted  = false;

// Case-insensitive ASCII compare on the basename (ignores the "GBC/" prefix), so
// a root ROM and a GBC/ ROM interleave alphabetically — same ordering rule the
// music playlist uses across its music/ + root sources.
static int rom_list_cmp(const void *a, const void *b) {
    const char *pa = basename_from_path((const char *)a);
    const char *pb = basename_from_path((const char *)b);
    while (*pa && *pb) {
        unsigned char ca = (unsigned char)*pa;
        unsigned char cb = (unsigned char)*pb;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)ca - (int)cb;
        pa++; pb++;
    }
    return (int)(unsigned char)*pa - (int)(unsigned char)*pb;
}

// Release the SD resources the prefetch holds (open dir + our mount). No-op when
// nothing is held (e.g. after the SORT phase already unmounted).
static void rom_prefetch_release_sd(void) {
    if (g_rpf_dir_open) { f_closedir(&g_rpf_dir); g_rpf_dir_open = false; }
    if (g_rpf_mounted) {
        sd_card_t *pSD = sd_get_by_num(0);
        f_unmount(pSD->pcName);
        g_rpf_mounted = false;
    }
}

// Append one directory entry to the list if it's a real .gb/.gbc ROM. `prefix`
// is "" for root or "GBC/" for the folder (the same relative path the live
// scanner stores, so load_cart_rom_file / build_save_path keep working).
static inline void rom_prefetch_consider(const char *prefix, const FILINFO *fno) {
    if (fno->fattrib & AM_DIR)        return;   // skip directories
    if (fno->fname[0] == '.')         return;   // skip hidden / ._ metadata
    // GB, Game Gear and Master System ROMs share ONE alphabetical list: the
    // extension shows which is which, and load_cart_rom_file picks the core.
    bool ok = has_gb_extension(fno->fname) || has_gg_extension(fno->fname) ||
              has_sms_extension(fno->fname) || has_nes_extension(fno->fname);
#if ENABLE_GBA
    ok = ok || has_gba_extension(fno->fname);
#endif
    if (!ok) return;
    if (g_rom_count >= ROM_PF_MAX_FILES) return;
    snprintf(g_rom_list[g_rom_count], ROM_PF_PATH_LEN, "%s%s", prefix, fno->fname);
    g_rom_count++;
}

// Advance the background scan by up to `budget` directory entries AND/OR until
// `deadline_us` (0 = no deadline), whichever comes first. Cheap no-op once
// finished or failed. Same split as the music prefetch — see mp3_prefetch_run()
// in mp3.h for why the time slice exists and what the one-shot phases do to it.
static void rom_prefetch_run(int budget, uint64_t deadline_us) {
    switch (g_rpf_phase) {
    case ROM_PF_DONE:
    case ROM_PF_FAILED:
        return;

    case ROM_PF_IDLE: {
        // First call: mount, allocate the list, open the root directory.
        sd_card_t *pSD = sd_get_by_num(0);
        // Recovering mount: a wedged card here is what surfaced as "No games
        // found" for the whole boot (see sd_mount_retry).
        if (!sd_mount_retry("rom-prefetch")) {
            g_rpf_phase = ROM_PF_FAILED;
            return;
        }
        g_rpf_mounted = true;
        if (!g_rom_list)
            g_rom_list = (char (*)[ROM_PF_PATH_LEN])malloc(ROM_PF_MAX_FILES * ROM_PF_PATH_LEN);
        if (!g_rom_list) {
            rom_prefetch_release_sd();
            g_rpf_phase = ROM_PF_FAILED;
            return;
        }
        g_rom_count = 0;
        if (f_opendir(&g_rpf_dir, "") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_ROOT;
        } else if (f_opendir(&g_rpf_dir, "GBC") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GBC;
        } else if (f_opendir(&g_rpf_dir, "GG") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GG;
        } else if (f_opendir(&g_rpf_dir, "SMS") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_SMS;
        } else if (f_opendir(&g_rpf_dir, "NES") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_NES;
#if ENABLE_GBA
        } else if (f_opendir(&g_rpf_dir, "GBA") == FR_OK) {
            g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GBA;
#endif
        } else {
            g_rpf_phase = ROM_PF_SORT;   // no readable dirs -> sort 0 entries
        }
        return;
    }

    case ROM_PF_SCAN_ROOT:
    case ROM_PF_SCAN_GBC:
    case ROM_PF_SCAN_GG:
    case ROM_PF_SCAN_SMS:
    case ROM_PF_SCAN_NES:
    case ROM_PF_SCAN_GBA: {
        const char *prefix = (g_rpf_phase == ROM_PF_SCAN_ROOT) ? "" :
                             (g_rpf_phase == ROM_PF_SCAN_GBC)  ? "GBC/" :
                             (g_rpf_phase == ROM_PF_SCAN_GG)   ? "GG/" :
                             (g_rpf_phase == ROM_PF_SCAN_SMS)  ? "SMS/" :
                             (g_rpf_phase == ROM_PF_SCAN_NES)  ? "NES/" : "GBA/";
        FILINFO fno;
        for (int i = 0; i < budget; i++) {
            // End of this directory (read error or empty name) or list full.
            if (f_readdir(&g_rpf_dir, &fno) != FR_OK || fno.fname[0] == '\0' ||
                g_rom_count >= ROM_PF_MAX_FILES) {
                f_closedir(&g_rpf_dir); g_rpf_dir_open = false;
                // Next folder: root -> GBC/ -> GG/ -> SMS/ -> NES/ -> GBA/ (a missing one is skipped).
                const rom_prefetch_phase_t done = g_rpf_phase;
                g_rpf_phase = ROM_PF_SORT;
                if (g_rom_count < ROM_PF_MAX_FILES) {
                    if (done == ROM_PF_SCAN_ROOT && f_opendir(&g_rpf_dir, "GBC") == FR_OK) {
                        g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GBC;
                    } else if (done < ROM_PF_SCAN_GG && f_opendir(&g_rpf_dir, "GG") == FR_OK) {
                        g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GG;
                    } else if (done < ROM_PF_SCAN_SMS && f_opendir(&g_rpf_dir, "SMS") == FR_OK) {
                        g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_SMS;
                    } else if (done < ROM_PF_SCAN_NES && f_opendir(&g_rpf_dir, "NES") == FR_OK) {
                        g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_NES;
#if ENABLE_GBA
                    } else if (done < ROM_PF_SCAN_GBA && f_opendir(&g_rpf_dir, "GBA") == FR_OK) {
                        g_rpf_dir_open = true; g_rpf_phase = ROM_PF_SCAN_GBA;
#endif
                    }
                }
                return;
            }
            rom_prefetch_consider(prefix, &fno);
            // Checked AFTER the entry, so every call retires at least one.
            if (deadline_us && time_us_64() >= deadline_us) return;
        }
        return;     // budget spent; resume next call
    }

    case ROM_PF_SORT:
        qsort(g_rom_list, g_rom_count, ROM_PF_PATH_LEN, rom_list_cmp);
        // Trim the 1 MB cap-sized block to the real count (in place, no copy) so
        // it doesn't sit next to the music prefetch's ~5 MB scan block -- see
        // mp3_playlist_trim(). Keep one row so an empty card still has a block.
        if (g_rom_count < ROM_PF_MAX_FILES) {
            void *p = realloc(g_rom_list,
                              (size_t)(g_rom_count > 0 ? g_rom_count : 1) * ROM_PF_PATH_LEN);
            if (p) g_rom_list = (char (*)[ROM_PF_PATH_LEN])p;
        }
        rom_prefetch_release_sd();
        g_rom_list_prefetched = (g_rom_count > 0);
        g_rpf_phase = ROM_PF_DONE;
        printf("ROM-list prefetch done: %d ROMs\n", g_rom_count);
        return;
    }
}

// Entry-count form (synchronous finalize path: retire everything left, fast).
void rom_prefetch_step(int budget) {
    rom_prefetch_run(budget, 0);
}

// Time-sliced form: work for at most `slice_us` of wall clock. What the
// launcher calls per frame — see the pacing block in run_launcher.
void rom_prefetch_step_us(uint32_t slice_us) {
    rom_prefetch_run(INT32_MAX, time_us_64() + (uint64_t)slice_us);
}

// True once the background scan has finished (or failed) and no longer owns the
// SD card. The launcher uses this to scope its power-hold + watchdog window.
bool rom_prefetch_done(void) {
    return g_rpf_phase == ROM_PF_DONE || g_rpf_phase == ROM_PF_FAILED;
}

// Free any prefetched/partial list and reset state (user picked a non-Games app,
// shutdown, or we need the PSRAM back for the ROM). The picker falls back to its
// live per-page scan if Games is somehow reached afterwards.
void rom_prefetch_discard(void) {
    rom_prefetch_release_sd();
    if (g_rom_list) { free(g_rom_list); g_rom_list = NULL; }
    g_rom_count = 0;
    g_rom_list_prefetched = false;
    g_rpf_phase = ROM_PF_IDLE;
}

// Called when leaving the launcher for Games. Finishes any in-progress scan
// synchronously (SD already mounted, most work already done) so the picker opens
// sorted-and-instant, and leaves the card unmounted for rom_file_selector.
void rom_prefetch_finalize_for_games(void) {
    int guard = 0;
    while (g_rpf_phase != ROM_PF_DONE && g_rpf_phase != ROM_PF_FAILED && guard++ < 100000) {
        rom_prefetch_step(256);
        watchdog_update();   // pet in case the launcher armed the dog for a long sync finish
    }
    if (g_rpf_phase == ROM_PF_FAILED) {
        // Couldn't prefetch (mount/alloc error) — clear so the picker does its
        // own live scan (and surfaces its own error if the card is truly bad).
        rom_prefetch_discard();
    }
    rom_prefetch_release_sd();   // defensive: ensure the card is unmounted
}

/**
 * Function used by the rom file selector to display one page of .gb rom files
 */
uint16_t rom_file_selector_display_page(char filename[MAX_FILES][256],uint16_t num_page) {
    if (!sd_filename_init()) return 0;
    char (*names)[256] = filename;

    // Every page is now a RAM slice of the full ALPHABETICALLY-SORTED ROM list
    // ([[project_playlist_prefetch]]-style). If the launcher already prefetched it
    // while idle this is instant; otherwise — boot shortcut straight to the picker
    // (hold-A), or returning from a game (main.c loops back here after
    // load_cart_rom_file freed the old list) — build it now, ONCE, synchronously.
    // That one-time build is a readdir+sort (no file opens); subsequent
    // page-turns just slice from PSRAM. rom_file_selector latches power + arms
    // the watchdog for its whole session now, so the build no longer scopes its
    // own hold/release — it just runs (finalize pets the dog per step). This
    // replaces the old streamed findfirst/findnext walk, which couldn't sort
    // (it only ever saw one page's worth of the directory at a time, in raw
    // FatFs order).
    if (!g_rom_list_prefetched || !g_rom_list) {
        rom_prefetch_finalize_for_games();   // builds from IDLE; mounts + scans + sorts
        watchdog_update();
    }

    // Rows ahead of the ROMs: "Play Cartridge", on boards with a cartridge slot.
    // Row numbers run across pages, so page 1 carries it plus eight ROMs and
    // every later page is shifted by one -- the slice below does that and
    // nothing else has to know.
#if ENABLE_CART_PORT
    const uint32_t lead = 1;
#else
    const uint32_t lead = 0;
#endif

    // Empty card or build failure: no ROMs to show (caller routes to the
    // friendly no-games dead-end). finalize already unmounted the card. With a
    // cartridge slot the picker is never empty -- there is still the cartridge
    // to play -- so it comes up holding just that row instead.
    if (!g_rom_list_prefetched || !g_rom_list) {
        for (uint8_t ifile = 0; ifile < MAX_FILES; ifile++) strcpy(names[ifile], "");
        if (lead && num_page == 0) {
            snprintf(names[0], 256, "%s", ROM_ROW_PLAY_CART);
            return 1;
        }
        return 0;
    }

    for (uint8_t ifile = 0; ifile < MAX_FILES; ifile++) strcpy(names[ifile], "");
    const uint32_t start = (uint32_t)num_page * MAX_FILES;
    const uint32_t rows  = (uint32_t)g_rom_count + lead;
    uint16_t num_file = 0;
    while (num_file < MAX_FILES && (start + num_file) < rows) {
        const uint32_t row = start + num_file;
        snprintf(names[num_file], 256, "%s",
                 (lead && row == 0) ? ROM_ROW_PLAY_CART : g_rom_list[row - lead]);
        num_file++;
    }
    // Per-page debug listing is OFF by default: stdio is blocking UART, so 9
    // lines on every page-turn would add ~10 ms of pure UART stall to what is now
    // an instant RAM slice. Flip ROM_SELECTOR_DEBUG_LOG on to bring it back.
#ifdef ROM_SELECTOR_DEBUG_LOG
    for (uint8_t ifile = 0; ifile < num_file; ifile++)
        printf("ROM[%u]: %s\n", ifile, filename[ifile]);
#endif
    return num_file;
}

// Forward declaration
uint16_t rom_file_selector_display_page(char filename[MAX_FILES][256], uint16_t num_page);

uint16_t get_bat_charge_percent();
uint16_t get_bat_charge_percent_with_learning(uint16_t voltage_mV, uint16_t reported_percent);
uint16_t get_remaining_bat_capacity_mAh();
uint16_t get_full_bat_capacity_mAh();
uint16_t read_voltage_mV();
int16_t get_average_current_mA();
int16_t get_smoothed_current_mA();

static int powman_example_off(void);

#define VISIBLE_ITEMS 9  // depends on your screen height / font
static uint16_t page_start = 0; // first item currently visible
bool show_settings = false;

bool mcp7940n_get_tm(i2c_inst_t *i2c, struct tm *out_tm);
bool mcp7940n_set_tm(i2c_inst_t *i2c, struct tm *in_tm);
bool sync_aon_from_mcp7940n(void);  // rtc.h (included after sd.h)
uint8_t selected_date_value = 1;  // 0=weekday, 1=month, 2=day, 3=year, 4=hour, 5=minute, 6=second
struct tm draft_tm; // current editable time

// static lv_timer_t *scroll_timer = NULL;

// // callback to start scrolling
// void start_scroll_cb(lv_timer_t * t) {
//     lv_obj_t *label = (lv_obj_t *)t->user_data;
//     lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR); // enable scroll
//     lv_obj_set_style_anim_speed(label, 20, 0); // adjust speed
//     lv_timer_del(t); // delete timer after running once
// }
void modify_draft_tm(struct tm *draft_tm, uint8_t selected_date_value, int8_t increment) {
    switch(selected_date_value) {
        case 0: // weekday manually (1=Sunday, 7=Saturday)
            draft_tm->tm_wday += increment;
            if(draft_tm->tm_wday < 0) draft_tm->tm_wday = 6;
            else if(draft_tm->tm_wday > 6) draft_tm->tm_wday = 0;
            break;

        case 1: // year
            draft_tm->tm_year += increment;
            if(draft_tm->tm_year < 0) draft_tm->tm_year = 0;
            break;

        case 2: // month 0-11
            draft_tm->tm_mon += increment;
            if(draft_tm->tm_mon < 0) draft_tm->tm_mon = 11;
            else if(draft_tm->tm_mon > 11) draft_tm->tm_mon = 0;
            break;

        case 3: // day of month
            draft_tm->tm_mday += increment;
            break;

        case 4: // hour
            draft_tm->tm_hour += increment;
            break;

        case 5: // minute
            draft_tm->tm_min += increment;
            break;

        case 6: // second
            draft_tm->tm_sec += increment;
            break;
    }

    // Normalize tm struct (handles overflows and recalculates tm_wday/tm_yday)
    mktime(draft_tm);
}

// Runtime flag: when the rom selector has a backdrop image loaded
// (auto-saved last-exit frame), the list bg + top/bottom bars switch
// to translucent so the screenshot shows through.
static bool g_rom_selector_has_bg = false;

// ============================================================
// Rom-selector backdrop theme (only applied when bg image loads)
// 1 = cinematic dark wash + white text  (black fade @ LV_OPA_70)
// 0 = bright readable + black text      (white fade @ LV_OPA_80)
// Either ROM_SELECTOR_BG_FADE_COLOR or ROM_SELECTOR_BG_FADE can
// be overridden individually from settings.h to fine-tune.
// ============================================================
#ifndef ROM_SELECTOR_DARK_THEME
#define ROM_SELECTOR_DARK_THEME 1
#endif

#if ROM_SELECTOR_DARK_THEME
#  ifndef ROM_SELECTOR_BG_FADE_COLOR
#    define ROM_SELECTOR_BG_FADE_COLOR 0x000000
#  endif
#  ifndef ROM_SELECTOR_BG_FADE
#    define ROM_SELECTOR_BG_FADE LV_OPA_70
#  endif
#  define ROM_SELECTOR_FG_HEX 0xFFFFFF
#else
#  ifndef ROM_SELECTOR_BG_FADE_COLOR
#    define ROM_SELECTOR_BG_FADE_COLOR 0xFFFFFF
#  endif
#  ifndef ROM_SELECTOR_BG_FADE
#    define ROM_SELECTOR_BG_FADE LV_OPA_80
#  endif
#  define ROM_SELECTOR_FG_HEX 0x202020
#endif

// ============================================================
// Idle fade: after the launcher sits untouched for a moment, the
// top/bottom bars + ROM list ease toward translucent so the game
// backdrop reads through better. Any button (press or hold) snaps the
// activity timer and they fade back to full opacity. Only active when a
// backdrop image is actually loaded (g_rom_selector_has_bg).
// ============================================================
#ifndef ROM_SELECTOR_IDLE_FADE_MS
#define ROM_SELECTOR_IDLE_FADE_MS 6000       // idle time before fading out
#endif
#ifndef ROM_SELECTOR_IDLE_FADE_OPA
#define ROM_SELECTOR_IDLE_FADE_OPA LV_OPA_30 // translucent target (~40%)
#endif
#ifndef ROM_SELECTOR_FADE_MS
#define ROM_SELECTOR_FADE_MS 350             // fade in/out duration (ms)
#endif

// ------------------------------------------------------------------
// Time & Battery: cached gauge snapshot
// ------------------------------------------------------------------
// draw_settings() is redrawn ~1x/second now (so the clock ticks and the battery
// figures update live instead of only on entry), but the gauge is only SAMPLED
// every BATTERY_TIMER_INTERVAL_MS -- five blocking I2C reads per redraw would be
// pure waste for a value that cannot have changed. So the reads live here and the
// redraw just formats the last snapshot. run_settings_screen() forces a refresh on
// the battery tick, right after process_bat_percent() has fed the rolling average;
// any other caller (the rom-picker's legacy settings view) is covered by the
// staleness check in draw_settings, which re-reads once the snapshot ages past one
// sample interval.
static struct {
    bool     valid;
    uint32_t taken_ms;
    uint16_t percent;
    uint16_t remaining_cap;
    uint16_t full_cap;
    uint16_t voltage_mV;
    int16_t  current_mA;      // smoothed while discharging, live while charging
} g_bat_snap;

void settings_refresh_bat_snapshot(void) {
    g_bat_snap.percent       = get_bat_charge_percent();
    g_bat_snap.current_mA    = get_smoothed_current_mA();
    g_bat_snap.remaining_cap = get_remaining_bat_capacity_mAh();
    g_bat_snap.full_cap      = get_full_bat_capacity_mAh();
    g_bat_snap.voltage_mV    = read_voltage_mV();
    g_bat_snap.taken_ms      = to_ms_since_boot(get_absolute_time());
    g_bat_snap.valid         = true;
}

#if SHOW_BAT_RATE_AS_TIME_REMAINING
// Rest voltage (mV) vs gauge SoC at 0, 5, ... 100% for THIS pack. 0-80% is the
// generic 4.2V LiCoO2/LiPo curve (gauge ChemID 0x1202), which the 2026-10-10 log
// matched within ~10mV. Above 80% the real cell is ~25mV flatter than generic, and
// the slope there is what sets how fast the CV current decays, so 85-95% are the
// OCV implied by that log (V - I x 390mR) and 100% extrapolates its slope. The
// generic 4080/4110/4150/4200 top made "to full" read ~8 min short of 61.
static const uint16_t k_lipo_ocv_mV[21] = {
    3500, 3610, 3690, 3710, 3730, 3750, 3770, 3790, 3800, 3820, 3840,
    3850, 3870, 3910, 3950, 3980, 4020, 4052, 4085, 4129, 4185,
};

static float lipo_ocv_mV(float soc) {
    if (soc <= 0.0f) return k_lipo_ocv_mV[0];
    if (soc >= 1.0f) return k_lipo_ocv_mV[20];
    float x = soc * 20.0f;
    int   i = (int)x;
    return k_lipo_ocv_mV[i] + (k_lipo_ocv_mV[i + 1] - k_lipo_ocv_mV[i]) * (x - i);
}

// Seconds until RemainingCapacity reaches target_rm (to_full: until the gauge
// declares full instead), charging at mA now.
// Circuit: charger regulation point (BAT_CV_PIN_mV) -> BAT_CHG_PATH_mOHM -> the
// gauge's measuring point -> cell resistance R -> OCV(SoC). R is fitted live from
// how far the measured voltage sits above the OCV curve. Then SoC steps forward in
// 0.5% slices: each slice charges at the present current until the charger would
// exceed its regulation voltage, after which the current is whatever
// (Vpin - OCV) / (R + Rpath) allows -- i.e. the CV taper falls out of the OCV slope
// instead of being assumed. The present current is the CC ceiling, so a charge
// slowed by the input limit (USB port, heavy system load) stays slowed.
// Real pack, 2026-10-10 log (68% -> full at ~1C, R ~390mR): within ~1.5 min to
// 80% and ~2 min to full the whole way (the table above was fitted to that same
// log). remaining/current read up to 37 min short at the end of the charge.
static uint32_t bat_charge_eta_s(uint16_t mV, int32_t mA, uint16_t rm,
                                 uint16_t fcc, uint16_t target_rm, bool to_full) {
    float soc    = (float)rm / (float)fcc;
    float target = to_full ? 1.0f : (float)target_rm / (float)fcc;
    float ocv    = lipo_ocv_mV(soc);
    float r_mohm = (mV > ocv) ? (mV - ocv) * 1000.0f / (float)mA : BAT_CHG_R_MIN_mOHM;
    if (r_mohm < BAT_CHG_R_MIN_mOHM) r_mohm = BAT_CHG_R_MIN_mOHM;
    if (r_mohm > BAT_CHG_R_MAX_mOHM) r_mohm = BAT_CHG_R_MAX_mOHM;
    float r_tot = r_mohm + BAT_CHG_PATH_mOHM;
    // Already in CV, V + I x Rpath IS the regulation point as this gauge sees it;
    // use it so the first slice charges at exactly the current being measured.
    float v_pin = (float)mV + (float)mA * BAT_CHG_PATH_mOHM / 1000.0f;
    if (v_pin < BAT_CV_PIN_mV) v_pin = BAT_CV_PIN_mV;

    float secs = 0.0f;
    while (soc < target) {
        float i = (v_pin - lipo_ocv_mV(soc)) * 1000.0f / r_tot;
        if (i > (float)mA) i = (float)mA;
        if (to_full && i <= (float)BAT_FULL_TAPER_mA) break;   // gauge's FC point
        if (i < (float)BAT_FULL_TAPER_mA) i = BAT_FULL_TAPER_mA;
        float ds = target - soc;
        if (ds > 0.005f) ds = 0.005f;
        secs += ds * (float)fcc * 3600.0f / i;
        soc  += ds;
    }
    if (to_full) secs += BAT_FULL_QUAL_S;
    return (uint32_t)secs;
}
#endif

// accent: highlight color (0xRRGGBB) for the field being edited. Passed in so
// it can match the menu that opened the screen (in-game green / now-playing
// blue / Settings-hub grey) with no persistent state.
void draw_settings(lv_obj_t *list, uint32_t accent) {
    lv_obj_clean(list);

    if (!g_bat_snap.valid ||
        (to_ms_since_boot(get_absolute_time()) - g_bat_snap.taken_ms) >= BATTERY_TIMER_INTERVAL_MS) {
        settings_refresh_bat_snapshot();
    }
    uint16_t bat_percent   = g_bat_snap.percent;
    int16_t  current_mA    = g_bat_snap.current_mA;
    uint16_t remaining_cap = g_bat_snap.remaining_cap;
    uint16_t full_cap      = g_bat_snap.full_cap;
    uint16_t voltage_mV    = g_bat_snap.voltage_mV;

    struct tm now = draft_tm;

    // Translucent backdrop active → white text so it reads over the
    // screenshot; otherwise the usual dark text on the opaque white list.
    lv_color_t normal_color = g_rom_selector_has_bg
        ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_hex(0x202020);
    // Build the "#RRGGBB" recolor prefix for the selected field from the
    // context accent (uppercase hex, matching the LVGL recolor syntax).
    char hl[8];
    snprintf(hl, sizeof(hl), "%06lX", (unsigned long)(accent & 0xFFFFFFu));

    int y_offset = 6;
    int spacing = 6;

    // ------------------------------
    // SECTION: BATTERY
    // ------------------------------
    lv_obj_t *bat_title = lv_label_create(list);
    lv_obj_set_style_text_color(bat_title, normal_color, 0);
    lv_obj_set_style_text_font(bat_title, LV_FONT_DEFAULT, 0);

    char bat_title_text[48];
    snprintf(bat_title_text, sizeof(bat_title_text),
            "Battery  %d%%  %.2fV",
            bat_percent, voltage_mV / 1000.0f);

    lv_label_set_text(bat_title, bat_title_text);
    lv_obj_align(bat_title, LV_ALIGN_TOP_MID, 0, y_offset);

    // Second line: battery rate/current + capacity
    lv_obj_t *bat_line2 = lv_label_create(list);
    lv_obj_set_style_text_color(bat_line2, normal_color, 0);

    char line2_text[48];
#if SHOW_BAT_RATE_AS_TIME_REMAINING
    // Estimated time, from the capacity the gauge reports and the current it is
    // moving -- a rate in %/h meant doing that division in your head. Discharge
    // rides the rolling average (see get_smoothed_current_mA), so the estimate
    // reflects the last ~100s of real use rather than whatever one sample caught.
    // Charging stays on the live reading by design, so the charge ETA moves with
    // it instead of lagging a minute behind a plug-in.
    char eta[20];
    int32_t mA_abs = current_mA < 0 ? -(int32_t)current_mA : (int32_t)current_mA;
    if (mA_abs < BAT_ETA_MIN_mA || full_cap == 0) {
        // Idle-ish current: remaining/current blows up to a meaningless number.
        snprintf(eta, sizeof(eta), "--:--");
    } else if (current_mA >= 0) {          // charging (is_charging(), which battery.h
                                           // defines after this header is included)
        // "to 80%" until the pack passes 80%, then "to full". Both run through the
        // CC-CV model, since at high C-rates or with a high-R pack the taper
        // already starts below 80%.
        // The gauge ROUNDS StateOfCharge UP (seen on HW: 1336/1690 = 79.05% reads
        // 80, 1318/1690 = 77.99% reads 78), so the 80% on the line above appears at
        // just over 79%. Aim at that capacity, not a true 80% -- otherwise this read
        // "0:03 to 80%" under a title already showing 80%.
        uint32_t target80 = (uint32_t)full_cap * 79u / 100u + 1u;
        bool     to_full  = (remaining_cap >= target80);
        uint32_t target   = to_full ? full_cap : target80;
        if (remaining_cap >= target) {
            snprintf(eta, sizeof(eta), "charged");
        } else {
            uint32_t secs = bat_charge_eta_s(voltage_mV, mA_abs, remaining_cap,
                                             full_cap, (uint16_t)target80, to_full);
            uint32_t mins = (secs + 59u) / 60u;   // round up: never "0:00" mid-charge
            if (mins > 99 * 60 + 59) mins = 99 * 60 + 59;
            snprintf(eta, sizeof(eta), "%lu:%02lu to %s",
                     (unsigned long)(mins / 60), (unsigned long)(mins % 60),
                     to_full ? "full" : "80%");
        }
    } else {
        uint32_t mins = ((uint32_t)remaining_cap * 60u) / (uint32_t)mA_abs;
        if (mins > 99 * 60 + 59) mins = 99 * 60 + 59;
        snprintf(eta, sizeof(eta), "%lu:%02lu left",
                 (unsigned long)(mins / 60), (unsigned long)(mins % 60));
    }
    snprintf(line2_text, sizeof(line2_text),
            "%s  %d/%dmAh",
            eta, remaining_cap, full_cap);
#else
    snprintf(line2_text, sizeof(line2_text),
            "%+dmA  %d/%dmAh",
            current_mA, remaining_cap, full_cap);
#endif

    lv_label_set_text(bat_line2, line2_text);
    lv_obj_align_to(bat_line2, bat_title, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);


    // ------------------------------
    // SECTION: DATE
    // ------------------------------
    lv_obj_t *date_title = lv_label_create(list);
    lv_label_set_text(date_title, "\nDate");
    lv_obj_set_style_text_color(date_title, normal_color, 0);
    lv_obj_align_to(date_title, bat_line2, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);

    // create label for the formatted date
    lv_obj_t *date_label = lv_label_create(list);
    lv_label_set_recolor(date_label, true);
    lv_obj_set_style_text_color(date_label, normal_color, 0);
    lv_obj_set_style_text_font(date_label, LV_FONT_DEFAULT, 0);

    char date_str[48];

    if (selected_date_value == 1) {
        snprintf(date_str, sizeof(date_str),
                 "#%s %04d#/%02d/%02d",
                 hl, now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    } else if (selected_date_value == 2) {
        snprintf(date_str, sizeof(date_str),
                 "%04d/#%s %02d#/%02d",
                 now.tm_year + 1900, hl, now.tm_mon + 1, now.tm_mday);
    } else if (selected_date_value == 3) {
        snprintf(date_str, sizeof(date_str),
                 "%04d/%02d/#%s %02d#",
                 now.tm_year + 1900, now.tm_mon + 1, hl, now.tm_mday);
    } else {
        snprintf(date_str, sizeof(date_str),
                 "%04d/%02d/%02d",
                 now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    }

    lv_label_set_text(date_label, date_str);
    lv_obj_align_to(date_label, date_title, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);


    // Weekday (not editable)
    const char *weekdays[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    lv_obj_t *weekday_label = lv_label_create(list);
    char weekday_str[16];
    snprintf(weekday_str, sizeof(weekday_str), "Weekday: %s", weekdays[now.tm_wday]);
    lv_label_set_text(weekday_label, weekday_str);
    lv_obj_set_style_text_color(weekday_label, normal_color, 0);
    lv_obj_align_to(weekday_label, date_label, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);


    // ------------------------------
    // SECTION: TIME
    // ------------------------------
    lv_obj_t *time_title = lv_label_create(list);
    lv_label_set_text(time_title, "\nTime");
    lv_obj_set_style_text_color(time_title, normal_color, 0);
    lv_obj_align_to(time_title, weekday_label, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);


    lv_obj_t *time_label = lv_label_create(list);
    lv_label_set_recolor(time_label, true);
    lv_obj_set_style_text_color(time_label, normal_color, 0);
    lv_obj_set_style_text_font(time_label, LV_FONT_DEFAULT, 0);

    char time_str[48];

    if (selected_date_value == 4) {
        snprintf(time_str, sizeof(time_str),
                 "#%s %02d#:%02d:%02d",
                 hl, now.tm_hour, now.tm_min, now.tm_sec);
    } else if (selected_date_value == 5) {
        snprintf(time_str, sizeof(time_str),
                 "%02d:#%s %02d#:%02d",
                 now.tm_hour, hl, now.tm_min, now.tm_sec);
    } else if (selected_date_value == 6) {
        snprintf(time_str, sizeof(time_str),
                 "%02d:%02d:#%s %02d#",
                 now.tm_hour, now.tm_min, hl, now.tm_sec);
    } else {
        snprintf(time_str, sizeof(time_str),
                 "%02d:%02d:%02d",
                 now.tm_hour, now.tm_min, now.tm_sec);
    }

    lv_label_set_text(time_label, time_str);
    lv_obj_align_to(time_label, time_title, LV_ALIGN_OUT_BOTTOM_MID, 0, spacing);
}

// Standalone blocking settings screen — call from any menu context.
// list: an existing LVGL list/container to draw into.
// hint_left/hint_right: bottom bar label objects; hints are restored on exit.
// accent: highlight color for the selected field (matches the opening menu).
void run_settings_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right, uint32_t accent) {
    mcp7940n_get_tm(RTC_I2C_PORT, &draft_tm);
    selected_date_value = 1;
    draw_settings(list, accent);
    // Hints set directly (not via update_bottom_bar, which the rom-selector's
    // legacy settings toggle also uses and still exits on Select). Action on the
    // left, exit on the right — matching the in-game / now-playing / hub menus.
    lv_label_set_text(hint_left,  "Start: Save");
    lv_label_set_text(hint_right, "B: Exit");

    bool up=1, down=1, left=1, right=1, start=1, b=1;
    bool prev_up=1, prev_down=1, prev_left=1, prev_right=1, prev_start=1, prev_b=1;

    // The clock re-reads the RTC once a second so the page is live, but only until
    // the first edit -- after that draft_tm belongs to the user and refreshing it
    // would eat what they just typed in.
    bool     draft_dirty   = false;
    uint32_t last_clock_ms = to_ms_since_boot(get_absolute_time());

    while (true) {
        // Live refresh. Consuming battery_task_flag here matters twice over: it is
        // what makes the reading update while you watch it, and without it the
        // sampler would stall for as long as this blocking screen is open -- the
        // rolling average would freeze at whatever it held when you walked in.
        bool needs_redraw = false;
        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();          // feeds the rolling-average ring
            settings_refresh_bat_snapshot();
#endif
            needs_redraw = true;
        }
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        if (!draft_dirty && (now_ms - last_clock_ms) >= 1000) {
            last_clock_ms = now_ms;
            mcp7940n_get_tm(RTC_I2C_PORT, &draft_tm);
            needs_redraw = true;
        }
        if (needs_redraw) draw_settings(list, accent);

        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
            start = gpio_read(IOX_B_START);
            b     = gpio_read(IOX_B_B);
        }
        // Power switch / low battery → leave without saving, so the caller's
        // loop (which owns the shutdown path) sees it. Same exit every other
        // sub-screen has; without it the switch did nothing while this was open.
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) break;
        // START → save and exit
        if (prev_start && !start) {
            mcp7940n_set_tm(RTC_I2C_PORT, &draft_tm);
            sync_aon_from_mcp7940n();   // keep SD file timestamps on the new time
            gb_rtc_wall_invalidate();   // and let a running cartridge see it now
            break;
        }
        // B → exit without saving. Drain the release first so the caller's menu
        // (in-game / now-playing / Settings hub) doesn't treat the same hold as
        // its own B press.
        if (prev_b && !b) {
            do { read_io_expander_states(0); watchdog_update(); sleep_ms(5); }
            while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
            break;
        }

        if (prev_up   && !up)   { draft_dirty = true; modify_draft_tm(&draft_tm, selected_date_value, +1); draw_settings(list, accent); }
        if (prev_down && !down) { draft_dirty = true; modify_draft_tm(&draft_tm, selected_date_value, -1); draw_settings(list, accent); }
        if (prev_right && !right) {
            if (++selected_date_value > 6) selected_date_value = 1;
            draw_settings(list, accent);
        }
        if (prev_left && !left) {
            if (--selected_date_value < 1) selected_date_value = 6;
            draw_settings(list, accent);
        }
        prev_up=up; prev_down=down; prev_left=left; prev_right=right;
        prev_start=start; prev_b=b;
        lv_tick_inc(5); lv_timer_handler(); watchdog_update(); sleep_ms(3);
    }
}

static const char* basename_from_path(const char *path);

// ============================================================
// Shared menu-list style
// ------------------------------------------------------------
// Every scrolling list in the UI — ROM picker, music track list, in-game and
// now-playing menus, the Settings app — is the same white pane sitting between
// the top and bottom bars, so they are all built by ui_menu_list_create() and
// highlight their selected row the same way.
//
// End-of-list cue: the selected row's accent bar is rounded on its TOP corners
// when it is the FIRST item and on its BOTTOM corners when it is the LAST, so
// you can see at a glance where the list begins and ends. See
// ui_list_row_edges() for how the two-corner rounding is done.
// ============================================================

// Build the standard list pane. Callers add their own extras afterwards (the
// ROM picker, for one, makes it transparent when a backdrop image is loaded).
static lv_obj_t *ui_menu_list_create(lv_obj_t *parent) {
    lv_obj_t *list = lv_list_create(parent);
    lv_obj_set_size(list, DISP_HOR_RES, DISP_VER_RES - 20);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_color(list, lv_color_black(), 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    // The default theme clips rows to the pane's rounded corners, which curved
    // whichever row happened to sit at the top of the page whether or not it
    // was the first item. Off, so the only curvature is the deliberate
    // first/last-item cue below.
    lv_obj_set_style_clip_corner(list, false, 0);
    return list;
}

// ---------------------------------------------------------- the marquee ----
//
// ONE set of numbers for every scrolling label on the device. The music track
// list settled them and every list since has copied them by hand; they live
// here now so a new screen inherits the feel instead of re-picking it.
//
// SPEED is px/s. PAUSE is held before the name starts moving AND between loops:
// without it the text slides the moment a row is selected and the first
// characters are gone before they can be read, which is what makes arrowing
// through a list unreadable. 1000 ms was the first try and read as sluggish --
// it gates the wrap as well as the start.
#define UI_MARQUEE_SPEED    20
#define UI_MARQUEE_PAUSE_MS 500

// The animation TEMPLATE behind the pause. This is LVGL's supported way to
// delay a scrolling label, and it fixes a second problem for free:
// lv_label_refr_text() only takes its "keep the old position when the text is
// updated mid-scroll" branch when NO template is set. With one, it seeds
// act_time from the template (negative = start delay) and leaves early_apply
// set, so every text change snaps the offset back to 0 and then waits. That is
// exactly the restart a destroy/recreate gives, without the stale-offset flash
// lv_anim_del() alone leaves behind.
//
// MUST be static: lv_obj_set_style_anim() stores a POINTER to it, not a copy.
static lv_anim_t s_ui_marquee_tmpl;
static bool      s_ui_marquee_tmpl_ready = false;

static const lv_anim_t *ui_marquee_template(void) {
    if (!s_ui_marquee_tmpl_ready) {
        lv_anim_init(&s_ui_marquee_tmpl);
        lv_anim_set_delay(&s_ui_marquee_tmpl, UI_MARQUEE_PAUSE_MS);
        lv_anim_set_repeat_delay(&s_ui_marquee_tmpl, UI_MARQUEE_PAUSE_MS);
        s_ui_marquee_tmpl_ready = true;
    }
    return &s_ui_marquee_tmpl;
}

// Turn a label's marquee on or off. `idle` is the long mode to fall back to
// when it is off: CLIP for a left-aligned list row (the convention the track
// list and the in-game menu use), LV_LABEL_LONG_DOT for CENTRED text, where
// clipping eats both ends and an ellipsis is the only readable answer.
//
// The template has to be set BEFORE the long mode takes effect on later
// refreshes -- it is read on every lv_label_refr_text().
static void ui_label_marquee(lv_obj_t *label, bool on, lv_label_long_mode_t idle) {
    if (!label) return;
    if (on) {
        lv_obj_set_style_anim_speed(label, UI_MARQUEE_SPEED, 0);
        lv_obj_set_style_anim(label, ui_marquee_template(), LV_PART_MAIN);
        lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    } else {
        lv_label_set_long_mode(label, idle);
    }
}

// Round the selected row's outer corners when it sits at an end of the list:
// top corners on the first item, bottom corners on the last one. A row in the
// middle is left square.
//
// Rounding the row object itself is not enough: LVGL caps a corner radius at
// half the rect's height, and a row is only one line tall (11px), so the pane's
// 7px radius would flatten out to 5px. Instead the highlight is redrawn as a
// rounded bar that OVERHANGS the row by the radius, inside a row-sized window
// that clips the overhang away. The bar is tall enough to keep the full radius,
// and the clipped end comes out square for free. Window and bar sit behind the
// rows so the row's own text still draws on top; the row's square background is
// switched off since the bar now supplies the fill.
//
// Both are children of the list, so the lv_obj_clean(list) that starts the next
// redraw drops them — nothing to track.
//
// `fill` must match the row's highlight color.
static void ui_list_row_edges(lv_obj_t *row, bool is_first, bool is_last, lv_color_t fill) {
    if (!row || (!is_first && !is_last)) return;

    lv_obj_t *list = lv_obj_get_parent(row);
    if (!list) return;

    // Match the pane's own corner radius so an end-of-list row reads as part of
    // the frame.
    lv_coord_t r = lv_obj_get_style_radius(list, LV_PART_MAIN);
    if (r <= 0) return;

    lv_obj_update_layout(list);        // row geometry must be valid before we mirror it
    lv_coord_t row_h = lv_obj_get_height(row);
    if (row_h <= 0) return;

    // Clipping window: exactly the row, transparent, under the rows.
    lv_obj_t *win = lv_obj_create(list);
    lv_obj_remove_style_all(win);
    lv_obj_add_flag(win, LV_OBJ_FLAG_IGNORE_LAYOUT);   // not a row; keep it out of the flex flow
    lv_obj_clear_flag(win, LV_OBJ_FLAG_SCROLLABLE);
    // The theme grows a row's fill by the list's horizontal padding on each side
    // (list_item_grow), so the visible highlight spans the full pane width.
    lv_obj_set_size(win, lv_obj_get_width(list), row_h);
    lv_obj_align_to(win, row, LV_ALIGN_CENTER, 0, 0);
    lv_obj_move_background(win);

    // The highlight bar, overhanging past whichever end has to stay flush.
    // Rounded at both ends when it is the only item — nothing to overhang into,
    // so that one lone case keeps the shallower half-height curve.
    bool both = (is_first && is_last);
    lv_obj_t *bar = lv_obj_create(win);
    lv_obj_remove_style_all(bar);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(bar, fill, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, r, 0);
    lv_obj_set_size(bar, LV_PCT(100), both ? row_h : row_h + r);
    lv_obj_align(bar, both      ? LV_ALIGN_CENTER
                    : is_first  ? LV_ALIGN_TOP_MID
                                : LV_ALIGN_BOTTOM_MID, 0, 0);

    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_PART_MAIN);
}

void draw_rom_list(lv_obj_t *list, char filenames[][256], uint16_t num_file, uint16_t selected, uint16_t page_start) {
    lv_obj_clean(list);
    if (show_settings) {
        draw_settings(list, 0x33CC66);   // rom-picker settings view: green
        return;
    }
    for (uint16_t i = 0; i < VISIBLE_ITEMS && (i + page_start) < num_file; i++) {
        const char *row = filenames[i + page_start];
        lv_obj_t *list_title = lv_list_add_text(list,
            rom_row_is_cart(row) ? row + 1 : basename_from_path(row));
        lv_obj_set_style_text_font(list_title, LV_FONT_DEFAULT, 0); // &lv_font_dejavu_16_persian_hebrew
        lv_obj_set_style_text_color(list_title,
            g_rom_selector_has_bg ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_black(), 0);
        lv_obj_set_style_bg_color(list_title, lv_color_hex(0xFFFFFF), 0);

#if SHOW_PICS_IN_MENU
        lv_obj_set_style_bg_opa(list_title, LV_OPA_80, LV_PART_MAIN);
#else
        if (g_rom_selector_has_bg) {
            // Item bg transparent so the fullscreen fade panel is the sole
            // controller of how much screenshot shows through.
            lv_obj_set_style_bg_opa(list_title, LV_OPA_TRANSP, LV_PART_MAIN);
        }
#endif
        // lv_obj_set_width(list_title, DISP_HOR_RES - 30); // important for clipping/ellipsis
        // lv_label_set_long_mode(list_title, LV_LABEL_LONG_CLIP); // clip/ellipsis for others

        if ((i + page_start) == selected) {
            lv_obj_set_style_bg_color(list_title, lv_color_hex(0x33CC66), LV_PART_MAIN); // faint green.. pure = 0x00C000
            // Re-enable bg opacity on the selected row — we forced all rows
            // to TRANSP above so the bg-image fade panel controls the look,
            // but the highlight needs a solid fill to actually show.
            lv_obj_set_style_bg_opa(list_title, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_text_color(list_title, lv_color_black(), 0);
            // Same marquee as the music track list: 500 ms pause before the
            // name moves (and between loops), then 20 px/s.
            ui_label_marquee(list_title, true, LV_LABEL_LONG_CLIP);
            // Curve the top/bottom of the bar at the ends of the ROM list.
            ui_list_row_edges(list_title, (i + page_start) == 0,
                              (i + page_start) == (num_file - 1), lv_color_hex(0x33CC66));
        } else {
            lv_obj_set_width(list_title, DISP_HOR_RES - 30); // important for clipping/ellipsis
            lv_label_set_long_mode(list_title, LV_LABEL_LONG_CLIP); // clip/ellipsis for others
        }
    }
}

// Delete the status-bar flash timer when its label (the bar) is destroyed, so
// the timer never fires against a freed object.
static void status_flash_del_cb(lv_event_t *e) {
    lv_timer_t *t = (lv_timer_t *)lv_event_get_user_data(e);
    if (t) lv_timer_del(t);
}

#if ENABLE_ESP
// "Is a connect job still in flight?" -- the status bar greys its BT glyph while
// one is. It is a static inline in audio.h, which main.c includes AFTER this
// file, so declare it here: a static declaration may legally precede its
// definition in the same translation unit, and that keeps the bar reading the
// connect engine's real phase instead of mirroring it into another global.
static inline bool bt_link_busy(void);
#endif

// Sole renderer of the right-hand status label: shows time+battery, and once a
// step reading exists, briefly fades the step count in on the STEP_FLASH_*
// schedule. Phase is wall-clock based (stateless, every bar agrees). Text is
// swapped only at the fully-transparent points so time/steps never overlap.
static void status_flash_timer_cb(lv_timer_t *t) {
    lv_obj_t *label = (lv_obj_t *)t->user_data;
    if (!label) return;

    // Sample the pedometer HERE (throttled internally to STEP_SAMPLE_MIN_US) so
    // the count advances on ANY screen that pumps LVGL — ROM selector, paused
    // Now Playing, menus — not only when update_status_label() happens to run on
    // the 10s battery tick. Rebuild the display string only when the total moves.
    step_counter_tick();
    { static uint32_t last_total = 0xFFFFFFFFu;
      if (g_step_total_today != last_total) {
          snprintf(g_status_steps_str, sizeof(g_status_steps_str), "%lu steps",
                   (unsigned long)g_step_total_today);
          last_total = g_step_total_today;
      } }

    bool steps;      // which string to show
    uint32_t opa;    // 0..255
    if (!g_step_ready) {
        // No step reading yet (or no IMU): time+battery solid, no flashing.
        steps = false; opa = 255;
    } else {
        const uint32_t FADE = STEP_FLASH_FADE_MS;
        const uint32_t HOLD = STEP_FLASH_HOLD_MS;
        const uint32_t WIN  = 4u * FADE + HOLD;           // full steps-flash window
        const uint32_t PERIOD = g_step_flash_period_ms;   // 10 s, or 30 s in Notes
        uint32_t ph = (uint32_t)((time_us_64() / 1000ULL) % (uint64_t)PERIOD);
        if (ph + WIN <= PERIOD) {                         // resting: time shown solid
            steps = false; opa = 255;
        } else {
            uint32_t w = ph - (PERIOD - WIN);
            if (w < FADE)                 { steps = false; opa = 255u * (FADE - w) / FADE; }        // time fade out
            else if (w < 2u*FADE)         { steps = true;  opa = 255u * (w - FADE) / FADE; }        // steps fade in
            else if (w < 2u*FADE + HOLD)  { steps = true;  opa = 255; }                             // steps hold
            else if (w < 3u*FADE + HOLD)  { steps = true;  opa = 255u * (3u*FADE + HOLD - w) / FADE; } // steps fade out
            else                          { steps = false; opa = 255u * (w - (3u*FADE + HOLD)) / FADE; } // time fade in
        }
    }

    // Only touch the object when something actually changes (avoids redrawing a
    // static label ~30x/s during the long resting phase).
    static uint32_t last_opa = 0xFFFF; static bool last_steps = false; static const void *last_lbl = NULL;
    const char *want = steps ? g_status_steps_str : g_status_time_str;
    // The chosen string's CONTENTS change under us too -- the clock minute rolls
    // over, and the charging "+" appears/disappears on the battery tick. Without
    // this the text only refreshed when the steps/time rotation flipped, so on a
    // board with no step reading yet (no IMU, or pre-first-sample) `steps` never
    // moves and the bar would sit on whatever it was first populated with.
    static char last_want[32];
    bool text_changed = strncmp(want, last_want, sizeof(last_want)) != 0;
    if (text_changed) { strncpy(last_want, want, sizeof(last_want) - 1); last_want[sizeof(last_want) - 1] = 0; }
#if ENABLE_ESP
    // Bluetooth indicator, shown ONLY on the steps half of the rotation. The
    // time+battery string is already at the bar's width limit in its worst case
    // ("12:00  100%"), so a glyph in front of it would push it off; the steps
    // string is short and has the room. Formatted straight into the label (LVGL
    // owns that buffer) rather than through a scratch string of our own. U+F293
    // is in the font's built range, so it renders as the real BT glyph, not a box
    // -- and that slot is built from FontAwesome's circle-less "bluetooth-b", so
    // the rune fills the 10px line instead of hiding inside an oval. The gap
    // after it is two spaces, matching the one g_status_time_str puts between the
    // clock and the battery percent.
    //
    // Three states, not two:
    //   ON  - a live stream: glyph in the bar's own text colour.
    //   DIM - the radio is working but nothing is playing yet: a connect job in
    //         flight (bt_link_busy() -- the power-up auto-connect sweep, or a
    //         connect issued from the BT menu), or an "Add New Device" inquiry
    //         (g_bt_scanning). The two are separate flags because a scan never
    //         touches the connect engine's phase, so bt_link_busy() alone left
    //         the glyph dark for the whole search. Greyed through the label's
    //         recolor markup, which the bar enables for exactly this.
    //         0x808080 reads as dimmed against BOTH bar_text choices -- 0x202020
    //         on the plain bar, 0xFFFFFF over a wallpaper.
    //   NONE - radio idle: no glyph at all.
    // Nothing in either status string contains '#', so enabling recolor on this
    // label cannot eat part of the time/steps text.
    enum { BT_ICON_NONE = 0, BT_ICON_DIM, BT_ICON_ON };
    static int last_icon = BT_ICON_NONE;
    int icon = !steps                              ? BT_ICON_NONE
             : g_bt_streaming                      ? BT_ICON_ON
             : (bt_link_busy() || g_bt_scanning)   ? BT_ICON_DIM
                                                   : BT_ICON_NONE;
    if (label != last_lbl || steps != last_steps || icon != last_icon || text_changed) {
        if (icon == BT_ICON_ON)
            lv_label_set_text_fmt(label, LV_SYMBOL_BLUETOOTH "  %s", want);
        else if (icon == BT_ICON_DIM)
            lv_label_set_text_fmt(label, "#808080 " LV_SYMBOL_BLUETOOTH "#  %s", want);
        else
            lv_label_set_text(label, want);
    }
    last_icon = icon;
#else
    if (label != last_lbl || steps != last_steps || text_changed) lv_label_set_text(label, want);
#endif
    if (label != last_lbl || opa != last_opa)     lv_obj_set_style_text_opa(label, (lv_opa_t)opa, 0);
    last_opa = opa; last_steps = steps; last_lbl = label;
}

// `s` = 1: the 160x144 bar every screen has. `s` = 2: the same bar at exactly
// twice the size for the 320x288 home screen (UI_HIRES) -- its parent must be a
// 2x container too (ui_hr_card_fix), since the -15 is measured from the
// parent's content area.
static lv_obj_t *create_top_bar_ex(lv_obj_t *parent, lv_obj_t **status_label_out, int s) {
    const lv_font_t *font = (s > 1) ? UI_HR_FONT : UI_FONT_10;
    lv_obj_t *top_bar = lv_obj_create(parent);
#if UI_HIRES
    if (s > 1) ui_hr_card_fix(top_bar);
#endif
    lv_obj_set_size(top_bar, DISP_HOR_RES * s, 20 * s);
    lv_obj_align(top_bar, LV_ALIGN_TOP_MID, 0, -15 * s);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(0xE0E0E0), 0);
#if SHOW_PICS_IN_MENU
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_80, 0);
#else
    if (g_rom_selector_has_bg) {
        lv_obj_set_style_bg_opa(top_bar, LV_OPA_TRANSP, 0);
    }
#endif
    lv_obj_set_style_border_width(top_bar, 0, 0);
    lv_obj_set_scrollbar_mode(top_bar, LV_SCROLLBAR_MODE_OFF);

    // Bottom border line
    lv_obj_set_style_border_width(top_bar, 1 * s, 0);
    lv_obj_set_style_border_side(top_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(top_bar,
        g_rom_selector_has_bg ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_hex(0x000000), 0);

    lv_color_t bar_text = g_rom_selector_has_bg ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_hex(0x202020);

    // Left label (title)
    lv_obj_t *title_label = lv_label_create(top_bar);
    lv_label_set_text(title_label, "Pico Pal");
    lv_obj_set_style_text_font(title_label, font, 0);
    lv_obj_set_style_text_color(title_label, bar_text, 0);
    lv_obj_align(title_label, LV_ALIGN_LEFT_MID, 5 * s, 0);

    // Right label (time + battery, with the step count fading in periodically).
    // Rendered/animated entirely by status_flash_timer_cb; update_status_label
    // only refreshes the cached strings it draws from.
    lv_obj_t *status_label = lv_label_create(top_bar);
    lv_obj_set_style_text_font(status_label, font, 0);
    lv_obj_set_style_text_color(status_label, bar_text, 0);
    lv_obj_align(status_label, LV_ALIGN_RIGHT_MID, -5 * s, 0);
#if ENABLE_ESP
    // Lets status_flash_timer_cb grey JUST the BT glyph with #808080 ...# markup
    // while a connect is in flight, without touching the label-wide text colour
    // the step/time fade animates through.
    lv_label_set_recolor(status_label, true);
#endif
    lv_label_set_text(status_label, g_status_time_str);   // immediate populate

    // Own fade timer, auto-deleted with the bar (LV_EVENT_DELETE).
    lv_timer_t *ft = lv_timer_create(status_flash_timer_cb, STEP_FLASH_TICK_MS, status_label);
    lv_obj_add_event_cb(status_label, status_flash_del_cb, LV_EVENT_DELETE, ft);

    if (status_label_out) *status_label_out = status_label;
    return top_bar;
}

lv_obj_t *create_top_bar(lv_obj_t *parent, lv_obj_t **status_label_out) {
    return create_top_bar_ex(parent, status_label_out, 1);
}

// Refresh the strings the status bar draws from. Does NOT touch the label — the
// per-bar flash timer is the sole renderer (so its fade is never clobbered).
// Safe to call at any cadence; the visible time updates within one flash cycle.
void update_status_label(lv_obj_t *status_label) {
    (void)status_label;   // label is driven by status_flash_timer_cb, not here

    // Keep the background step count fresh (throttled internally; one tiny I2C
    // read at most every STEP_SAMPLE_MIN_US).
    step_counter_tick();

    uint16_t bat_percent = get_bat_charge_percent_with_learning(read_voltage_mV(), get_bat_charge_percent());
    struct tm now = {0};
    mcp7940n_get_tm(RTC_I2C_PORT, &now);
    int hour12 = now.tm_hour % 12;
    if (hour12 == 0) hour12 = 12;
    const char *ampm = (now.tm_hour >= 12) ? "PM" : "AM";
    // Trailing "+" while plugged in ("3:15PM  85%+"). Cached plug state, so this
    // costs no I2C here; it follows the battery tick (see g_bat_charging).
    snprintf(g_status_time_str, sizeof(g_status_time_str), "%d:%02d%s  %d%%%s",
             hour12, now.tm_min, ampm, bat_percent, g_bat_charging ? "+" : "");

    snprintf(g_status_steps_str, sizeof(g_status_steps_str), "%lu steps",
             (unsigned long)g_step_total_today);
}

lv_obj_t *create_bottom_bar(lv_obj_t *parent, lv_obj_t **left_out, lv_obj_t **right_out) {
    lv_obj_t *bottom_bar = lv_obj_create(parent);
    lv_obj_set_size(bottom_bar, DISP_HOR_RES, 20);
    lv_obj_align(bottom_bar, LV_ALIGN_BOTTOM_MID, 0, 15);
    lv_obj_set_style_bg_color(bottom_bar, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_border_width(bottom_bar, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar, LV_SCROLLBAR_MODE_OFF);

#if SHOW_PICS_IN_MENU
    lv_obj_set_style_bg_opa(bottom_bar, LV_OPA_80, 0);
#else
    if (g_rom_selector_has_bg) {
        lv_obj_set_style_bg_opa(bottom_bar, LV_OPA_TRANSP, 0);
    }
#endif

    // Top border line
    lv_obj_set_style_border_width(bottom_bar, 1, 0);
    lv_obj_set_style_border_side(bottom_bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(bottom_bar,
        g_rom_selector_has_bg ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_hex(0x000000), 0);

    lv_color_t bot_text = g_rom_selector_has_bg ? lv_color_hex(ROM_SELECTOR_FG_HEX) : lv_color_hex(0x202020);

    // Left label
    lv_obj_t *left = lv_label_create(bottom_bar);
    lv_label_set_text(left, "A: Load");
    lv_obj_set_style_text_font(left, UI_FONT_10, 0);
    lv_obj_set_style_text_color(left, bot_text, 0);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, 5, 0);

    // Right label
    lv_obj_t *right = lv_label_create(bottom_bar);
    lv_label_set_text(right, "Start: Resume");
    lv_obj_set_style_text_font(right, UI_FONT_10, 0);
    lv_obj_set_style_text_color(right, bot_text, 0);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, -5, 0);

    if (left_out)  *left_out  = left;
    if (right_out) *right_out = right;
    return bottom_bar;
}

void update_bottom_bar(lv_obj_t *left, lv_obj_t *right, bool show_settings) {
    if (show_settings) {
        lv_label_set_text(left, "Select: Exit");
        lv_label_set_text(right,  "Start: Save");
    } else {
        lv_label_set_text(left,  "A: Load");
        // Only offer START when it has a game to resume. The pointer is empty
        // on a fresh card, and after the resumed game was archived or found
        // missing (rom_resume_forget).
        lv_label_set_text(right, last_filename_raw[0] ? "Start: Resume" : "");
    }
}

// ============================================================
// Page indicator — dots set into the bottom separator
// ------------------------------------------------------------
// The bottom bar's top border is the rule that closes off the list. When the
// list spans more than one page, a gap is cut out of the middle of that rule
// and one dot per page is set into it, sitting ON the line — the current page
// filled, the others hollow. The gap is only as wide as the dots need, so a
// 2-page list gets a small break and a 10-page list a wide one. Nothing is
// drawn above or below the dots; the rule just stops and picks up again.
//
// The rule has to be rebuilt from a pair of 1px rectangles because a style
// border is drawn along a whole side — there is no way to punch a hole in it.
// The bar's own top border is switched off for as long as the dots are
// showing, and handed back when they aren't (single page, or the settings
// view).
//
// Past UI_PAGE_DOTS_MAX the gap stops growing and the dots start scrolling
// instead: the strip becomes a window onto the full page list that slides to
// keep the current page centered, with whichever end dot can still scroll drawn
// faded so it reads as "more beyond here".
// ============================================================
#define UI_PAGE_DOTS_MAX    12   // widest strip; beyond this the window slides
#define UI_PAGE_DOT_SIZE     5   // bitmap is square, this is both w and h
#define UI_PAGE_DOT_PITCH    7   // dot-to-dot spacing (2px of air between dots)
// Air between the rule's cut end and a dot. The cut ends are rounded, so the
// corner arc already peels the line away from the dots on its own — this is 0
// where a square-ended rule wanted 3. Negative tucks the dots in over the
// hooks; the arc is well clear of them vertically until about -4.
#define UI_PAGE_NOTCH_PAD    0
#define UI_PAGE_END_CAPS     0   // 1 = tick the rule's cut ends up/down
#define UI_PAGE_CAP_HALF     2   // half-height of an end tick, above and below
#define UI_PAGE_DOT_OFF_OPA  LV_OPA_70   // an unvisited page
#define UI_PAGE_DOT_EDGE_OPA LV_OPA_30   // "the strip keeps going this way"

// The dots straddle the rule, so the odd size is deliberate: the middle row of
// a 5px bitmap lands exactly on the 1px line.
#define UI_PAGE_DOT_TOP     (-(UI_PAGE_DOT_SIZE / 2))

// 5x5 alpha bitmaps (ALPHA_4BIT: one nibble per pixel, leftmost pixel in the
// high nibble, rows padded to whole bytes — hence the trailing zero nibble).
// Alpha-only so the dots take the separator's color from the img_recolor
// style — the launcher flips that color between black and white depending on
// whether a backdrop is loaded.
static const uint8_t ui_page_dot_on_map[] = {   // solid round dot
    0x0C, 0xFC, 0x00,
    0xCF, 0xFF, 0xC0,
    0xFF, 0xFF, 0xF0,
    0xCF, 0xFF, 0xC0,
    0x0C, 0xFC, 0x00,
};
static const uint8_t ui_page_dot_off_map[] = {  // same circle, hollowed out
    0x0B, 0xDB, 0x00,
    0xB8, 0x08, 0xB0,
    0xD0, 0x00, 0xD0,
    0xB8, 0x08, 0xB0,
    0x0B, 0xDB, 0x00,
};
static const lv_img_dsc_t ui_page_dot_on = {
    .header.cf = LV_IMG_CF_ALPHA_4BIT, .header.always_zero = 0,
    .header.w = UI_PAGE_DOT_SIZE, .header.h = UI_PAGE_DOT_SIZE,
    .data_size = sizeof(ui_page_dot_on_map), .data = ui_page_dot_on_map,
};
static const lv_img_dsc_t ui_page_dot_off = {
    .header.cf = LV_IMG_CF_ALPHA_4BIT, .header.always_zero = 0,
    .header.w = UI_PAGE_DOT_SIZE, .header.h = UI_PAGE_DOT_SIZE,
    .data_size = sizeof(ui_page_dot_off_map), .data = ui_page_dot_off_map,
};

typedef struct {
    lv_obj_t  *bar;
    lv_obj_t  *run_l, *run_r;             // the straight parts of the rule
    lv_obj_t  *cap_l, *cap_r;             // optional ticks on the cut ends
    uint16_t   n_dot;                     // dots created = visible window size
    uint16_t   pages;
    lv_coord_t ox, oy;                    // bar's outer top-left, in align coords
    lv_obj_t  *dot[];                     // n_dot entries, sized at alloc time
} ui_page_dots_t;

#if UI_PAGE_END_CAPS
// One hairline. Style-stripped so nothing but the fill draws — the end ticks
// want hard square ends, so they stay plain rectangles.
static lv_obj_t *ui_page_rule(lv_obj_t *parent, lv_color_t c,
                              lv_coord_t w, lv_coord_t h) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, c, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    return o;
}
#endif

// Half of the rule, drawn the way the TOP bar draws its line: a top border on
// a rounded box, so the ends taper into the corner arc by themselves instead of
// being told how far to hold off the screen edge.
//
// Two consequences of borrowing the top bar's trick:
//   - The radius is clamped to half the SHORT side, so a 1px-tall box rounds to
//     nothing. The box has to be 2*r tall, with a transparent fill, and only its
//     top border shows.
//   - Radius is per-object, not per-corner, so the gap-facing end curves down
//     too — small hooks flanking the dots.
static lv_obj_t *ui_page_run(lv_obj_t *parent, lv_color_t c, lv_coord_t r) {
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_side(o, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(o, c, 0);
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_set_size(o, 1, 2 * r);   // width comes from update(); height feeds the arc
    return o;
}

// Place a piece by its top-left corner in the bar's OUTER pixel space (0,0 =
// the corner the border sits on). Alignment is normally measured from the
// content area, so the bar's border + padding is undone first.
static void ui_page_place(ui_page_dots_t *pd, lv_obj_t *o,
                          lv_coord_t x, lv_coord_t y) {
    lv_obj_align(o, LV_ALIGN_TOP_LEFT, pd->ox + x, pd->oy + y);
}

static void ui_page_dots_update(ui_page_dots_t *pd, uint16_t page, bool visible);

// `pages` is fixed for the life of the picker (the ROM list can't change under
// it), so the strip is sized to exactly the dots the window needs and built
// once, up front. Returns NULL when there is nothing to indicate — every entry
// point below tolerates that, so the picker just runs without the indicator.
static ui_page_dots_t *ui_page_dots_create(lv_obj_t *bar, uint16_t pages) {
    if (!bar || pages < 2) return NULL;   // one page: nothing to indicate

    uint16_t n = (pages < UI_PAGE_DOTS_MAX) ? pages : UI_PAGE_DOTS_MAX;
    ui_page_dots_t *pd = calloc(1, sizeof(*pd) + n * sizeof(lv_obj_t *));
    if (!pd) return NULL;   // purely cosmetic; not worth failing the picker over
    pd->bar   = bar;
    pd->pages = pages;
    pd->n_dot = n;

    lv_coord_t bw = lv_obj_get_style_border_width(bar, LV_PART_MAIN);
    pd->ox = -(lv_obj_get_style_pad_left(bar, LV_PART_MAIN) + bw);
    pd->oy = -(lv_obj_get_style_pad_top(bar, LV_PART_MAIN)  + bw);
    // The rule sits out in the bar's padding, which would otherwise read as
    // scrollable content and let the bar drift.
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    // A dot centered on the rule hangs its top half above the bar's edge, so
    // the bar has to stop clipping its children. Everything else it holds (the
    // two hint labels) sits well inside, so nothing else changes.
    lv_obj_add_flag(bar, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    lv_color_t c = lv_obj_get_style_border_color(bar, LV_PART_MAIN);

    lv_coord_t r = lv_obj_get_style_radius(bar, LV_PART_MAIN);
    pd->run_l = ui_page_run(bar, c, r);       // real widths come from update()
    pd->run_r = ui_page_run(bar, c, r);
#if UI_PAGE_END_CAPS
    pd->cap_l = ui_page_rule(bar, c, 1, 2 * UI_PAGE_CAP_HALF + 1);
    pd->cap_r = ui_page_rule(bar, c, 1, 2 * UI_PAGE_CAP_HALF + 1);
#endif

    for (uint16_t i = 0; i < pd->n_dot; i++) {
        lv_obj_t *d = lv_img_create(bar);
        lv_img_set_src(d, &ui_page_dot_off);
        // An alpha-only image is painted in the recolor color, and recolor is
        // only picked up when its opacity is non-zero.
        lv_obj_set_style_img_recolor(d, c, 0);
        lv_obj_set_style_img_recolor_opa(d, LV_OPA_COVER, 0);
        pd->dot[i] = d;
    }
    return pd;
}

// Drops the bookkeeping. The objects themselves belong to the bar and go when
// the screen does, so they are deliberately left alone — by the time this is
// called the picker is on its way out and the bar may already be gone.
static void ui_page_dots_free(ui_page_dots_t **ppd) {
    if (!ppd || !*ppd) return;
    free(*ppd);
    *ppd = NULL;
}

// `page` is 0-based. `visible` false parks the whole indicator and restores the
// bar's plain border (used by the settings view, which isn't paged).
static void ui_page_dots_update(ui_page_dots_t *pd, uint16_t page, bool visible) {
    if (!pd || !pd->bar || pd->n_dot == 0) return;

    lv_obj_t *const parts[] = { pd->run_l, pd->run_r, pd->cap_l, pd->cap_r };
    if (!visible) {
        for (uint8_t i = 0; i < 4; i++)
            if (parts[i]) lv_obj_add_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
        for (uint16_t i = 0; i < pd->n_dot; i++) lv_obj_add_flag(pd->dot[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_border_side(pd->bar, LV_BORDER_SIDE_TOP, 0);
        return;
    }
    for (uint8_t i = 0; i < 4; i++)
        if (parts[i]) lv_obj_clear_flag(parts[i], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_border_side(pd->bar, LV_BORDER_SIDE_NONE, 0);   // we draw it now

    // The break in the rule: wide enough for the dots plus a little air at each
    // cut end, centered on the bar.
    const lv_coord_t span = UI_PAGE_DOT_SIZE + (pd->n_dot - 1) * UI_PAGE_DOT_PITCH;
    const lv_coord_t gap  = span + 2 * UI_PAGE_NOTCH_PAD;
    const lv_coord_t xl   = (DISP_HOR_RES - gap) / 2;   // first column of the gap
    const lv_coord_t xr   = xl + gap;                   // rule picks up again here

    // Each run spans its full half of the bar; the corner radius takes care of
    // holding the visible line off the screen edge.
    lv_obj_set_width(pd->run_l, xl);
    ui_page_place(pd, pd->run_l, 0, 0);
    lv_obj_set_width(pd->run_r, DISP_HOR_RES - xr);
    ui_page_place(pd, pd->run_r, xr, 0);
    if (pd->cap_l) ui_page_place(pd, pd->cap_l, xl,     -UI_PAGE_CAP_HALF);
    if (pd->cap_r) ui_page_place(pd, pd->cap_r, xr - 1, -UI_PAGE_CAP_HALF);

    // More pages than dots: slide the window so the current page stays centered
    // until the strip runs into one of its ends.
    uint16_t start = 0;
    if (pd->pages > pd->n_dot) {
        int32_t s = (int32_t)page - pd->n_dot / 2;
        if (s < 0) s = 0;
        if (s > (int32_t)(pd->pages - pd->n_dot)) s = pd->pages - pd->n_dot;
        start = (uint16_t)s;
    }

    for (uint16_t i = 0; i < pd->n_dot; i++) {
        lv_obj_t *d = pd->dot[i];
        bool cur = ((uint16_t)(start + i) == page);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(d, cur ? &ui_page_dot_on : &ui_page_dot_off);

        lv_opa_t opa = cur ? LV_OPA_COVER : UI_PAGE_DOT_OFF_OPA;
        if (!cur && ((i == 0 && start > 0) ||
                     (i == pd->n_dot - 1 && (uint32_t)(start + pd->n_dot) < pd->pages))) {
            opa = UI_PAGE_DOT_EDGE_OPA;
        }
        lv_obj_set_style_img_opa(d, opa, 0);

        ui_page_place(pd, d, xl + UI_PAGE_NOTCH_PAD + i * UI_PAGE_DOT_PITCH,
                      UI_PAGE_DOT_TOP);
    }
}

// -------------------------
// Small helpers
// -------------------------
static lv_img_dsc_t *g_bg_dsc   = NULL;
static void         *g_bg_pix   = NULL;  // malloc'd pixel buffer (RGB565)
static lv_obj_t     *g_bg_img   = NULL;
static lv_obj_t     *g_bg_fade  = NULL;

static void lvgl_bg_free_current(void) {
    if (g_bg_img) {
        // Detach source so LVGL isn't referencing freed memory
        lv_img_set_src(g_bg_img, NULL);
    }
    if (g_bg_dsc) { free(g_bg_dsc); g_bg_dsc = NULL; }
    if (g_bg_pix) { free(g_bg_pix); g_bg_pix = NULL; }
}

static bool read_exact(FIL *f, void *dst, UINT len) {
    UINT br = 0;
    return (f_read(f, dst, len, &br) == FR_OK) && (br == len);
}

static uint32_t be32_u(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t v = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
#if defined(LV_COLOR_16_SWAP) && LV_COLOR_16_SWAP
    v = (uint16_t)((v << 8) | (v >> 8));
#endif
    return v;
}

// Decodes ONLY the PNGs you generate:
// - IHDR: bit_depth=8, color_type=2 (RGB), interlace=0, filter per-row = 0
// - IDAT: zlib header + DEFLATE stored blocks (no compression), then Adler32
// NOTE: truecolor-only, and deliberately left that way. The screenshot writer now
// emits indexed (color type 3) PNGs, which this rejects -- its only caller is the
// random-screenshot LVGL background, a path being retired in favour of the ROM
// background / homescreen picture. Anything that must read a modern screenshot
// should use png_load_rgb565_inflate() below, which handles color types 2/3/6.
static bool png_load_rgb565_from_fatfs(const char *path,
                                      uint16_t **out_pixels,
                                      int *out_w, int *out_h)
{
    if (!out_pixels || !out_w || !out_h) return false;
    *out_pixels = NULL;
    *out_w = *out_h = 0;

    // FatFs FIL is ~500+ bytes — push it to the heap to keep the stack lean.
    FIL *fp = (FIL *)malloc(sizeof(FIL));
    if (!fp) return false;
    FRESULT fr = f_open(fp, path, FA_READ);
    if (fr != FR_OK) {
        printf("E png open %s: %s (%d)\n", path, FRESULT_str(fr), fr);
        free(fp);
        return false;
    }

    // PNG signature
    uint8_t sig[8];
    if (!read_exact(fp, sig, 8)) { f_close(fp); free(fp); return false; }
    static const uint8_t png_sig[8] = {137,80,78,71,13,10,26,10};
    if (memcmp(sig, png_sig, 8) != 0) { f_close(fp); free(fp); return false; }

    // PASS 1: read IHDR and sum IDAT sizes
    uint32_t w=0, h=0;
    uint8_t  bit_depth=0, color_type=0, comp=0, filt=0, interlace=0;
    uint32_t idat_total = 0;
    bool got_ihdr = false;

    for (;;) {
        uint8_t len_be[4], type[4];
        if (!read_exact(fp, len_be, 4)) break;
        if (!read_exact(fp, type, 4)) break;

        uint32_t len = be32_u(len_be);

        if (memcmp(type, "IHDR", 4) == 0) {
            uint8_t ihdr[13];
            if (len != 13 || !read_exact(fp, ihdr, 13)) { f_close(fp); free(fp); return false; }
            w = be32_u(&ihdr[0]);
            h = be32_u(&ihdr[4]);
            bit_depth = ihdr[8];
            color_type = ihdr[9];
            comp = ihdr[10];
            filt = ihdr[11];
            interlace = ihdr[12];
            got_ihdr = true;

            // skip CRC
            uint8_t crc[4];
            if (!read_exact(fp, crc, 4)) { f_close(fp); free(fp); return false; }
        } else if (memcmp(type, "IDAT", 4) == 0) {
            idat_total += len;
            // skip data + CRC
            if (f_lseek(fp, f_tell(fp) + len + 4) != FR_OK) { f_close(fp); free(fp); return false; }
        } else if (memcmp(type, "IEND", 4) == 0) {
            // skip CRC (len should be 0)
            if (f_lseek(fp, f_tell(fp) + len + 4) != FR_OK) { f_close(fp); free(fp); return false; }
            break;
        } else {
            // skip chunk + CRC
            if (f_lseek(fp, f_tell(fp) + len + 4) != FR_OK) { f_close(fp); free(fp); return false; }
        }
    }

    if (!got_ihdr) { f_close(fp); free(fp); return false; }

    // Validate it matches YOUR writer
    if (bit_depth != 8 || color_type != 2 || comp != 0 || filt != 0 || interlace != 0) {
        printf("E png format unsupported: bd=%u ct=%u c=%u f=%u i=%u\n",
               bit_depth, color_type, comp, filt, interlace);
        f_close(fp); free(fp);
        return false;
    }

    // PASS 2: re-scan and collect IDAT bytes into one buffer
    fr = f_lseek(fp, 8);
    if (fr != FR_OK) { f_close(fp); free(fp); return false; }

    uint8_t *idat = (uint8_t*)malloc(idat_total);
    if (!idat) { f_close(fp); free(fp); return false; }
    uint32_t idat_off = 0;

    for (;;) {
        uint8_t len_be[4], type[4];
        if (!read_exact(fp, len_be, 4)) break;
        if (!read_exact(fp, type, 4)) break;

        uint32_t len = be32_u(len_be);

        if (memcmp(type, "IDAT", 4) == 0) {
            if (idat_off + len > idat_total) { free(idat); f_close(fp); free(fp); return false; }
            if (!read_exact(fp, &idat[idat_off], len)) { free(idat); f_close(fp); free(fp); return false; }
            idat_off += len;

            // skip CRC
            uint8_t crc[4];
            if (!read_exact(fp, crc, 4)) { free(idat); f_close(fp); free(fp); return false; }
        } else {
            // skip chunk data + CRC
            if (f_lseek(fp, f_tell(fp) + len + 4) != FR_OK) { free(idat); f_close(fp); free(fp); return false; }
            if (memcmp(type, "IEND", 4) == 0) break;
        }
    }

    f_close(fp);
    free(fp);

    if (idat_off != idat_total) {
        free(idat);
        return false;
    }

    // Decode zlib(stored) -> raw scanlines
    // raw per row: [filter=0][RGB...]
    const uint32_t row_bytes = 1 + 3 * w;
    const uint32_t raw_need  = row_bytes * h;

    if (idat_total < 2 + 4) { free(idat); return false; }
    uint32_t p = 0;

    // zlib header
    uint8_t cmf = idat[p++], flg = idat[p++];
    (void)cmf; (void)flg;

    uint8_t *raw = (uint8_t*)malloc(raw_need);
    if (!raw) { free(idat); return false; }
    uint32_t raw_off = 0;

    // stored blocks
    for (;;) {
        if (p + 5 > idat_total) { free(raw); free(idat); return false; }

        uint8_t bh = idat[p++];              // your writer uses full byte, bit0 = BFINAL
        uint8_t bfinal = (uint8_t)(bh & 1);
        uint8_t btype_bits = (uint8_t)(bh & 0x06);
        if (btype_bits != 0) { free(raw); free(idat); return false; } // must be stored (00)

        uint16_t LEN  = (uint16_t)(idat[p] | (idat[p+1] << 8)); p += 2;
        uint16_t NLEN = (uint16_t)(idat[p] | (idat[p+1] << 8)); p += 2;
        if ((uint16_t)~LEN != NLEN) { free(raw); free(idat); return false; }

        if (p + LEN > idat_total) { free(raw); free(idat); return false; }
        if (raw_off + LEN > raw_need) { free(raw); free(idat); return false; }

        memcpy(&raw[raw_off], &idat[p], LEN);
        raw_off += LEN;
        p += LEN;

        if (bfinal) break;
    }

    // There is an Adler32 at end of zlib stream (4 bytes). We can ignore/skip validation.
    // Ensure we got exactly the raw bytes we need.
    if (raw_off != raw_need) { free(raw); free(idat); return false; }

    // Convert raw scanlines -> RGB565 pixels
    uint32_t pixel_count = w * h;
    uint16_t *pix = (uint16_t*)malloc(pixel_count * sizeof(uint16_t));
    if (!pix) { free(raw); free(idat); return false; }

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = &raw[y * row_bytes];
        if (row[0] != 0) { // only filter 0 supported
            free(pix); free(raw); free(idat);
            return false;
        }
        const uint8_t *rgb = &row[1];
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = rgb[3*x + 0];
            uint8_t g = rgb[3*x + 1];
            uint8_t b = rgb[3*x + 2];
            pix[y*w + x] = pack_rgb565(r, g, b);
        }
    }

    free(raw);
    free(idat);

    *out_pixels = pix;
    *out_w = (int)w;
    *out_h = (int)h;
    return true;
}

// ============================================================================
// Streaming PNG -> RGB565 decoder (real DEFLATE inflate).
//
// Handles standard compressed PNGs as exported by normal image tools:
//   - bit_depth = 8, color_type = 2 (RGB) or 6 (RGBA, alpha ignored)
//   - interlace = 0, all PNG filter types (0..4)
//   - zlib/DEFLATE: stored, fixed-Huffman and dynamic-Huffman blocks
//
// Memory-frugal: the compressed IDAT bytes are streamed straight from the
// FatFs file (never buffered whole), inflate uses a 32 KB sliding window,
// and pixels are unfiltered + converted row-by-row directly into the output
// RGB565 buffer. Peak RAM ~= out (w*h*2) + 32 KB window + ~2 small rows.
// Used for the launcher background + icons; the old uncompressed-only
// png_load_rgb565_from_fatfs above is kept for screenshots.
// ============================================================================

#define PNG_WND_SIZE 32768u

// IDAT read granularity. This used to be 512, which was the worst possible
// choice: the IDAT payload never starts on a sector boundary (8-byte signature
// + IHDR + PLTE + chunk headers precede it, and every IDAT boundary eats a
// 4-byte CRC), so a 512-byte read always straddled two sectors and FatFs could
// never take its multi-sector fast path -- the whole picture came off the card
// as single-block CMD17s, one per 512 bytes. Same trap the screenshot writer
// hit from the other direction (see png_wsink_t above). At 4 KB the middle
// seven sectors of each read go out as one multi-block burst even though the
// start stays misaligned.
#define PNG_SRC_BUF_SIZE 4096u

typedef struct {
    FIL     *f;                 // file source (use_mem == false)
    const uint8_t *mem;         // memory source (use_mem == true)
    size_t   mem_len, mem_pos;
    bool     use_mem;
    uint32_t chunk_remaining;   // bytes left in current IDAT chunk
    bool     ended;             // hit IEND / EOF / error
    uint8_t  buf[PNG_SRC_BUF_SIZE];
    uint32_t buf_pos, buf_len;
} png_src_t;

// Advance to the next IDAT payload bytes, skipping ancillary chunks.
static int png_src_fill(png_src_t *s) {
    if (s->ended) return -1;

    if (s->use_mem) {
        while (s->chunk_remaining == 0) {
            if (s->mem_pos + 8 > s->mem_len) { s->ended = true; return -1; }
            uint32_t len = be32_u(s->mem + s->mem_pos);
            const uint8_t *tp = s->mem + s->mem_pos + 4;
            s->mem_pos += 8;
            if (memcmp(tp, "IDAT", 4) == 0) {
                if (len == 0) { s->mem_pos += 4; continue; }   // skip CRC of empty IDAT
                s->chunk_remaining = len;
            } else if (memcmp(tp, "IEND", 4) == 0) {
                s->ended = true; return -1;
            } else {
                s->mem_pos += (size_t)len + 4;                 // skip data + CRC
            }
        }
        uint32_t want = s->chunk_remaining < sizeof(s->buf) ? s->chunk_remaining : (uint32_t)sizeof(s->buf);
        if (s->mem_pos + want > s->mem_len) want = (uint32_t)(s->mem_len - s->mem_pos);
        if (want == 0) { s->ended = true; return -1; }
        memcpy(s->buf, s->mem + s->mem_pos, want);
        s->mem_pos += want;
        s->buf_pos = 0; s->buf_len = want; s->chunk_remaining -= want;
        if (s->chunk_remaining == 0) s->mem_pos += 4;          // skip IDAT CRC
        return 0;
    }

    while (s->chunk_remaining == 0) {
        uint8_t lb[4], tp[4];
        if (!read_exact(s->f, lb, 4) || !read_exact(s->f, tp, 4)) { s->ended = true; return -1; }
        uint32_t len = be32_u(lb);
        if (memcmp(tp, "IDAT", 4) == 0) {
            if (len == 0) { uint8_t crc[4]; if (!read_exact(s->f, crc, 4)) { s->ended = true; return -1; } continue; }
            s->chunk_remaining = len;
        } else if (memcmp(tp, "IEND", 4) == 0) {
            s->ended = true; return -1;
        } else {
            if (f_lseek(s->f, f_tell(s->f) + len + 4) != FR_OK) { s->ended = true; return -1; }
        }
    }
    UINT want = s->chunk_remaining < sizeof(s->buf) ? s->chunk_remaining : (UINT)sizeof(s->buf);
    UINT br = 0;
    if (f_read(s->f, s->buf, want, &br) != FR_OK || br == 0) { s->ended = true; return -1; }
    s->buf_pos = 0; s->buf_len = br; s->chunk_remaining -= br;
    if (s->chunk_remaining == 0) { uint8_t crc[4]; read_exact(s->f, crc, 4); } // skip IDAT CRC
    return 0;
}

static inline int png_src_byte(png_src_t *s) {
    if (s->buf_pos >= s->buf_len) { if (png_src_fill(s) < 0) return -1; }
    return s->buf[s->buf_pos++];
}

typedef struct { png_src_t *s; uint32_t bitbuf; int bitcnt; } png_br_t;

static int png_br_get(png_br_t *b, int n) {
    while (b->bitcnt < n) {
        int c = png_src_byte(b->s);
        if (c < 0) return -1;
        b->bitbuf |= (uint32_t)c << b->bitcnt;
        b->bitcnt += 8;
    }
    int v = (int)(b->bitbuf & ((1u << n) - 1));
    b->bitbuf >>= n;
    b->bitcnt -= n;
    return v;
}

typedef struct { uint16_t count[16]; uint16_t symbol[288]; } png_huff_t;

static int png_huff_build(png_huff_t *h, const uint8_t *lengths, int n) {
    for (int i = 0; i < 16; i++) h->count[i] = 0;
    for (int i = 0; i < n; i++) h->count[lengths[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) { left <<= 1; left -= h->count[len]; if (left < 0) return -1; }
    uint16_t offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + h->count[len];
    for (int sym = 0; sym < n; sym++) if (lengths[sym]) h->symbol[offs[lengths[sym]]++] = (uint16_t)sym;
    return 0;
}

static int png_huff_decode(png_br_t *b, const png_huff_t *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        int bit = png_br_get(b, 1);
        if (bit < 0) return -1;
        code |= bit;
        int cnt = h->count[len];
        if (code - first < cnt) return h->symbol[index + (code - first)];
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

// Per-decode state for the row sink.
typedef struct {
    uint16_t *out;          // w*h RGB565
    uint32_t  w, h;
    int       bpp;          // bytes per pixel = channels * bps (filter distance)
    int       bps;          // bytes per sample: 1 (8-bit) or 2 (16-bit, MSB used)
    uint32_t  stride;       // w*bpp
    uint8_t  *line;         // 1 + stride (filter byte + row)
    uint8_t  *prev;         // stride (previous unfiltered row)
    uint32_t  lfill;        // bytes collected into line
    uint32_t  cur_y;
    uint8_t  *wnd;          // 32 KB sliding window
    uint32_t  wpos;
    bool      done;         // all h rows produced
    bool      error;
    const uint16_t *pal;    // color type 3: PLTE pre-packed to RGB565 (else NULL)
    int       pal_n;        // number of palette entries
} png_sink_t;

static inline uint8_t png_paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    return (pb <= pc) ? (uint8_t)b : (uint8_t)c;
}

static void png_sink_row(png_sink_t *k) {
    uint8_t  ft   = k->line[0];
    uint8_t *d    = k->line + 1;
    uint8_t *prev = k->prev;
    int bpp = k->bpp;
    uint32_t st = k->stride;
    for (uint32_t i = 0; i < st; i++) {
        int a = (i >= (uint32_t)bpp) ? d[i - bpp] : 0;
        int b = prev[i];
        int c = (i >= (uint32_t)bpp) ? prev[i - bpp] : 0;
        switch (ft) {
            case 0: break;
            case 1: d[i] = (uint8_t)(d[i] + a); break;
            case 2: d[i] = (uint8_t)(d[i] + b); break;
            case 3: d[i] = (uint8_t)(d[i] + ((a + b) >> 1)); break;
            case 4: d[i] = (uint8_t)(d[i] + png_paeth(a, b, c)); break;
            default: k->error = true; return;
        }
    }
    uint16_t *orow = k->out + (size_t)k->cur_y * k->w;
    if (k->pal) {
        // Color type 3: one byte per pixel, already packed to RGB565 at load.
        for (uint32_t x = 0; x < k->w; x++) {
            uint8_t idx = d[x];
            orow[x] = (idx < k->pal_n) ? k->pal[idx] : 0;   // out-of-range index -> black
        }
    } else {
        // For 16-bit samples (bps==2) the channels are big-endian; we use the MSB
        // at offset c*bps. For 8-bit (bps==1) this is just d[x*bpp + c].
        int bps = k->bps;
        for (uint32_t x = 0; x < k->w; x++)
            orow[x] = pack_rgb565(d[x * bpp + 0 * bps], d[x * bpp + 1 * bps], d[x * bpp + 2 * bps]);
    }
    memcpy(prev, d, st);
    k->cur_y++;
    k->lfill = 0;
    // The decode is one long inflate with no other progress point, and the
    // callers (launcher homescreen bg.png on every boot, Photo Viewer on every
    // page) run under the 2 s dog. Nothing bounds a user-supplied picture's
    // size, so pet per scanline -- otherwise a big PNG dropped on the card is
    // an unrecoverable boot loop (the homescreen decodes before any UI exists
    // to change it).
    watchdog_update();
    if (k->cur_y >= k->h) k->done = true;
}

static inline void png_sink_byte(png_sink_t *k, uint8_t v) {
    k->wnd[k->wpos & (PNG_WND_SIZE - 1)] = v;
    k->wpos++;
    if (k->done) return;
    k->line[k->lfill++] = v;
    if (k->lfill == 1 + k->stride) png_sink_row(k);
}

// DEFLATE length/distance base + extra-bit tables.
static const uint16_t PNG_LBASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const uint8_t  PNG_LEXT[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t PNG_DBASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t  PNG_DEXT[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static bool png_inflate_block(png_br_t *b, png_sink_t *k,
                              const png_huff_t *lit, const png_huff_t *dist) {
    for (;;) {
        int sym = png_huff_decode(b, lit);
        if (sym < 0) return false;
        if (sym < 256) {
            png_sink_byte(k, (uint8_t)sym);
            if (k->error) return false;
            if (k->done) return true;
        } else if (sym == 256) {
            return true;                       // end of block
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            int eb = png_br_get(b, PNG_LEXT[sym]); if (eb < 0) return false;
            int length = PNG_LBASE[sym] + eb;
            int dsym = png_huff_decode(b, dist);
            if (dsym < 0 || dsym >= 30) return false;
            int db = png_br_get(b, PNG_DEXT[dsym]); if (db < 0) return false;
            uint32_t d = PNG_DBASE[dsym] + db;
            if (d > k->wpos) return false;
            while (length-- > 0) {
                uint8_t v = k->wnd[(k->wpos - d) & (PNG_WND_SIZE - 1)];
                png_sink_byte(k, v);
                if (k->error) return false;
                if (k->done) return true;
            }
        }
    }
}

// Heap scratch for the inflate state machine. Holds the two Huffman tables
// (~576 bytes each) plus the code-length buffer. We reuse `lit` as the
// temporary code-length Huffman during dynamic-block setup (it gets rebuilt
// before use) and reuse `lens` for fixed-block ll/dl, so this is the only
// large allocation the decoder needs.
typedef struct {
    png_huff_t lit;
    png_huff_t dist;
    uint8_t    lens[288 + 30];
} png_inflate_scratch_t;

static bool png_inflate(png_br_t *b, png_sink_t *k) {
    // zlib header (CMF/FLG) — 2 bytes, ignore (no preset dict for PNG).
    if (png_br_get(b, 8) < 0 || png_br_get(b, 8) < 0) return false;

    png_inflate_scratch_t *sc = (png_inflate_scratch_t *)malloc(sizeof(*sc));
    if (!sc) return false;
    bool ok = false;

    for (;;) {
        int bfinal = png_br_get(b, 1);
        int btype  = png_br_get(b, 2);
        if (bfinal < 0 || btype < 0) goto out;

        if (btype == 0) {                                  // stored
            b->bitbuf = 0; b->bitcnt = 0;                  // align to byte
            int l0 = png_src_byte(b->s), l1 = png_src_byte(b->s);
            int n0 = png_src_byte(b->s), n1 = png_src_byte(b->s);
            if (l0 < 0 || l1 < 0 || n0 < 0 || n1 < 0) goto out;
            uint16_t len = (uint16_t)(l0 | (l1 << 8));
            uint16_t nlen = (uint16_t)(n0 | (n1 << 8));
            if ((uint16_t)~len != nlen) goto out;
            for (uint16_t i = 0; i < len; i++) {
                int c = png_src_byte(b->s);
                if (c < 0) goto out;
                png_sink_byte(k, (uint8_t)c);
                if (k->error) goto out;
                if (k->done) { ok = true; goto out; }
            }
        } else if (btype == 1) {                           // fixed Huffman
            uint8_t *ll = sc->lens;          // 288 entries
            uint8_t *dl = sc->lens + 288;    // 30 entries (fits in lens[318])
            for (int i = 0;   i < 144; i++) ll[i] = 8;
            for (int i = 144; i < 256; i++) ll[i] = 9;
            for (int i = 256; i < 280; i++) ll[i] = 7;
            for (int i = 280; i < 288; i++) ll[i] = 8;
            for (int i = 0;   i < 30;  i++) dl[i] = 5;
            if (png_huff_build(&sc->lit,  ll, 288) < 0) goto out;
            if (png_huff_build(&sc->dist, dl, 30)  < 0) goto out;
            if (!png_inflate_block(b, k, &sc->lit, &sc->dist)) { ok = k->done; goto out; }
        } else if (btype == 2) {                           // dynamic Huffman
            int hlit  = png_br_get(b, 5); if (hlit  < 0) goto out; hlit  += 257;
            int hdist = png_br_get(b, 5); if (hdist < 0) goto out; hdist += 1;
            int hclen = png_br_get(b, 4); if (hclen < 0) goto out; hclen += 4;
            static const uint8_t ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            uint8_t cl[19] = {0};
            for (int i = 0; i < hclen; i++) { int v = png_br_get(b, 3); if (v < 0) goto out; cl[ord[i]] = (uint8_t)v; }
            // Build the code-length Huffman into sc->lit; it's overwritten
            // with the real literal/length table once `lens` is decoded.
            if (png_huff_build(&sc->lit, cl, 19) < 0) goto out;
            memset(sc->lens, 0, sizeof(sc->lens));
            int n = 0, total = hlit + hdist;
            while (n < total) {
                int sym = png_huff_decode(b, &sc->lit);
                if (sym < 0) goto out;
                if (sym < 16) { sc->lens[n++] = (uint8_t)sym; }
                else if (sym == 16) { if (n == 0) goto out; int r = png_br_get(b, 2); if (r < 0) goto out; r += 3; while (r-- && n < total) { sc->lens[n] = sc->lens[n-1]; n++; } }
                else if (sym == 17) { int r = png_br_get(b, 3); if (r < 0) goto out; r += 3;  while (r-- && n < total) sc->lens[n++] = 0; }
                else                { int r = png_br_get(b, 7); if (r < 0) goto out; r += 11; while (r-- && n < total) sc->lens[n++] = 0; }
            }
            if (png_huff_build(&sc->lit,  sc->lens,        hlit)  < 0) goto out;
            if (png_huff_build(&sc->dist, sc->lens + hlit, hdist) < 0) goto out;
            if (!png_inflate_block(b, k, &sc->lit, &sc->dist)) { ok = k->done; goto out; }
        } else {
            goto out;                                      // btype 3 invalid
        }

        if (k->done) { ok = true; goto out; }
        if (bfinal)  { ok = k->done; goto out; }
    }
out:
    free(sc);
    return ok;
}

// PNG_MAX_PAL entries of RGB565; the spec caps a bit-depth-8 palette at 256.
#define PNG_MAX_PAL 256

// Walk chunks from just-past-IHDR to the PLTE and unpack it to RGB565. The spec
// requires PLTE before the first IDAT, so hitting IDAT/IEND first is a malformed
// file. Leaves the source positioned after the palette, where the IDAT walker
// takes over. Returns the entry count, or -1.
static int png_read_plte_file(FIL *fp, uint16_t *pal) {
    for (;;) {
        uint8_t lb[4], tp[4];
        if (!read_exact(fp, lb, 4) || !read_exact(fp, tp, 4)) return -1;
        uint32_t len = be32_u(lb);

        if (memcmp(tp, "PLTE", 4) == 0) {
            if (len == 0 || len % 3 || len > PNG_MAX_PAL * 3) return -1;
            int n = (int)(len / 3);
            for (int i = 0; i < n; i++) {
                uint8_t e[3];
                if (!read_exact(fp, e, 3)) return -1;
                pal[i] = pack_rgb565(e[0], e[1], e[2]);
            }
            uint8_t crc[4];
            if (!read_exact(fp, crc, 4)) return -1;
            return n;
        }
        if (memcmp(tp, "IDAT", 4) == 0 || memcmp(tp, "IEND", 4) == 0) return -1;
        if (f_lseek(fp, f_tell(fp) + len + 4) != FR_OK) return -1;
    }
}

// Same, over a memory buffer; *pos is advanced past the palette.
static int png_read_plte_mem(const uint8_t *data, size_t len_total, size_t *pos, uint16_t *pal) {
    for (;;) {
        if (*pos + 8 > len_total) return -1;
        uint32_t len = be32_u(data + *pos);
        const uint8_t *tp = data + *pos + 4;
        *pos += 8;

        if (memcmp(tp, "PLTE", 4) == 0) {
            if (len == 0 || len % 3 || len > PNG_MAX_PAL * 3) return -1;
            if (*pos + len + 4 > len_total) return -1;
            int n = (int)(len / 3);
            for (int i = 0; i < n; i++) {
                const uint8_t *e = data + *pos + (size_t)i * 3;
                pal[i] = pack_rgb565(e[0], e[1], e[2]);
            }
            *pos += (size_t)len + 4;   // past palette + CRC
            return n;
        }
        if (memcmp(tp, "IDAT", 4) == 0 || memcmp(tp, "IEND", 4) == 0) return -1;
        *pos += (size_t)len + 4;
    }
}

// Decode any standard PNG to a freshly malloc'd RGB565 buffer.
static bool png_load_rgb565_inflate(const char *path,
                                    uint16_t **out_pixels, int *out_w, int *out_h) {
    if (!out_pixels || !out_w || !out_h) return false;
    *out_pixels = NULL; *out_w = *out_h = 0;

    // FatFs FIL is ~500+ bytes — heap-allocate to keep the stack lean.
    FIL *fp = (FIL *)malloc(sizeof(FIL));
    if (!fp) return false;
    if (f_open(fp, path, FA_READ) != FR_OK) { free(fp); return false; }

    uint8_t sig[8];
    static const uint8_t png_sig[8] = {137,80,78,71,13,10,26,10};
    if (!read_exact(fp, sig, 8) || memcmp(sig, png_sig, 8) != 0) { f_close(fp); free(fp); return false; }

    // IHDR must be the first chunk.
    uint8_t lb[4], tp[4], ihdr[13], crc[4];
    if (!read_exact(fp, lb, 4) || !read_exact(fp, tp, 4) ||
        be32_u(lb) != 13 || memcmp(tp, "IHDR", 4) != 0 ||
        !read_exact(fp, ihdr, 13) || !read_exact(fp, crc, 4)) { f_close(fp); free(fp); return false; }

    uint32_t w = be32_u(&ihdr[0]), h = be32_u(&ihdr[4]);
    uint8_t bd = ihdr[8], ct = ihdr[9], interlace = ihdr[12];
    // Color type 3 (palette) is what the screenshot writer emits; bit depth 8 only.
    if ((bd != 8 && bd != 16) || (ct != 2 && ct != 6 && ct != 3) ||
        (ct == 3 && bd != 8) || interlace != 0 ||
        w == 0 || h == 0 || w > 4096 || h > 4096) {
        printf("E png unsupported: bd=%u ct=%u il=%u %ux%u\n", bd, ct, interlace, (unsigned)w, (unsigned)h);
        f_close(fp); free(fp);
        return false;
    }
    int bps = (bd == 16) ? 2 : 1;                              // 16-bit samples: keep the MSB
    int bpp = (ct == 3) ? 1 : ((ct == 6) ? 4 : 3) * bps;       // bytes per pixel

    uint16_t  *out = (uint16_t *)malloc((size_t)w * h * sizeof(uint16_t));
    uint8_t   *wnd = (uint8_t  *)malloc(PNG_WND_SIZE);
    uint8_t   *ln  = (uint8_t  *)malloc(1 + (size_t)w * bpp);
    uint8_t   *pv  = (uint8_t  *)calloc((size_t)w * bpp, 1);
    png_src_t *src = (png_src_t *)calloc(1, sizeof(*src));  // off the stack: 512-byte buf
    uint16_t  *pal = (ct == 3) ? (uint16_t *)malloc(PNG_MAX_PAL * sizeof(uint16_t)) : NULL;
    if (!out || !wnd || !ln || !pv || !src || (ct == 3 && !pal)) {
        // Distinguishes "the heap couldn't hold this picture" from "the card
        // read went bad" for the callers -- they look identical otherwise, and
        // only the second one is worth retrying.
        printf("E png OOM: %ux%u ct=%u needs %luB out + %uB wnd\n",
               (unsigned)w, (unsigned)h, ct,
               (unsigned long)((size_t)w * h * sizeof(uint16_t)), PNG_WND_SIZE);
        free(out); free(wnd); free(ln); free(pv); free(src); free(pal); f_close(fp); free(fp); return false;
    }
    src->f = fp;

    int pal_n = 0;
    if (ct == 3) {
        pal_n = png_read_plte_file(fp, pal);
        if (pal_n <= 0) {
            printf("E png missing/bad PLTE\n");
            free(out); free(wnd); free(ln); free(pv); free(src); free(pal); f_close(fp); free(fp); return false;
        }
    }

    png_br_t  br = { .s = src, .bitbuf = 0, .bitcnt = 0 };
    png_sink_t k = { .out = out, .w = w, .h = h, .bpp = bpp, .bps = bps, .stride = w * bpp,
                     .line = ln, .prev = pv, .lfill = 0, .cur_y = 0,
                     .wnd = wnd, .wpos = 0, .done = false, .error = false,
                     .pal = pal, .pal_n = pal_n };

    bool ok = png_inflate(&br, &k) && k.done && !k.error;

    free(src); free(wnd); free(ln); free(pv); free(pal);
    f_close(fp); free(fp);

    if (!ok) { free(out); return false; }
    *out_pixels = out;
    *out_w = (int)w;
    *out_h = (int)h;
    return true;
}

// Same decoder, but reading a PNG already in memory (e.g. embedded in flash).
static bool png_load_rgb565_inflate_mem(const uint8_t *data, size_t len,
                                        uint16_t **out_pixels, int *out_w, int *out_h) {
    if (!out_pixels || !out_w || !out_h || !data) return false;
    *out_pixels = NULL; *out_w = *out_h = 0;

    static const uint8_t png_sig[8] = {137,80,78,71,13,10,26,10};
    if (len < 8 + 8 + 13 + 4 || memcmp(data, png_sig, 8) != 0) return false;

    // IHDR must be the first chunk.
    const uint8_t *p = data + 8;
    if (be32_u(p) != 13 || memcmp(p + 4, "IHDR", 4) != 0) return false;
    const uint8_t *ihdr = p + 8;
    uint32_t w = be32_u(&ihdr[0]), h = be32_u(&ihdr[4]);
    uint8_t bd = ihdr[8], ct = ihdr[9], interlace = ihdr[12];
    if ((bd != 8 && bd != 16) || (ct != 2 && ct != 6 && ct != 3) ||
        (ct == 3 && bd != 8) || interlace != 0 ||
        w == 0 || h == 0 || w > 4096 || h > 4096) {
        printf("E embedded png unsupported: bd=%u ct=%u il=%u %ux%u\n", bd, ct, interlace, (unsigned)w, (unsigned)h);
        return false;
    }
    int bps = (bd == 16) ? 2 : 1;                              // 16-bit samples: keep the MSB
    int bpp = (ct == 3) ? 1 : ((ct == 6) ? 4 : 3) * bps;       // bytes per pixel

    uint16_t  *out = (uint16_t *)malloc((size_t)w * h * sizeof(uint16_t));
    uint8_t   *wnd = (uint8_t  *)malloc(PNG_WND_SIZE);
    uint8_t   *ln  = (uint8_t  *)malloc(1 + (size_t)w * bpp);
    uint8_t   *pv  = (uint8_t  *)calloc((size_t)w * bpp, 1);
    png_src_t *src = (png_src_t *)calloc(1, sizeof(*src));  // off the stack: 512-byte buf
    uint16_t  *pal = (ct == 3) ? (uint16_t *)malloc(PNG_MAX_PAL * sizeof(uint16_t)) : NULL;
    if (!out || !wnd || !ln || !pv || !src || (ct == 3 && !pal)) {
        free(out); free(wnd); free(ln); free(pv); free(src); free(pal); return false;
    }
    src->use_mem = true;
    src->mem     = data;
    src->mem_len = len;
    src->mem_pos = (size_t)(ihdr + 13 + 4 - data);   // just past IHDR + CRC

    int pal_n = 0;
    if (ct == 3) {
        pal_n = png_read_plte_mem(data, len, &src->mem_pos, pal);
        if (pal_n <= 0) {
            printf("E embedded png missing/bad PLTE\n");
            free(out); free(wnd); free(ln); free(pv); free(src); free(pal); return false;
        }
    }

    png_br_t  br = { .s = src, .bitbuf = 0, .bitcnt = 0 };
    png_sink_t k = { .out = out, .w = w, .h = h, .bpp = bpp, .bps = bps, .stride = w * bpp,
                     .line = ln, .prev = pv, .lfill = 0, .cur_y = 0,
                     .wnd = wnd, .wpos = 0, .done = false, .error = false,
                     .pal = pal, .pal_n = pal_n };

    bool ok = png_inflate(&br, &k) && k.done && !k.error;
    free(src); free(wnd); free(ln); free(pv); free(pal);
    if (!ok) { free(out); return false; }
    *out_pixels = out;
    *out_w = (int)w;
    *out_h = (int)h;
    return true;
}

// ---------------------------------------------------------------------------
// Shrink an over-sized picture to fit the panel, preserving aspect. A JPEG comes
// out of jpeg.h already fitted (it scales inside the decode), but a PNG decodes
// 1:1 — so a 1200x800 PNG used to be shown, and applied as a wallpaper, CENTRE-
// CROPPED to 160x144 while the same photo as a JPEG was shown whole.
//
// Point-samples into a fresh (small) buffer and frees the original, so the big
// decode is handed back to the heap right away instead of being held for as
// long as the picture is on screen. On a failed allocation the original is left
// alone and false is returned: an unfitted picture still displays.
// ---------------------------------------------------------------------------
// `max_w`/`max_h` is usually the panel, but the photo viewer's zoom builds a
// larger working copy with it. Plain malloc throughout: SRAM-first, spilling
// into the big PSRAM pool when the picture is too big for SRAM.
// Resample the sw x sh window at (x0, y0) of an RGB565 image `stride` pixels
// wide into a dw x dh image. Shrinking AREA-AVERAGES: each output pixel is the
// mean of the source area it covers, with exact fractional coverage (integer
// weights in units of 1/dw and 1/dh of a source pixel), so thin lines and small
// text survive a non-integer shrink like 256 -> 160 instead of losing 3 of every
// 8 columns to point sampling. Enlarging (the zoom levels past "fill") stays
// nearest-neighbour so pixel art stays crisp. False only if the row
// accumulators can't be allocated.
static bool img_resample_rgb565(const uint16_t *src, int stride, int x0, int y0, int sw, int sh,
                                uint16_t *dst, int dw, int dh) {
    if (sw <= dw && sh <= dh) {
        for (int y = 0; y < dh; y++) {
            const uint16_t *srow = src + (size_t)(y0 + ((int64_t)y * sh) / dh) * stride + x0;
            uint16_t *drow = dst + (size_t)y * dw;
            for (int x = 0; x < dw; x++) drow[x] = srow[((int64_t)x * sw) / dw];
            watchdog_update();
        }
        return true;
    }
    uint64_t *acc = (uint64_t *)malloc((size_t)dw * 3 * sizeof(uint64_t));
    if (!acc) return false;
    const uint64_t total = (uint64_t)sw * (uint64_t)sh;   // weight sum per output pixel
    for (int y = 0; y < dh; y++) {
        memset(acc, 0, (size_t)dw * 3 * sizeof(uint64_t));
        // Output row y covers [y*sh, (y+1)*sh) in units where a source row is dh.
        const int64_t ya = (int64_t)y * sh, yb = ya + sh;
        for (int j = (int)(ya / dh); j < sh && (int64_t)j * dh < yb; j++) {
            int64_t lo = (int64_t)j * dh, hi = lo + dh;
            const uint32_t wy = (uint32_t)((hi < yb ? hi : yb) - (lo > ya ? lo : ya));
            const uint16_t *srow = src + (size_t)(y0 + j) * stride + x0;
            for (int x = 0; x < dw; x++) {
                const int64_t xa = (int64_t)x * sw, xb = xa + sw;
                uint32_t r = 0, g = 0, b = 0;
                for (int i = (int)(xa / dw); i < sw && (int64_t)i * dw < xb; i++) {
                    int64_t l = (int64_t)i * dw, h = l + dw;
                    const uint32_t wx = (uint32_t)((h < xb ? h : xb) - (l > xa ? l : xa));
                    const uint32_t p = srow[i];
                    r += ((p >> 11) & 0x1Fu) * wx;
                    g += ((p >> 5) & 0x3Fu) * wx;
                    b += (p & 0x1Fu) * wx;
                }
                acc[3 * x + 0] += (uint64_t)r * wy;
                acc[3 * x + 1] += (uint64_t)g * wy;
                acc[3 * x + 2] += (uint64_t)b * wy;
            }
        }
        uint16_t *drow = dst + (size_t)y * dw;
        for (int x = 0; x < dw; x++) {
            const uint32_t r = (uint32_t)((acc[3 * x + 0] + total / 2) / total);
            const uint32_t g = (uint32_t)((acc[3 * x + 1] + total / 2) / total);
            const uint32_t b = (uint32_t)((acc[3 * x + 2] + total / 2) / total);
            drow[x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
        watchdog_update();
    }
    free(acc);
    return true;
}

static bool img_fit_to(uint16_t **pix, int *w, int *h, int max_w, int max_h) {
    if (!pix || !*pix || !w || !h) return false;
    int sw = *w, sh = *h;
    if (sw <= max_w && sh <= max_h) return true;   // already fits

    int ow = sw, oh = sh;
    if (ow > max_w) { oh = (int)(((int64_t)oh * max_w + ow / 2) / ow); ow = max_w; }
    if (oh > max_h) { ow = (int)(((int64_t)ow * max_h + oh / 2) / oh); oh = max_h; }
    if (ow < 1) ow = 1;
    if (oh < 1) oh = 1;

    uint16_t *dst = (uint16_t *)malloc((size_t)ow * oh * sizeof(uint16_t));
    if (!dst) {
        printf("E img fit OOM: %dx%d -> %dx%d\n", sw, sh, ow, oh);
        return false;
    }
    if (!img_resample_rgb565(*pix, sw, 0, 0, sw, sh, dst, ow, oh)) {
        printf("E img fit OOM (accumulators)\n");
        free(dst);
        return false;
    }
    free(*pix);
    *pix = dst; *w = ow; *h = oh;
    printf("[img] fitted %dx%d -> %dx%d\n", sw, sh, ow, oh);
    return true;
}

// The common case: fit a picture to the panel, on the ordinary heap. Its only
// user is the home screen's wallpaper decode, so "the panel" is the home
// screen's (HOME_PIC_*: 160x144 unless HOME_HIRES). Photos fits to its own.
static bool img_fit_to_panel(uint16_t **pix, int *w, int *h) {
    return img_fit_to(pix, w, h, HOME_PIC_W, HOME_PIC_H);
}

#if HOME_HIRES

// A fit that comes within this much (percent) of filling the panel on its
// short side is stretched to fill it: a NES frame (256x240 -> 307x288) then
// shows at 320x288 exactly like in game (core1's 5:4 x 6:5) instead of with two
// 6px slivers of the white backdrop down its sides.
#ifndef IMG_FILL_SLACK_PCT
#define IMG_FILL_SLACK_PCT 5
#endif

// The size a w x h picture is ENLARGED to so it fits max_w x max_h: aspect kept,
// IMG_FILL_SLACK_PCT stretched away. Returns false when it already reaches the
// box on one side (nothing to enlarge).
static bool img_fit_up_size(int w, int h, int max_w, int max_h, int *ow, int *oh) {
    if (w <= 0 || h <= 0 || w >= max_w || h >= max_h) return false;
    int fw, fh;
    if ((int64_t)w * max_h >= (int64_t)h * max_w) {            // width-limited
        fw = max_w; fh = (int)(((int64_t)h * max_w + w / 2) / w);
    } else {                                                    // height-limited
        fh = max_h; fw = (int)(((int64_t)w * max_h + h / 2) / h);
    }
    if (fw > max_w) fw = max_w;
    if (fh > max_h) fh = max_h;
    if (fw * 100 >= max_w * (100 - IMG_FILL_SLACK_PCT)) fw = max_w;
    if (fh * 100 >= max_h * (100 - IMG_FILL_SLACK_PCT)) fh = max_h;
    *ow = fw; *oh = fh;
    return true;
}

// Enlarge a picture smaller than the panel to fit it, NEAREST neighbour: a
// screenshot's pixels stay sharp blocks, exactly what the 2x scan-out made of
// them before (160x144 -> 320x288 is a pure 2x). The new buffer is plain
// malloc -- at 320x288 that is 184KB, which normally lands in PSRAM. No-op (and
// true) for a picture that already fills the panel one way; false only on OOM,
// leaving *pix as it was.
static bool img_fit_up(uint16_t **pix, int *w, int *h, int max_w, int max_h) {
    if (!pix || !*pix || !w || !h) return false;
    int sw = *w, sh = *h, ow, oh;
    if (!img_fit_up_size(sw, sh, max_w, max_h, &ow, &oh)) return true;
    uint16_t *dst = (uint16_t *)malloc((size_t)ow * oh * sizeof(uint16_t));
    if (!dst) {
        printf("E img fit-up OOM: %dx%d -> %dx%d\n", sw, sh, ow, oh);
        return false;
    }
    // Source column per output column, worked out once (640 B at 320 wide:
    // heap, per the big-buffers rule -- 8KB core stacks).
    uint16_t *colx = (uint16_t *)malloc((size_t)ow * sizeof(uint16_t));
    if (!colx) { free(dst); printf("E img fit-up OOM (columns)\n"); return false; }
    for (int x = 0; x < ow; x++) colx[x] = (uint16_t)(((int64_t)x * sw) / ow);
    const uint16_t *src = *pix;
    for (int y = 0; y < oh; y++) {
        const uint16_t *srow = src + (size_t)(((int64_t)y * sh) / oh) * sw;
        uint16_t *drow = dst + (size_t)y * ow;
        for (int x = 0; x < ow; x++) drow[x] = srow[colx[x]];
    }
    free(colx);
    free(*pix);
    *pix = dst; *w = ow; *h = oh;
    printf("[img] enlarged %dx%d -> %dx%d\n", sw, sh, ow, oh);
    return true;
}
#endif // HOME_HIRES

// ---------------------------------------------------------------------------
// Load any picture the device understands into a fresh RGB565 buffer, scaled to
// fit the panel: PNG through the inflate decoder above (then img_fit_to_panel),
// JPEG through TJpgDec (jpeg.h), which scales inside the decode.
//
// Use this (not png_load_rgb565_inflate) anywhere a user-supplied picture is
// read off the card; the caller frees *out_pixels with free().
// ---------------------------------------------------------------------------
static bool img_load_rgb565(const char *path,
                            uint16_t **out_pixels, int *out_w, int *out_h) {
    if (jpg_is_jpeg_name(path))
        return jpg_load_rgb565(path, out_pixels, out_w, out_h);
    if (!png_load_rgb565_inflate(path, out_pixels, out_w, out_h)) return false;
    img_fit_to_panel(out_pixels, out_w, out_h);   // no-op for a 160x144 screenshot
    return true;
}

// ---------------------------------------------------------------------------
// Pre-scaled wallpaper cache (".565").
//
// The homescreen picture is always drawn at panel size, so keeping the ORIGINAL
// on the card costs twice over: a phone JPEG is megabytes of SD space, and every
// single boot pays for decoding and scaling it down again to the same 160x144.
// The cache is that end result, stored once: a small header plus raw RGB565,
// which boot reads in one f_read with no decoder involved at all.
//
// It is written by "Set as Wallpaper" (straight from the picture already
// decoded on screen) and, for a wallpaper the user drops on the card by hand,
// by the launcher itself the first time it decodes that file.
//
// A cache made from a dropped bg.png/bg.jpg records that file's size and
// timestamp, so replacing the file invalidates the cache instead of silently
// keeping the old picture. src_kind BG_SRC_NONE means "no source file" -- the
// cache IS the wallpaper, which is what "Set as Wallpaper" writes.
//
// The magic doubles as the format version: bump it whenever the PIXELS a given
// source would produce change, not just the header layout. "PPB2" retired the
// first caches, which were written before over-sized PNGs were fitted to the
// panel (img_fit_to_panel) and so held a centre-cropped picture. A retired
// cache is re-decoded from its .png/.jpg; one written by "Set as Wallpaper"
// has no source to rebuild from, so that wallpaper needs setting again.
//
// "PPB3" = fitted to the 320x288 home screen (HOME_HIRES), "PPB2" = to the
// 160x144 one. Both are read, whichever the build: a cache made from a
// .png/.jpg in the OTHER format is redone once at this build's size; one
// written by "Set as Wallpaper" has no source, so it is kept -- a smaller one
// is enlarged on the way in (img_fit_up, HOME_HIRES), a bigger one is fitted
// down and rewritten in this build's format (launcher_try_bg), so the next
// boot reads the small file again.
//
// The cache is never ENLARGED on the way in: a 160x144 screenshot stays a 46KB
// file and the launcher enlarges it after the read, so only a wallpaper that
// really has the detail pays for a bigger read.
//
// Layout (little-endian, native RGB565 -- this file never leaves the device):
//   0  magic "PPB2/3"    8  flags (bit0 = LV_COLOR_16_SWAP)
//   4  u16 w             9  u8  src_kind
//   6  u16 h            10  u32 src_size      14  u32 src_mtime (fdate<<16|ftime)
//   18 .. w*h*2 pixels
// ---------------------------------------------------------------------------
#define BG_CACHE_HDR_BYTES  18
#define BG_SRC_NONE  0
#define BG_SRC_PNG   1
#define BG_SRC_JPG   2
#if HOME_HIRES
#define BG_CACHE_MAGIC  "PPB3"
#else
#define BG_CACHE_MAGIC  "PPB2"
#endif
// The biggest cache either format can hold (PPB3), which every build reads.
#define BG_CACHE_MAX_W  UI_HR_W
#define BG_CACHE_MAX_H  UI_HR_H

#if defined(LV_COLOR_16_SWAP) && LV_COLOR_16_SWAP
#define BG_CACHE_FLAGS 0x01
#else
#define BG_CACHE_FLAGS 0x00
#endif

static inline void bg_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void bg_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static inline uint16_t bg_get16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t bg_get32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

// Write `pix` (w x h) as a wallpaper cache, fitted down to the home screen
// (HOME_PIC_*) if it is bigger -- area-averaged into a temporary copy at the
// wallpaper's size when there is heap for it (Photos' 320x288 picture -> a
// 160x144 wallpaper, like its own fitted view), else point-sampled a row at a
// time straight into the file. The row buffer is all it needs either way.
static bool bg_cache_write(const char *path, const uint16_t *pix, int w, int h,
                           uint8_t src_kind, uint32_t src_size, uint32_t src_mtime) {
    if (!pix || w <= 0 || h <= 0) return false;

    int ow = w, oh = h;
    if (ow > HOME_PIC_W) { oh = (int)(((int64_t)oh * HOME_PIC_W + ow / 2) / ow); ow = HOME_PIC_W; }
    if (oh > HOME_PIC_H) { ow = (int)(((int64_t)ow * HOME_PIC_H + oh / 2) / oh); oh = HOME_PIC_H; }
    if (ow < 1) ow = 1;
    if (oh < 1) oh = 1;

    uint16_t *fitted = NULL;
    if (ow != w || oh != h) {
        fitted = (uint16_t *)malloc((size_t)ow * oh * sizeof(uint16_t));
        if (fitted && img_resample_rgb565(pix, w, 0, 0, w, h, fitted, ow, oh)) {
            pix = fitted; w = ow; h = oh;    // written 1:1 below
        } else {
            free(fitted); fitted = NULL;     // point-sample instead
        }
    }

    uint8_t hdr[BG_CACHE_HDR_BYTES];
    memcpy(hdr, BG_CACHE_MAGIC, 4);
    bg_put16(hdr + 4, (uint16_t)ow);
    bg_put16(hdr + 6, (uint16_t)oh);
    hdr[8] = BG_CACHE_FLAGS;
    hdr[9] = src_kind;
    bg_put32(hdr + 10, src_size);
    bg_put32(hdr + 14, src_mtime);

    FIL      *fp  = (FIL *)malloc(sizeof(FIL));
    uint16_t *row = (uint16_t *)malloc((size_t)ow * sizeof(uint16_t));
    bool ok = false;
    if (!fp || !row) { free(fp); free(row); free(fitted); return false; }

    if (f_open(fp, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) { free(fp); free(row); free(fitted); return false; }
    UINT bw = 0;
    ok = (f_write(fp, hdr, BG_CACHE_HDR_BYTES, &bw) == FR_OK && bw == BG_CACHE_HDR_BYTES);
    for (int y = 0; ok && y < oh; y++) {
        const uint16_t *srow = pix + (size_t)(((int64_t)y * h) / oh) * w;
        for (int x = 0; x < ow; x++) row[x] = srow[((int64_t)x * w) / ow];
        ok = (f_write(fp, row, (UINT)ow * 2, &bw) == FR_OK && bw == (UINT)ow * 2);
        watchdog_update();
    }
    if (f_close(fp) != FR_OK) ok = false;
    free(fp); free(row); free(fitted);
    if (!ok) {
        printf("[bg] cache write FAILED %s -- removing partial\n", path);
        f_unlink(path);      // a short file would just fail validation next boot
    }
    return ok;
}

// Load a cache, but only if it still describes the source it was made from --
// the header is checked BEFORE the pixels are read, so a stale cache costs one
// open and 18 bytes, not a whole picture.
// `out_read_err` (optional) is set when the cache was there, fresh and
// allocated for, but the PIXEL read failed -- a bus error worth a re-mount and
// one more try, unlike "absent" or "stale". (At 320x288 the read is ~360
// blocks in one stream, 4x the old exposure to the SD RX overrun.)
static bool bg_cache_load_if_fresh(const char *path,
                                   uint8_t want_kind, uint32_t want_size, uint32_t want_mtime,
                                   uint16_t **out_pixels, int *out_w, int *out_h,
                                   bool *out_read_err) {
    if (!out_pixels || !out_w || !out_h) return false;
    *out_pixels = NULL; *out_w = *out_h = 0;
    if (out_read_err) *out_read_err = false;

    FIL *fp = (FIL *)malloc(sizeof(FIL));
    if (!fp) return false;
    if (f_open(fp, path, FA_READ) != FR_OK) { free(fp); return false; }

    uint8_t hdr[BG_CACHE_HDR_BYTES];
    UINT br = 0;
    bool ok = (f_read(fp, hdr, BG_CACHE_HDR_BYTES, &br) == FR_OK && br == BG_CACHE_HDR_BYTES &&
               hdr[8] == BG_CACHE_FLAGS &&
               (memcmp(hdr, "PPB2", 4) == 0 || memcmp(hdr, "PPB3", 4) == 0));
    // The other format, made from a .png/.jpg: redo it at this build's size.
    // ("Set as Wallpaper" caches have no source and are kept either way.)
    if (ok && memcmp(hdr, BG_CACHE_MAGIC, 4) != 0 && hdr[9] != BG_SRC_NONE) {
        printf("[bg] cache %s was made for the other home screen size -- re-decoding\n", path);
        ok = false;
    }
    int w = ok ? (int)bg_get16(hdr + 4) : 0;
    int h = ok ? (int)bg_get16(hdr + 6) : 0;
    if (ok && (w < 1 || h < 1 || w > BG_CACHE_MAX_W || h > BG_CACHE_MAX_H)) ok = false;
    if (ok && f_size(fp) != (FSIZE_t)BG_CACHE_HDR_BYTES + (FSIZE_t)w * h * 2) ok = false;
    if (ok && (hdr[9] != want_kind ||
               bg_get32(hdr + 10) != want_size || bg_get32(hdr + 14) != want_mtime)) {
        printf("[bg] cache %s is stale (source changed) -- re-decoding\n", path);
        ok = false;
    }

    uint16_t *pix = NULL;
    if (ok) {
        size_t bytes = (size_t)w * h * 2;
        pix = (uint16_t *)malloc(bytes);
        ok = pix && (f_read(fp, pix, (UINT)bytes, &br) == FR_OK && br == bytes);
        if (!ok) printf("[bg] cache %s read failed\n", path);
        if (!ok && pix && out_read_err) *out_read_err = true;
    }
    f_close(fp);
    free(fp);
    if (!ok) { free(pix); return false; }

    *out_pixels = pix; *out_w = w; *out_h = h;
    return true;
}

static int str_endswith_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    if (lf > ls) return 0;
    s += (ls - lf);
    for (size_t i = 0; i < lf; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)suffix[i])) return 0;
    }
    return 1;
}

static int str_startswith_ci(const char *s, const char *prefix) {
    while (*prefix && *s) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return 0;
        s++; prefix++;
    }
    return *prefix == '\0';
}

// Match: screenshot*.png  (case-insensitive)
static bool is_screenshot_png_name(const char *name) {
    if (!name || !name[0]) return false;
    if (!str_endswith_ci(name, ".png")) return false;
    if (!str_startswith_ci(name, "screenshot")) return false;
    return true;
}

// Reservoir sampling: when we see the Nth candidate, replace selection with prob 1/N
static void reservoir_maybe_take(char *selected, size_t selected_sz,
                                 const char *candidate,
                                 uint32_t *count) {
    (*count)++;
    // rand() must be seeded somewhere in your app for "different each boot"
    // (e.g. seed from RTC/time_us_64/ADC noise, etc.)
    uint32_t r = (uint32_t)(rand() % (int)(*count));
    if (r == 0) {
        strncpy(selected, candidate, selected_sz);
        selected[selected_sz - 1] = '\0';
    }
}

static FRESULT find_random_screenshot_recursive(const char *fatfs_dir,
                                               char *out_path, size_t out_path_sz,
                                               uint32_t *seen_count)
{
    FRESULT fr;
    DIR dir;
    FILINFO fno;

    fr = f_opendir(&dir, fatfs_dir);
    if (fr != FR_OK) return fr;

    for (;;) {
        fr = f_readdir(&dir, &fno);
        if (fr != FR_OK) break;
        if (fno.fname[0] == 0) break; // end
        watchdog_update();   // caller arms the dog; keep a big/deep tree from tripping it

        const char *name = (const char *)fno.fname; // LFN-capable in your build

        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

        char child[PATH_MAX_LEN];
        int n = snprintf(child, sizeof(child), "%s/%s", fatfs_dir, name);
        if (n <= 0 || n >= (int)sizeof(child)) continue;

        if (fno.fattrib & AM_DIR) {
            FRESULT fr2 = find_random_screenshot_recursive(child, out_path, out_path_sz, seen_count);
            if (fr2 != FR_OK && fr2 != FR_NO_PATH && fr2 != FR_NO_FILE) { fr = fr2; break; }
        } else {
            if (is_screenshot_png_name(name)) {
                reservoir_maybe_take(out_path, out_path_sz, child, seen_count);
            }
        }
    }

    f_closedir(&dir);
    return fr;
}

// -------------------------
// PUBLIC API
// -------------------------
// Sets a random screenshot PNG from root_dir as LVGL background.
// root_dir example: "GBC/Saves" (FatFs path) OR "0:/GBC/Saves" depending on your setup.
// Returns true if it found one and applied it.
bool lvgl_set_random_gbc_screenshot_background_from_sd(lv_obj_t *parent,
                                                       int sd_num,
                                                       const char *subdir,   // "GBC/Saves"
                                                       lv_opa_t fade_opa,
                                                       bool hold_sd_busy)
{
    shutdown_lcd(false, false);

    // The SD read is protected by rom_file_selector's session-wide power latch
    // + watchdog (armed at its entry) — this function used to scope its own
    // transient hold, but releasing here would drop the picker's session latch
    // and break its switch-off step save. The recursive scan pets the dog per
    // entry.
    sd_card_t *pSD = sd_get_by_num(sd_num);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E f_mount error: %s (%d)\n", FRESULT_str(fr), fr);
        goto cleanup;
    }

    // Build volume-prefixed root for FatFs recursion
    char root[PATH_MAX_LEN];
    snprintf(root, sizeof(root), "%s/%s", pSD->pcName, subdir);   // e.g. "0:/GBC/Saves"

    // Find random screenshot
    char chosen[PATH_MAX_LEN] = {0};
    uint32_t seen = 0;
    fr = find_random_screenshot_recursive(root, chosen, sizeof(chosen), &seen);

    if (fr != FR_OK && fr != FR_NO_FILE && fr != FR_NO_PATH) {
        printf("E random screenshot scan failed: %s (%d)\n", FRESULT_str(fr), fr);
        goto cleanup;
    }
    if (seen == 0) {
        printf("W no screenshots found under %s\n", root);
        goto cleanup;
    }

    // Decode PNG now (while mounted)
    uint16_t *pix = NULL;
    int w = 0, h = 0;
    if (!png_load_rgb565_from_fatfs(chosen, &pix, &w, &h)) {
        printf("E png decode failed: %s\n", chosen);
        goto cleanup;
    }

    // Done with SD now
    f_unmount(pSD->pcName);
    if (!hold_sd_busy) start_lcd(false, false);

    // Replace any previous bg
    lvgl_bg_free_current();

    // Create LVGL objects if needed
    if (!g_bg_img) {
        g_bg_img = lv_img_create(parent);
        lv_obj_clear_flag(g_bg_img, LV_OBJ_FLAG_SCROLLABLE);
    }
    if (!g_bg_fade) {
        g_bg_fade = lv_obj_create(parent);
        lv_obj_remove_style_all(g_bg_fade);
        lv_obj_set_size(g_bg_fade, LV_PCT(100), LV_PCT(100));
        lv_obj_align(g_bg_fade, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(g_bg_fade, lv_color_black(), 0);
        lv_obj_clear_flag(g_bg_fade, LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_set_style_bg_opa(g_bg_fade, fade_opa, 0);

    // Build an in-RAM image descriptor (malloc)
    lv_img_dsc_t *dsc = (lv_img_dsc_t*)malloc(sizeof(lv_img_dsc_t));
    if (!dsc) {
        free(pix);            // SD already unmounted above
        return false;
    }
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.cf = LV_IMG_CF_TRUE_COLOR;
    dsc->header.w  = (uint32_t)w;
    dsc->header.h  = (uint32_t)h;
    dsc->data_size = (uint32_t)(w * h * sizeof(lv_color_t));
    dsc->data      = (const uint8_t*)pix;

    // Keep pointers so we can free later
    g_bg_dsc = dsc;
    g_bg_pix = pix;

    // Apply
    lv_img_set_src(g_bg_img, dsc);
    lv_obj_center(g_bg_img);

    // Make sure ordering is: bg image -> fade -> your UI items (created after)
    lv_obj_move_background(g_bg_img);
    lv_obj_move_to_index(g_bg_fade, 1);

    printf("I random screenshot bg loaded to RAM: %dx%d from %s\n", w, h, chosen);
    return true;

    cleanup:
        f_unmount(pSD->pcName);
        if (!hold_sd_busy) start_lcd(false, false);
        return false;
}

// Load the auto-saved last-exit frame (raw RGB565, EMU_FB_W x EMU_FB_H)
// from SD and apply it as the rom-selector background. The file is the same
// pixel format as lvgl_fb / front_fb->data so no decode/conversion is needed.
// Returns true on success; on failure the caller should fall back to the
// plain white theme.
static bool lvgl_set_last_exit_bg_from_sd(lv_obj_t *parent) {
    // The SD read is protected by rom_file_selector's session-wide power latch
    // + watchdog (armed at its entry) — this function used to scope its own
    // transient hold, but releasing here would drop the picker's session latch
    // and break its switch-off step save. The read loop pets the dog.
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        return false;
    }

    char *path = (char *)malloc(PATH_MAX_LEN);
    if (!path) {
        f_unmount(pSD->pcName);
        start_lcd(false, false);
        return false;
    }
    snprintf(path, PATH_MAX_LEN, "%s/%s/%s", pSD->pcName, emu_dir(), ROM_SELECTOR_BG_NAME);

    bool ok = false;
    FIL fil;
    fr = f_open(&fil, path, FA_READ);
    if (fr == FR_OK) {
        const size_t total = (size_t)EMU_FB_W * (size_t)EMU_FB_H * sizeof(uint16_t);
        if ((size_t)f_size(&fil) == total) {
            uint16_t *pix = (uint16_t *)malloc(total);
            if (pix) {
                size_t got = 0;
                while (got < total) {
                    UINT chunk = (UINT)((total - got) > 4096 ? 4096 : (total - got));
                    UINT br = 0;
                    fr = f_read(&fil, ((uint8_t *)pix) + got, chunk, &br);
                    if (fr != FR_OK || br == 0) break;
                    got += br;
                    watchdog_update();
                }
                if (fr == FR_OK && got == total) {
                    // g_bg_img / g_bg_fade are file-static globals that may
                    // be left over from a previous LVGL context (e.g. the
                    // launcher's bg.png). lv_init has since been called so
                    // those pointers are dangling — null them first so
                    // lvgl_bg_free_current doesn't lv_img_set_src into dead
                    // memory and we re-create a fresh image below.
                    g_bg_img  = NULL;
                    g_bg_fade = NULL;
                    lvgl_bg_free_current();
                    if (!g_bg_img) {
                        g_bg_img = lv_img_create(parent);
                        lv_obj_clear_flag(g_bg_img, LV_OBJ_FLAG_SCROLLABLE);
                    }
                    lv_img_dsc_t *dsc = (lv_img_dsc_t *)malloc(sizeof(lv_img_dsc_t));
                    if (dsc) {
                        memset(dsc, 0, sizeof(*dsc));
                        dsc->header.cf = LV_IMG_CF_TRUE_COLOR;
                        dsc->header.w  = EMU_FB_W;
                        dsc->header.h  = EMU_FB_H;
                        dsc->data_size = (uint32_t)total;
                        dsc->data      = (const uint8_t *)pix;
                        g_bg_dsc = dsc;
                        g_bg_pix = pix;
                        lv_img_set_src(g_bg_img, dsc);
                        lv_obj_center(g_bg_img);
                        lv_obj_move_background(g_bg_img);
                        ok = true;
                    } else {
                        free(pix);
                    }
                } else {
                    free(pix);
                }
            }
        } else {
            printf("W last_exit bg unexpected size: %u (expected %u)\n",
                   (unsigned)f_size(&fil), (unsigned)total);
        }
        f_close(&fil);
    }

    free(path);
    f_unmount(pSD->pcName);
    return ok;
}

// No .gb/.gbc ROMs on the card: show a friendly dead-end instead of an empty,
// un-selectable picker (selecting an empty slot used to underflow/crash). The
// boot gate already guaranteed a usable FAT32 card, so this only fires when the
// card is fine but has no games yet. Reuses the LVGL display rom_file_selector
// has already brought up. Never returns — the user adds ROMs on a PC and reboots.
// rom_file_selector latches power (+ arms the watchdog) for its whole session
// now, so switch-off lands in the software handler below (which persists the
// step total) instead of cutting Vcc directly; the dog must be fed here since
// a hang with the latch held would leave the device stuck ON.
static void rom_selector_no_games_idle(void) {
    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);

    lv_obj_t *title = lv_label_create(cont);
    lv_obj_set_style_text_font(title, UI_FONT_10, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFD24A), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 16);
    lv_label_set_text(title, "No Games Found");

    lv_obj_t *body = lv_label_create(cont);
    lv_obj_set_style_text_font(body, UI_FONT_10, 0);
    lv_obj_set_style_text_color(body, lv_color_white(), 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body, DISP_HOR_RES - 20);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(body, LV_ALIGN_CENTER, 0, 4);
    lv_label_set_text(body, "Copy .gb or .gbc ROMs to the SD card root or the GBC folder, then power back on.");

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    // Synchronous redraw — the idle loop below never pumps lv_timer_handler()
    // again, so a deferred refresh would leave the prior frame on screen.
    lv_refr_now(NULL);

    while (1) {
        watchdog_update();   // latch is held for the whole picker session
#if ENABLE_BAT_MONITORING
        if (battery_task_flag) {
            battery_task_flag = false;
            process_bat_percent();
        }
        if (low_power_shutdown) {
            step_counter_sample();
            step_counter_save();
            sd_settle_for_power_off();
            release_power();
            sleep_ms(1);
            watchdog_disable();
            shutdown_screen(1500);
            shutdown_peripherals(true);
            sleep_ms(10);
        }
        battery_dead_park();
#endif
        if (!gpio_read(GPIO_SW_OUT)) {
            // Light power-off: persist ONLY the step total (no settings change
            // is possible on this screen), settle, drop the latch.
            step_counter_sample();
            step_counter_save();
            sd_settle_for_power_off();
            release_power();
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);
        }
        // sleep_ms (timer-IRQ wake) instead of the old __wfi: the only frequent
        // core0 interrupt is the 10s battery timer, and the armed watchdog needs
        // feeding well inside its 2s window.
        sleep_ms(50);
    }
}

void save_system_settings_if_changed(uint16_t lcd_brightness, uint16_t button_brightness,
                                     uint16_t power_brightness, int8_t selected_palette,
                                     uint8_t wash_out_level, char last_filename_raw[FILENAME_MAX_LEN],
                                     bool auto_load_state, uint8_t in_crt_mode,
                                     bool battery_resume_pending,
                                     uint8_t last_used_app,
                                     bool hold_sd_busy);

// Power-off (switch or battery-die) from the ROM picker / home screen. Neither
// in-game Exit item writes system.bin -- only gameplay's own power-off does --
// so brightness/palette/wash-out edits made in the in-game menu (and the resume
// pointer Exit & Save just advanced) would otherwise die with the session.
// Same argument mapping as gameplay's switch-off (main.c); diff-gated, so a
// no-change power-off costs no write. hold_sd_busy=true: panel stays down.
static void menu_power_off_save_settings(void) {
#if TIE_PWR_LED_TO_LCD
    pwr_led_duty_cycle = lcd_led_duty_cycle;
#endif
    save_system_settings_if_changed(lcd_led_duty_cycle, button_led_duty_cycle,
                                    low_power ? prev_pwr_led_duty_cycle : pwr_led_duty_cycle,
                                    manual_palette_selected, wash_out_level,
                                    last_filename_raw, auto_load_state, crt_mode,
                                    battery_resume_pending, last_used_app, true);
}

// The resume pointer names a ROM that is no longer on the card (deleted or moved
// over USB / WiFi, or from a PC): forget it ON THE CARD too, so neither START in
// the picker, a power-on hold-START nor a battery resume keeps reaching for it.
// Call only after load_cart_rom_file() failed with g_rom_load_missing set -- a
// card that merely failed to read must keep the pointer for the retry.
// Same arguments as the Settings app's save; hold_sd_busy=false brings the panel
// back after the write.
static void rom_resume_forget(void) {
    printf("W resume ROM '%s' is gone -- clearing the resume pointer\n", last_filename_raw);
    last_filename_raw[0] = '\0';
    battery_resume_pending = false;
    save_system_settings_if_changed(lcd_led_duty_cycle, button_led_duty_cycle,
                                    pwr_led_duty_cycle, manual_palette_selected,
                                    wash_out_level, last_filename_raw, auto_load_state,
                                    crt_mode, battery_resume_pending, last_used_app, false);
}

// The picker's way out, for the power switch and for B. Persist system.bin if
// a game session left it dirty (in-game menu edits survive Exit w/o Save into
// here), then the step total and BT pairings, settle the card, drop the latch.
// Mirrors the music switch-off (mp3.h main loop). On a switch-off release_power()
// is the real power cut and the reboot only runs if Vcc didn't fall; on B the
// switch is still on, so the reboot lands on the home screen -- the same way
// Photos leaves (the launcher is only reachable through a fresh boot).
static void rom_selector_leave(void) {
    menu_power_off_save_settings();
    step_counter_sample();
    step_counter_save();
#if ENABLE_ESP
    bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
    sd_settle_for_power_off(); // let the card finish committing before Vcc drops
    release_power();
    sleep_ms(100);
    watchdog_reboot(0, 0, 0); // switch-off: only if Vcc didn't drop; B: home screen
    while (1) tight_loop_contents();
}

void rom_file_selector() {
    // Latch power + arm the watchdog for the WHOLE picker session (like gameplay
    // and music do). With the latch held, flipping the switch can't cut Vcc on
    // its own — the loop below gets a software window to persist the step total
    // before dropping the latch ("light" power-off: menus change no system
    // settings, so ONLY steps.bin is written). The watchdog must stay armed the
    // entire time power is latched: a hang while latched would otherwise leave
    // the device stuck ON with no way to cut power (see [[project_power_hold]]).
    // On game launch we break out with the latch/dog intentionally left armed —
    // load_cart_rom_file and gameplay (main.c) re-hold + re-arm anyway.
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    if (!sd_filename_init()) return;
    char (*names)[256] = filename;
    // Create list
    lv_init();

    memset(lvgl_fb, 0, lvgl_fb_bytes);

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;

	lv_disp_t * disp = lv_disp_drv_register(&disp_drv);
	///

	num_file = rom_file_selector_display_page(names, num_page);

	// FAT32 card present but holds no ROMs -> friendly dead-end (never returns).
	if (num_file == 0) {
		rom_selector_no_games_idle();
	}

    // Create a container to hold UI
	lv_obj_t *cont = lv_obj_create(lv_scr_act());
	lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
	lv_obj_center(cont);
#if !SHOW_PICS_IN_MENU
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);  // dark gray background
#else
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);   // IMPORTANT: make container transparent so bg shows through
#endif
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    // The theme's rounded card frame stays HERE, unlike the homescreen. This
    // screen is a bordered list, not a full-bleed picture, so the frame reads
    // as the list's edge rather than as a stray arc over a wallpaper -- taking
    // it out was tried and looked wrong.

#if SHOW_PICS_IN_MENU
    lvgl_set_random_gbc_screenshot_background_from_sd(cont, 0, "GBC/Saves", LV_OPA_TRANSP, false);
#endif
#if !SHOW_PICS_IN_MENU
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);  // match your container

    // Try to load the auto-saved last-exit frame as the launcher backdrop.
    // If it loads, drop the container's white fill so the image shows through;
    // create_top_bar / create_bottom_bar / draw_rom_list pick up the runtime
    // flag and switch their styling to translucent.
    // The backdrop is the frame the START = Resume game was left on, which
    // lives in that game's system folder (<dir>/last_exit.rgb565).
    if (last_filename_raw[0]) g_emu_sys = emu_sys_from_path(last_filename_raw);
    g_rom_selector_has_bg = lvgl_set_last_exit_bg_from_sd(cont);
    if (g_rom_selector_has_bg) {
        lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    }
#endif

	// // Title label
	// lv_obj_t *title = lv_label_create(cont);
	// lv_label_set_text(title, filename[selected]);
	// lv_obj_set_style_text_font(title, LV_FONT_DEFAULT, 0);
	// lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);
    // lv_obj_set_scrollbar_mode(title, LV_SCROLLBAR_MODE_OFF);


    // Full-screen tint panel sitting above the bg image and below all the
    // UI. Color + opacity together control how the screenshot reads —
    // black/30 = cinematic dark wash (pair with white text), white/80 =
    // bright readable launcher (pair with black text).
#ifndef ROM_SELECTOR_BG_FADE_COLOR
#define ROM_SELECTOR_BG_FADE_COLOR 0x000000
#endif
#ifndef ROM_SELECTOR_BG_FADE
#define ROM_SELECTOR_BG_FADE LV_OPA_70
#endif
    if (g_rom_selector_has_bg) {
        lv_obj_t *bg_fade = lv_obj_create(cont);
        lv_obj_remove_style_all(bg_fade);
        lv_obj_set_size(bg_fade, DISP_HOR_RES, DISP_VER_RES);
        lv_obj_align(bg_fade, LV_ALIGN_TOP_MID, 0, -15);
        lv_obj_set_style_bg_color(bg_fade, lv_color_hex(ROM_SELECTOR_BG_FADE_COLOR), 0);
        lv_obj_set_style_bg_opa(bg_fade, ROM_SELECTOR_BG_FADE, 0);
        lv_obj_clear_flag(bg_fade, LV_OBJ_FLAG_SCROLLABLE);
    }

    // === ROM List ===
    lv_obj_t *list = ui_menu_list_create(cont);
#if SHOW_PICS_IN_MENU
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
#else
    if (g_rom_selector_has_bg) {
        lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    }
#endif

    draw_rom_list(list, names, num_file, selected, page_start);
        
    lv_obj_t *status_label;
    lv_obj_t *top_bar = create_top_bar(cont, &status_label);

    // Initial update
    update_status_label(status_label);

    // === Bottom hint bar ===
    lv_obj_t *hint_left;
    lv_obj_t *hint_right;
    lv_obj_t *hint_bar = create_bottom_bar(cont, &hint_left, &hint_right);
    update_bottom_bar(hint_left, hint_right, show_settings);

    // Page dots recessed into the separator above the hint bar. The ROM list is
    // fixed for this session, so the page count is too — LEFT/RIGHT just move
    // which dot is filled.
#if ENABLE_CART_PORT
    const uint32_t list_rows = (uint32_t)g_rom_count + 1u;   // + Play Cartridge
#else
    const uint32_t list_rows = (uint32_t)g_rom_count;
#endif
    uint16_t rom_pages = list_rows
        ? (uint16_t)((list_rows + MAX_FILES - 1) / MAX_FILES) : 0;
#if ROM_PAGE_DOTS_TEST
    rom_pages = ROM_PAGE_DOTS_TEST;   // see the strip at counts the card lacks
#endif
    // Which dot is filled. Normally just num_page; under the test override it
    // runs ahead of the real ROM pages so the whole strip can be walked.
    uint16_t dots_page = 0;

    // An error hint ("SD read failed", "No cartridge", ...) belongs to the row
    // it was raised on: once the cursor is on any other row -- or a page turn
    // has moved it -- the bar goes back to its normal hints. -1 = none showing.
    int32_t hint_err_row = -1;
    ui_page_dots_t *page_dots = ui_page_dots_create(hint_bar, rom_pages);
    ui_page_dots_update(page_dots, dots_page, !show_settings);
    if (g_rom_session_why) {   // the game just turned away (see g_rom_session_why)
        lv_label_set_text(hint_left,  g_rom_session_why);
        lv_label_set_text(hint_right, "");
        hint_err_row = (int32_t)num_page * MAX_FILES + selected;
        g_rom_session_why = NULL;
    }


	// input loop
    bool up = true, down = true, left = true, right = true, a = true, b = true, select = true, start = true;
	// Keep previous states (initialize all to "released" = true, since buttons are active-low)
	static bool prev_up = true, prev_down = true, prev_left = true, prev_right = true;
	static bool prev_a = true, prev_b = true, prev_start = true, prev_select = true;

    // need this for the start recent on power up straight in.
    // the state gets refreshed in main so no need to read iox
    start = gpio_read(IOX_B_START);

    // Same idea for A, opposite intent. The launcher hands off on the A PRESS
    // edge, so we routinely arrive here with the button still down (or still
    // chattering, which re-asserts nINT while it's down). Leaving prev_a at the
    // blanket "released" above would turn that inherited press into a fresh edge
    // for the loop below and load a ROM before the list is even on screen —
    // START wants exactly that behaviour, A very much does not. Seeding BOTH
    // sides from the live pin means a held A is already accounted for: no edge
    // until the user actually presses it again in here.
    a = prev_a = gpio_read(IOX_B_A);
    // B leaves for the home screen, so it gets the same treatment: a B still
    // down on the way in (pressed through an in-game menu, say) is not a press.
    b = prev_b = gpio_read(IOX_B_B);

	// sleep_ms(3000);
	print_memory_usage();

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Idle-fade state for the launcher chrome (see ROM_SELECTOR_IDLE_FADE_*).
    // last_input_ms = wall-clock of the last button activity; chrome_opa =
    // the opacity currently applied to the bars + list (eased each loop).
    uint32_t last_input_ms = to_ms_since_boot(get_absolute_time());
    uint32_t last_fade_ms  = last_input_ms;
    lv_opa_t chrome_opa    = LV_OPA_COVER;

	while (true) {
		watchdog_update();   // power is latched for the whole picker session

		// Switch flipped off: power is latched, so this is our software window.
		if (!gpio_read(GPIO_SW_OUT)) rom_selector_leave();

		// The periodic timer flag fires regardless of ENABLE_BAT_MONITORING; we
		// always consume it to tick the top-bar clock (RTC read), and only run
		// the battery sampling when monitoring is enabled.
		if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_label);
        }
#if ENABLE_BAT_MONITORING
		if (low_power_shutdown) {
			// Persist settings + today's step total on battery-die too (matches gameplay).
			menu_power_off_save_settings();
			step_counter_sample();
			step_counter_save();
#if ENABLE_ESP
			bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
			sd_settle_for_power_off();
			release_power(); // Cut power hold
			sleep_ms(1);
			watchdog_disable();
            shutdown_screen(1500);
			shutdown_peripherals(true);
			sleep_ms(10);
		}
		battery_dead_park();
#endif
        select = gpio_read(GPIO_B_SELECT);
		bool iox_nint = gpio_read(GPIO_IOX_nINT);
		if (!iox_nint) {
			read_io_expander_states(0);
			up      = gpio_read(IOX_B_UP);
			down    = gpio_read(IOX_B_DOWN);
			left    = gpio_read(IOX_B_LEFT);
			right   = gpio_read(IOX_B_RIGHT);
			a       = gpio_read(IOX_B_A);
			b       = gpio_read(IOX_B_B);
			start   = gpio_read(IOX_B_START);
#if ENABLE_ESP
			// Service a Port1-sourced ESP event (BT doorbell) so it doesn't leave
			// nINT stuck asserted at the home screen (a Port0 button read won't
			// clear it). Detail is picked up by whichever app the user launches.
			esp_event_poll();
#endif
		}
#if ENABLE_ESP
		// Keep a connect in flight moving (boot sweep, or a post-sleep reconnect)
		// while the user browses ROMs.
		bt_service_idle();
#endif

		if (!start && prev_start) {   // just pressed
            if (show_settings) {
                mcp7940n_set_tm(RTC_I2C_PORT, &draft_tm);
                sync_aon_from_mcp7940n();   // keep SD file timestamps on the new time
                show_settings = false;
                draw_rom_list(list, filename, num_file, selected, page_start);
                update_status_label(status_label);
                update_bottom_bar(hint_left, hint_right, show_settings);
                ui_page_dots_update(page_dots, dots_page, !show_settings);
            } else {
                bool launched = false;
#if ENABLE_PSRAM && !ROM_FLASH
                if (last_filename_raw[0] != '\0') {
                    // START = resume: load the last ROM and force the auto-save
                    // state load (matches power-on hold-START behavior).
                    force_auto_load = true;
                    // Only "launched" if the WHOLE ROM made it. On a short read
                    // load_cart_rom_file has already freed the buffer, re-inited
                    // the card and brought the panel back, so we stay in the
                    // picker with a message instead of running a hole.
                    launched = load_cart_rom_file(last_filename_raw, true);
                    if (!launched && g_rom_load_missing) {
                        force_auto_load = false;
                        rom_resume_forget();
                        lv_label_set_text(hint_left,  "Game not found");
                        lv_label_set_text(hint_right, "");
                        hint_err_row = (int32_t)num_page * MAX_FILES + selected;
                        draw_rom_list(list, filename, num_file, selected, page_start);
                    } else if (!launched) {
                        force_auto_load = false;   // don't force a state load later
                        // A file turned down on purpose (GBA) says why, as A does
                        lv_label_set_text(hint_left,  g_rom_load_why ? g_rom_load_why : "SD read failed");
                        lv_label_set_text(hint_right, g_rom_load_why ? "" : "A: Retry");
                        hint_err_row = (int32_t)num_page * MAX_FILES + selected;
                        draw_rom_list(list, filename, num_file, selected, page_start);
                    }
                } else {
                    // The hint isn't offered, but START used to do nothing at
                    // all here, which reads as a hang.
                    lv_label_set_text(hint_left,  "Nothing to resume");
                    lv_label_set_text(hint_right, "");
                    hint_err_row = (int32_t)num_page * MAX_FILES + selected;
                }
#endif
                if (launched || ROM_FLASH) break;
            }
		}
		if (!a && prev_a) {
            if (!show_settings) {
#if ENABLE_CART_PORT
                if (rom_row_is_cart(filename[selected])) {
                    // Play Cartridge. Same contract as the load below: true
                    // means the ROM is in PSRAM and the session is set up, so
                    // leave exactly as an SD pick does. Anything else comes back
                    // here with the panel already on again.
                    const char *why = NULL;
                    if (cart_play_launch(&why)) break;
                    if (why) {
                        lv_label_set_text(hint_left,  why);
                        lv_label_set_text(hint_right, "A: Retry");
                        hint_err_row = (int32_t)num_page * MAX_FILES + selected;
                    } else {
                        // Backed out on purpose (B on the prompt or the dump):
                        // nothing went wrong, so nothing to report.
                        update_bottom_bar(hint_left, hint_right, show_settings);
                    }
                    draw_rom_list(list, filename, num_file, selected, page_start);
                    // The flow ran button loops of its own, so these are stale:
                    // re-read everything and make the live levels the edge
                    // memory NOW, before the handlers below this one run -- a
                    // press the flow consumed must not fire again here.
                    read_io_expander_states(0);
                    prev_up    = up    = gpio_read(IOX_B_UP);
                    prev_down  = down  = gpio_read(IOX_B_DOWN);
                    prev_left  = left  = gpio_read(IOX_B_LEFT);
                    prev_right = right = gpio_read(IOX_B_RIGHT);
                    prev_a     = a     = gpio_read(IOX_B_A);
                    prev_b     = b     = gpio_read(IOX_B_B);
                    prev_start = start = gpio_read(IOX_B_START);
                    prev_select = select = gpio_read(GPIO_B_SELECT);
                } else
#endif
                {
                /* copy the rom from the SD card to flash and start the game */
                printf("LOADING\n");
                if (load_cart_rom_file(filename[selected], true)) break;
                // Short/failed read: buffer freed, card re-inited, panel back.
                // Stay in the picker and say so rather than booting a hole.
                // A file turned down on purpose (GBA: not Emerald US, no
                // image) says why instead.
                lv_label_set_text(hint_left,  g_rom_load_why ? g_rom_load_why : "SD read failed");
                lv_label_set_text(hint_right, g_rom_load_why ? "" : "A: Retry");
                hint_err_row = (int32_t)num_page * MAX_FILES + selected;
                draw_rom_list(list, filename, num_file, selected, page_start);
                }
            }
		}
        if (!b && prev_b) {
            if (show_settings) {
                // The clock editor is a view inside the picker: B backs out of
                // it (unsaved, like Select) rather than leaving the app.
                show_settings = false;
                draw_rom_list(list, filename, num_file, selected, page_start);
                update_bottom_bar(hint_left, hint_right, show_settings);
                ui_page_dots_update(page_dots, dots_page, !show_settings);
            } else {
                // Home screen, like Photos. A failed battery resume falls back
                // into the picker with its one-shot flag still set (main.c only
                // consumes it once the picker returns); consume it here too, or
                // the save would boot straight back into that resume.
                battery_resume_pending = false;
                rom_selector_leave();
            }
        }
        if (!down && prev_down) {
            if (show_settings) {
                modify_draft_tm(&draft_tm, selected_date_value, -1);
            } else {
                if (selected + 1 < num_file) selected++;
                else selected = 0; // wrap around

                // scroll if selected goes beyond visible items
                if (selected >= page_start + VISIBLE_ITEMS) page_start++;
                else if (selected == 0) page_start = 0; // wrap
            }
            draw_rom_list(list, filename, num_file, selected, page_start);
        }

        if (!up && prev_up) {
            if (show_settings) {
                modify_draft_tm(&draft_tm, selected_date_value, +1);
            } else {
                if (selected == 0) selected = num_file - 1;
                else selected--;

                if (selected < page_start) page_start--;
                else if (selected == num_file - 1) page_start = (num_file > VISIBLE_ITEMS) ? num_file - VISIBLE_ITEMS : 0;
            }
            draw_rom_list(list, filename, num_file, selected, page_start);
        }

		if (!right && prev_right) {
            if (show_settings) {
                selected_date_value++;
                if (selected_date_value > 6) {
                    selected_date_value = 1;
                }
            } else {
                /* select the next page */
                num_page++;
                num_file=rom_file_selector_display_page(filename,num_page);
                if(num_file==0) {
                    /* no files in this page, go to the previous page */
                    num_page--;
                    num_file=rom_file_selector_display_page(filename,num_page);
                }
                /* select the first file */
                selected=0;
                // lv_label_set_text(title, filename[selected]);
                page_start = 0;
#if ROM_PAGE_DOTS_TEST
                if (dots_page + 1 < rom_pages) dots_page++;
#else
                dots_page = num_page;
#endif
            }
            draw_rom_list(list, filename, num_file, selected, page_start);
            ui_page_dots_update(page_dots, dots_page, !show_settings);

		}
		if (!left && prev_left) {
            if (show_settings) {
                selected_date_value--;
                if (selected_date_value < 1) {
                    selected_date_value = 6;
                }
            } else {
                if (num_page > 0) {
                    /* select the previous page */
                    num_page--;
                    num_file=rom_file_selector_display_page(filename,num_page);
                    /* select the first file */
                    selected=0;
                    // lv_label_set_text(title, filename[selected]);
                    page_start = 0;
                }
#if ROM_PAGE_DOTS_TEST
                if (dots_page > 0) dots_page--;
#else
                dots_page = num_page;
#endif
            }
            draw_rom_list(list, filename, num_file, selected, page_start);
            ui_page_dots_update(page_dots, dots_page, !show_settings);

		}

        if (!select && prev_select) {
            show_settings = !show_settings;
            if (show_settings) {
                mcp7940n_get_tm(RTC_I2C_PORT, &draft_tm);
            }
            draw_rom_list(list, filename, num_file, selected, page_start);
            update_bottom_bar(hint_left, hint_right, show_settings);
            ui_page_dots_update(page_dots, dots_page, !show_settings);
        }

        // An error hint the cursor has moved away from goes back to the normal
        // ones. The settings view draws its own hints, so leaving for it just
        // forgets the error.
        if (hint_err_row >= 0 &&
            (show_settings || (int32_t)num_page * MAX_FILES + selected != hint_err_row)) {
            if (!show_settings) update_bottom_bar(hint_left, hint_right, show_settings);
            hint_err_row = -1;
        }

		// Save states for edge detection
		prev_up = up;
		prev_down = down;
		prev_left = left;
		prev_right = right;
		prev_a = a;
		prev_b = b;
		prev_start = start;
        prev_select = select;

        // --- Idle fade of the launcher chrome over the game backdrop ---
        // Any button held or pressed counts as activity and keeps the bars +
        // list fully opaque; after ROM_SELECTOR_IDLE_FADE_MS of stillness they
        // ease down to ROM_SELECTOR_IDLE_FADE_OPA so the game shows through.
        // Settings view stays fully opaque (you're actively editing there).
        if (g_rom_selector_has_bg) {
            uint32_t now_ms = to_ms_since_boot(get_absolute_time());
            bool any_pressed = !(up && down && left && right && a && b && start && select);
            if (any_pressed) last_input_ms = now_ms;

            lv_opa_t target = (!show_settings &&
                               (now_ms - last_input_ms) >= ROM_SELECTOR_IDLE_FADE_MS)
                                  ? ROM_SELECTOR_IDLE_FADE_OPA : LV_OPA_COVER;

            if (chrome_opa != target) {
                // Frame-rate independent ease: cover the full 0..255 opacity
                // range in ROM_SELECTOR_FADE_MS, scaled by real time elapsed.
                uint32_t dt = now_ms - last_fade_ms;
                int step = (int)((dt * 255U) / ROM_SELECTOR_FADE_MS);
                if (step < 1) step = 1;
                if (chrome_opa < target) {
                    chrome_opa = (chrome_opa + step >= target)
                                   ? target : (lv_opa_t)(chrome_opa + step);
                } else {
                    chrome_opa = (chrome_opa - step <= target)
                                   ? target : (lv_opa_t)(chrome_opa - step);
                }
                lv_obj_set_style_opa(top_bar,  chrome_opa, 0);
                lv_obj_set_style_opa(hint_bar, chrome_opa, 0);
                lv_obj_set_style_opa(list,     chrome_opa, 0);
            }
            last_fade_ms = now_ms;
        }

		// in a 1ms timer interrupt or loop
		lv_tick_inc(5);
		lv_timer_handler();
		sleep_ms(3);
	}

    ui_page_dots_free(&page_dots);

    // Clear the bg-loaded flag on exit so create_top_bar / create_bottom_bar /
    // draw_rom_list don't carry the rom-selector's bg-styled look into the
    // in-game menu (or any other LVGL screen that reuses these helpers).
    g_rom_selector_has_bg = false;
}

#endif

// MARK: SETTINGS
// --- System settings ---

// Apps shown on the home/launcher carousel, in left-to-right order. This enum
// IS the carousel order — the launcher's label/hint/icon tables are keyed by
// these values — so reordering the apps means editing only this list. The
// values are persisted as last_used_app, so a reorder makes an already-saved
// value name a different app once, until the next launch re-saves it.
typedef enum {
    APP_GAMES    = 0,
    APP_MUSIC    = 1,
    APP_ALARM    = 2,
    APP_PHOTOS   = 3,
    // Notes went in right after Photos (Peter, 2026-12-01) -- inserted, not
    // appended, the same call as APP_CART: every app after it moved up one, so
    // one boot per card reads a stale last_used_app / hidden-apps bit as the
    // neighbouring app before re-saving. docs/notes-app.md §7.
    APP_NOTES    = 4,
    APP_STEPS    = 5,
    APP_GMETER   = 6,
    APP_CART     = 7,
    APP_TRANSFER = 8,
    APP_SETTINGS = 9,
    APP_COUNT    = 10
} launcher_app_t;

// Display names, keyed by the enum above. Shared so the launcher carousel and
// the Settings app's "Hide Apps" rows can never drift apart — add an app to the
// enum and both screens pick the name up from here.
static const char *const launcher_app_names[APP_COUNT] = {
    "Games", "Music", "Alarm", "Photos", "Notes", "Steps", "G-Meter", "Cart",
    "Transfer", "Settings"
};

typedef struct {
    uint32_t magic;
    // Brightness fields hold a LEVEL INDEX (resolution-independent), not a raw duty,
    // when bright_fmt==1 (see below). lcd/power index the 16-step display curve
    // (brightness_levels[]), button indexes the 6-step button curve. Legacy files
    // (bright_fmt==0) stored an old 0..255 duty here and are migrated on read.
    uint8_t lcd_brightness;       // DAY profile (level index)
    uint8_t button_brightness;    // DAY profile (level index)
    uint8_t power_brightness;     // DAY profile (level index)
    int8_t selected_palette;
    uint8_t wash_out_level;
    char last_filename_raw[FILENAME_MAX_LEN];
    bool auto_load_state;
    uint8_t crt_mode;
    bool battery_resume_pending;
    uint8_t last_used_app;   // launcher_app_t; appended (old files fail size check -> defaults)
    // --- Night profile (appended; legacy files default these on read) ---
    uint8_t night_lcd_brightness;
    uint8_t night_button_brightness;
    uint8_t night_power_brightness;
    uint8_t night_mode;        // night_mode_t: 0=Auto, 1=On, 2=Off
    uint8_t night_start_hour;  // 0-23, default 19
    uint8_t night_end_hour;    // 0-23, default 7
    // --- Night warmth (appended after the night block; tolerant read defaults it) ---
    uint8_t night_warmth;      // 0..255 GBC warm-tint level, default 96
    // Was night_reserved0: forces sizeof to grow past the previous 276-byte layout
    // so a size-based tolerant read can actually tell warmth-aware files apart
    // (without it, night_warmth would land in the old struct's trailing padding
    // and old files would read a garbage warmth). Every file that has it wrote it
    // as 0 (zero-init), so each flag here must mean "not the default".
    uint8_t game_flags;
#define SETTINGS_GAME_GBA_ORIGINAL 0x01  // !g_gba_tall_view (Emerald's 10:9 View off: the game's own 240x160)
#define SETTINGS_GAME_GBA_ZOOM     0x06  // g_gba_zoom << 1 (Emerald's overworld Zoom: 0 off, 1 1.5x, 2 2x)
    // --- Display offset + battery monitoring (appended; tolerant read defaults
    // these for older files). ---
    uint8_t top_padding;       // vertical display offset, 0..TOP_PADDING_MAX, default TOP_PADDING (6)
    // Reserved bytes: the pre-offset layout was 280 bytes (277 used + 3 trailing
    // padding for the uint32_t magic). top_padding alone would land inside that
    // old padding, so a legacy 280-byte file would read it as the zeroed padding
    // (offset 0) and has_disp couldn't tell it apart. These THREE spares push
    // sizeof to 284 so the size-based tolerant read distinguishes offset-aware
    // files. Spare for future appended fields.
    // always_on repurposes the first spare: 0/1 Music "Always-On Display" flag.
    // Existing 284-byte files wrote this as 0 (zero-init), so they read back as
    // off — exactly the default — with no new tolerant-read tier needed.
    uint8_t always_on;        // g_mp3_always_on: 0=sleep on idle, 1=dim+stay on
    // Repurposed from disp_reserved1: brightness storage format. 0 = legacy raw
    // 0..255 duty (any file written before the 16-bit/level-index change, which
    // zero-inited this byte); 1 = the six brightness_* fields hold level indices.
    // Files too short to include this byte are treated as format 0 (legacy).
    uint8_t bright_fmt;
    // Repurposed from disp_reserved2: idle check-in ENABLE bit (universal, covers
    // both Music and Game). Stored as an "enabled" flag so existing 284-byte
    // files — which zero-inited this byte — read back as 0 = OFF, the default.
    uint8_t idle_flags;
#define SETTINGS_IDLE_ENABLED   0x01
#define SETTINGS_POCKET_ENABLED 0x02   // g_pocket_detect (IMU pocket detection)
#define SETTINGS_TWISTMENU_ENABLED 0x04  // g_imu_menu_gesture (twist-to-menu gesture)
// INVERTED on purpose: the power-on chime defaults to ON, and every existing
// file zeroed this byte, so the bit has to mean DISABLED for those files to read
// back as "chime on". (The three flags above default to off, hence "enabled".)
#define SETTINGS_CHIME_DISABLED    0x08  // !g_startup_chime (power-on chime off)
// Also INVERTED, and for the same reason as the chime: Gen 2 clock sync defaults
// to ON, so a zeroed byte in an existing file must read back as enabled.
#define SETTINGS_GEN2SYNC_DISABLED 0x10  // !g_gen2_auto_clock (Gen 2 clock sync off)
// INVERTED too: the tilt-left camera screenshot defaults to ON.
#define SETTINGS_CAMSS_DISABLED    0x20  // !g_cam_screenshot (Tilt Left+A to SS off)
// Not inverted: defaults off. Belongs to the game last_filename_raw names.
#define SETTINGS_TILT_RESUME       0x40  // g_resume_tilt != TILT_OFF (resume game had Tilt D-Pad on)
#define SETTINGS_TILT_RESUME_UD    0x80  // g_resume_tilt == TILT_STEER_UD
    // Home-screen app visibility bitmask (g_hidden_apps): bit N = launcher_app_t
    // N is HIDDEN. Lands in the 284-byte layout's TRAILING PADDING, so sizeof
    // doesn't move and no new tolerant-read tier is needed: existing files wrote
    // this byte as 0 (the struct is always zero-initialised before it's filled),
    // which reads back as "nothing hidden" — exactly the default.
    uint8_t hidden_apps;      // mask bits 0-7
    // APP_CART pushed the mask past 8 apps. This is the HIGH BYTE of that mask,
    // and it is two uint8_t rather than one uint16_t DELIBERATELY: hidden_apps
    // sits at offset 281, which is odd, so a uint16_t there would be padded to
    // 282 and every existing file's byte 281 would stop being read as the mask —
    // silently resetting everyone's hidden apps to "all shown". Keeping the low
    // byte where it is costs one shift and preserves every card in the field.
    // Byte 282 is more of the same trailing padding, so it too reads back 0 on an
    // existing file, and sizeof stays 284.
    uint8_t hidden_apps_hi;   // mask bits 8-15
} system_settings_t;
// Lock the low byte in place: the whole point of splitting the mask across two
// bytes is that this offset never moves. If a future appended field shifts it,
// every system.bin in the field silently loses its hidden-apps choices.
_Static_assert(offsetof(system_settings_t, hidden_apps) == 281,
               "hidden_apps must stay at byte 281 or existing system.bin files misread it");
// Lock the layout: must be strictly larger than the pre-offset 280-byte file so
// read_system_settings()'s has_disp size check can default legacy files instead
// of reading top_padding out of the old trailing padding.
_Static_assert(sizeof(system_settings_t) == 284,
               "system_settings_t must be 284 bytes (grown past the 280-byte pre-offset layout)");

system_settings_t g_saved_settings = {0};

typedef struct {
    uint32_t magic;
    char last_filename[FILENAME_MAX_LEN];
    uint8_t battery_slot;
    uint8_t state_slot;
} rom_settings_t;

#define SYSTEM_MAGIC 0xCAFEBABE
#define ROM_MAGIC    0xA5A5A5A5

// --- Helpers ---
static bool ensure_settings_dir(void) {
    FRESULT fr;
    DIR dir;
    fr = f_opendir(&dir, SETTINGS_DIR);
    if (fr == FR_NO_PATH) {
        fr = f_mkdir(SETTINGS_DIR);
        if (fr != FR_OK) {
            printf("E Failed to create settings dir: %s (%d)\n", FRESULT_str(fr), fr);
            return false;
        }
    } else if (fr != FR_OK) {
        printf("E Failed to open settings dir: %s (%d)\n", FRESULT_str(fr), fr);
        return false;
    } else {
        f_closedir(&dir);
    }
    return true;
}

// Brightness persistence helpers. Settings store a resolution-independent LEVEL
// INDEX (bright_fmt==1) rather than a raw duty, so changing the PWM resolution never
// touches saved files. lcd/power use the 16-step display curve, button the 6-step
// curve. Legacy files (bright_fmt==0) hold an old 0..255 duty; migrate by scaling to
// the new range (×LED_SCALE) and snapping to the nearest current curve level.
static inline uint16_t persist_legacy_disp_to_duty(uint8_t old) {
    return index_to_brightness(brightness_to_index((uint16_t)((uint32_t)old * LED_SCALE)));
}
static inline uint16_t persist_legacy_btn_to_duty(uint8_t old) {
    return index_to_button_brightness(button_brightness_to_index((uint16_t)((uint32_t)old * LED_SCALE)));
}

// Build a full system_settings_t from the live (active-profile) brightness
// params plus the stored inactive profile + night-schedule globals.
// The active profile's fresh values are the params (= live duty cycles); the
// other profile is preserved from g_day_brightness / g_night_brightness.
// Duties are converted to level indices for storage (bright_fmt = 1).
static system_settings_t make_system_settings(uint16_t lcd_brightness,
                                              uint16_t button_brightness,
                                              uint16_t power_brightness,
                                              int8_t selected_palette,
                                              uint8_t wash_out_level,
                                              const char *last_filename_raw,
                                              bool auto_load_state,
                                              uint8_t in_crt_mode,
                                              bool battery_resume_pending,
                                              uint8_t last_used_app) {
    uint16_t day[3], night[3];   // live 16-bit duties
    if (g_active_profile == NIGHT_PROFILE_NIGHT) {
        night[0] = lcd_brightness; night[1] = button_brightness; night[2] = power_brightness;
        day[0] = g_day_brightness[0]; day[1] = g_day_brightness[1]; day[2] = g_day_brightness[2];
    } else {
        day[0] = lcd_brightness; day[1] = button_brightness; day[2] = power_brightness;
        night[0] = g_night_brightness[0]; night[1] = g_night_brightness[1]; night[2] = g_night_brightness[2];
    }

    system_settings_t s = {
        .magic = SYSTEM_MAGIC,
        .lcd_brightness    = (uint8_t)brightness_to_index(day[0]),
        .button_brightness = (uint8_t)button_brightness_to_index(day[1]),
        .power_brightness  = (uint8_t)brightness_to_index(day[2]),
        .selected_palette = selected_palette,
        .wash_out_level = wash_out_level,
        .auto_load_state = auto_load_state,
        .crt_mode = in_crt_mode,
        .battery_resume_pending = battery_resume_pending,
        .last_used_app = last_used_app,
        .night_lcd_brightness    = (uint8_t)brightness_to_index(night[0]),
        .night_button_brightness = (uint8_t)button_brightness_to_index(night[1]),
        .night_power_brightness  = (uint8_t)brightness_to_index(night[2]),
        .night_mode = g_night_mode,
        .night_start_hour = g_night_start_hour,
        .night_end_hour = g_night_end_hour,
        .night_warmth = night_warmth_setting,
        .game_flags = (uint8_t)((g_gba_tall_view ? 0 : SETTINGS_GAME_GBA_ORIGINAL) |
                                ((g_gba_zoom << 1) & SETTINGS_GAME_GBA_ZOOM)),
        .top_padding = (uint8_t)(g_top_padding > TOP_PADDING_MAX ? TOP_PADDING_MAX : g_top_padding),
        .always_on = g_mp3_always_on ? 1 : 0,
        .bright_fmt = 1,   // brightness_* fields are level indices
        .idle_flags = (uint8_t)((g_idle_checkin ? SETTINGS_IDLE_ENABLED : 0) |
                                (g_pocket_detect ? SETTINGS_POCKET_ENABLED : 0) |
                                (g_imu_menu_gesture ? SETTINGS_TWISTMENU_ENABLED : 0) |
                                (g_startup_chime ? 0 : SETTINGS_CHIME_DISABLED) |
                                (g_gen2_auto_clock ? 0 : SETTINGS_GEN2SYNC_DISABLED) |
                                (g_cam_screenshot ? 0 : SETTINGS_CAMSS_DISABLED) |
                                (g_resume_tilt != TILT_OFF ? SETTINGS_TILT_RESUME : 0) |
                                (g_resume_tilt == TILT_STEER_UD ? SETTINGS_TILT_RESUME_UD : 0)),
        // Settings can never be hidden (see g_hidden_apps) — mask its bit off on
        // the way out so a stale/garbage file can't persist an unreachable state.
        .hidden_apps    = (uint8_t)((g_hidden_apps & ~(1u << APP_SETTINGS)) & 0xFFu),
        .hidden_apps_hi = (uint8_t)((g_hidden_apps & ~(1u << APP_SETTINGS)) >> 8),
    };
    strncpy(s.last_filename_raw, last_filename_raw, FILENAME_MAX_LEN);
    s.last_filename_raw[FILENAME_MAX_LEN - 1] = '\0';
    return s;
}

// --- System settings ---
bool read_system_settings(uint16_t *lcd_brightness, uint16_t *button_brightness,
                          uint16_t *power_brightness, int8_t *selected_palette,
                          uint8_t *wash_out_level, char last_filename_raw[FILENAME_MAX_LEN],
                          bool *auto_load_state, uint8_t *out_crt_mode,
                          bool *battery_resume_pending,
                          uint8_t *out_last_used_app) {
    FIL fil;
    UINT br;
    system_settings_t s = {0};

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) return false;

    fr = f_open(&fil, SYSTEM_FILE_PATH, FA_READ);
    if (fr != FR_OK) {
        f_unmount(pSD->pcName);
        return false;
    }

    fr = f_read(&fil, &s, sizeof(s), &br);
    f_close(&fil);
    f_unmount(pSD->pcName);

    // Tolerant read: accept legacy files written before the night-profile block
    // was appended (they are shorter). Require everything through last_used_app
    // to be present; default the night fields when they are absent.
    const UINT legacy_size = (UINT)offsetof(system_settings_t, night_lcd_brightness);
    if (fr != FR_OK || s.magic != SYSTEM_MAGIC || br < legacy_size) return false;

    // Two-tier tolerant read: the night block and the (later) night_warmth field
    // were appended at different times, so check each independently — otherwise
    // adding night_warmth would make older night-block files look "short" and
    // silently reset their night schedule.
    bool has_night  = (br >= (UINT)offsetof(system_settings_t, night_warmth));
    // has_warmth threshold = offsetof(top_padding), which equals the OLD struct
    // size (through game_flags, was night_reserved0) — so warmth-aware files predating the display
    // offset block still read their warmth correctly instead of being reset.
    bool has_warmth = (br >= (UINT)offsetof(system_settings_t, top_padding));
    bool has_disp   = (br >= sizeof(s));
    // Brightness storage format: indices (1) vs legacy raw 0..255 duty (0). The flag
    // lives in the display block, so any file too short to include it is legacy.
    bool bright_is_index = (has_disp && s.bright_fmt == 1);
    if (!has_night) {
        // Legacy file: default the night profile to the Auto schedule. (Night
        // brightness is defaulted below in the duty-conversion step.)
        s.night_mode       = NIGHT_MODE_AUTO;
        s.night_start_hour = 19;
        s.night_end_hour   = 7;
    } else {
        // Validate ranges; fall back to defaults on garbage.
        if (s.night_mode >= NIGHT_MODE_COUNT) s.night_mode = NIGHT_MODE_AUTO;
        if (s.night_start_hour > 23) s.night_start_hour = 19;
        if (s.night_end_hour   > 23) s.night_end_hour   = 7;
    }
    if (!has_warmth) {
        s.night_warmth = 96;   // default warmth for files predating the slider
        s.game_flags   = 0;    // (the same block) every game flag at its default
    }
    if (!has_disp) {
        // Files predating the display-offset block: default the offset and the
        // always-on flag (the latter lives in the same appended block). The idle
        // check-in flags live in the same block too; 0 = both OFF (default) --
        // and 0 is also "startup chime ON", which is why that bit is stored
        // inverted (SETTINGS_CHIME_DISABLED).
        s.top_padding = TOP_PADDING;
        s.always_on   = 0;
        s.idle_flags  = 0;
        s.hidden_apps = 0;   // every app shown
        s.hidden_apps_hi = 0;
    } else {
        if (s.top_padding > TOP_PADDING_MAX) s.top_padding = TOP_PADDING;
    }

    // Convert stored brightness -> live 16-bit duty (index lookup, or migrate a
    // legacy raw duty). Night brightness defaults to the factory L4/L2 when absent.
    uint16_t day_lcd, day_btn, day_pwr, night_lcd, night_btn, night_pwr;
    if (bright_is_index) {
        day_lcd = index_to_brightness(s.lcd_brightness);
        day_btn = index_to_button_brightness(s.button_brightness);
        day_pwr = index_to_brightness(s.power_brightness);
    } else {
        day_lcd = persist_legacy_disp_to_duty(s.lcd_brightness);
        day_btn = persist_legacy_btn_to_duty(s.button_brightness);
        day_pwr = persist_legacy_disp_to_duty(s.power_brightness);
    }
    if (!has_night) {
        night_lcd = NIGHT_DEFAULT_LCD_DC;   // already a 16-bit duty
        night_btn = NIGHT_DEFAULT_BTN_DC;
        night_pwr = NIGHT_DEFAULT_LCD_DC;
    } else if (bright_is_index) {
        night_lcd = index_to_brightness(s.night_lcd_brightness);
        night_btn = index_to_button_brightness(s.night_button_brightness);
        night_pwr = index_to_brightness(s.night_power_brightness);
    } else {
        night_lcd = persist_legacy_disp_to_duty(s.night_lcd_brightness);
        night_btn = persist_legacy_btn_to_duty(s.night_button_brightness);
        night_pwr = persist_legacy_disp_to_duty(s.night_power_brightness);
    }

    // Copy to output params (DAY profile = live values applied at boot)
    *lcd_brightness    = day_lcd;
    *button_brightness = day_btn;
    *power_brightness  = day_pwr;
    *selected_palette  = s.selected_palette;
    *wash_out_level    = s.wash_out_level;
    strncpy(last_filename_raw, s.last_filename_raw, FILENAME_MAX_LEN);
    last_filename_raw[FILENAME_MAX_LEN - 1] = '\0'; // ensure null termination
    *auto_load_state   = s.auto_load_state;
    *out_crt_mode      = s.crt_mode;
    *battery_resume_pending = s.battery_resume_pending;
    if (out_last_used_app) *out_last_used_app = s.last_used_app;

    // Populate night-profile runtime globals (live 16-bit duties).
    g_day_brightness[0]   = day_lcd;
    g_day_brightness[1]   = day_btn;
    g_day_brightness[2]   = day_pwr;
    g_night_brightness[0] = night_lcd;
    g_night_brightness[1] = night_btn;
    g_night_brightness[2] = night_pwr;
    g_night_mode          = s.night_mode;
    g_night_start_hour    = s.night_start_hour;
    g_night_end_hour      = s.night_end_hour;
    night_warmth_setting  = s.night_warmth;
    g_gba_tall_view       = (s.game_flags & SETTINGS_GAME_GBA_ORIGINAL) == 0;
    g_gba_zoom            = (uint8_t)((s.game_flags & SETTINGS_GAME_GBA_ZOOM) >> 1);
    if (g_gba_zoom > 2) g_gba_zoom = 0;   // (3: no such zoom)
    g_top_padding         = s.top_padding;
    g_mp3_always_on       = (s.always_on != 0);
    g_idle_checkin        = (s.idle_flags & SETTINGS_IDLE_ENABLED) != 0;
    g_pocket_detect       = (s.idle_flags & SETTINGS_POCKET_ENABLED) != 0;
    g_imu_menu_gesture    = (s.idle_flags & SETTINGS_TWISTMENU_ENABLED) != 0;
    g_startup_chime       = (s.idle_flags & SETTINGS_CHIME_DISABLED) == 0;
    g_gen2_auto_clock     = (s.idle_flags & SETTINGS_GEN2SYNC_DISABLED) == 0;
    g_cam_screenshot      = (s.idle_flags & SETTINGS_CAMSS_DISABLED) == 0;
    g_resume_tilt         = !(s.idle_flags & SETTINGS_TILT_RESUME)   ? TILT_OFF
                          : (s.idle_flags & SETTINGS_TILT_RESUME_UD) ? TILT_STEER_UD : TILT_STEER;
    // Clamp to real apps and force Settings visible: the launcher walks this mask
    // to build its carousel, so a bit for an app that no longer exists (or for
    // Settings itself) would hide a slot the user can't get back. Done on the
    // RECOMBINED 16-bit value: `(1u << APP_COUNT) - 1` is 0x3FF now that Notes
    // and Cart exist, which does not fit the uint8_t halves and would truncate
    // to 0xFF.
    {
        const uint16_t mask = (uint16_t)(((1u << APP_COUNT) - 1u) & ~(1u << APP_SETTINGS));
        uint16_t hidden = (uint16_t)(s.hidden_apps | ((uint16_t)s.hidden_apps_hi << 8));
        hidden &= mask;
        s.hidden_apps    = (uint8_t)(hidden & 0xFFu);
        s.hidden_apps_hi = (uint8_t)(hidden >> 8);
        g_hidden_apps    = hidden;
    }

    // Normalize the struct's brightness fields to the index format so g_saved_settings
    // matches what a fresh make_system_settings() produces (no spurious migration save
    // unless something actually changed).
    s.lcd_brightness          = (uint8_t)brightness_to_index(day_lcd);
    s.button_brightness       = (uint8_t)button_brightness_to_index(day_btn);
    s.power_brightness        = (uint8_t)brightness_to_index(day_pwr);
    s.night_lcd_brightness    = (uint8_t)brightness_to_index(night_lcd);
    s.night_button_brightness = (uint8_t)button_brightness_to_index(night_btn);
    s.night_power_brightness  = (uint8_t)brightness_to_index(night_pwr);
    s.bright_fmt = 1;
    g_saved_settings = s;

    return true;
}

void save_system_settings(uint16_t lcd_brightness, uint16_t button_brightness,
                          uint16_t power_brightness, int8_t selected_palette,
                          uint8_t wash_out_level, char last_filename_raw[FILENAME_MAX_LEN],
                          bool auto_load_state, uint8_t in_crt_mode,
                          bool battery_resume_pending,
                          uint8_t last_used_app,
                          bool hold_sd_busy) {

    shutdown_lcd(false, false);

    system_settings_t s = make_system_settings(lcd_brightness, button_brightness,
                                               power_brightness, selected_palette,
                                               wash_out_level, last_filename_raw,
                                               auto_load_state, in_crt_mode,
                                               battery_resume_pending, last_used_app);

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        if (!hold_sd_busy) start_lcd(false, false);
        return;
    }

    if (!ensure_settings_dir()) {
        f_unmount(pSD->pcName);
        if (!hold_sd_busy) start_lcd(false, false);
        return;
    }

    FIL fil;
    fr = f_open(&fil, SYSTEM_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr == FR_OK) {
        UINT bw;
        f_write(&fil, &s, sizeof(s), &bw);
        f_close(&fil);
        printf("I Saved system settings (%u bytes)\n", bw);
    } else {
        printf("E f_open system settings: %s (%d)\n", FRESULT_str(fr), fr);
    }

    f_unmount(pSD->pcName);
    if (!hold_sd_busy)
        start_lcd(false, false);
}

static inline bool system_settings_equal(const system_settings_t *a, const system_settings_t *b) {
    return a->lcd_brightness     == b->lcd_brightness &&
           a->button_brightness  == b->button_brightness &&
           a->power_brightness   == b->power_brightness &&
           a->selected_palette   == b->selected_palette &&
           a->wash_out_level     == b->wash_out_level &&
           a->auto_load_state    == b->auto_load_state &&
           a->crt_mode           == b->crt_mode &&
           a->battery_resume_pending == b->battery_resume_pending &&
           a->last_used_app      == b->last_used_app &&
           a->night_lcd_brightness    == b->night_lcd_brightness &&
           a->night_button_brightness == b->night_button_brightness &&
           a->night_power_brightness  == b->night_power_brightness &&
           a->night_mode         == b->night_mode &&
           a->night_start_hour   == b->night_start_hour &&
           a->night_end_hour     == b->night_end_hour &&
           a->night_warmth       == b->night_warmth &&
           a->game_flags         == b->game_flags &&   // 10:9 View + Zoom (GBA): missing, a toggle alone was never written
           a->top_padding        == b->top_padding &&
           a->always_on          == b->always_on &&
           a->idle_flags         == b->idle_flags &&
           a->hidden_apps        == b->hidden_apps &&
           a->hidden_apps_hi     == b->hidden_apps_hi &&
           strncmp(a->last_filename_raw, b->last_filename_raw, FILENAME_MAX_LEN) == 0;
}

// ============================================================================
// Boot log (boot_stage.h): if the last run ended in a watchdog timeout or a
// hardfault, append one line saying where. Call once per boot, after
// sd_boot_gate() has proven the card. A clean boot writes nothing.
// ============================================================================
#include "pico/aon_timer.h"

#define BOOT_LOG_PATH     SETTINGS_DIR "/boot_log.txt"
#define BOOT_LOG_MAX_SIZE (64u * 1024u)   // past this, start the file over

void boot_log_flush(void) {
	const boot_prev_t p = g_boot_prev;
	// init_i2c() found a slave holding the bus: worth a line even after a clean
	// power-up, since it's the direct evidence for the stuck-bus boot loop.
	const bool bus = (g_i2c_boot_bus != I2C_BUS_FREE);
	// ...and a slave grabbing it later in THIS boot, before this line: the
	// AUDIO_EN check in main(), or any transfer that failed on a held line.
	const bool held = (g_i2c_held_count != 0);
	if (p.kind == BOOT_PREV_CLEAN && !bus && !held) return;

	char line[200];
	char when[24] = "????-??-?? ??:??:??";   // AON timer not running = RTC unreadable
	struct tm t;
	if (aon_timer_get_time_calendar(&t))
		snprintf(when, sizeof(when), "%04d-%02d-%02d %02d:%02d:%02d",
		         t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
	int n;
	if (p.kind == BOOT_PREV_FAULT)
		n = snprintf(line, sizeof(line), "%s  FAULT  stage=%s (%u)  pc=0x%08lX  core=%u",
		             when, boot_stage_name(p.stage), p.stage, (unsigned long)p.pc, p.core);
	else if (p.kind == BOOT_PREV_CLEAN)
		n = snprintf(line, sizeof(line), "%s  I2C   ", when);
	else   // HANG or CUT. A CUT's time is when power came back, not when it stopped.
		n = snprintf(line, sizeof(line), "%s  %-5s  stage=%s (%u)",
		             when, boot_prev_kind_name(p.kind), boot_stage_name(p.stage), p.stage);
	if (bus && n > 0 && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - (size_t)n, "  i2c bus stuck at boot: %s",
		              g_i2c_boot_bus == I2C_BUS_CLEARED ? "cleared" : "STILL STUCK");
	if (held && n > 0 && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - (size_t)n, "  i2c held at %s (%s%s): %s x%lu",
		              boot_stage_name(g_i2c_held_stage),
		              (g_i2c_held_lines & I2C_HELD_SDA) ? "SDA" : "",
		              (g_i2c_held_lines & I2C_HELD_SCL) ? " SCL" : "",
		              g_i2c_held_result == I2C_BUS_STILL_STUCK ? "STILL STUCK" : "cleared",
		              (unsigned long)g_i2c_held_count);
	if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n] = '\n';
	line[n + 1] = '\0';
	printf("[BOOTLOG] %s", line);

	// The last boot hung WRITING this log: don't walk into it again, or a card
	// that is slow to append becomes a reboot loop. The serial print is all it gets.
	if (p.stage == BS_BOOT_LOG) return;

	// sd_probe()'s window: an append can have to search the FAT for a free cluster,
	// which can outlast the 750ms boot window on a big card.
	watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
	hold_power();   // a switch-off mid-append must not cut the card mid-write

	sd_card_t *pSD = sd_get_by_num(0);
	if (f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
		if (ensure_settings_dir()) {
			FIL fil;
			FILINFO fno;
			const BYTE mode = (f_stat(BOOT_LOG_PATH, &fno) == FR_OK && fno.fsize > BOOT_LOG_MAX_SIZE)
			                  ? (FA_CREATE_ALWAYS | FA_WRITE) : (FA_OPEN_APPEND | FA_WRITE);
			FRESULT fr = f_open(&fil, BOOT_LOG_PATH, mode);
			if (fr == FR_OK) {
				UINT bw;
				f_write(&fil, line, (UINT)strlen(line), &bw);
				f_close(&fil);
			} else {
				printf("E f_open boot log: %s (%d)\n", FRESULT_str(fr), fr);
			}
		}
		f_unmount(pSD->pcName);
	}

	if (!gpio_read(GPIO_SW_OUT)) sd_settle_for_power_off();   // letting go cuts Vcc
	release_power();
	watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);         // back to the boot tail's window
}

void save_system_settings_if_changed(uint16_t lcd_brightness, uint16_t button_brightness,
                                     uint16_t power_brightness, int8_t selected_palette,
                                     uint8_t wash_out_level, char last_filename_raw[FILENAME_MAX_LEN],
                                     bool auto_load_state, uint8_t in_crt_mode,
                                     bool battery_resume_pending,
                                     uint8_t last_used_app,
                                     bool hold_sd_busy) {

	system_settings_t current = make_system_settings(lcd_brightness, button_brightness,
                                                     power_brightness, selected_palette,
                                                     wash_out_level, last_filename_raw,
                                                     auto_load_state, in_crt_mode,
                                                     battery_resume_pending, last_used_app);

    if (!system_settings_equal(&g_saved_settings, &current)) {
        printf("Settings changed, saving...\n");
        save_system_settings(lcd_brightness,
                             button_brightness,
                             power_brightness,
                             selected_palette,
                             wash_out_level,
                             last_filename_raw,
                             auto_load_state,
                             in_crt_mode,
                             battery_resume_pending,
                             last_used_app,
                             hold_sd_busy);
        g_saved_settings = current;
    }
}

// The nap's mark (SLEEP_NAP_MARK_PATH, near the top): the game and its tilt,
// what in_game_save_auto_state would have put in the resume pointer. Written
// last by sleep's save, panel already down (hold_sd_busy contract).
static void sleep_nap_mark_write(bool hold_sd_busy) {
    shutdown_lcd(false, false);
    sd_card_t *pSD = sd_get_by_num(0);
    if (active_rom_filename && active_rom_filename[0] &&
        f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
        FIL fil;
        if (ensure_settings_dir() &&
            f_open(&fil, SLEEP_NAP_MARK_PATH, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
            const uint8_t tilt = g_tilt_dpad;
            const UINT n = (UINT)strnlen(active_rom_filename, FILENAME_MAX_LEN - 1) + 1;   // with its NUL
            UINT bw1 = 0, bw2 = 0;
            f_write(&fil, &tilt, 1, &bw1);
            f_write(&fil, active_rom_filename, n, &bw2);
            f_close(&fil);
            printf("%s sleep mark: %s\n", bw1 + bw2 == n + 1 ? "I" : "E", active_rom_filename);
        }
        f_unmount(pSD->pcName);
    }
    if (!hold_sd_busy) start_lcd(false, false);
}

// Boot, right after read_system_settings(): a nap mark still on the card is a
// nap the session never came back from. Leave the card as a switch-off while
// playing would have: the game's backups promoted (with its picker frame) and
// the resume pointer + tilt on it -- written to system.bin NOW, since a later
// power-off from some apps never writes it. Only for a game that then has a
// state0.sta: Start = Resume always lands on one. system.bin is patched in
// place (pointer + idle_flags only): save_system_settings() needs the panel
// and core1, neither up yet. No LCD calls here.
//
// The boot watchdog is 750 ms and this is ~30 card ops, so it pets the dog
// between steps (2026-12-02: unpetted, it rebooted mid-way, twice). Every step
// is safe to run again, so the mark goes LAST: a boot cut short part way does
// the rest next time. Except when this very step hung or faulted last boot --
// then the mark is dropped unread, so a card that hangs here can't boot-loop.
static void sleep_nap_adopt(bool settings_ok) {
    if (!last_filename_raw) return;
    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) return;

    FIL fil;
    if (f_open(&fil, SLEEP_NAP_MARK_PATH, FA_READ) != FR_OK) {   // the normal case: none
        f_unmount(pSD->pcName);
        return;
    }
    static uint8_t mark[1 + FILENAME_MAX_LEN];
    UINT br = 0;
    if (f_read(&fil, mark, sizeof(mark), &br) != FR_OK) br = 0;
    f_close(&fil);
    watchdog_update();

    const char *rom = (const char *)mark + 1;
    const bool retried_badly = g_boot_prev.stage == BS_SLEEP_NAP &&
                               (g_boot_prev.kind == BOOT_PREV_HANG || g_boot_prev.kind == BOOT_PREV_FAULT);
    if (retried_badly || br < 2 || !memchr(rom, 0, br - 1) || !rom[0]) {
        f_unlink(SLEEP_NAP_MARK_PATH);
        printf("W sleep mark %s -- dropped\n", retried_badly ? "hung last boot" : "unreadable");
        f_unmount(pSD->pcName);
        return;
    }

    const emu_sys_t prev_sys = g_emu_sys;
    char *prev = (char *)malloc(FILENAME_MAX_LEN + 2 * PATH_MAX_LEN);
    if (!prev) {
        f_unmount(pSD->pcName);
        return;
    }
    char *path = prev + FILENAME_MAX_LEN;
    char *path2 = path + PATH_MAX_LEN;
    memcpy(prev, last_filename_raw, FILENAME_MAX_LEN);

    // The pointer first: the promote moves the frame only for the resume game.
    strncpy(last_filename_raw, rom, FILENAME_MAX_LEN - 1);
    last_filename_raw[FILENAME_MAX_LEN - 1] = '\0';
    g_emu_sys = emu_sys_from_path(last_filename_raw);
    sleep_backup_promote(last_filename_raw);
    watchdog_update();

    static FILINFO st;
    const bool has_state = build_save_path(last_filename_raw, SAVE_STATE, 0, path, PATH_MAX_LEN) == 0 &&
                           f_stat(path, &st) == FR_OK && st.fsize > 0;
    watchdog_update();
    if (!has_state) {
        memcpy(last_filename_raw, prev, FILENAME_MAX_LEN);
        printf("W sleep mark %s: no state0.sta -- resume pointer left alone\n", rom);
    } else {
        // A boot cut short after the state's rename but before the frame's
        // leaves the frame behind: the promote above no longer sees the state
        // move, so finish it here (a no-op when it already went).
        sleep_frame_promote(path, path2);

        const uint8_t tilt = mark[0];
        g_resume_tilt = (tilt == TILT_OFF || tilt == TILT_STEER || tilt == TILT_STEER_UD) ? tilt : TILT_OFF;
        const uint8_t tilt_bits = (uint8_t)((g_resume_tilt != TILT_OFF ? SETTINGS_TILT_RESUME : 0) |
                                            (g_resume_tilt == TILT_STEER_UD ? SETTINGS_TILT_RESUME_UD : 0));
        bool persisted = false;
        watchdog_update();
        if (settings_ok && f_open(&fil, SYSTEM_FILE_PATH, FA_READ | FA_WRITE) == FR_OK) {
            const FSIZE_t size = f_size(&fil);
            UINT bw = 0;
            const FSIZE_t name_at = offsetof(system_settings_t, last_filename_raw);
            const FSIZE_t flags_at = offsetof(system_settings_t, idle_flags);
            if (size >= name_at + FILENAME_MAX_LEN && f_lseek(&fil, name_at) == FR_OK &&
                f_write(&fil, last_filename_raw, FILENAME_MAX_LEN, &bw) == FR_OK && bw == FILENAME_MAX_LEN) {
                memcpy(g_saved_settings.last_filename_raw, last_filename_raw, FILENAME_MAX_LEN);
                persisted = true;
                // The tilt bits only where the file has the byte (a short legacy
                // file got its flags defaulted on read).
                uint8_t flags = (uint8_t)((g_saved_settings.idle_flags &
                                           ~(SETTINGS_TILT_RESUME | SETTINGS_TILT_RESUME_UD)) | tilt_bits);
                if (size > flags_at && f_lseek(&fil, flags_at) == FR_OK &&
                    f_write(&fil, &flags, 1, &bw) == FR_OK && bw == 1)
                    g_saved_settings.idle_flags = flags;
            }
            f_close(&fil);
        }
        printf("I sleep mark adopted: resume -> %s%s\n", last_filename_raw,
               persisted ? "" : " (system.bin not written: the next settings save does it)");
    }
    watchdog_update();
    f_unlink(SLEEP_NAP_MARK_PATH);   // last: everything above is on the card
    free(prev);
    g_emu_sys = prev_sys;
    f_unmount(pSD->pcName);
}

// --- ROM settings ---
bool read_rom_settings(char *out_filename, size_t max_len, uint8_t *battery_slot, uint8_t *state_slot, bool unmount) {
    FIL fil;
    UINT br;
    rom_settings_t r = {0};

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) return false;

    fr = f_open(&fil, ROM_FILE_PATH, FA_READ);
    if (fr != FR_OK) {
        f_unmount(pSD->pcName);
        return false;
    }

    fr = f_read(&fil, &r, sizeof(r), &br);
    f_close(&fil);
	if (unmount) {
		f_unmount(pSD->pcName);
	}

    if (fr != FR_OK || br != sizeof(r) || r.magic != ROM_MAGIC) return false;

    strncpy(out_filename, r.last_filename, max_len - 1);
    out_filename[max_len - 1] = '\0';
    *battery_slot = r.battery_slot;
    *state_slot = r.state_slot;

	printf("I Loaded ROM settings: %s (battery slot %d, state slot %d)\n",
		   out_filename, *battery_slot, *state_slot);

    return true;
}

void save_rom_settings(const char *filename, uint8_t battery_slot, uint8_t state_slot) {
    rom_settings_t r = {0};
    r.magic = ROM_MAGIC;
    strncpy(r.last_filename, filename, FILENAME_MAX_LEN - 1);
    r.battery_slot = battery_slot;
    r.state_slot = state_slot;

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) return;

    if (!ensure_settings_dir()) {
        f_unmount(pSD->pcName);
        return;
    }

    FIL fil;
    fr = f_open(&fil, ROM_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr == FR_OK) {
        UINT bw;
        f_write(&fil, &r, sizeof(r), &bw);
        f_close(&fil);
        printf("I Saved ROM settings (%u bytes)\n", bw);
    } else {
        printf("E f_open ROM settings: %s (%d)\n", FRESULT_str(fr), fr);
    }

    f_unmount(pSD->pcName);
}


void print_sd_free_space(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    FATFS *fs = &pSD->fatfs;
    DWORD fre_clust, fre_sect, tot_sect;
    FRESULT fr;

    // Mount SD card
    fr = f_mount(fs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E: SD mount failed: %d\n", fr);
        return;
    }

    // Get free clusters
    fr = f_getfree("", &fre_clust, &fs);
    if (fr != FR_OK) {
        printf("E: f_getfree failed: %d\n", fr);
        f_unmount(pSD->pcName);
        return;
    }

    // Calculate total and free space (in bytes)
    tot_sect = (fs->n_fatent - 2) * fs->csize;
    fre_sect = fre_clust * fs->csize;

    printf("SD total space: %lu KB\n", tot_sect / 2);  // 512B per sector, so /2 for KB
    printf("SD free space:  %lu KB\n", fre_sect / 2);

    f_unmount(pSD->pcName);
}

// ============================================================================
// Home / launcher screen (standard 160x144, hardware-upscaled like every
// other screen). Single-icon carousel: one app shown at a time, Left/Right
// switches the selection (no wrap), Left/Right arrows hide at the ends.
// Optional faded user background; last-used app pre-selected & persisted.
// ============================================================================

// App-icon PNG bytes embedded from the project's images/ folder at build time
// (generated into the build dir by tools/embed_pngs.cmake). Missing files
// simply don't define their HAVE_* macro -> NULL entry -> colored-square
// fallback for that app. The background is NOT embedded — it stays on the SD
// card so it remains user-editable.
#include "launcher_assets.h"

// --- LAUNCHER_LEGACY_STYLE --------------------------------------------------
// Build-time revert of the 2026-09-04 homescreen cleanup. 0 (default) is the
// current look; 1 restores every part of what was there before, as one switch:
//
//     top bar     rule under it + a faint LV_OPA_10/2 grey wash behind it
//     bottom bar  back, carrying the one-line app blurb ("Play a game")
//     container   the default theme's rounded grey card frame, so the
//                 wallpaper's square corners run past it again
//     app name    the montserrat_10 label under the icon
//     strip       sits 6px higher (LAUNCHER_CF_Y -8), balancing icon + name
//     D-pad       Up/Down NOT inverted -- Up == Left == previous app
//
// Set it from CMake (target_compile_definitions ... LAUNCHER_LEGACY_STYLE=1)
// or just flip the default below. It touches the homescreen ONLY: the ROM
// selector, Music, Settings etc. never took these changes.
//
// Everything the legacy build needs -- the hint[] strings, the name label, the
// bottom bar -- is compiled out entirely at 0, so the default build pays no
// flash or RAM for the switch being here.
#ifndef LAUNCHER_LEGACY_STYLE
#define LAUNCHER_LEGACY_STYLE  0
#endif

// Day / night wallpapers, both user-editable on the SD card. Which one the
// launcher shows follows the SAME day/night phase the LED brightness profiles
// use (g_active_profile, picked from the wall clock in
// night_profile_init_from_clock() well before run_launcher runs) -- so the home
// screen goes dark at the same moment the LEDs dim. Either file may be absent:
// the launcher falls back to the other one, then to the built-in default.
// The day file keeps the historical name so existing cards keep their picture.
#ifndef LAUNCHER_BG_PATH
#define LAUNCHER_BG_PATH        "homescreen/bg.png"        // day wallpaper
#endif
#ifndef LAUNCHER_BG_NIGHT_PATH
#define LAUNCHER_BG_NIGHT_PATH  "homescreen/bg_night.png"  // night wallpaper
#endif

// Same two slots as .jpg. "Set as Wallpaper" on a JPEG photo installs it under
// these names rather than re-encoding the picture as a PNG, so each slot holds
// EITHER a .png or a .jpg -- photo_copy_to_wallpaper() deletes the other
// extension when it writes one, and the launcher tries .png first purely
// because that is what every existing card already has.
#ifndef LAUNCHER_BG_JPG_PATH
#define LAUNCHER_BG_JPG_PATH        "homescreen/bg.jpg"
#endif
#ifndef LAUNCHER_BG_NIGHT_JPG_PATH
#define LAUNCHER_BG_NIGHT_JPG_PATH  "homescreen/bg_night.jpg"
#endif

// The pre-scaled cache for each slot (see bg_cache_write): what boot actually
// reads. "Set as Wallpaper" writes ONLY this -- no copy of the original -- and
// a hand-dropped .png/.jpg gets one written the first time it is decoded.
#ifndef LAUNCHER_BG_CACHE_PATH
#define LAUNCHER_BG_CACHE_PATH        "homescreen/bg.565"
#endif
#ifndef LAUNCHER_BG_NIGHT_CACHE_PATH
#define LAUNCHER_BG_NIGHT_CACHE_PATH  "homescreen/bg_night.565"
#endif

// One wallpaper slot: the cache plus the two formats the user can drop in.
typedef struct {
    const char *cache;
    const char *png;
    const char *jpg;
} launcher_bg_slot_t;

// How long the homescreen picture takes to fade in over the white theme (ms).
#ifndef LAUNCHER_BG_FADE_MS
#define LAUNCHER_BG_FADE_MS   200
#endif

// --- Coverflow carousel -----------------------------------------------------
// The apps sit on a strip: the selected one centred at full size, its
// neighbours peeking in at each side, scaled down and dimmed by how far they
// are from centre. Navigating glides the strip rather than cutting between
// icons.
//
// Layout is derived from a continuous scroll position (see cf_pos in
// run_launcher), so an icon's distance from centre is fractional mid-glide and
// its size/opacity track it smoothly.
//
// SLOTS is the number of icon objects, not the number on screen: only three are
// ever visible. The outer two are the staging area at |d| >= ~1.6, off both
// edges, so an icon can slide in and out instead of popping into existence.
// Off-screen objects are clipped by LVGL and cost nothing to draw.
#ifndef LAUNCHER_CF_SLOTS
#define LAUNCHER_CF_SLOTS      5           // app indices sel-2 .. sel+2
#endif
#ifndef LAUNCHER_CF_SPACING
#define LAUNCHER_CF_SPACING    52          // px between neighbouring icon centres
#endif
#ifndef LAUNCHER_CF_SIDE_ZOOM
#define LAUNCHER_CF_SIDE_ZOOM  160         // LVGL zoom at |d| >= 1 (256 = 100%)
#endif
#ifndef LAUNCHER_CF_SIDE_OPA
#define LAUNCHER_CF_SIDE_OPA   LV_OPA_50   // opacity at |d| >= 1
#endif
// Depth cues on top of the scaling. Distant things are dimmer, hazier and sit
// lower in frame; leaning on all three sells "further away" far better than
// size alone, and all three are style writes the blit already handles.
#ifndef LAUNCHER_CF_SIDE_DROP
#define LAUNCHER_CF_SIDE_DROP  4           // px lower at |d| >= 1
#endif
#ifndef LAUNCHER_CF_SIDE_DARK
#define LAUNCHER_CF_SIDE_DARK  LV_OPA_30   // blend toward black at |d| >= 1
#endif
// The icons deliberately have NO drop shadow. One was tried and removed: a
// shadow is drawn on the object's BOX by the rect pass, while the artwork is
// scaled by lv_img_set_zoom, and reconciling the two through a glide never
// looked right. Two attempts are on record so they aren't repeated —
//   * shrinking the box to the zoomed artwork (transform_width/height, which
//     move only the rect part, never the image), so the shadow tracked the
//     picture at every size;
//   * ramping its strength across the whole step instead of cutting it at
//     |d| = 0.5, so an icon was never gliding over unshadowed wallpaper.
// Both are correct in themselves and neither removed the flash of colour that
// sweeps under a growing icon, so the shadow is simply gone. Anything that
// grounds these icons in future wants to live in the icon's own pixels (baked
// into the PNG's alpha, which scales with the zoom for free), not in a style
// applied to a box that doesn't match what's drawn.
#ifndef LAUNCHER_CF_Y
#if LAUNCHER_LEGACY_STYLE
#define LAUNCHER_CF_Y          -8          // strip's vertical offset from centre
#else
#define LAUNCHER_CF_Y          -2          // (legacy sat 6px higher to leave
#endif                                     //  room for the name label below)
#endif
#if LAUNCHER_LEGACY_STYLE
#ifndef LAUNCHER_CF_NAME_Y
#define LAUNCHER_CF_NAME_Y     36          // app-name label's offset from centre
#endif
#endif
// At SPACING 52 / SIDE_ZOOM 160 the icons touch but never overlap (centre spans
// +/-32, the neighbour 32..72), so the draw order never has to be reshuffled.
// Raising SPACING opens gaps; lowering it (or raising SIDE_ZOOM) makes them
// overlap, which would need per-frame reordering to look right.

// Glide durations by input type. Every press gets the unhurried one, however
// fast it follows the last; a hold gets a short one so the strip scrolls
// continuously (it lands inside the repeat period below). Holding is THE way
// to travel quickly -- rapid taps deliberately don't speed the glide up.
#ifndef LAUNCHER_CF_GLIDE_MS
#define LAUNCHER_CF_GLIDE_MS       220
#endif
#ifndef LAUNCHER_CF_GLIDE_HOLD_MS
#define LAUNCHER_CF_GLIDE_HOLD_MS   90
#endif

// Hold left/right (or up/down) to keep moving: the first repeat waits
// _DELAY_MS so a normal press is never mistaken for a hold, then repeats every
// _PERIOD_MS.
#ifndef LAUNCHER_NAV_REPEAT_DELAY_MS
#define LAUNCHER_NAV_REPEAT_DELAY_MS  400
#endif
#ifndef LAUNCHER_NAV_REPEAT_PERIOD_MS
#define LAUNCHER_NAV_REPEAT_PERIOD_MS 130
#endif

// --- Idle wallpaper view ----------------------------------------------------
// Left alone for LAUNCHER_IDLE_FADE_DELAY_MS (no button held), the app icons
// AND the top bar (title, clock, battery, steps) fade out so the whole
// wallpaper shows; with no wallpaper (the plain white theme) there is nothing
// to show and nothing fades. Any button brings them back. A press that lands while they are mostly gone (under half
// opacity) ONLY brings them back -- it is swallowed until every button is
// released -- so you never move or launch something you can't see. Auto-launch
// (3s, Music/Games) fires before this and is unaffected. 0 = off.
#ifndef LAUNCHER_IDLE_FADE
#define LAUNCHER_IDLE_FADE            1
#endif
#ifndef LAUNCHER_IDLE_FADE_DELAY_MS
#define LAUNCHER_IDLE_FADE_DELAY_MS   5000
#endif
#ifndef LAUNCHER_IDLE_FADE_OUT_MS
#define LAUNCHER_IDLE_FADE_OUT_MS     800    // gentle on the way out...
#endif
#ifndef LAUNCHER_IDLE_FADE_IN_MS
#define LAUNCHER_IDLE_FADE_IN_MS      200    // ...quick on the way back
#endif

// --- Background-scan pacing -------------------------------------------------
// The home screen builds the playlist AND the ROM list from the card while it
// idles. Both are SD work on the same core that runs the carousel, so the only
// question that matters is how much of it is allowed to land inside a frame.
//
// It used to be "32 directory entries", which is a proxy for time and a poor
// one: one f_readdir is anything from a cached hit to a cluster-chain walk, so
// the frame cost swung wildly and a scan slice could easily land in the middle
// of a 220ms glide -- the lag you feel when changing app selection while the
// card is still being scanned. Three things fix that, in order of how much they
// matter:
//
//   1. Nothing runs while something is ANIMATING. A glide (or the pre-launch
//      fade) owns its frames outright; the scan resumes when the strip settles.
//   2. What does run is bounded in TIME, not entries (mp3/rom_prefetch_step_us),
//      and only gets the slack left before the frame deadline -- so it fills the
//      idle sleep that was there anyway instead of extending the frame.
//   3. LVGL is ticked by REAL elapsed time (see the loop). With a fixed tick, a
//      frame that ran long made LVGL's clock lag real time, so the redraw came
//      late while cf_pos (which reads time_us_64 directly) had already moved --
//      i.e. the scan didn't just steal time, it desynced the animation.
//
// FRAME_TARGET is the cadence the loop paces itself to (it was ~5ms of work +
// a flat 3ms sleep). SLICE_MAX caps a single slice even when more slack exists,
// so one call can't monopolise a frame; SLICE_MIN is the floor below which the
// slack isn't worth a call at all. MAX_STALL is the escape hatch: hold a
// direction long enough and rule 1 would starve the scan forever, so past this
// long without progress one SLICE_MIN call goes through regardless.
#ifndef LAUNCHER_FRAME_TARGET_US
#define LAUNCHER_FRAME_TARGET_US   8000
#endif
#ifndef LAUNCHER_PF_SLICE_MAX_US
#define LAUNCHER_PF_SLICE_MAX_US   4000
#endif
#ifndef LAUNCHER_PF_SLICE_MIN_US
#define LAUNCHER_PF_SLICE_MIN_US   1000
#endif
#ifndef LAUNCHER_PF_MAX_STALL_MS
#define LAUNCHER_PF_MAX_STALL_MS   750
#endif
// 1 = print a summary line every _WINDOW frames (worst frame, worst slice,
// slices run, how many frames the animation guard skipped). Measure with this
// before retuning any of the numbers above -- do not guess.
#ifndef LAUNCHER_PF_PROFILE
#define LAUNCHER_PF_PROFILE        0
#endif
#ifndef LAUNCHER_PF_PROFILE_WINDOW
#define LAUNCHER_PF_PROFILE_WINDOW 128
#endif

// --- 320x288 home screen (UI_HIRES) ----------------------------------------
// The layout above is in 160x144 pixels. On the hi-res surface every one of
// them is drawn at exactly 2x -- LHR() -- so the screen is the same one, just
// sharper: text in the 20px twin of the UI face, the 64x64 icons at LVGL zoom
// 512 (nearest neighbour at rest = the same 2x2 blocks as before), and the
// wallpaper at real 320x288 detail. s_lhr is set when the launcher starts and
// stays 1 if the surface can't come up (or in the legacy build, which is not
// laid out for it), so every path below still works at 160x144.
#define LAUNCHER_HIRES (HOME_HIRES && !LAUNCHER_LEGACY_STYLE)
static int s_lhr = 1;
#define LHR(x) ((x) * s_lhr)

typedef struct {
    lv_img_dsc_t *icon_dsc[APP_COUNT];
    uint16_t     *icon_pix[APP_COUNT];
    const unsigned char *icon_data[APP_COUNT];
    unsigned icon_data_len[APP_COUNT];
#if LAUNCHER_LEGACY_STYLE
    const char *label[APP_COUNT];   // name under the icon
    const char *hint[APP_COUNT];    // blurb in the bottom bar
#endif
    uint32_t fallback_col[APP_COUNT];
    // Carousel order: vis[0..vis_n-1] maps a STRIP POSITION to the app enum that
    // sits there, skipping whatever the user hid (g_hidden_apps). Everything the
    // strip does — selection, glide, bounds — works in positions; the app enum is
    // only recovered through this table (at draw time and when returning the
    // pick), so hiding an app really does remove it from the carousel rather than
    // leaving a gap. Settings is always present, so vis_n >= 1.
    uint8_t vis[APP_COUNT];
    int     vis_n;
} launcher_state_t;

static void launcher_free_images(launcher_state_t *st) {
    lvgl_bg_free_current();
    if (!st) return;
    for (int i = 0; i < APP_COUNT; i++) {
        if (st->icon_dsc[i]) { free(st->icon_dsc[i]); st->icon_dsc[i] = NULL; }
        if (st->icon_pix[i]) { free(st->icon_pix[i]); st->icon_pix[i] = NULL; }
    }
}

// Wrap a decoded RGB565 buffer in an LVGL image descriptor. `alpha` selects
// RGB565A8 — the SAME colour plane with a w*h alpha plane appended (see
// launcher_round_icon_corners) — instead of plain opaque TRUE_COLOR.
static lv_img_dsc_t *launcher_wrap_img(uint16_t *pix, int w, int h, bool alpha) {
    lv_img_dsc_t *dsc = (lv_img_dsc_t *)malloc(sizeof(lv_img_dsc_t));
    if (!dsc) return NULL;
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.cf = alpha ? LV_IMG_CF_RGB565A8 : LV_IMG_CF_TRUE_COLOR;
    dsc->header.w  = (uint32_t)w;
    dsc->header.h  = (uint32_t)h;
    dsc->data_size = (uint32_t)(w * h * (alpha ? sizeof(lv_color_t) + 1
                                               : sizeof(lv_color_t)));
    dsc->data      = (const uint8_t *)pix;
    return dsc;
}

// Bake rounded corners into an icon's ALPHA rather than clipping them at draw
// time.
//
// The shipped icons are fully opaque 64x64 squares, so their rounded look came
// entirely from the object's `clip_corner` style — a radius mask LVGL builds per
// draw. That mask is tied to the object's box and to the draw path taken, so it
// is not guaranteed to be in force on every frame of a glide (the icon is
// zoom-transformed the whole way in), which is why an icon could show square
// corners while travelling and only "become" rounded once it landed. Corner
// alpha that lives in the bitmap can't do that: it is the same pixels at every
// zoom, on every path, and it costs nothing per frame.
//
// Converts *pix in place (reallocating) from RGB565 to LVGL's RGB565A8 layout:
// the colour plane is byte-identical and untouched, with a w*h alpha plane
// appended. Coverage is 4x4-supersampled so the curve is antialiased like the
// mask was. Returns false and leaves *pix as valid RGB565 if the alloc fails —
// the caller then keeps clip_corner as the fallback.
static bool launcher_round_icon_corners(uint16_t **pix, int w, int h, int radius) {
    if (!pix || !*pix || w <= 0 || h <= 0 || radius <= 0) return false;
    if (radius > w / 2) radius = w / 2;
    if (radius > h / 2) radius = h / 2;

    const size_t cbytes = (size_t)w * (size_t)h * sizeof(uint16_t);
    const size_t abytes = (size_t)w * (size_t)h;
    uint8_t *buf = (uint8_t *)malloc(cbytes + abytes);
    if (!buf) return false;
    memcpy(buf, *pix, cbytes);

    uint8_t *a = buf + cbytes;
    memset(a, 0xFF, abytes);            // opaque everywhere but the four corners

    // Only the radius x radius box in each corner can be anything but solid.
    const int32_t r2 = (int32_t)radius * (int32_t)radius;
    for (int cy = 0; cy < radius; cy++) {
        for (int cx = 0; cx < radius; cx++) {
            // Coverage of this pixel by the quarter-disc centred at (r, r),
            // sampled at 16 sub-positions.
            int cover = 0;
            for (int sy = 0; sy < 4; sy++) {
                // +0.125 .. +0.875 through the pixel, in 1/8ths to stay integer.
                int32_t dy = (int32_t)(radius * 8) - (cy * 8 + sy * 2 + 1);
                for (int sx = 0; sx < 4; sx++) {
                    int32_t dx = (int32_t)(radius * 8) - (cx * 8 + sx * 2 + 1);
                    if (dx * dx + dy * dy <= r2 * 64) cover++;
                }
            }
            uint8_t v = (uint8_t)((cover * 255) / 16);
            a[(size_t)cy * w + cx]                         = v;   // top-left
            a[(size_t)cy * w + (w - 1 - cx)]               = v;   // top-right
            a[(size_t)(h - 1 - cy) * w + cx]               = v;   // bottom-left
            a[(size_t)(h - 1 - cy) * w + (w - 1 - cx)]     = v;   // bottom-right
        }
    }

    free(*pix);
    *pix = (uint16_t *)buf;
    return true;
}

// Mean luma (0..255) over a rect of a decoded RGB565 buffer, clamped to the
// image. Subsampled to ~16x16 samples: this only has to answer "light or dark
// here?", and it runs on the blocking boot path. Mirrors pack_rgb565's
// LV_COLOR_16_SWAP handling.
static uint8_t launcher_bg_luma_rect(const uint16_t *pix, int w, int h,
                                     int x0, int y0, int x1, int y1) {
    if (!pix || w <= 0 || h <= 0) return 0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w - 1) x1 = w - 1;
    if (y1 > h - 1) y1 = h - 1;
    if (x1 < x0 || y1 < y0) return 0;
    const int step_x = ((x1 - x0 + 1) / 16) > 0 ? ((x1 - x0 + 1) / 16) : 1;
    const int step_y = ((y1 - y0 + 1) / 16) > 0 ? ((y1 - y0 + 1) / 16) : 1;
    uint32_t sum = 0, n = 0;
    for (int y = y0; y <= y1; y += step_y) {
        const uint16_t *row = pix + (size_t)y * (size_t)w;
        for (int x = x0; x <= x1; x += step_x) {
            uint16_t v = row[x];
#if defined(LV_COLOR_16_SWAP) && LV_COLOR_16_SWAP
            v = (uint16_t)((v << 8) | (v >> 8));
#endif
            uint32_t r = ((v >> 11) & 0x1F) << 3;
            uint32_t g = ((v >>  5) & 0x3F) << 2;
            uint32_t b = ( v        & 0x1F) << 3;
            sum += (r * 77 + g * 151 + b * 28) >> 8;   // ITU-R BT.601 luma
            n++;
        }
    }
    return n ? (uint8_t)(sum / n) : 0;
}

static uint8_t launcher_bg_mean_luma(const uint16_t *pix, int w, int h) {
    return launcher_bg_luma_rect(pix, w, h, 0, 0, w - 1, h - 1);
}

// Luma above this counts as "light" -> dark text on top. White text on a bright
// wallpaper is unreadable (and vice versa).
#ifndef LAUNCHER_BG_LIGHT_LUMA
#define LAUNCHER_BG_LIGHT_LUMA   140
#endif

// Colour of the dark half of the pair (the light half is plain white).
#ifndef LAUNCHER_FG_DARK_HEX
#define LAUNCHER_FG_DARK_HEX     0x101010
#endif

// True when the installed homescreen picture is light *overall*. Only used for
// whole-screen decisions (the picture's own tint, the pre-launch flash);
// individual text items ask launcher_fg_over_bg() about their own patch.
static bool g_launcher_bg_light = false;

// Install a decoded RGB565 buffer as the launcher background: tinted so the UI
// text stays readable (dark tint under white text on a dark picture, light tint
// under dark text on a light one), then faded up over the white theme. On
// success ownership of `pix` passes to the g_bg_* globals (freed via
// lvgl_bg_free_current); on failure `pix` is freed here. Returns true if the
// background was installed. Shared by the SD bg.png and embedded-default paths.
static bool launcher_apply_bg(lv_obj_t *cont, uint16_t *pix, int w, int h) {
    // On the 320x288 surface a smaller picture (a 160x144 screenshot, a GBA
    // frame, the built-in default) is enlarged to fit HERE, after the cache was
    // read or written, so the cache keeps only the detail the picture has. OOM
    // just leaves it at its own size, centred.
#if LAUNCHER_HIRES
    if (s_lhr > 1) img_fit_up(&pix, &w, &h, UI_HR_W, UI_HR_H);
    else
#endif
    // ...and on the 160x144 screen a picture made for the 320x288 one (a PPB3
    // "Set as Wallpaper" cache) is fitted down to it.
    img_fit_to(&pix, &w, &h, DISP_HOR_RES, DISP_VER_RES);
    lv_img_dsc_t *bdsc = launcher_wrap_img(pix, w, h, false);
    if (!bdsc) { free(pix); return false; }
    lvgl_bg_free_current();
    if (!g_bg_img) { g_bg_img = lv_img_create(cont); lv_obj_clear_flag(g_bg_img, LV_OBJ_FLAG_SCROLLABLE); }
    g_bg_dsc = bdsc; g_bg_pix = pix;
    lv_img_set_src(g_bg_img, bdsc);
    lv_obj_center(g_bg_img);
    // Push the picture away from the text colour it will sit under: darken a
    // dark picture (white text), lighten a light one (dark text).
    g_launcher_bg_light = (launcher_bg_mean_luma(pix, w, h) >= LAUNCHER_BG_LIGHT_LUMA);
    lv_obj_set_style_img_recolor(g_bg_img, g_launcher_bg_light ? lv_color_white()
                                                               : lv_color_black(), 0);
    lv_obj_set_style_img_recolor_opa(g_bg_img, LV_OPA_10/2, 0);
    lv_obj_move_background(g_bg_img);
    // Start hidden and fade up over the white cont. Bars/labels (full opacity,
    // white text) become readable as it rises.
    lv_obj_set_style_opa(g_bg_img, LV_OPA_TRANSP, 0);
    lv_obj_fade_in(g_bg_img, LAUNCHER_BG_FADE_MS, 0);
    return true;
}

// ---------------------------------------------------------------------------
// Load ONE wallpaper candidate off the mounted card and install it.
//
// Every step used to fail silently, which made an intermittent miss look
// identical to "no wallpaper set" -- the card path just returned false and the
// flash default came up, with nothing on the UART to say why. Each exit now
// names itself, and the two failures are told apart:
//   - not on the card        -> expected (only one phase's wallpaper is set)
//   - decode/read failed     -> a transient SD read error, worth ONE retry
//   - apply failed           -> out of heap, a retry cannot help
//
// The retry is the actual fix for the "it's gone this boot, back after a
// restart" symptom: a CRC/timeout error anywhere in the inflate aborts the
// whole decode (see [[project_sd_25mhz_hangs]]), and we were throwing the
// wallpaper away for the rest of the session over one bad block.
// ---------------------------------------------------------------------------
// `out_missing` (optional) reports "this slot is empty", which is the normal
// case for the phase the user has not set a wallpaper for -- the caller uses it
// to skip the recovering re-mount, which is only worth doing after a real read
// error.
//
// Order within a slot: the pre-scaled cache first (one f_read, no decoder), and
// only if it is absent or stale does the hand-dropped .png/.jpg get decoded --
// and that decode then writes the cache, so it happens once per file, not once
// per boot.
static bool launcher_try_bg(lv_obj_t *cont, sd_card_t *pSD,
                            const launcher_bg_slot_t *slot, bool *out_missing) {
    if (out_missing) *out_missing = false;

    char cpath[PATH_MAX_LEN], spath[PATH_MAX_LEN];
    snprintf(cpath, sizeof(cpath), "%s/%s", pSD->pcName, slot->cache);

    // Which source file is in this slot? A .png wins over a .jpg, matching the
    // order the two candidates used to be tried in.
    // FILINFO carries a 256-char LFN -- off the stack (8KB core stacks).
    FILINFO *fi = (FILINFO *)malloc(sizeof(FILINFO));
    if (!fi) { printf("[bg] FILINFO malloc failed\n"); return false; }
    uint8_t     kind   = BG_SRC_NONE;
    uint32_t    ssize  = 0, smtime = 0;
    const char *srel   = NULL;
    unsigned long fsize = 0;
    for (int i = 0; i < 2 && kind == BG_SRC_NONE; i++) {
        const char *rel = i ? slot->jpg : slot->png;
        snprintf(spath, sizeof(spath), "%s/%s", pSD->pcName, rel);
        if (f_stat(spath, fi) != FR_OK) continue;
        kind   = i ? BG_SRC_JPG : BG_SRC_PNG;
        srel   = rel;
        ssize  = (uint32_t)fi->fsize;
        smtime = ((uint32_t)fi->fdate << 16) | fi->ftime;
        fsize  = (unsigned long)fi->fsize;
    }
    free(fi);

    // 1. The cache, if it matches the source that produced it. With no source
    //    file at all a cache written by "Set as Wallpaper" (src_kind NONE) is
    //    the wallpaper itself.
    uint16_t *pix = NULL; int w = 0, h = 0;
    bool read_err = false;
    bool cached = bg_cache_load_if_fresh(cpath, kind, ssize, smtime, &pix, &w, &h, &read_err);
    if (!cached && read_err && sd_mount_retry("bg-cache-retry")) {
        // The same recovery the .png/.jpg decode below gets: one bad block
        // shouldn't cost the wallpaper for the whole session.
        watchdog_update();
        cached = bg_cache_load_if_fresh(cpath, kind, ssize, smtime, &pix, &w, &h, NULL);
        if (cached) printf("[bg] %s: read OK on retry\n", slot->cache);
    }
    if (cached && s_lhr == 1 && (w > DISP_HOR_RES || h > DISP_VER_RES)) {
        // A 320x288 "Set as Wallpaper" cache on the 160x144 home screen (left
        // by a HOME_HIRES build): fit it down and rewrite it at this screen's
        // size, so only this boot pays for the big read.
        if (img_fit_to(&pix, &w, &h, DISP_HOR_RES, DISP_VER_RES) &&
            bg_cache_write(cpath, pix, w, h, BG_SRC_NONE, 0, 0))
            printf("[bg] %s: rewritten at %dx%d for the 160x144 home screen\n", slot->cache, w, h);
    }
    if (cached) {
        if (launcher_apply_bg(cont, pix, w, h)) {
            printf("[bg] %s: %dx%d from cache\n", slot->cache, w, h);
            return true;
        }
        printf("[bg] %s: apply failed (out of heap)\n", slot->cache);
        return false;
    }

    if (!srel) {                       // nothing in this slot at all
        printf("[bg] %s: slot empty\n", slot->cache);
        if (out_missing) *out_missing = true;
        return false;
    }
    snprintf(spath, sizeof(spath), "%s/%s", pSD->pcName, srel);

    // 2. Decode the source the user dropped in, then leave a cache behind so
    //    the next boot skips all of this.
    for (int attempt = 1; attempt <= 2; attempt++) {
        pix = NULL; w = h = 0;
        if (img_load_rgb565(spath, &pix, &w, &h)) {
            // Written BEFORE apply: apply hands ownership of `pix` to the
            // background globals on success, and frees it on failure.
            if (bg_cache_write(cpath, pix, w, h, kind, ssize, smtime))
                printf("[bg] %s: cached %dx%d for next boot\n", slot->cache, w, h);
            if (launcher_apply_bg(cont, pix, w, h)) {
                printf("[bg] %s: %dx%d ok%s\n", srel, w, h, attempt > 1 ? " (on retry)" : "");
                return true;
            }
            printf("[bg] %s: apply failed (out of heap) -- not retrying\n", srel);
            return false;
        }
        printf("[bg] %s: decode FAILED (attempt %d, %lu bytes on card)\n",
               srel, attempt, fsize);
        watchdog_update();
        // The read that failed may have left the card desynced mid-block, in
        // which case retrying the decode just re-reads a dead bus. Bring it
        // back first -- this is what turns the failure into a hiccup instead
        // of a whole boot with no SD.
        if (attempt < 2 && !sd_mount_retry("bg-retry")) return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Per-element contrast over the homescreen picture.
//
// A single light/dark verdict for the whole picture fails on a wallpaper that
// is bright on one side and dark on the other: whichever colour the text takes,
// half of it disappears. So each text item is coloured from the patch of
// picture directly beneath IT, and is backed by a 1px shadow copy in the
// opposite colour, which carries the item across a light/dark edge running
// through the middle of the item itself (where no single colour can win).
// ---------------------------------------------------------------------------

// Margin (px) added around a label's box before sampling, so a glyph sitting
// right on the edge of a bright patch is judged with its surroundings.
#ifndef LAUNCHER_FG_SAMPLE_PAD
#define LAUNCHER_FG_SAMPLE_PAD   3
#endif

// Pick the text colour for `obj` from the picture underneath it. Returns white
// (dark patch) or LAUNCHER_FG_DARK_HEX (light patch); *out_light reports which
// way the patch went, so callers can colour a shadow the opposite way. With no
// picture installed it falls back to the whole-image verdict.
static lv_color_t launcher_fg_over_bg(lv_obj_t *obj, bool *out_light) {
    bool light = g_launcher_bg_light;
    if (obj && g_bg_img && g_bg_dsc && g_bg_pix) {
        lv_area_t oa, ia;
        lv_obj_get_coords(obj, &oa);
        lv_obj_get_coords(g_bg_img, &ia);   // picture is centred; map screen -> image
        const int pad = LHR(LAUNCHER_FG_SAMPLE_PAD);
        const int iw = (int)g_bg_dsc->header.w, ih = (int)g_bg_dsc->header.h;
        int x0 = oa.x1 - ia.x1 - pad, y0 = oa.y1 - ia.y1 - pad;
        int x1 = oa.x2 - ia.x1 + pad, y1 = oa.y2 - ia.y1 + pad;
        if (x1 < 0 || y1 < 0 || x0 > iw - 1 || y0 > ih - 1) {
            // Picture smaller than the screen and this item sits in the margin:
            // the backdrop there is the white cont, so it needs dark text.
            light = true;
        } else {
            light = (launcher_bg_luma_rect((const uint16_t *)g_bg_pix, iw, ih,
                                           x0, y0, x1, y1) >= LAUNCHER_BG_LIGHT_LUMA);
        }
    }
    if (out_light) *out_light = light;
    return light ? lv_color_hex(LAUNCHER_FG_DARK_HEX) : lv_color_white();
}

// Registered foreground/shadow label pairs. Small fixed table: the homescreen
// has 7 text items (2 per bar, app name, 2 arrows).
#ifndef LAUNCHER_SHADOW_MAX
#define LAUNCHER_SHADOW_MAX   8
#endif
#define LAUNCHER_SHADOW_TXT   32

typedef struct {
    lv_obj_t *fg;                       // the real label
    lv_obj_t *sh;                       // its shadow, drawn one index earlier
    char      last[LAUNCHER_SHADOW_TXT];// last text mirrored onto the shadow
    lv_opa_t  last_opa;
} launcher_shadow_t;

// Heap, not .bss, and freed at the launcher handoff. As a static array this was
// 352 bytes of permanently-resident SRAM that only the homescreen ever touches —
// and because .bss sits below the heap, it pushed EVERY later heap allocation up
// by that much for the whole session (it was visible as the music decoder's
// pData moving 0x20041C44 -> 0x20041DA8). Launcher-only state has no business
// costing the apps anything after the launcher is gone.
static launcher_shadow_t *g_lsh   = NULL;
static uint8_t            g_lsh_n = 0;

// Copy `src` to `dst` with LVGL's recolor commands removed, mirroring exactly
// what lv_draw_label does with LV_TEXT_FLAG_RECOLOR: "#RRGGBB " opens a run and
// the next "#" closes it, both markers invisible, and "##" is a literal '#'.
//
// A shadow must never carry the markup through. It is a plain label -- nobody
// turns recolor on for it -- so a mirrored "#808080 <bt>#  1234 steps" drew the
// hex ITSELF, in the shadow's opposite colour, 1px off under the real text. That
// was the black hex next to the Bluetooth glyph on the homescreen.
//
// Stripping rather than enabling recolor on the shadow is deliberate: recolor
// would paint the shadow's glyph the SAME grey as the foreground's, collapsing
// the light/dark contrast pair that the shadow exists to provide.
//
// Byte-oriented on purpose: no UTF-8 continuation byte can be '#' or ' ', so
// multi-byte glyphs inside a coloured run pass through untouched.
static void launcher_strip_recolor(const char *src, char *dst, size_t dst_sz) {
    enum { RC_WAIT, RC_PAR, RC_IN } st = RC_WAIT;
    size_t o = 0;
    for (const char *s = src; *s && o + 1 < dst_sz; s++) {
        if (*s == '#') {
            if (st == RC_WAIT)     { st = RC_PAR; continue; }  // opening marker
            else if (st == RC_PAR) { st = RC_WAIT; }           // "##" -> literal '#'
            else                   { st = RC_WAIT; continue; } // closing marker
        }
        if (st == RC_PAR) {                 // inside "RRGGBB ", all invisible
            if (*s == ' ') st = RC_IN;      // the space ends the parameter
            continue;
        }
        dst[o++] = *s;
    }
    dst[o] = '\0';
}

// Mirror one pair: text, position, fade opacity and hidden state. Colours are
// re-picked whenever the text changes, because a label that grew, shrank or is
// centred/right-aligned now sits over a different patch of picture.
static void launcher_shadow_refresh(launcher_shadow_t *p, bool force) {
    const char *txt = lv_label_get_text(p->fg);
    if (!txt) txt = "";
    if (force || strncmp(txt, p->last, LAUNCHER_SHADOW_TXT - 1) != 0) {
        strncpy(p->last, txt, LAUNCHER_SHADOW_TXT - 1);
        p->last[LAUNCHER_SHADOW_TXT - 1] = '\0';
        // Compare on the RAW text above (that is what the foreground holds), but
        // mirror the stripped form, so the shadow shows the same glyphs the
        // foreground actually draws -- and is the same width, so the position
        // sampling below still lines the two up.
        if (lv_label_get_recolor(p->fg)) {
            char plain[LAUNCHER_SHADOW_TXT];
            launcher_strip_recolor(txt, plain, sizeof plain);
            lv_label_set_text(p->sh, plain);
        } else {
            lv_label_set_text(p->sh, txt);
        }
        lv_obj_update_layout(p->fg);            // settle coords before sampling
        bool light;
        lv_obj_set_style_text_color(p->fg, launcher_fg_over_bg(p->fg, &light), 0);
        lv_obj_set_style_text_color(p->sh, light ? lv_color_white()
                                                 : lv_color_hex(LAUNCHER_FG_DARK_HEX), 0);
        lv_obj_set_pos(p->sh, lv_obj_get_x(p->fg) + LHR(1), lv_obj_get_y(p->fg) + LHR(1));
    }
    // Everything below runs every loop iteration, so only WRITE on a change:
    // lv_obj_add_flag/clear_flag(HIDDEN) invalidate the object unconditionally,
    // which would redraw all the shadows on every frame for nothing.
    lv_opa_t o = lv_obj_get_style_text_opa(p->fg, LV_PART_MAIN);
    if (force || o != p->last_opa) { lv_obj_set_style_text_opa(p->sh, o, 0); p->last_opa = o; }
    bool hid = lv_obj_has_flag(p->fg, LV_OBJ_FLAG_HIDDEN);
    if (hid != lv_obj_has_flag(p->sh, LV_OBJ_FLAG_HIDDEN)) {
        if (hid) lv_obj_add_flag(p->sh, LV_OBJ_FLAG_HIDDEN);
        else     lv_obj_clear_flag(p->sh, LV_OBJ_FLAG_HIDDEN);
    }
}

// Give `lbl` a shadow and colour it for the picture beneath it. The shadow is a
// sibling moved to the label's own child index, i.e. drawn immediately before
// it — NOT lv_obj_move_background(), which would drop it behind g_bg_img.
static void launcher_shadow_add(lv_obj_t *lbl) {
    if (!lbl || !g_lsh || g_lsh_n >= LAUNCHER_SHADOW_MAX) return;
    lv_obj_t *sh = lv_label_create(lv_obj_get_parent(lbl));
    if (!sh) return;
    lv_obj_set_style_text_font(sh, lv_obj_get_style_text_font(lbl, LV_PART_MAIN), 0);
    lv_obj_move_to_index(sh, (int32_t)lv_obj_get_index(lbl));
    launcher_shadow_t *p = &g_lsh[g_lsh_n++];
    p->fg = lbl; p->sh = sh; p->last[0] = '\0'; p->last_opa = LV_OPA_COVER;
    launcher_shadow_refresh(p, true);
}

// Called from the launcher's input loop, so the clock/battery text never
// renders a frame ahead of its shadow.
static void launcher_shadows_sync(void) {
    if (!g_lsh) return;
    for (uint8_t i = 0; i < g_lsh_n; i++) launcher_shadow_refresh(&g_lsh[i], false);
}

// Show/hide without the unconditional invalidate a bare add/clear_flag costs.
static void launcher_set_hidden(lv_obj_t *o, bool hide) {
    if (hide == lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (hide) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else      lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
}

// Point the strip's slots at apps sel-2 .. sel+2. Slot k always holds the same
// app index relative to `sel`, so this runs once per selection change; the
// per-frame work is launcher_cf_layout() below. Positions come from the app's
// ABSOLUTE index, so re-pointing the slots as sel moves doesn't disturb the
// picture — each app stays where the strip says it should be.
static void launcher_cf_assign(launcher_state_t *st, int sel, lv_obj_t **slot) {
    for (int k = 0; k < LAUNCHER_CF_SLOTS; k++) {
        int pos = sel - (LAUNCHER_CF_SLOTS / 2) + k;
        if (pos < 0 || pos >= st->vis_n) { lv_img_set_src(slot[k], NULL); continue; }
        int idx = st->vis[pos];
        if (st->icon_dsc[idx]) {
            lv_img_set_src(slot[k], st->icon_dsc[idx]);
            // The box stays the ARTWORK's size (64x64): the 2x of the hi-res
            // screen is the zoom, which LVGL draws around the box's centre.
            lv_obj_set_size(slot[k], 64, 64);
            lv_obj_set_style_bg_opa(slot[k], LV_OPA_TRANSP, 0);
        } else {
            // No PNG for this app: fall back to its colored square. The square
            // is the object's own background, so it doesn't scale with zoom —
            // acceptable, since every shipped app has an icon. Sized like the
            // icon at rest (LHR: 128x128 on the hi-res screen).
            lv_img_set_src(slot[k], NULL);
            lv_obj_set_size(slot[k], LHR(64), LHR(64));
            lv_obj_set_style_bg_color(slot[k], lv_color_hex(st->fallback_col[idx]), 0);
            lv_obj_set_style_bg_opa(slot[k], LV_OPA_COVER, 0);
        }
    }
}

// The whole strip's opacity on top of each icon's own (the idle wallpaper view,
// LAUNCHER_IDLE_FADE): 255 = shown, 0 = gone. Applied by launcher_cf_layout.
static uint8_t s_lcf_opa = 255;

// Place every slot for scroll position `pos` (app units, 8.8 fixed point).
// An app at distance d from centre sits at d * SPACING px, scaled and faded
// from full at d = 0 to SIDE_ZOOM/SIDE_OPA at |d| >= 1. Beyond |d| = 2 it is
// off both screen edges and gets hidden so it costs nothing to draw.
static void launcher_cf_layout(int sel, int vis_n, lv_obj_t **slot, int32_t pos) {
    for (int k = 0; k < LAUNCHER_CF_SLOTS; k++) {
        int idx = sel - (LAUNCHER_CF_SLOTS / 2) + k;
        if (idx < 0 || idx >= vis_n) { launcher_set_hidden(slot[k], true); continue; }

        int32_t d  = ((int32_t)idx << 8) - pos;      // 8.8 app units from centre
        int32_t ad = (d < 0) ? -d : d;
        if (ad >= (2 << 8)) { launcher_set_hidden(slot[k], true); continue; }

        int32_t f = (ad > 256) ? 256 : ad;           // 0 = centred, 256 = a full step out
        // Zoom 256 = the artwork's own 64px; the hi-res screen draws it at
        // LHR(256) = 512 at rest, and every step of the strip scales with it.
        const int32_t zfull = LHR(256), zside = LHR(LAUNCHER_CF_SIDE_ZOOM);
        lv_coord_t x    = (lv_coord_t)((d * LHR(LAUNCHER_CF_SPACING)) >> 8);
        uint16_t   zoom = (uint16_t)(zfull - (((zfull - zside) * f) >> 8));
        lv_opa_t   opa  = (lv_opa_t)(LV_OPA_COVER -
                                     (((LV_OPA_COVER - LAUNCHER_CF_SIDE_OPA) * f) >> 8));
        opa = (lv_opa_t)(((uint32_t)opa * s_lcf_opa + 127) / 255);
        lv_coord_t y    = (lv_coord_t)((LHR(LAUNCHER_CF_SIDE_DROP) * f) >> 8);
        lv_opa_t   dark = (lv_opa_t)((LAUNCHER_CF_SIDE_DARK * f) >> 8);

        launcher_set_hidden(slot[k], false);
        lv_obj_set_style_translate_x(slot[k], x, 0);
        lv_obj_set_style_translate_y(slot[k], y, 0);
        lv_img_set_zoom(slot[k], zoom);
#if LAUNCHER_HIRES
        // The settled centre icon is an exact 2x: nearest neighbour, i.e. the
        // same sharp 2x2 blocks the 160x144 screen showed. Everything else
        // (neighbours, mid-glide) is a fractional zoom and keeps LVGL's smooth
        // sampling, as before. lv_img_set_antialias() is a no-op unless it
        // changes, so this costs nothing per frame.
        if (s_lhr > 1) lv_img_set_antialias(slot[k], zoom != (uint16_t)zfull);
#endif
        lv_obj_set_style_opa(slot[k], opa, 0);
        lv_obj_set_style_img_recolor_opa(slot[k], dark, 0);
    }
}

// Selection changed: point the strip at app `sel`. In the legacy build this
// also refreshes the name + blurb that build puts on screen (and re-mirrors
// their shadows in the same pass, so the next render never shows the old text
// ghosting behind the new one). Content only -- the glide is advanced by the
// input loop, so buttons stay live throughout.
static void launcher_select(launcher_state_t *st, int sel, lv_obj_t **slot,
                            lv_obj_t *name_lbl, lv_obj_t *hint_lbl) {
    launcher_cf_assign(st, sel, slot);
#if LAUNCHER_LEGACY_STYLE
    int app = st->vis[sel];
    lv_label_set_text(name_lbl, st->label[app]);
    lv_label_set_text(hint_lbl, st->hint[app]);
    launcher_shadows_sync();
#else
    (void)name_lbl; (void)hint_lbl;
#endif
}

// Returns the chosen launcher_app_t. Blocks until the user picks an app.
launcher_app_t run_launcher(void) {
    // Latch power + arm the watchdog for the WHOLE launcher session (like
    // gameplay/music/alarm). The latch gives switch-off a software window so the
    // loop below can persist the step total before cutting power ("light"
    // power-off — the launcher changes no system settings, so ONLY steps.bin is
    // written). The watchdog must stay armed the whole time power is latched: a
    // hang while latched would otherwise leave the device stuck ON with no way
    // to cut power (see [[project_power_hold]]). This also subsumes the
    // per-scan/per-bg-load protection windows this function used to open and
    // close around each SD-mounted stretch. Released at the handoff below.
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    // The 320x288 surface (UI_HIRES) when it can come up, else the standard
    // 160x144 LVGL screen (hardware-upscaled like every other UI). Everything
    // below is laid out in 160x144 pixels through LHR().
    lv_init();
    // Shadow pairs point at objects lv_init just wiped, so the table starts empty
    // every time. Allocated here and freed at the handoff below; if the alloc
    // fails the homescreen simply renders without shadows rather than failing.
    g_lsh_n = 0;
    if (!g_lsh) g_lsh = (launcher_shadow_t *)calloc(LAUNCHER_SHADOW_MAX, sizeof(*g_lsh));

    s_lhr = 1;
    s_lcf_opa = 255;   // the strip starts shown (idle wallpaper view)
#if LAUNCHER_HIRES
    if (lvgl_hires_display_begin()) s_lhr = UI_HR_SCALE;
    else printf("[home] hi-res surface unavailable -- 160x144\n");
#endif
    if (s_lhr == 1) {
        memset(lvgl_fb, 0, lvgl_fb_bytes);
        static lv_disp_draw_buf_t draw_buf;
        lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
        lv_disp_drv_init(&disp_drv);
        disp_drv.hor_res  = DISP_HOR_RES;
        disp_drv.ver_res  = DISP_VER_RES;
        disp_drv.flush_cb = lvgl_flush_cb;
        disp_drv.draw_buf = &draw_buf;
        lv_disp_drv_register(&disp_drv);
    }

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
#if LAUNCHER_HIRES
    // The theme's padding/border at exactly 2x: the top bar's -15 is measured
    // from cont's content area (see below), so this is what keeps it in place.
    if (s_lhr > 1) ui_hr_card_fix(cont);
#endif
    lv_obj_set_size(cont, LHR(DISP_HOR_RES), LHR(DISP_VER_RES));
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);
    // Drop the default theme's rounded grey card frame. The wallpaper is a
    // square-cornered child drawn OVER cont's own background, so a radius here
    // buys nothing but a mismatch: the picture runs straight into the corners
    // the frame has rounded off, and the frame line shows as four stray arcs.
    // Squaring cont is what makes the wallpaper read as the screen itself.
    //
    // border_OPA, not border_width: the width is part of the content-area
    // geometry the top bar's -15 alignment is measured against (see the
    // create_top_bar/create_bottom_bar note in step_app.h), so zeroing the
    // width would shove the bar off the top edge. Hiding it costs nothing.
#if !LAUNCHER_LEGACY_STYLE
    lv_obj_set_style_radius(cont, 0, 0);
    lv_obj_set_style_border_opa(cont, LV_OPA_TRANSP, 0);
#endif

    // The homescreen picture (/homescreen/bg.png) is loaded *after* the first
    // flush below so the backlight fade reveals the white theme immediately
    // instead of black. We build optimistically in the with-picture style
    // (translucent bars + white text over an opaque white cont); the picture
    // then fades up over that white. If no picture loads we fall back to the
    // readable dark-on-white theme so the white text isn't invisible on white.

    // Heap-allocated launcher state (moved off static .bss to ease RAM pressure).
    launcher_state_t *st = (launcher_state_t *)calloc(1, sizeof(launcher_state_t));

    // Per-app icon and no-icon fallback colour (plus, in the legacy build, the
    // name and blurb), keyed by the app's
    // enum value — so the carousel order is the launcher_app_t order and
    // nothing else, and reordering the apps means editing only that enum.
#ifdef HAVE_launcher_icon_games_png
    st->icon_data[APP_GAMES]     = launcher_icon_games_png;
    st->icon_data_len[APP_GAMES] = launcher_icon_games_png_len;
#endif
#ifdef HAVE_launcher_icon_music_png
    st->icon_data[APP_MUSIC]     = launcher_icon_music_png;
    st->icon_data_len[APP_MUSIC] = launcher_icon_music_png_len;
#endif
#ifdef HAVE_launcher_icon_alarm_png
    st->icon_data[APP_ALARM]     = launcher_icon_alarm_png;
    st->icon_data_len[APP_ALARM] = launcher_icon_alarm_png_len;
#endif
#ifdef HAVE_launcher_icon_photos_png
    st->icon_data[APP_PHOTOS]    = launcher_icon_photos_png;
    st->icon_data_len[APP_PHOTOS] = launcher_icon_photos_png_len;
#endif
#ifdef HAVE_launcher_icon_notes_png
    st->icon_data[APP_NOTES]     = launcher_icon_notes_png;
    st->icon_data_len[APP_NOTES] = launcher_icon_notes_png_len;
#endif
#ifdef HAVE_launcher_icon_steps_png
    st->icon_data[APP_STEPS]     = launcher_icon_steps_png;
    st->icon_data_len[APP_STEPS] = launcher_icon_steps_png_len;
#endif
#ifdef HAVE_launcher_icon_gmeter_png
    st->icon_data[APP_GMETER]    = launcher_icon_gmeter_png;
    st->icon_data_len[APP_GMETER] = launcher_icon_gmeter_png_len;
#endif
#ifdef HAVE_launcher_icon_cart_png
    st->icon_data[APP_CART]      = launcher_icon_cart_png;
    st->icon_data_len[APP_CART]  = launcher_icon_cart_png_len;
#endif
#ifdef HAVE_launcher_icon_transfer_png
    st->icon_data[APP_TRANSFER]  = launcher_icon_transfer_png;
    st->icon_data_len[APP_TRANSFER] = launcher_icon_transfer_png_len;
#endif
#ifdef HAVE_launcher_icon_settings_png
    st->icon_data[APP_SETTINGS]  = launcher_icon_settings_png;
    st->icon_data_len[APP_SETTINGS] = launcher_icon_settings_png_len;
#endif

#if LAUNCHER_LEGACY_STYLE
    // Names come from the shared table so the Settings app's "Hide Apps" rows
    // and this carousel always show the same word for an app.
    for (int i = 0; i < APP_COUNT; i++) st->label[i] = launcher_app_names[i];
    st->hint[APP_GAMES]    = "Play a game";
    st->hint[APP_MUSIC]    = "Listen to music";
    st->hint[APP_ALARM]    = "Go to bed";
    st->hint[APP_PHOTOS]   = "View your pics";
    st->hint[APP_NOTES]    = "Write it down";
    st->hint[APP_STEPS]    = "Take a walk";
    st->hint[APP_GMETER]   = "Drive your car";
    st->hint[APP_CART]     = "Dump a cartridge";
    st->hint[APP_TRANSFER] = "Move your files";
    st->hint[APP_SETTINGS] = "Perfect your Pal";
#endif

    // Build the carousel order: every app the user hasn't hidden, in enum order.
    // Settings is forced in regardless — it owns the editor that un-hides the
    // others, so it must always be reachable.
    st->vis_n = 0;
    for (int i = 0; i < APP_COUNT; i++) {
        if (i != APP_SETTINGS && (g_hidden_apps & (1u << i))) continue;
#if !ENABLE_CART_PORT
        // Cart IS board-gated, unlike Transfer below: the whole bus is four
        // shift registers on the ESP32's SPI3 and there is no RP2350 path to a
        // cartridge at all, so on a board with no slot the app can do nothing.
        // Gated HERE and not in launcher_app_t, because that enum is a storage
        // format (see APP_CART) and must be identical on every board.
        if (i == APP_CART) continue;
#endif
        // File Transfer is NOT ESP-gated: its USB half is pure RP2350 + TinyUSB
        // (usb_msc.h), so a board with no co-processor still gets the app --
        // just without the Wi-Fi transport the A button would otherwise offer.
        st->vis[st->vis_n++] = (uint8_t)i;
    }

    st->fallback_col[APP_GAMES]    = 0x3070D0;
    st->fallback_col[APP_MUSIC]    = 0x30A050;
    st->fallback_col[APP_ALARM]    = 0xD06030;
    st->fallback_col[APP_PHOTOS]   = 0xC71585;
    st->fallback_col[APP_NOTES]    = 0xF2B01E;   // inside notes.png's gold gradient
    st->fallback_col[APP_STEPS]    = 0x00BFA5;
    st->fallback_col[APP_GMETER]   = 0x9040C0;
    st->fallback_col[APP_CART]     = 0x8D6E63;
    st->fallback_col[APP_TRANSFER] = 0x0288D1;
    st->fallback_col[APP_SETTINGS] = 0x607D8B;

    // App icons are embedded at build time from the project's images/ folder.
    // Each gets its corners rounded into its alpha at load time, at the same
    // radius the slot's clip_corner used to apply, so the icon is rounded in its
    // own pixels at every zoom instead of only on frames where the draw-time
    // mask happens to be in force. Costs w*h bytes per icon (~4KB of the
    // launcher's own, freed with the rest in launcher_free_images).
    bool icons_rounded_all = true;
    for (int i = 0; i < APP_COUNT; i++) {
        if (!st->icon_data[i] || st->icon_data_len[i] == 0) continue;
        uint16_t *ip = NULL; int iw = 0, ih = 0;
        if (png_load_rgb565_inflate_mem(st->icon_data[i], st->icon_data_len[i], &ip, &iw, &ih)) {
            // Radius scales with the art so a differently-sized icon still
            // matches the 12px-at-64px corner the UI is drawn around.
            bool rounded = launcher_round_icon_corners(&ip, iw, ih, (12 * iw) / 64);
            if (!rounded) icons_rounded_all = false;
            lv_img_dsc_t *d = launcher_wrap_img(ip, iw, ih, rounded);
            if (d) { st->icon_dsc[i] = d; st->icon_pix[i] = ip; }
            else   { free(ip); }
        }
    }

    // Reuse the shared top bar for "Pico Pal" + time/battery, but WITHOUT its
    // rule: the homescreen is the one screen with no list under the bar for a
    // line to separate, so the divider only chopped the wallpaper in two. Every
    // other screen still gets the bordered bar — this is a launcher-local
    // restyle, not a change to create_top_bar.
    //
    // There is deliberately no bottom bar here either. It carried a one-line
    // app blurb ("Play a game"), which said nothing the icon and its name don't
    // already say, and a second rule across the picture to say it. The name
    // under the icon is now the only caption, which also keeps the caption
    // attached to the thing it names as the strip glides.
    lv_obj_t *status_label;
    lv_obj_t *top_bar = create_top_bar_ex(cont, &status_label, s_lhr);
    update_status_label(status_label);
    // NULL in the current build and stays that way; the legacy build fills them
    // in below. Declared unconditionally so the handful of sites that touch
    // them don't each need their own #if.
    lv_obj_t *bot_bar = NULL, *hint_left = NULL, *name_lbl = NULL;
#if LAUNCHER_LEGACY_STYLE
    lv_obj_t *hint_right = NULL;
    bot_bar = create_bottom_bar(cont, &hint_left, &hint_right);
    lv_label_set_text(hint_right, "");
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_10/2, 0);
    lv_obj_set_style_bg_opa(bot_bar, LV_OPA_10/2, 0);
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(bot_bar); i++)
        lv_obj_set_style_text_color(lv_obj_get_child(bot_bar, i), lv_color_white(), 0);
#else
    lv_obj_set_style_border_width(top_bar, 0, 0);
    // Fully transparent, not merely translucent: the old LV_OPA_10/2 wash was
    // too faint to read as a bar and too visible to ignore -- it just greyed a
    // 20px strip of the wallpaper. The text carries itself over the picture via
    // the per-label colour pick + 1px shadow set up below, so it needs no plate
    // under it. (Fallback below restyles this if no picture loads.)
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_TRANSP, 0);
#endif
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(top_bar); i++)
        lv_obj_set_style_text_color(lv_obj_get_child(top_bar, i), lv_color_white(), 0);

    // Coverflow strip: one icon object per visible-or-staging slot, all aligned
    // to the same centre and moved apart by their translate_x. Created before
    // the auto-launch overlay so that stays on top of the centre icon. No edge
    // arrows: a missing neighbour is what tells you you're at an end.
    lv_obj_t *slot[LAUNCHER_CF_SLOTS];
    for (int k = 0; k < LAUNCHER_CF_SLOTS; k++) {
        slot[k] = lv_img_create(cont);
        lv_obj_clear_flag(slot[k], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(slot[k], 64, 64);              // icons are 64x64 (zoomed
        lv_obj_set_style_radius(slot[k], LHR(12), 0);  // 2x on hi-res); also rounds
                                                       // the fallback square
        lv_obj_set_style_border_width(slot[k], 0, 0);
        lv_obj_set_style_pad_all(slot[k], 0, 0);
        lv_obj_set_style_bg_opa(slot[k], LV_OPA_TRANSP, 0);
        // The icons carry their own rounded corners in alpha now, so the
        // draw-time radius mask is only kept if some icon's bake couldn't
        // allocate (that one would otherwise show as a hard square). Off
        // otherwise — the mask was both the source of the square-until-it-lands
        // corners and a per-frame cost. The colored fallback square doesn't need
        // it either way: that's the object's own background, and lv_draw_rect
        // rounds a background by `radius` without any clipping.
        //
        // Never on the hi-res screen: the mask is the 64x64 BOX's, and the icon
        // is drawn zoomed 2x beyond it, so it would cut the icon to its middle.
        // A failed bake there just shows square corners.
        lv_obj_set_style_clip_corner(slot[k], !icons_rounded_all && s_lhr == 1, 0);
        // Constant parts of the depth cues; the per-frame opacities that drive
        // them live in launcher_cf_layout.
        lv_obj_set_style_img_recolor(slot[k], lv_color_black(), 0);
        lv_obj_set_style_img_recolor_opa(slot[k], LV_OPA_TRANSP, 0);
        // No shadow here on purpose — see the LAUNCHER_CF_SIDE_* block above.
        lv_obj_align(slot[k], LV_ALIGN_CENTER, 0, LHR(LAUNCHER_CF_Y));
        lv_obj_add_flag(slot[k], LV_OBJ_FLAG_HIDDEN);    // laid out below
    }

#if LAUNCHER_LEGACY_STYLE
    // Sits LAUNCHER_CF_NAME_Y below centre, i.e. just under the 64px icon.
    name_lbl = lv_label_create(cont);
    lv_obj_set_style_text_font(name_lbl, UI_FONT_10, 0);
    lv_obj_set_style_text_color(name_lbl, lv_color_white(), 0);
    lv_obj_align(name_lbl, LV_ALIGN_CENTER, 0, LAUNCHER_CF_NAME_Y);
#endif

    // Overlay that fades in over the pre-selected icon during the 1s before
    // auto-launch to telegraph that something is about to happen. Only created
    // when Music or Games is pre-selected — otherwise auto-launch can't fire.
    // A hidden app is never pre-selected, so it can never auto-launch either —
    // check that here too rather than building an overlay that can't fire.
    bool auto_launch_eligible = (last_used_app == APP_MUSIC || last_used_app == APP_GAMES) &&
                                !(g_hidden_apps & (1u << last_used_app));
    lv_obj_t *auto_launch_overlay = NULL;
    if (auto_launch_eligible) {
        auto_launch_overlay = lv_obj_create(cont);
        lv_obj_set_size(auto_launch_overlay, LHR(64), LHR(64));
        lv_obj_align(auto_launch_overlay, LV_ALIGN_CENTER, 0, LHR(LAUNCHER_CF_Y));
        lv_obj_set_style_radius(auto_launch_overlay, LHR(12), 0);
        lv_obj_set_style_border_width(auto_launch_overlay, 0, 0);
        lv_obj_set_style_pad_all(auto_launch_overlay, 0, 0);
        lv_obj_set_style_bg_color(auto_launch_overlay, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(auto_launch_overlay, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(auto_launch_overlay, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(auto_launch_overlay, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(auto_launch_overlay);
    }

    // sel is a POSITION on the strip, not an app enum. Start on the last-used app
    // if it's still visible; if the user hid it since, fall back to Games, and to
    // position 0 (whatever that is now) if Games is hidden too. Settings is never
    // the last-used app (see the bottom of this function), but a system.bin saved
    // before that rule can still name it -- treat it like a hidden app.
    int sel = 0;
    for (int i = 0; i < st->vis_n; i++) {
        if (st->vis[i] == last_used_app && last_used_app != APP_SETTINGS) { sel = i; break; }
        if (st->vis[i] == APP_GAMES)     { sel = i; }   // fallback, keep looking
    }
    launcher_select(st, sel, slot, name_lbl, hint_left);
    launcher_cf_layout(sel, st->vis_n, slot, (int32_t)sel << 8);   // strip at rest, centred

    // Reveal the white theme immediately: flush it once before touching the SD
    // card so the async backlight ramp fades in over the UI (white + centered
    // icon) instead of a black screen.
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1);
    lv_timer_handler();

    // Now bring up the background and fade it up over the white theme. The
    // backlight keeps ramping on its timer meanwhile. Priority:
    //   1. the SD-card wallpaper for the current day/night phase, then the
    //      other phase's file as a fallback  (user-supplied, blocking ~20ms)
    //   2. the embedded wallpaper.png default  (no SD card needed)
    //   3. the plain white theme               (fallback below)
    // want_white_theme forces (3) regardless; it's a placeholder for a future
    // settings toggle ("homescreen theme"), so the white path stays reachable.
    bool have_bg = false;
#if LAUNCHER_ENABLE_BG
    bool want_white_theme = false;
    if (!want_white_theme) {
        // 1. User background on the SD card. The session-wide power latch +
        //    watchdog (armed at run_launcher entry) already protect this
        //    SD-mounted read; a switch-off during it is caught by the main
        //    loop's handler a few ms later. Just pet the dog around the decode.
        //    The flash-default decode below touches no SD.
        sd_card_t *pSD = sd_get_by_num(0);
        // The mount is the one failure BOTH candidates share, so a flaky one
        // takes the wallpaper out entirely -- go through the recovering mount.
        if (sd_mount_retry("bg")) {
            // Night phase first when we're in it, day first otherwise; the
            // other one is the fallback so a user who only set ONE wallpaper
            // still gets it around the clock.
            // Two slots: this phase's wallpaper, then the other phase's as a
            // fallback so a user who set only ONE still gets it around the clock.
            static const launcher_bg_slot_t day_slot   = {
                LAUNCHER_BG_CACHE_PATH, LAUNCHER_BG_PATH, LAUNCHER_BG_JPG_PATH };
            static const launcher_bg_slot_t night_slot = {
                LAUNCHER_BG_NIGHT_CACHE_PATH, LAUNCHER_BG_NIGHT_PATH, LAUNCHER_BG_NIGHT_JPG_PATH };
            const launcher_bg_slot_t *cand[2];
            bool night = (g_active_profile == NIGHT_PROFILE_NIGHT);
            if (night) { cand[0] = &night_slot; cand[1] = &day_slot; }
            else       { cand[0] = &day_slot;   cand[1] = &night_slot; }
            printf("[bg] phase=%s, trying %s then %s\n",
                   night ? "NIGHT" : "DAY", cand[0]->cache, cand[1]->cache);
            for (int c = 0; c < 2 && !have_bg; c++) {
                bool missing = false;
                have_bg = launcher_try_bg(cont, pSD, cand[c], &missing);
                // A failed candidate may have wedged the card (see
                // sd_mount_retry). Re-mount before the next one rather than
                // reading the whole rest of the boot off a dead bus -- but not
                // for a candidate that was merely absent, which touched nothing.
                if (!have_bg && !missing && !sd_mount_retry("bg-remount")) break;
            }
            f_unmount(pSD->pcName);
        }
        watchdog_update();
        if (!have_bg) printf("[bg] no card wallpaper -- using the flash default\n");
        // 2. Built-in default wallpaper (decoded from flash, no SD needed).
#ifdef HAVE_launcher_bg_default_png
        if (!have_bg) {
            uint16_t *pix = NULL; int w = 0, h = 0;
            if (png_load_rgb565_inflate_mem(launcher_bg_default_png,
                                            launcher_bg_default_png_len, &pix, &w, &h)) {
                have_bg = launcher_apply_bg(cont, pix, w, h);
            }
        }
#endif
    }
#endif // LAUNCHER_ENABLE_BG

    // Text colour vs. the picture:
    //   - no picture -> dark text on the opaque white theme (the white text
    //                   built above would be invisible), and the bar goes solid
    //                   again: with no wallpaper there is nothing to show
    //                   through, so the grey band is the only thing giving the
    //                   blank white screen a header.
    //   - picture    -> every text item picks its own colour from the patch of
    //                   picture beneath it and gets a 1px shadow in the
    //                   opposite colour, so neither a bright wallpaper nor a
    //                   light/dark split inside one label can hide it. The bar
    //                   itself stays fully transparent.
    if (!have_bg) {
        lv_color_t dark = lv_color_hex(LAUNCHER_FG_DARK_HEX);
        lv_obj_set_style_bg_opa(top_bar, LV_OPA_COVER, 0);
        for (uint32_t i = 0; i < lv_obj_get_child_cnt(top_bar); i++)
            lv_obj_set_style_text_color(lv_obj_get_child(top_bar, i), dark, 0);
#if LAUNCHER_LEGACY_STYLE
        lv_obj_set_style_text_color(name_lbl, dark, 0);
        lv_obj_set_style_bg_opa(bot_bar, LV_OPA_COVER, 0);
        for (uint32_t i = 0; i < lv_obj_get_child_cnt(bot_bar); i++)
            lv_obj_set_style_text_color(lv_obj_get_child(bot_bar, i), dark, 0);
#endif
        lv_tick_inc(1);
        lv_timer_handler();
    } else {
        // Snapshot the bar children first: launcher_shadow_add() inserts into
        // the same parent, so the child list grows while we walk it.
        lv_obj_t *bar_txt[LAUNCHER_SHADOW_MAX];
        uint8_t   bar_n = 0;
        lv_obj_t *bars[2] = { top_bar, bot_bar };   // bot_bar NULL unless legacy
        for (int b = 0; b < 2 && bars[b]; b++)
            for (uint32_t i = 0; i < lv_obj_get_child_cnt(bars[b]) && bar_n < LAUNCHER_SHADOW_MAX; i++) {
                lv_obj_t *ch = lv_obj_get_child(bars[b], i);
                if (lv_obj_check_type(ch, &lv_label_class)) bar_txt[bar_n++] = ch;
            }
        for (uint8_t i = 0; i < bar_n; i++) launcher_shadow_add(bar_txt[i]);
        launcher_shadow_add(name_lbl);   // no-ops on NULL (current build)
        if (auto_launch_overlay && g_launcher_bg_light) {
            // The pre-launch flash has to darken a light picture, not brighten it.
            lv_obj_set_style_bg_color(auto_launch_overlay, lv_color_black(), 0);
        }
        lv_tick_inc(1);
        lv_timer_handler();
    }

#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
    // Power-on chime, started HERE so it lands with the homescreen reveal: the
    // wallpaper's LAUNCHER_BG_FADE_MS fade is armed and the first full frame has
    // been flushed just above, so the 167ms of audio and the 200ms fade bloom
    // together and finish within ~30ms of each other -- the sound IS the reveal,
    // rather than a beep bolted on after it.
    //
    // Living in the launcher (not main) is deliberate twice over: the held-button
    // quick-launches bypass this function entirely, so they correctly get no
    // chime, and the transfer is DMA-backed so it costs the fade nothing -- the
    // call expands the whole chime into dma_buf and arms ONE transfer, then
    // returns; main.c joins it after this function.
    // ...and it is the user's to switch off: g_startup_chime comes from
    // system.bin, which is read long before the launcher draws. Skipping the
    // call is all that is needed -- main.c's startup_chime_finish() is a no-op
    // when nothing was armed, so dma_buf still drops back to the gameplay size.
    if (g_startup_chime) play_startup_chime();
#endif

    // Input loop (mirrors rom_file_selector cadence + battery handling).
    bool up = true, down = true, left = true, right = true, a = true, b = true, start = true;
    static bool prev_left = true, prev_right = true, prev_a = true, prev_start = true;
    bool prev_up = true, prev_down = true, prev_b = true;
    start = gpio_read(IOX_B_START);

    // Coverflow glide state, advanced by the loop below from elapsed time:
    // cf_pos is where the strip currently sits (app units, 8.8 fixed point),
    // cf_from where the running glide started, and sel is always its target.
    // The strip starts settled on the pre-selected app.
    int32_t  cf_pos     = (int32_t)sel << 8;
    int32_t  cf_from    = cf_pos;
    uint32_t cf_dur_ms  = LAUNCHER_CF_GLIDE_MS;
    uint64_t cf_start_us = 0;
    bool     cf_moving  = false;

    // Hold-to-repeat state for the direction buttons: which way is currently
    // held (0 = none), when that hold started or last repeated, and whether the
    // initial delay has already elapsed.
    int      nav_held    = 0;
    uint64_t nav_hold_us = 0;
    bool     nav_repeating = false;
    print_memory_usage();

    // Pocket use case: if Music or Games was the last app used (so it's
    // pre-selected on boot) and the user doesn't touch any button for 3s,
    // auto-launch it. Edge-detected so holding the power button at boot doesn't count.
    const uint64_t auto_launch_us = 3000000ULL;
    uint64_t launcher_entry_us = time_us_64();
    bool user_interacted = false;

#if LAUNCHER_IDLE_FADE
    // Idle wallpaper view (LAUNCHER_IDLE_FADE): when a button was last down,
    // the strip's fade (8.8 fixed point, linear in time -- eased when shown),
    // and whether the press that woke it is still being swallowed.
    uint64_t idle_since_us = launcher_entry_us;
    uint64_t fade_prev_us  = launcher_entry_us;
    int32_t  strip_fade    = 255 << 8;
    bool     wake_swallow  = false;
#endif

    // Background music preload: a few directory entries are scanned per idle
    // frame so that picking Music is instant (no "loading" screen). Start after
    // the short bg fade so its initial SD mount doesn't hitch the fade-in. The
    // result is kept for Music or freed for any other app in the cleanup below.
    //
    // The scan needs no protection window of its own anymore: the session-wide
    // power latch + watchdog (armed at run_launcher entry) already guarantee the
    // switch can't yank Vcc out from under the mounted card, and an intentional
    // switch-off is handled in software below (which also persists the steps).
    const uint64_t prefetch_start_us = launcher_entry_us + (LAUNCHER_BG_FADE_MS + 60) * 1000ULL;

    // Frame pacing + background-scan state (see the LAUNCHER_PF_* block above).
    // lv_tick_ref_us is the real-time base LVGL is ticked from; keeping the
    // sub-millisecond remainder in it means the tick tracks wall clock exactly
    // instead of drifting a fraction of a ms per frame.
    uint64_t lv_tick_ref_us  = time_us_64();
    uint64_t pf_last_run_us  = lv_tick_ref_us;   // last frame a slice actually ran
    bool     ui_animating    = false;            // set per frame by whatever is moving
#if LAUNCHER_PF_PROFILE
    uint32_t pf_frames = 0, pf_slices = 0, pf_skipped = 0;
    uint32_t pf_worst_frame_us = 0, pf_worst_slice_us = 0;
#endif

    launcher_app_t result = APP_GAMES;
    while (true) {
        uint64_t frame_start_us = time_us_64();
        ui_animating = false;

        watchdog_update();   // power is latched for the whole launcher session

        // The periodic timer flag fires regardless of ENABLE_BAT_MONITORING; we
        // always consume it to tick the top-bar clock (RTC read), and only run
        // the battery sampling when monitoring is enabled.
        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_label);
        }
#if ENABLE_BAT_MONITORING
        if (low_power_shutdown) {
            mp3_prefetch_discard();   // unmount the card if a scan was in flight
            rom_prefetch_discard();
            // Persist settings + today's step total on battery-die too (matches gameplay).
            menu_power_off_save_settings();
            step_counter_sample();
            step_counter_save();
#if ENABLE_ESP
            bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
            sd_settle_for_power_off();
            release_power();
            sleep_ms(1);
            watchdog_disable();
            shutdown_screen(1500);
            shutdown_peripherals(true);
            sleep_ms(10);
        }
        battery_dead_park();
#endif
        // Switch flipped off: power is latched for the whole session, so this is
        // our software window. Tear down any in-flight scan first (releases the
        // SD mount), then persist system.bin if a game session left it dirty
        // (in-game menu edits ride Exit -> picker -> home without a write), the
        // step total, settle the card, drop the latch. watchdog_reboot as a
        // fallback so a spurious read can't wedge us with power latched.
        if (!gpio_read(GPIO_SW_OUT)) {
            mp3_prefetch_discard();   // close dir + unmount so steps.bin can mount
            rom_prefetch_discard();
            menu_power_off_save_settings();
            step_counter_sample();
            step_counter_save();
#if ENABLE_ESP
            bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
            sd_settle_for_power_off(); // let the card finish committing before Vcc drops
            release_power();          // switch already off + hold dropped -> Vcc falls
            sleep_ms(100);
            watchdog_reboot(0, 0, 0); // fallback if Vcc didn't actually drop
        }

        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            start = gpio_read(IOX_B_START);
#if ENABLE_ESP
            // Clear a Port1-sourced ESP event (BT doorbell) — a Port0 button read
            // won't, and it would leave nINT stuck asserted at the home screen.
            esp_event_poll();
#endif
        }
#if ENABLE_ESP
        // Step the boot auto-connect sweep: the home screen is usually where it
        // lands, and nothing else would advance it to the next paired device (or
        // power the radio back down when none of them answer).
        bt_service_idle();
#endif

#if LAUNCHER_IDLE_FADE
        // Any button down is activity. One pressed while the icons are mostly
        // faded only brings them back: it is swallowed (no move, no launch)
        // until every button is up again. (Holding resets the idle timer, so
        // a button found down while faded was pressed just now.)
        {
            const bool any_down = !up || !down || !left || !right || !a || !b || !start;
            if (any_down) {
                if (strip_fade < (128 << 8)) wake_swallow = true;
                idle_since_us = time_us_64();
            } else {
                wake_swallow = false;
            }
        }
#endif

        // Direction input. The carousel crossfade never blocks here: it is
        // advanced once per loop pass below, so input is always sampled within
        // one pass (~8ms) instead of being swallowed by a 240ms sleep loop.
        // The button state read above persists between IOX interrupts, so a
        // held direction reads as held here and can repeat.
        uint64_t now_nav = time_us_64();
        int nav = 0;
        int held = 0;
        // Up/Down are INVERTED relative to Left/Right on purpose: the strip
        // scrolls like a wheel under the thumb, so pushing Up rolls the next
        // app toward you (the way Left/Right's Right does), not the previous.
        // The legacy build kept Up == Left.
#if LAUNCHER_LEGACY_STYLE
        if      (!left  || !up)   held = -1;
        else if (!right || !down) held = +1;
#else
        if      (!left  || !down) held = -1;
        else if (!right || !up)   held = +1;
#endif

#if LAUNCHER_IDLE_FADE
        // A waking press: keep the repeat clock at "just pressed" so neither
        // the press nor holding it moves the strip.
        if (wake_swallow) { nav_held = held; nav_hold_us = now_nav; nav_repeating = false; }
#endif
        if (held != nav_held) {              // press or release edge
            nav_held = held;
            nav_hold_us = now_nav;
            nav_repeating = false;
            nav = held;                      // fresh press moves immediately
        } else if (held) {                   // still held: repeat on schedule
            uint64_t due = nav_repeating ? (LAUNCHER_NAV_REPEAT_PERIOD_MS * 1000ULL)
                                         : (LAUNCHER_NAV_REPEAT_DELAY_MS  * 1000ULL);
            if (now_nav - nav_hold_us >= due) {
                nav = held;
                nav_hold_us = now_nav;
                nav_repeating = true;
            }
        }
        // Don't run off either end (a hold at the last app just sits there).
        if ((nav < 0 && sel <= 0) || (nav > 0 && sel >= st->vis_n - 1)) nav = 0;

        if (nav) {
            sel += nav;
            bool holding = nav_repeating;    // a hold is travelling by definition

            // The slot contents update NOW: the strip is what animates, and
            // it glides from wherever it currently is toward the new selection,
            // so input mid-glide retargets instead of queueing.
            launcher_select(st, sel, slot, name_lbl, hint_left);
            cf_from     = cf_pos;
            cf_start_us = now_nav;
            cf_dur_ms   = holding ? LAUNCHER_CF_GLIDE_HOLD_MS : LAUNCHER_CF_GLIDE_MS;
            cf_moving   = true;
            // Re-place immediately: the slots now point at different apps, so
            // their positions must follow in the same pass or the strip renders
            // one frame of new icons at old positions.
            launcher_cf_layout(sel, st->vis_n, slot, cf_pos);
        }

        // Advance the glide from elapsed time, ease-out so it decelerates into
        // place. Nothing is touched once settled, so an idle homescreen redraws
        // nothing at all.
        if (cf_moving) {
            // The strip is in flight: this frame belongs to the animation, and
            // the background scans stay off it (LAUNCHER_PF_* block above).
            ui_animating = true;
            int32_t  target = (int32_t)sel << 8;
            uint32_t el_ms  = (uint32_t)((now_nav - cf_start_us) / 1000ULL);
            if (el_ms >= cf_dur_ms) {
                cf_pos = target;
                cf_moving = false;
            } else {
                uint32_t p   = (256u * el_ms) / cf_dur_ms;      // 0..255 linear
                uint32_t inv = 256u - p;
                uint32_t e   = 256u - ((inv * inv) >> 8);       // ease-out quadratic
                cf_pos = cf_from + (int32_t)(((int64_t)(target - cf_from) * (int32_t)e) >> 8);
            }
            launcher_cf_layout(sel, st->vis_n, slot, cf_pos);
        }

#if LAUNCHER_IDLE_FADE
        // The idle wallpaper view: fade the strip out after the idle delay, back
        // in on activity (or while it glides). Time-based like the glide, so a
        // slow frame doesn't slow it; the layout is only re-applied when the
        // visible opacity actually changes. Eased (smoothstep), so the fade
        // settles in and out instead of starting/stopping abruptly.
        {
            const uint64_t now_f = time_us_64();
            const bool hide = have_bg && !cf_moving &&
                              (now_f - idle_since_us) >= (uint64_t)LAUNCHER_IDLE_FADE_DELAY_MS * 1000ULL;
            const int32_t target = hide ? 0 : (255 << 8);
            if (strip_fade != target) {
                const uint32_t span_us = (hide ? LAUNCHER_IDLE_FADE_OUT_MS : LAUNCHER_IDLE_FADE_IN_MS) * 1000u;
                int32_t step = (int32_t)(((now_f - fade_prev_us) * (uint64_t)(255u << 8)) / span_us);
                if (step < 1) step = 1;
                strip_fade = hide ? (strip_fade - step < 0 ? 0 : strip_fade - step)
                                  : (strip_fade + step > target ? target : strip_fade + step);
                const uint32_t x = (uint32_t)strip_fade >> 8;                    // 0..255
                const uint8_t  o = (uint8_t)((x * x * (765u - 2u * x)) / 65025u); // smoothstep
                if (o != s_lcf_opa) {
                    s_lcf_opa = o;
                    launcher_cf_layout(sel, st->vis_n, slot, cf_pos);
                    // The bars by their OBJECT opacity, which LVGL multiplies
                    // into everything drawn inside them -- labels and their
                    // shadows alike -- so the status label's own text_opa (the
                    // steps flash, status_flash_timer_cb) carries on untouched.
                    lv_obj_set_style_opa(top_bar, o, 0);
                    if (bot_bar) lv_obj_set_style_opa(bot_bar, o, 0);   // legacy build
                    // The legacy build's caption goes with its icon (its shadow
                    // mirrors text_opa).
                    if (name_lbl) lv_obj_set_style_text_opa(name_lbl, o, 0);
                }
                ui_animating = true;   // keep the background scans off its frames
            }
            fade_prev_us = now_f;
        }
#endif

        if (((!a && prev_a) || (!start && prev_start))
#if LAUNCHER_IDLE_FADE
            && !wake_swallow   // a waking A/START launches nothing
#endif
           ) {
            result = (launcher_app_t)st->vis[sel];
            break;
        }

        if (!user_interacted) {
            if ((!up && prev_up) || (!down && prev_down) ||
                (!left && prev_left) || (!right && prev_right) ||
                (!a && prev_a) || (!b && prev_b) || (!start && prev_start)) {
                user_interacted = true;
                if (auto_launch_overlay) {
                    lv_obj_add_flag(auto_launch_overlay, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_set_style_bg_opa(auto_launch_overlay, LV_OPA_TRANSP, 0);
                }
            } else if (auto_launch_eligible && st->vis[sel] == last_used_app) {
                uint64_t elapsed = time_us_64() - launcher_entry_us;
                if (elapsed >= auto_launch_us) {
                    result = (launcher_app_t)last_used_app;
                    break;
                }
                if (auto_launch_overlay && elapsed >= 2000000ULL) {
                    // Pre-launch fade is an animation too — same rule.
                    ui_animating = true;
                    if (lv_obj_has_flag(auto_launch_overlay, LV_OBJ_FLAG_HIDDEN))
                        lv_obj_clear_flag(auto_launch_overlay, LV_OBJ_FLAG_HIDDEN);
                    uint64_t f = elapsed - 2000000ULL;
                    if (f > 1000000ULL) f = 1000000ULL;
                    lv_obj_set_style_bg_opa(auto_launch_overlay,
                        (lv_opa_t)((LV_OPA_60 * f) / 1000000ULL), 0);
                }
            }
        }

        prev_left = left; prev_right = right;
        prev_a = a; prev_start = start;
        prev_up = up; prev_down = down; prev_b = b;

        // Mirror the clock/battery/steps text (and its flash fade) onto the
        // shadows before rendering. No-op when there's no picture.
        launcher_shadows_sync();

        // Tick LVGL by REAL elapsed time rather than a flat 5ms. The flat tick
        // made LVGL's clock run slower than the wall clock by whatever the frame
        // actually cost, so a frame that ran long (a scan slice, a slow card)
        // pushed the redraw out while cf_pos — computed from time_us_64 straight
        // above — had already moved on. That desync IS the visible stutter; a
        // real-time tick keeps the redraw cadence fixed no matter what else the
        // frame did. The remainder stays in lv_tick_ref_us so nothing is lost.
        uint64_t ui_start_us = time_us_64();
        uint32_t tick_ms = (uint32_t)((ui_start_us - lv_tick_ref_us) / 1000ULL);
        if (tick_ms) {
            lv_tick_inc(tick_ms);
            lv_tick_ref_us += (uint64_t)tick_ms * 1000ULL;
        }
        lv_timer_handler();

        // Chew through a slice of the background scans with the frame's LEFTOVER
        // time — after the render, so what a slice eats is the idle sleep that
        // was there anyway instead of time the UI wanted.
        // TWO lists are prefetched — the music playlist AND the sorted ROM list —
        // so picking either Music or Games is instant. They run SEQUENTIALLY
        // (each owns the single SD mount only while active), in PRIORITY ORDER:
        // whichever app was used last is built first, so the most likely pick is
        // ready soonest. The other follows on remaining idle time. We never block
        // on the "wrong" list: if the user picks an app whose list is already
        // done, the cleanup below abandons the other mid-flight scan and launches
        // immediately (see the result handling). The session-wide latch +
        // watchdog already cover the SD mount.
        const uint64_t frame_end_us = frame_start_us + LAUNCHER_FRAME_TARGET_US;
        bool both_done = mp3_prefetch_done() && rom_prefetch_done();
        if (time_us_64() >= prefetch_start_us && !both_done) {
            uint64_t now_pf = time_us_64();
            // Overdue = the animation guard has been holding the scan off for
            // too long (a held direction glides frame after frame). Let one
            // minimum slice through so a long hold slows the scan, not stops it.
            bool overdue = (now_pf - pf_last_run_us) >= (LAUNCHER_PF_MAX_STALL_MS * 1000ULL);

            uint32_t slice_us = 0;
            if (!ui_animating || overdue) {
                if (now_pf < frame_end_us) slice_us = (uint32_t)(frame_end_us - now_pf);
                if (slice_us > LAUNCHER_PF_SLICE_MAX_US) slice_us = LAUNCHER_PF_SLICE_MAX_US;
                // Too little slack to be worth a call — unless we're overdue, in
                // which case take the floor and accept the small overrun.
                if (slice_us < LAUNCHER_PF_SLICE_MIN_US)
                    slice_us = overdue ? LAUNCHER_PF_SLICE_MIN_US : 0;
            }
#if LAUNCHER_PF_PROFILE
            if (!slice_us && ui_animating) pf_skipped++;
#endif
            if (slice_us) {
                if (last_used_app == APP_MUSIC) {
                    if (!mp3_prefetch_done())       mp3_prefetch_step_us(slice_us);
                    else if (!rom_prefetch_done())  rom_prefetch_step_us(slice_us);
                } else {
                    if (!rom_prefetch_done())       rom_prefetch_step_us(slice_us);
                    else if (!mp3_prefetch_done())  mp3_prefetch_step_us(slice_us);
                }
                pf_last_run_us = time_us_64();
#if LAUNCHER_PF_PROFILE
                pf_slices++;
                uint32_t spent = (uint32_t)(pf_last_run_us - now_pf);
                if (spent > pf_worst_slice_us) pf_worst_slice_us = spent;
#endif
            }
        }

        // Pace to a fixed cadence: sleep only what's left of the frame, so a
        // frame that did scan work doesn't ALSO pay the old flat 3ms on top.
        // A frame that overran (render, or an unsplittable sort) just doesn't
        // sleep — the real-time tick above already absorbs it.
        uint64_t frame_now = time_us_64();
        if (frame_now < frame_end_us) sleep_us(frame_end_us - frame_now);
        else                          sleep_us(500);   // never spin flat out
#if LAUNCHER_PF_PROFILE
        uint32_t frame_us = (uint32_t)(time_us_64() - frame_start_us);
        if (frame_us > pf_worst_frame_us) pf_worst_frame_us = frame_us;
        if (++pf_frames >= LAUNCHER_PF_PROFILE_WINDOW) {
            printf("[LPF] worst frame %lu us, worst slice %lu us, slices %lu, "
                   "guard-skips %lu\n",
                   (unsigned long)pf_worst_frame_us, (unsigned long)pf_worst_slice_us,
                   (unsigned long)pf_slices, (unsigned long)pf_skipped);
            pf_frames = pf_slices = pf_skipped = 0;
            pf_worst_frame_us = pf_worst_slice_us = 0;
        }
#endif
    }

    // Keep the prefetched list the chosen app needs; ABANDON the other one no
    // matter what state it's in. This is the "never wait for the irrelevant scan"
    // rule: if Music is picked we discard the (possibly half-built) ROM scan and
    // finalize the playlist, and vice-versa for Games — so a finished list always
    // launches instantly and an unfinished one for the OTHER app is just dropped.
    // Discard the abandoned scan FIRST: if it was the one holding the SD mount,
    // that releases the card so the picked app's finalize can mount and finish.
    // The session-wide latch + watchdog cover the synchronous finish (finalize
    // pets the dog per step).
    if (result == APP_MUSIC) {
        rom_prefetch_discard();              // abandon the irrelevant ROM scan
        mp3_prefetch_finalize_for_music();   // finish the playlist synchronously if needed
        watchdog_update();
    } else if (result == APP_GAMES) {
        mp3_prefetch_discard();              // abandon the irrelevant music scan
        rom_prefetch_finalize_for_games();   // finish the ROM list synchronously if needed
        watchdog_update();
    } else {
        mp3_prefetch_discard();
        rom_prefetch_discard();
#if ENABLE_ESP
        // Games and Music are the only apps that produce audio to send over BT.
        // Anything else (Alarm, Photos, Steps, G-Meter, Settings) has nothing for
        // the radio to carry, so give up any auto-connect still sweeping and cut
        // the ESP's power. The ROM picker is deliberately NOT covered by this: it
        // is the transit hub between games, and dropping the sink there would cost
        // a reconnect on the way back in.
        bt_app_release_esp();
#endif
    }
    // Drop the session latch + watchdog before handing off; the chosen app
    // re-establishes power-hold + watchdog as it needs (gameplay @ main.c, music
    // in play_mp3_stream, alarm in run_alarm_clock, the ROM picker at its own
    // entry; gmeter runs unlatched). This restores the launcher's original
    // no-hold / no-watchdog handoff state.
    release_power();
    watchdog_disable();

    // So essential you don't even know...
    lv_deinit();
    // Quick black transition so the next app doesn't visibly glitch in:
    // blank the displayed framebuffer and hold it briefly before tearing down.
    // The chosen app then draws over black instead of over stale launcher pixels.
    launcher_free_images(st);
    // Shadow table goes back to the heap too — the labels it pointed at died with
    // lv_deinit() above, and holding it would put the launcher's 352 bytes under
    // every allocation the chosen app makes.
    free(g_lsh); g_lsh = NULL; g_lsh_n = 0;
    free(st);
    // this ensure that we are not pulling lvgl_fb in core1 anymore and thus protecting the core
    // from any race conditions while other parts of the code potentially mess with lvgl_fb.
    __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
    sleep_ms(20);
#if LAUNCHER_HIRES
    // Hand fb0-fb2 + lvgl_fb back as the 160x144 buffers every app expects,
    // cleared (they held the 320x288 screen), and scan them as such again.
    ui_hires_end();
#endif
    s_lhr = 1;

    // Prev here I was memsetting the lvgl_fb and thus yanking it from core1 not even parking.
    // this is very bad and wrong practice and caused race conditions where core1 froze up.
    // next time if you'd like to do that you need to wrap it around the shutdown and start lcd
    // I don't need to do this anymore because I went into in_game_menu and found my prev solution
    // to this issue of transistioning lvgl screens and tearing down the memory heavy UIs
    // because we were getting stack issues as well so we solved that by moving to heap and freeing
    // and also the biggest thing is to also deinit lvgl because it gets init everywhere else 
    // and takes up so much memory you don't even know. SO be careful. and keep this in mind pls.
    
    // Persist choice and tear down. Settings is a detour, not a destination: it
    // saves system.bin on exit, so recording it here would bring the home screen
    // back on Settings. Keep whatever app was last used before it instead.
    // (Photos records itself only when it sets a wallpaper -- photo_viewer.h.)
    if (result != APP_SETTINGS) last_used_app = (uint8_t)result;
    // this causes issues with music app where red screen glitch persists.. 
    // it's also not super necassary since it's already called on power downs in music and gameplay
    // and it's fine that it doesn't save for alarm and g-meter since those are kinda 1 off cases
    // and not primary/consistent uses of Pico Pal.
    // save_system_settings_if_changed(lcd_target_brightness, button_target_brightness,
    //                                 pwr_target_brightness, manual_palette_selected,
    //                                 wash_out_level, last_filename_raw, auto_load_state,
    //                                 crt_mode, battery_resume_pending, last_used_app, false);

    return result;
}
