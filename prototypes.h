#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
// Power-on chime (audio.h). Declared here because the launcher in sd.h starts
// it, and sd.h is included BEFORE audio.h.
void play_startup_chime(void);
void startup_chime_finish(void);
#endif

void shutdown_screen(uint32_t duration_ms);
void run_alarm_clock(void);
void sleep_and_shutdown_peripherals();
void gpio_write(uint8_t gpio_num, bool value);
void start_lcd(bool button_leds_restore, bool start_core1);
void shutdown_lcd(bool button_leds_restore, bool shutdown_core1);
// Defined in mp3.h (it needs the Music dim state), used by leds.h.
uint16_t pwr_led_tied_level(void);
void draw_now_playing(lv_obj_t *parent);
void draw_track_list(lv_obj_t *list,
                     char filenames[][256],
                     uint16_t num_file,
                     uint16_t selected,
                     uint16_t page_start);
// Defined in mp3.h, but used earlier in that file (e.g. draw_track_list).
static const char* basename_from_path(const char *path);
// MP3_MAX_PATH_LEN = 256
static inline void mp3_select_relative(int delta, lv_obj_t *mp3_list_obj);

void update_mp3_bottom_bar_shuffle_repeat(lv_obj_t *right,
                                            uint8_t repeat_state,
                                            bool shuffle,
                                            bool paused);
void update_mp3_bottom_bar_left(lv_obj_t *left, const char *text);
void mp3_apply_now_playing_theme();
void open_mp3_menu(void);

// Bluetooth device menu + auto-connect sweep (defined in bluetooth.h, which is
// included late because it needs the shared menu model). Forward-declared here
// because both are called from earlier headers: the "Bluetooth ->" row is
// dispatched by in_game_menu.h/mp3_menu.h, and audio.h's per-loop BT service
// hooks step the sweep.
void run_bt_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                   uint32_t accent);
void bt_auto_service(void);
void bt_auto_connect_start(void);
bool bt_auto_connect_enabled(void);
bool bt_sweep_running(void);
void bt_devices_load(void);
void bt_devices_save_if_dirty(void);
void bt_app_release_esp(void);
void bt_on_stream_lost(void);
void bt_service_idle(void);

// Home-screen playlist prefetch (defined in mp3.h, driven from the launcher in
// sd.h, which is included earlier). The launcher steps the scan while idle,
// then keeps it (Music -> instant) or frees it (any other app / shutdown).
// _step() is the entry-count form (finalize path); _step_us() the time-sliced
// one the launcher frames call, which is what keeps a scan off the carousel.
void mp3_prefetch_step(int budget);
void mp3_prefetch_step_us(uint32_t slice_us);
bool mp3_prefetch_done(void);
void mp3_prefetch_discard(void);
void mp3_prefetch_finalize_for_music(void);

// Home-screen ROM-list prefetch (defined + driven entirely in sd.h). Same idea
// as the playlist prefetch above but for the .gb/.gbc browser: builds the full
// alphabetical list in PSRAM while idle so the picker opens sorted and instant.
// Forward-declared here because load_cart_rom_file() (earlier in sd.h) frees it.
void rom_prefetch_step(int budget);
void rom_prefetch_step_us(uint32_t slice_us);
bool rom_prefetch_done(void);
void rom_prefetch_discard(void);
void rom_prefetch_finalize_for_games(void);

#if ENABLE_CART_PORT
// Play Cartridge (defined in cart_app.h, included last). Declared here because
// its callers come first: the ROM picker and write_cart_ram_file() in sd.h, and
// in_game_save_auto_state() in in_game_menu.h.
//
// cart_play_launch(): the picker's "Play Cartridge" row. true = ROM in PSRAM and
// a cartridge session set up (leave the picker exactly as after an SD pick);
// false = still in the picker with the panel back on, `*why` a short hint-bar
// message or NULL when the user backed out.
bool cart_play_launch(const char **why);
bool cart_play_session_active(void);
bool cart_play_one_off(void);        // "Run cart save on its own": keeps nothing
void cart_play_session_end(void);
void cart_play_write_back(void);     // no-op outside a cartridge session
#endif

// Step counter (defined in step_counter.h, included late). The menu power-off
// paths (launcher / ROM picker in sd.h) latch power for their whole session and
// persist ONLY the step total at switch-off ("light" power-off — menus change
// no system settings).
void step_counter_sample(void);
void step_counter_save(void);

size_t sfe_mem_size(void);
size_t sfe_mem_max_free_size(void);
size_t sfe_mem_sram_max_free_size(void);
size_t sfe_mem_used(void);
size_t sfe_mem_sram_size(void);
size_t sfe_mem_sram_used(void);
size_t sfe_mem_sram_in_use(void);      // without a walk (sfe_pico_alloc.c)
size_t sfe_mem_sram_peak(void);        // the most in use since sfe_mem_sram_peak_reset()
void   sfe_mem_sram_peak_reset(void);
bool   sfe_mem_sram_add_region(void *mem, size_t bytes);
size_t sfe_mem_psram_size(void);
size_t sfe_mem_psram_used(void);
void  *sfe_mem_psram_malloc(size_t size);   // main PSRAM pool only, never SRAM
void  *psram_malloc(size_t size);
void   psram_free(void *ptr);
void  *psram_calloc(size_t num, size_t size);
size_t psram_explicit_size(void);
size_t psram_explicit_used(void);

// PCM decode buffers live in PSRAM when 32-bit audio is on — the larger 32-bit
// buffers would not fit alongside the decoders in scarce SRAM. 16-bit keeps the
// legacy SRAM path unchanged. (USE_I2S_32BIT is always defined via CMake -D.)
#if USE_I2S_32BIT
#define PCM_ALLOC(sz)  psram_malloc(sz)
#define PCM_FREE(p)    psram_free(p)
#else
#define PCM_ALLOC(sz)  malloc(sz)
#define PCM_FREE(p)    free(p)
#endif

void imu_read_accel_raw(int16_t *ax, int16_t *ay, int16_t *az);