// mp3_menu.h — In-menu overlay for the MP3 player.
// Triggered by START+SELECT. Uses Blue Cola color scheme.
// Included after in_game_menu.h, mp3.h, sd.h, audio.h in main.c.
#pragma once

#define MP3_MENU_ACCENT  0x0094E1   // Blue Cola accent (matches ACCENT_COLOR in mp3.h)
// Row count is computed at build time (mp3_menu_count) since it varies with
// ENABLE_EQ and the menu scope. See mp3_build_menu_items().
#define MP3_GAIN_MIN     80
#define MP3_GAIN_MAX     127

// ================================================================
// Value text getters
// ================================================================

static void mp3_get_shuffle_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_shuffle_enabled ? "ON" : "OFF");
}

static void mp3_get_repeat_text(char *out, size_t sz) {
    static const char *names[] = { "Off", "Once", "Loop" };
    snprintf(out, sz, "%s", names[(int)g_repeat_mode % 3]);
}

static void mp3_get_lock_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_buttons_locked ? "ON" : "OFF");
}

static void mp3_get_gain_text(char *out, size_t sz) {
    static char bar[32];
    make_slider_bar(bar, sizeof(bar),
                    g_analog_gain - MP3_GAIN_MIN,
                    MP3_GAIN_MAX  - MP3_GAIN_MIN, 10);
    snprintf(out, sz, "%s %d", bar, g_analog_gain);
}

static void mp3_get_3d_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_3d_enabled ? "ON" : "OFF");
}

// "Spk Mono" = the auto mode: mono out of the built-in speakers (whose ~70mm
// spacing makes for a narrow stereo image some people would rather not hear),
// real stereo the moment headphones (or a BT sink) take over.
static void mp3_get_mono_text(char *out, size_t sz) {
    static const char *names[] = { "Stereo", "Mono", "Spk Mono" };
    snprintf(out, sz, "%s", names[(int)g_channel_mode % CH_MODE_COUNT]);
}

static void mp3_get_always_on_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_mp3_always_on ? "ON" : "OFF");
}

static void mp3_get_audio_mode_text(char *out, size_t sz) {
    static const char *names[] = { "Auto", "SPK+HP" };
    snprintf(out, sz, "%s", names[(int)audio_mode % 2]);
}

#if ENABLE_EQ
static void mp3_get_eq_text(char *out, size_t sz) {
    static const char *names[] = { "Flat", "Bass+", "Treble+", "V-Curve", "Vocal" };
    snprintf(out, sz, "%s", names[g_eq_preset % EQ_PRESET_COUNT]);
}
#endif

static void mp3_get_spk_gain_text(char *out, size_t sz) {
    static const char *names[] = { "6dB", "12dB", "18dB", "24dB" };
    snprintf(out, sz, "%s", names[g_spk_gain % 4]);
}

// ================================================================
// Controls
// ================================================================

static void mp3_toggle_shuffle(void) {
    // Same lines the START handler in mp3.h runs -- the order itself is rebuilt
    // at the playlist level on the next track change, not here. The printf
    // matches START's so both routes can be counted on the UART.
    mp3_shuffle_adopt_view();   // shuffles the screen behind the menu
    g_shuffle_enabled       = !g_shuffle_enabled;
    g_shuffle_needs_rebuild = true;
    printf("Shuffle: %s (menu)\n", g_shuffle_enabled ? "ON" : "OFF");
}

static void mp3_repeat_inc(void) {
    g_repeat_mode = (repeat_mode_t)((g_repeat_mode + 1) % 3);
}
static void mp3_repeat_dec(void) {
    g_repeat_mode = (repeat_mode_t)((g_repeat_mode == 0) ? 2 : g_repeat_mode - 1);
}

static void mp3_toggle_lock(void) {
    g_buttons_locked = !g_buttons_locked;
    g_mp3_inactive   = g_buttons_locked;
}

// ── Navigation: which browse screen the track list shows ────────────────────
// Cycles Songs -> Albums -> Artists. The pick is only STAGED here; the player
// loop applies it after open_mp3_menu() returns (see mp3_apply_nav_change),
// because building the library can block and mp3_list_obj must not be redrawn
// under this overlay.
// Wrapped in "< ... >" so the row reads as something you page through, rather
// than a state you toggle -- it is the only row here that cycles a SCREEN, and
// the arrows are what say "there is more on either side". Dropped when the
// library is unavailable, because then there is nothing to page to.
// Wrapped in "<...>" so the row reads as something you page through, rather than
// a state you toggle -- it is the only row here that cycles a SCREEN.
//
// Width matters: draw_options_list() leaves the SELECTED row at the list's
// content width (lv_list_add_text sets LV_PCT(100)) while unselected rows are
// forced to DISP_HOR_RES - 30, so the selected row is the narrower of the two at
// 130px, and anything past that marquees. "Navigation    " + "<Albums>" is the
// widest case at 125px. The spaces inside the arrows cost 6px and pushed it to
// 134px, which scrolled; the label is one space shorter than the 69-73px column
// for the same reason, which is inside the ~3px floor space-padding can hit.
// Degraded state drops the arrows entirely -- their absence IS the signal that
// there is nothing to page to, and it keeps that string short too.
static void mp3_get_nav_text(char *out, size_t sz) {
    if (g_lib_unavailable) { snprintf(out, sz, "Songs"); return; }
    snprintf(out, sz, "<%s>", mp3_nav_name(g_nav_pending));
}

static void mp3_nav_inc(void) {
    if (g_lib_unavailable) return;          // nothing to cycle to -- finding I
    g_nav_pending = (uint8_t)((g_nav_pending + 1) % MP3_NAV_COUNT);
    g_nav_dirty   = true;
}

static void mp3_nav_dec(void) {
    if (g_lib_unavailable) return;
    g_nav_pending = (uint8_t)((g_nav_pending + MP3_NAV_COUNT - 1) % MP3_NAV_COUNT);
    g_nav_dirty   = true;
}

static void mp3_get_sort_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_music_sort_newest ? "Newest" : "Name");
}

// Toggle the track-list order between alphabetical and newest-added (by the FAT
// creation date = "date added to the card"). The pref is persisted to mp3.bin.
//
// When music is running we re-sort the live list under the playing track and
// re-anchor every stored playlist index (current/now-playing/selection/queue)
// through the old->new map so nothing points at whatever slid into its old slot.
// Offline (Settings app), we just flip the pref — it applies on the next launch.
static void mp3_toggle_sort(void) {
    g_music_sort_newest = !g_music_sort_newest;

    if (!is_mp3_app || g_track_count <= 1 || !g_playlist)
        return;

    int n = g_track_count;
    int *newpos = (int *)malloc((size_t)n * sizeof(int));
    if (!newpos)
        return;   // pref still flips + persists; order rebuilds correctly next launch

    mp3_sort_playlist(newpos);

    #define MP3_REMAP(v) do { if ((v) >= 0 && (v) < n) (v) = newpos[(v)]; } while (0)
    MP3_REMAP(current_index);
    MP3_REMAP(g_now_playing_index);
    MP3_REMAP(g_selected_file);
    MP3_REMAP(g_manual_track_override);
    for (uint8_t i = 0; i < g_queue_len; i++) MP3_REMAP(g_queue[i]);
    #undef MP3_REMAP

    // Finding E: the library's per-track array is parallel to g_playlist, so it
    // permutes with it, and the group row arrays are remapped IN PLACE without
    // re-sorting -- within-group order is by album/track/filename, which doesn't
    // depend on the playlist's sort order.
    lib_remap(newpos, n);

    // In Songs the row IS the playlist index, so it follows the remap above. In
    // a group view the row number is unchanged (the group's k-th track is still
    // its k-th track), so re-derive the index from the row instead.
    if (g_view.nav == MP3_NAV_SONGS && !g_view.in_group)
        g_view.sel = g_selected_file;
    else
        mp3_view_sync_selected();

    // lib_remap() drops to unbuilt if it can't allocate its permute scratch,
    // rather than show wrong data. Don't leave the view pointed at groups that
    // no longer exist -- fall back to Songs on the playing track.
    if (g_view.nav != MP3_NAV_SONGS && !lib_ready()) {
        g_nav_pending = MP3_NAV_SONGS;
        mp3_view_select_track_in_songs(current_index);
    }
    mp3_view_stamp_bump();
    mp3_view_clamp();

    // The playback context is an identity, not a list, so it survives the
    // re-sort -- but its group's display position can move, and the linear
    // cursor points at an index that just changed meaning. Re-resolve both.
    mp3_ctx_revalidate(current_index);

    // Finding E: the saved SONGS shuffle slot is a permutation of the OLD index
    // space, so its seed no longer maps to the same songs. Group slots stay
    // valid -- within-group order doesn't depend on the playlist's sort.
    mp3_shuf_mru_drop_songs();

    // Shuffle order is a permutation of indices; rebuild it around the (remapped)
    // current track so it stays coherent after the reorder.
    if (g_shuffle_enabled)
        build_shuffle_order(current_index);

    free(newpos);

    // Redraw the track list when the menu overlay closes (same hook Clear Queue uses).
    g_queue_dirty = true;
}

// These same setters back both the live now-playing menu and the Settings
// app's "Music Settings ->" sub-screen. When music isn't the running app
// (is_mp3_app == false, e.g. editing from the home-screen Settings app) the
// audio codec isn't in a state to be poked, so we only update the g_* values;
// they persist to mp3.bin and are applied the next time Music launches. When
// music IS running the codec writes happen live, exactly as before.
static void mp3_gain_inc(void) {
    if (g_analog_gain < MP3_GAIN_MAX) { g_analog_gain++; if (is_mp3_app) set_gain(g_analog_gain); }
}
static void mp3_gain_dec(void) {
    if (g_analog_gain > MP3_GAIN_MIN) { g_analog_gain--; if (is_mp3_app) set_gain(g_analog_gain); }
}

static void mp3_toggle_3d(void) {
    g_3d_enabled = !g_3d_enabled;
    // Resolve through apply_speaker_dsp() rather than writing set_3d() directly:
    // 3D is speaker-only voicing on a DAC path both outputs share, so turning it
    // ON with the jack occupied must stay a no-op until the headphones come out.
    // (The pref is still stored, so it takes effect on the unplug edge.)
    if (is_mp3_app) apply_speaker_dsp();
}

// Stereo / Mono / Spk Mono (mono on the speaker, stereo on headphones). Live it's
// a single DAC data-path write (the codec sums (L+R)/2 itself) plus the BT tee;
// offline we only store the pref, applied on the next launch.
static void mp3_channels_set(channel_mode_t next) {
    if (is_mp3_app) set_channel_mode(next);
    else            g_channel_mode = next;
}
static void mp3_channels_inc(void) {
    mp3_channels_set((channel_mode_t)((g_channel_mode + 1) % CH_MODE_COUNT));
}
static void mp3_channels_dec(void) {
    mp3_channels_set(g_channel_mode == CH_STEREO ? (channel_mode_t)(CH_MODE_COUNT - 1)
                                                 : (channel_mode_t)(g_channel_mode - 1));
}

// Always-On Display: when ON, the Music app dims + stays lit on idle instead of
// sleeping. Just flips the flag (persisted in system.bin); the idle loop reads
// it on the next timeout. No live effect needed — toggling happens while awake.
static void mp3_toggle_always_on(void) {
    g_mp3_always_on = !g_mp3_always_on;
}

static void mp3_audio_mode_inc(void) {
    audio_mode = (audio_output_mode_t)((audio_mode + 1) % 2);
    if (is_mp3_app) apply_audio_mode();
}
static void mp3_audio_mode_dec(void) {
    audio_mode = (audio_output_mode_t)((audio_mode == 0) ? 1 : audio_mode - 1);
    if (is_mp3_app) apply_audio_mode();
}

#if ENABLE_EQ
// apply_eq_preset() also sets g_eq_preset; offline we set the value directly.
static void mp3_eq_set(eq_preset_t next) {
    if (is_mp3_app) apply_eq_preset(next);
    else            g_eq_preset = next;
}
static void mp3_eq_inc(void) {
    mp3_eq_set((eq_preset_t)((g_eq_preset + 1) % EQ_PRESET_COUNT));
}
static void mp3_eq_dec(void) {
    mp3_eq_set(g_eq_preset == EQ_FLAT ? (eq_preset_t)(EQ_PRESET_COUNT - 1) : (eq_preset_t)(g_eq_preset - 1));
}
#endif

// set_spk_driver_gain() also sets g_spk_gain; offline we set the value directly.
static void mp3_spk_gain_set(spk_gain_t next) {
    if (is_mp3_app) set_spk_driver_gain(next);
    else            g_spk_gain = next;
}
static void mp3_spk_gain_inc(void) {
    if (g_spk_gain < SPK_GAIN_24DB) mp3_spk_gain_set((spk_gain_t)(g_spk_gain + 1));
}
static void mp3_spk_gain_dec(void) {
    if (g_spk_gain > SPK_GAIN_6DB) mp3_spk_gain_set((spk_gain_t)(g_spk_gain - 1));
}

// Clear the play-next queue from the menu (the same thing a long hold-A on a
// track row does). The track list redraws with the markers gone when the menu
// closes. Shows the current depth so the row doubles as a queue indicator.
static void mp3_get_queue_text(char *out, size_t sz) {
    snprintf(out, sz, "%u", g_queue_len);
}
static void mp3_menu_clear_queue(void) {
    mp3_queue_clear();
    // Mark the track list dirty so the mp3 loop rebuilds it when the menu overlay
    // is torn down (same pattern as the Background dirty flag) — otherwise the
    // now-stale position markers linger until the next up/down redraw.
    g_queue_dirty = true;
}

// ── Rescan Library ──────────────────────────────────────────────────────────
// Force a full re-read of every track's tags. The normal build only reads files
// the cache doesn't already cover, so editing the tags on a file the card still
// reports as unchanged is invisible until you press this.
//
// An action row that NAVIGATES rather than toggles has to close the menu to show
// its result: the track list it moves is the very widget this overlay is drawn
// over. Consumed by the loop's exit test, cleared on every open.
static bool s_mp3_menu_close_req = false;

// The scan blocks for as long as the card takes and draws a full-screen progress
// overlay, neither of which can happen under this menu -- so A closes the menu
// and the player loop runs it the moment open_mp3_menu() returns.
static void mp3_menu_rescan_library(void) {
    if (!is_mp3_app) return;          // no player loop to run it
    g_rescan_dirty = true;
    s_mp3_menu_close_req = true;
}

// The right-hand column. Every other row in this menu is label + value, and the
// two "columns" are nothing but hand-tuned trailing spaces in the label -- see
// draw_options_list(), which renders the whole row as one "%s  %s" label. A row
// with no value getter is therefore just a long run of text, which is why
// "Jump to Now Playing" as a single label looked wrong next to its neighbours.
//
// No "->": in this codebase that suffix means "opens a sub-screen"
// (Background ->, Bluetooth ->, Time & Battery ->), and this one closes the menu
// instead. The hint bar already says "A: Open".
static void mp3_get_jump_np_text(char *out, size_t sz) {
    snprintf(out, sz, "Jump");
}

// "Jump to Now Playing" -- staged like every other row that redraws the list,
// then closes the menu so you see where it took you.
static void mp3_menu_jump_now_playing(void) {
    g_jump_np_dirty      = true;
    s_mp3_menu_close_req = true;
}

static void mp3_reset_audio_defaults(void) {
    g_analog_gain = ANALOG_GAIN;
    g_3d_enabled  = true;
    audio_mode    = AUDIO_AUTO;
    g_eq_preset   = EQ_FLAT;
    g_spk_gain    = SPK_GAIN_12DB;
    g_channel_mode = CH_STEREO;     // stereo is the default

    if (is_mp3_app) {
        set_gain(g_analog_gain);
        set_spk_driver_gain(g_spk_gain);
#if ENABLE_EQ
        apply_eq_preset(g_eq_preset);
#endif
        // No set_3d() here -- apply_audio_mode() ends in apply_speaker_dsp(),
        // which resolves 3D (and the DRC) against the live jack state.
        apply_channel_mode();
        apply_audio_mode();
    }
}

// ================================================================
// Menu items
// ================================================================

static ig_menu_item_t *mp3_menu_items = NULL;
static int             mp3_menu_count = 0;   // rows actually built (scope-dependent)
// Label of the root "... ->" row the open sub-page came from (NULL at the root).
static const char     *mp3_menu_items_root_opener = NULL;

// Upper bound on rows on any one page (allocation size: the one buffer is
// rebuilt for whichever page is showing). The largest is the FULL root page:
// Display + Buttons + Navigation + Now Playing/Jump + Shuffle + Repeat + Sort +
// Button Lock + Clear Queue + Bluetooth -> (ENABLE_ESP) + Audio -> +
// More Options -> + Time & Battery -> = 13. Now Playing is CONDITIONAL, so this is
// the maximum, not the count every build emits -- MP3_PUT silently drops
// anything past it, so it must never be short of the largest possible row set.
// (The flattened PREFS list is 9 with ENABLE_EQ + MP3_BG_RUNTIME_SELECT.)
#define MP3_MENU_MAX 13

// Build one page of the now-playing menu into a caller-provided array. Returns count.
//
// scope == MENU_SCOPE_FULL  -> the live now-playing menu, ONE page at a time:
//                              ROOT, "Audio ->" or "More Options ->". Used by
//                              open_mp3_menu() while music is playing.
// scope == MENU_SCOPE_PREFS -> `page` is ignored: every page's persistent prefs
//                              flattened into one list (the audio prefs, then
//                              Always-On / Background),
//                              shown under the Settings app's "Music Settings ->"
//                              when music isn't running.
//
// No Night rows: the night profile isn't offered from Music for now.
//
// Both scopes draw from this one list so a change here updates both places.
static int mp3_build_menu_items(ig_menu_item_t *out, int out_max, menu_scope_t scope,
                                menu_page_t page) {
    int i = 0;
    const bool full = (scope == MENU_SCOPE_FULL);
    #define MP3_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)
    // LIVE(p): live-menu-only row on page p.  PREF(p): persistent row on page p
    // that the Settings app's flattened PREFS list shows too.
    #define LIVE(p) (full && page == (p))
    #define PREF(p) (!full || page == (p))

    // ================= ROOT =================
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Display    ", IG_ITEM_SLIDER, ig_get_lcd_brightness_text,
        in_game_increase_lcd_brightness, in_game_decrease_lcd_brightness,
        in_game_increase_lcd_brightness, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Buttons   ", IG_ITEM_SLIDER, ig_get_btn_brightness_text,
        in_game_increase_button_brightness, in_game_decrease_button_brightness,
        in_game_increase_button_brightness, IG_ACT_NONE }));
    // Browse screen: Songs / Albums / Artists. Directly above Shuffle, which is
    // the other row that changes what the track list is a list OF.
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Navigation      ", IG_ITEM_VALUE, mp3_get_nav_text,
        mp3_nav_inc, mp3_nav_dec, mp3_nav_inc, IG_ACT_NONE }));
    // Directly under Navigation, and CONDITIONAL: it only appears once you have
    // browsed away from the playing track, which is the only time it does
    // anything. Nothing else returns the browse position now -- it survives
    // scrolling, the 7 s auto-swap and a power cycle -- so this row is the way
    // back, and a visible row beats a hidden hold for discoverability.
    // Padded to 3 trailing spaces to match "Clear Queue   ": that label is also
    // 11 visible characters with near-identical letterforms (one internal space,
    // two capitals), so its value column is the one this lines up with. Measured
    // by analogy rather than by eye -- and any residual difference is under the
    // ~2px floor that space-padding can resolve anyway.
    if (LIVE(MENU_PAGE_ROOT) && mp3_jump_np_available()) MP3_PUT(((ig_menu_item_t){
        "Now Playing   ", IG_ITEM_ACTION, mp3_get_jump_np_text,
        NULL, NULL, mp3_menu_jump_now_playing, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Shuffle            ", IG_ITEM_TOGGLE, mp3_get_shuffle_text,
        mp3_toggle_shuffle, mp3_toggle_shuffle, mp3_toggle_shuffle, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Repeat            ", IG_ITEM_VALUE, mp3_get_repeat_text,
        mp3_repeat_inc, mp3_repeat_dec, mp3_repeat_inc, IG_ACT_NONE }));
    // Track-list order: alphabetical ("Name") vs newest-added by SD creation date.
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Sort                 ", IG_ITEM_VALUE, mp3_get_sort_text,
        mp3_toggle_sort, mp3_toggle_sort, mp3_toggle_sort, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Button Lock    ", IG_ITEM_TOGGLE, mp3_get_lock_text,
        mp3_toggle_lock, mp3_toggle_lock, mp3_toggle_lock, IG_ACT_NONE }));
    // Play-next queue: hold A on a track row to add/remove it, long-hold A to
    // clear; this row shows the depth and clears it from the menu too.
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Clear Queue   ", IG_ITEM_ACTION, mp3_get_queue_text,
        mp3_menu_clear_queue, NULL, mp3_menu_clear_queue, IG_ACT_NONE }));

#if ENABLE_ESP
    // Live-menu only, same reason as the in-game copy: the screen drives real
    // connects and the ESP's power, neither of which exists offline. Directly
    // under Clear Queue here (Peter's call): in Music it's the headphones row,
    // so it sits with the playback rows rather than down by Time & Battery.
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Bluetooth ->", IG_ITEM_ACTION, NULL,
        NULL, NULL, NULL, IG_ACT_BLUETOOTH }));
#endif
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){ "Audio ->",        IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_AUDIO }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){ "More Options ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_MORE }));
    if (LIVE(MENU_PAGE_ROOT)) MP3_PUT(((ig_menu_item_t){
        "Time & Battery ->", IG_ITEM_ACTION, NULL,
        NULL, NULL, NULL, IG_ACT_TIME_BATTERY }));

    // ================= Audio -> =================
    // Exactly the prefs "Reset Audio" restores, with Reset Audio last. This page
    // runs inside open_mp3_menu()'s own loop, so the track keeps playing and
    // every change is heard live.
#if ENABLE_EQ
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "EQ Preset       ", IG_ITEM_VALUE, mp3_get_eq_text,
        mp3_eq_inc, mp3_eq_dec, mp3_eq_inc, IG_ACT_NONE }));
#endif
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "3D Effect        ", IG_ITEM_TOGGLE, mp3_get_3d_text,
        mp3_toggle_3d, mp3_toggle_3d, mp3_toggle_3d, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "Analog Gain ", IG_ITEM_SLIDER, mp3_get_gain_text,
        mp3_gain_inc, mp3_gain_dec, mp3_gain_inc, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "Speaker Gain  ", IG_ITEM_VALUE, mp3_get_spk_gain_text,
        mp3_spk_gain_inc, mp3_spk_gain_dec, mp3_spk_gain_inc, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "Audio Output  ", IG_ITEM_VALUE, mp3_get_audio_mode_text,
        mp3_audio_mode_inc, mp3_audio_mode_dec, mp3_audio_mode_inc, IG_ACT_NONE }));
    // Stereo (default), a (L+R)/2 mono downmix, or "Spk Mono" = downmix only while
    // the built-in speakers are the output. All done in the DAC, free.
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "Channels         ", IG_ITEM_VALUE, mp3_get_mono_text,
        mp3_channels_inc, mp3_channels_dec, mp3_channels_inc, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_AUDIO)) MP3_PUT(((ig_menu_item_t){
        "Reset Audio  ", IG_ITEM_ACTION, NULL,
        mp3_reset_audio_defaults, NULL, mp3_reset_audio_defaults, IG_ACT_NONE }));

    // ================= More Options -> =================
    // Always-On Display: dim + keep the panel lit on idle instead of sleeping.
    if (PREF(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Always-On      ", IG_ITEM_TOGGLE, mp3_get_always_on_text,
        mp3_toggle_always_on, mp3_toggle_always_on, mp3_toggle_always_on, IG_ACT_NONE }));
    // Idle Check-In: "Still listening?" prompt after MUSIC_CHECKIN_TIMEOUT_US of looping on repeat.
    if (LIVE(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Idle Check-In   ", IG_ITEM_TOGGLE, ig_get_idle_checkin_text,
        ig_toggle_idle_checkin, ig_toggle_idle_checkin, ig_toggle_idle_checkin, IG_ACT_NONE }));
    // Smart Sleep + Twist to Menu are universal flags: LIVE only, like Idle
    // Check-In, because the Settings app has its own rows for all three (under
    // its Gestures / More Options pages) -- as PREFs they showed up twice there.
    // Smart Sleep (universal): panel off in a pocket (pointing down) or face down on a table.
    if (LIVE(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Smart Sleep    ", IG_ITEM_TOGGLE, ig_get_pocket_detect_text,
        ig_toggle_pocket_detect, ig_toggle_pocket_detect, ig_toggle_pocket_detect, IG_ACT_NONE }));
    // Twist to Menu (universal): a wrist-twist opens this menu (alt to SELECT+START).
    if (LIVE(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Twist to Menu", IG_ITEM_TOGGLE, ig_get_twistmenu_text,
        ig_toggle_twistmenu, ig_toggle_twistmenu, ig_toggle_twistmenu, IG_ACT_NONE }));
#ifdef MP3_BG_RUNTIME_SELECT
    if (PREF(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Background ->", IG_ITEM_ACTION, NULL,
        NULL, NULL, NULL, IG_ACT_MUSIC_BG }));
#endif
    // Rebuild the Albums/Artists library from the files' tags. Parked last: the
    // incremental build already picks up new and replaced files on its own, so a
    // forced full rescan is only ever needed for tags edited in place. A on it
    // only -- it costs up to a minute on a big card and must not fire on a stray
    // L/R. Closes the menu and starts at once. FULL scope only: the Settings app
    // has no player loop to run it.
    if (LIVE(MENU_PAGE_MORE)) MP3_PUT(((ig_menu_item_t){
        "Rescan Library", IG_ITEM_ACTION, NULL,
        NULL, NULL, mp3_menu_rescan_library, IG_ACT_NONE }));

    #undef LIVE
    #undef PREF
    #undef MP3_PUT
    return i;
}

// Rebuild mp3_menu_items for `page` (the one buffer serves every page).
static void mp3_menu_build_page(menu_page_t page) {
    mp3_menu_count = mp3_build_menu_items(mp3_menu_items, MP3_MENU_MAX, MENU_SCOPE_FULL, page);
}

static bool mp3_menu_items_init(void) {
    mp3_menu_items = (ig_menu_item_t *)malloc(MP3_MENU_MAX * sizeof(*mp3_menu_items));
    if (!mp3_menu_items) { mp3_menu_count = 0; return false; }
    mp3_menu_build_page(MENU_PAGE_ROOT);
    return true;
}

// Index of the built row with this label, or -1. Labels are unique, and they
// are what stays put when a conditional row shifts the indices around it.
static int mp3_menu_row_of(const char *label) {
    if (!label) return -1;
    for (int i = 0; i < mp3_menu_count; i++)
        if (strcmp(mp3_menu_items[i].label, label) == 0) return i;
    return -1;
}

static void mp3_menu_items_free(void) {
    if (mp3_menu_items) { free(mp3_menu_items); mp3_menu_items = NULL; }
    mp3_menu_count = 0;
}

// ================================================================
// Draw — shared renderer with the Blue Cola accent.
// ================================================================

static inline void draw_mp3_options_list(lv_obj_t *list,
                                         const ig_menu_item_t *items,
                                         int item_count,
                                         int selected,
                                         int page_start)
{
    draw_options_list(list, items, item_count, selected, page_start, MP3_MENU_ACCENT);
}

// ================================================================
// Hints bar
// ================================================================

static void mp3_update_hints(const ig_menu_item_t *it,
                              lv_obj_t *hint_left, lv_obj_t *hint_right,
                              bool in_sub_page)
{
    lv_label_set_text(hint_right, in_sub_page ? "B: Back" : "B: Close");
    switch (it->type) {
        case IG_ITEM_ACTION: lv_label_set_text(hint_left, "A: Open");   break;
        case IG_ITEM_TOGGLE: lv_label_set_text(hint_left, "A: Toggle"); break;
        case IG_ITEM_SLIDER: /* fall-through */
        case IG_ITEM_VALUE:  lv_label_set_text(hint_left, "L/R: -/+"); break;
        default:             lv_label_set_text(hint_left, "");          break;
    }
}

// ================================================================
// Background picker — own sub-screen, one row per source filetype.
// Each row cycles CD / Tape / Vinyl / Random / None (g_np_bg_pref[]),
// which drives mp3_np_bg_mode_for_file() on the next/current track.
// Reached via the "Background ->" row in Music Settings.
// ================================================================
#ifdef MP3_BG_RUNTIME_SELECT

static void mp3_bg_get_text(int ft, char *out, size_t sz) {
    static const char *names[MP3_BG_CHOICE_COUNT] = {
        "CD", "Tape", "Vinyl", "Random", "None"
    };
    snprintf(out, sz, "%s", names[g_np_bg_pref[ft] % MP3_BG_CHOICE_COUNT]);
}

// The looks the menu cycles through (Random gated out by default — see
// MP3_BG_ALLOW_RANDOM in mp3.h). inc/dec step within this list, so a pref that
// holds a now-hidden choice (e.g. a stale Random) lands back on a valid look.
static const uint8_t mp3_bg_cycle[] = {
    MP3_BG_CHOICE_CD, MP3_BG_CHOICE_TAPE, MP3_BG_CHOICE_VINYL,
#ifdef MP3_BG_ALLOW_RANDOM
    MP3_BG_CHOICE_RANDOM,
#endif
    MP3_BG_CHOICE_NONE
};
static int mp3_bg_cycle_index(uint8_t choice) {
    for (int i = 0; i < (int)sizeof(mp3_bg_cycle); i++)
        if (mp3_bg_cycle[i] == choice) return i;
    return -1;   // not offered (e.g. stale Random) — step lands on index 0
}
static void mp3_bg_inc(int ft) {
    int n = (int)sizeof(mp3_bg_cycle);
    int i = mp3_bg_cycle_index(g_np_bg_pref[ft]);
    i = (i < 0) ? 0 : (i + 1) % n;
    g_np_bg_pref[ft] = mp3_bg_cycle[i];
    g_np_bg_pref_dirty = true;
}
static void mp3_bg_dec(int ft) {
    int n = (int)sizeof(mp3_bg_cycle);
    int i = mp3_bg_cycle_index(g_np_bg_pref[ft]);
    i = (i < 0) ? 0 : (i - 1 + n) % n;
    g_np_bg_pref[ft] = mp3_bg_cycle[i];
    g_np_bg_pref_dirty = true;
}

// One value getter + inc + dec per filetype (the menu model carries no context).
#define MP3_BG_ROW_FNS(FT, sfx)                                                   \
    static void mp3_bg_get_##sfx(char *o, size_t s) { mp3_bg_get_text((FT), o, s); } \
    static void mp3_bg_inc_##sfx(void) { mp3_bg_inc(FT); }                         \
    static void mp3_bg_dec_##sfx(void) { mp3_bg_dec(FT); }
MP3_BG_ROW_FNS(MP3_FT_MP3,  mp3)
MP3_BG_ROW_FNS(MP3_FT_AAC,  aac)
MP3_BG_ROW_FNS(MP3_FT_ALAC, alac)
MP3_BG_ROW_FNS(MP3_FT_WAV,  wav)
MP3_BG_ROW_FNS(MP3_FT_FLAC, flac)
#undef MP3_BG_ROW_FNS

static void mp3_bg_reset_defaults(void) {
    memcpy(g_np_bg_pref, g_np_bg_pref_defaults, sizeof(g_np_bg_pref));
    g_np_bg_pref_dirty = true;
}

// Rows: one per filetype (grouped MP3, AAC, ALAC, FLAC, WAV) + a reset action.
static const ig_menu_item_t mp3_bg_items[] = {
    { "MP3                    ",  IG_ITEM_VALUE,  mp3_bg_get_mp3,  mp3_bg_inc_mp3,  mp3_bg_dec_mp3,  mp3_bg_inc_mp3,  IG_ACT_NONE },
    { "AAC                    ",  IG_ITEM_VALUE,  mp3_bg_get_aac,  mp3_bg_inc_aac,  mp3_bg_dec_aac,  mp3_bg_inc_aac,  IG_ACT_NONE },
    { "ALAC                  ",  IG_ITEM_VALUE,  mp3_bg_get_alac, mp3_bg_inc_alac, mp3_bg_dec_alac, mp3_bg_inc_alac, IG_ACT_NONE },
    { "FLAC                   ",  IG_ITEM_VALUE,  mp3_bg_get_flac, mp3_bg_inc_flac, mp3_bg_dec_flac, mp3_bg_inc_flac, IG_ACT_NONE },
    { "WAV                   ",  IG_ITEM_VALUE,  mp3_bg_get_wav,  mp3_bg_inc_wav,  mp3_bg_dec_wav,  mp3_bg_inc_wav,  IG_ACT_NONE },
    { "Reset to Default", IG_ITEM_ACTION, NULL, NULL, NULL, mp3_bg_reset_defaults, IG_ACT_NONE },
};
// Filetype each row edits, matched to mp3_bg_items above (-1 = the reset row).
static const int mp3_bg_row_ft[] = {
    MP3_FT_MP3, MP3_FT_AAC, MP3_FT_ALAC, MP3_FT_FLAC, MP3_FT_WAV, -1
};

// Make the just-drawn rows see-through so the centered preview art shows behind
// them (Now Playing-style). The selected row keeps a translucent accent so the
// cursor stays visible. Re-applied after every draw (draw_options_list rebuilds
// the rows opaque).
static void mp3_bg_style_rows(lv_obj_t *list, int selected, int page) {
    uint32_t n = lv_obj_get_child_cnt(list);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *row = lv_obj_get_child(list, i);
        bool sel = ((int)i + page == selected);
        lv_obj_set_style_bg_opa(row, sel ? LV_OPA_80 : LV_OPA_TRANSP, LV_PART_MAIN);
    }
}

// Build (or rebuild) the centered STATIC preview art for the highlighted row.
// `choice` is a MP3_BG_CHOICE_* value, or -1 for "no art" (the reset row).
// `list` is the menu list — mp3_np_bg_build() places the art on the list's
// PARENT (behind it), exactly like draw_now_playing(); passing the parent
// directly would build a level too high and hide it under the opaque container.
// No spin: the disc/reels are drawn once at a fixed angle so the look is visible
// and steady (the actual Now Playing screen still animates).
static int g_bg_preview_mode = -999;
static void mp3_bg_preview_apply(lv_obj_t *list, int choice) {
    // Random shows NO preview: it rerolls per track at play time, so any single
    // still would just be misleading. Reset row passes choice < 0 → also no art.
    int mode = (choice < 0 || choice == MP3_BG_CHOICE_RANDOM)
                 ? MP3_NP_BG_NONE : mp3_bg_choice_to_mode((uint8_t)choice);
    if (mode == g_bg_preview_mode) return;
    g_bg_preview_mode = mode;

    mp3_np_bg_reset_handles();          // drop the previous preview / now-playing art
    g_np_bg_mode = (uint8_t)mode;
    if (mode != MP3_NP_BG_NONE) {
        g_np_bg_angle = 0.0f;           // canonical front frame for a steady still
        mp3_np_bg_build(list);
        mp3_np_bg_set_progress(0.45f);  // mid-song look (reels half-wound / arm mid-sweep)
        mp3_np_bg_apply_angle();
    }
}

// Runs on the caller's existing list/hints (no LVGL teardown), exactly like the
// Settings sub-screens. Up/Down navigate, Left/Right change the look, A on the
// last row resets to defaults, B returns. The selected row's look is previewed
// live behind the (made-transparent) list.
void run_mp3_bg_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                       uint32_t accent) {
    const int count = (int)(sizeof(mp3_bg_items) / sizeof(mp3_bg_items[0]));
    int sel = 0, page = 0;

    // See through the list so the preview art shows; restored on exit.
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_PART_MAIN);
    g_bg_preview_mode = -999;

    #define MP3_BG_PREVIEW_FOR_SEL()                                              \
        mp3_bg_preview_apply(list, mp3_bg_row_ft[sel] < 0 ? -1                     \
                                   : (int)g_np_bg_pref[mp3_bg_row_ft[sel]])
    #define MP3_BG_REFRESH() do {                                                 \
        draw_options_list(list, mp3_bg_items, count, sel, page, accent);          \
        mp3_bg_style_rows(list, sel, page);                                       \
        lv_label_set_text(hint_left,                                              \
            mp3_bg_items[sel].type == IG_ITEM_ACTION ? "A: Reset" : "L/R: Look"); \
        MP3_BG_PREVIEW_FOR_SEL();                                                 \
    } while (0)

    MP3_BG_REFRESH();
    lv_label_set_text(hint_right, "B: Back");

    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1;
    menu_nav_hold_t nav_hold = {0};
    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // Seed prev-state with the live buttons so the A/B still held from the
    // opening press isn't read as a fresh edge on the first row.
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }

        // B / power switch / low battery → back. Drain the B hold so the parent
        // menu doesn't see the same press as its own.
        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            do {
                read_io_expander_states(0);
                watchdog_update();
                sleep_ms(5);
            } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
            break;
        }

        bool ue = pressed_edge(pu, up),  de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool ae = pressed_edge(pa, a);

        int nsel = menu_nav_next(&nav_hold, sel, count, ue, de, up, down);
        bool nav_moved = (nsel != sel);
        if (nav_moved) { sel = nsel; page = menu_nav_page(sel, page); }

        ig_menu_item_t it = mp3_bg_items[sel];
        if (le && it.dec)      it.dec();
        if (re && it.inc)      it.inc();
        if (ae && it.press_a)  it.press_a();   // reset row

        if (nav_moved || le || re || ae) {
            MP3_BG_REFRESH();
        }

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b;

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }

    #undef MP3_BG_PREVIEW_FOR_SEL
    #undef MP3_BG_REFRESH

    // Tear down the preview art (deletes objects + nulls the shared handles) and
    // restore the list's opaque white background for the caller's reuse. The
    // dirty flag makes the now-playing screen rebuild its real look on return.
    mp3_np_bg_reset_handles();
    g_bg_preview_mode = -999;
    g_np_bg_pref_dirty = true;
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xFFFFFF), 0);
}
#endif // MP3_BG_RUNTIME_SELECT

// ================================================================
// Sub-screen playback hold
// ================================================================
// run_settings_screen / run_mp3_bg_screen / run_bt_screen are their own
// blocking loops and do NOT service the audio pump, so they keep exactly the
// behaviour the whole menu used to have: hold playback for as long as they are
// up, then restore the caller's pause state on the way out. Only the top-level
// menu below plays through. Restoring from the CAPTURED state (not an
// unconditional unpause) is what stops a sub-screen from resuming a track the
// user had deliberately paused.
typedef struct { bool was_paused; } mp3_menu_hold_t;

static mp3_menu_hold_t mp3_menu_hold_audio(void) {
    mp3_menu_hold_t h;
    h.was_paused = paused;
    if (!paused) {
        paused = true;
        toggle_speakers_if_paused();
    }
    return h;
}

static void mp3_menu_release_audio(mp3_menu_hold_t h) {
    if (!h.was_paused && paused) {
        paused = false;
        toggle_speakers_if_paused();
    }
}

// ================================================================
// Main menu function — called from mp3.h on START+SELECT
// LVGL is already initialized; uses overlay container, no deinit/reinit.
// ================================================================

void open_mp3_menu(void) {
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Full-screen opaque overlay — sits on top of existing MP3 LVGL objects.
    lv_obj_t *overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(overlay, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(overlay, LV_SCROLLBAR_MODE_OFF);

    // Screen background
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    // List (occupies most of screen, leaving room for top/bottom bars)
    lv_obj_t *list = ui_menu_list_create(overlay);

    // Top bar
    lv_obj_t *status_label;
    lv_obj_t *top_bar = create_top_bar(overlay, &status_label);
    (void)top_bar;
    update_status_label(status_label);

    // Bottom bar
    lv_obj_t *hint_left, *hint_right;
    lv_obj_t *hint_bar = create_bottom_bar(overlay, &hint_left, &hint_right);
    (void)hint_bar;

    // Populate menu. The conditional "Jump to Now Playing" row is why this is
    // rebuilt on every open rather than once per session.
    s_mp3_menu_close_req = false;
    mp3_menu_items_init();

    // Preserve cursor position across opens -- by ROW, not by index. The
    // conditional "Now Playing" row shifts every row below it whenever it comes
    // or goes, so a saved index lands on a neighbour: pressing Jump hides it,
    // and the next track (or a scroll) brings it back. Remember WHICH row the
    // cursor was on, plus the one above it as the fallback for a row that is no
    // longer built -- for the Jump row that is Navigation, the row the jump was
    // about.
    static uint8_t     mp3_sel  = 0;
    static uint8_t     mp3_page = 0;
    static const char *mp3_sel_label   = NULL;
    static const char *mp3_above_label = NULL;

    int row = mp3_menu_row_of(mp3_sel_label);
    if (row < 0) row = mp3_menu_row_of(mp3_above_label);
    if (row < 0) row = 0;                 // first open, or neither row is built
    mp3_sel = (uint8_t)row;
    // The row count can differ from the last open, so the saved page can hang
    // past the end (a blank last line) or no longer contain the cursor.
    {
        int max_page = (mp3_menu_count > IG_VISIBLE_ITEMS) ? (mp3_menu_count - IG_VISIBLE_ITEMS) : 0;
        if (mp3_page > (uint8_t)max_page) mp3_page = (uint8_t)max_page;
        if (mp3_sel < mp3_page)
            mp3_page = mp3_sel;
        else if (mp3_sel >= mp3_page + IG_VISIBLE_ITEMS)
            mp3_page = mp3_sel - (IG_VISIBLE_ITEMS - 1);
    }

    // Which page is showing. mp3_sel / mp3_page above are the ROOT cursor; a
    // sub-page ("Audio ->", "More Options ->") gets a fresh cursor of its own,
    // and the root cursor stays on the row that opened it so B lands back
    // there. `sel` / `pg` point at whichever cursor is live. Sub-pages run in
    // THIS loop, so the audio pump keeps the track playing under them.
    menu_page_t cur_page = MENU_PAGE_ROOT;
    uint8_t sub_sel = 0, sub_pg = 0;
    uint8_t *sel = &mp3_sel, *pg = &mp3_page;

    draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, *sel, *pg);
    mp3_update_hints(&mp3_menu_items[*sel], hint_left, hint_right, false);

    // Button state (active-low: 0=pressed, 1=released)
    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool prev_up=1, prev_down=1, prev_left=1, prev_right=1, prev_a=1, prev_b=1;
    menu_nav_hold_t nav_hold = {0};

    // B closes the menu on its LEVEL (as it always has) but only while armed:
    // backing out of a sub-page disarms it until B is released, otherwise the
    // same hold that left the page would close the whole menu.
    bool b_armed = true;

    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // Redraws are gated by the audio budget (see mp3_ui_budget_ok), so an input
    // handled during a tight window has to remember that the list still owes a
    // repaint rather than dropping it. lv_work_pending is the wider "something
    // is waiting to be drawn" flag the budget guard uses to decide whether
    // forcing a pass through is worth an audio chunk -- it covers the top-bar
    // clock/battery refresh as well as the list itself.
    bool redraw_pending  = false;
    bool lv_work_pending = true;   // the initial draw above still owes a flush

    // ================================================================
    // Input loop
    //
    // Music keeps playing underneath this menu: every pass services
    // mp3_ui_audio_service() BEFORE any UI work, and the LVGL half runs only
    // when mp3_ui_budget_ok() says there is room before the next refill --
    // the same reserve the playback loop gives its own controls pass. Both are
    // no-ops when nothing is playing, so the menu behaves as it always did if
    // it is ever opened with no track open.
    // ================================================================
    while (true) {

        // ---- AUDIO FIRST, every pass, before anything else ----
        mp3_pump_result_t pump = mp3_ui_audio_service();
        if (pump == MP3_PUMP_END) {
            // Track ended. Close so the player can advance the playlist; the
            // caller in mp3.h picks this up and leaves via END_PLAYBACK.
            g_mp3_ui_track_ended = true;
            break;
        }

        // The periodic timer flag fires regardless of ENABLE_BAT_MONITORING; we
        // always consume it to tick the top-bar clock (RTC read), and only run
        // the battery sampling when monitoring is enabled.
        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_label);
            lv_work_pending = true;
        }

        bool iox_nint = gpio_read(GPIO_IOX_nINT);
        if (!iox_nint) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);

            // nINT is shared across both IOX ports and only a READ clears it, so
            // a Port1-sourced interrupt survives the Port0 read above and leaves
            // the line asserted forever. Harmless when this loop idled at 5 ms a
            // pass; now that it spins for the audio pump it would mean a ~200 us
            // I2C transaction EVERY pass, which is enough to starve the decode.
            // Same service the playback loop does after its own button read.
#if ENABLE_ESP
            esp_event_poll();
#else
            if (!gpio_read(GPIO_IOX_nINT)) iox_clear_port1_latch();
#endif
        }

        // An action that asked to close, power switch, or low battery → exit
        if (s_mp3_menu_close_req || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            sleep_ms(10);
            break;
        }

        // B: step back out of a sub-page to the row that opened it, or close
        // the menu from the root.
        if (b) b_armed = true;
        bool back_edge = false;
        if (!b && b_armed) {
            if (cur_page == MENU_PAGE_ROOT) {
                sleep_ms(10);
                break;
            }
            // Rebuild the root and find the opener by LABEL: the conditional
            // "Now Playing" row can have come or gone while the page was up
            // (a track change), which shifts every index below it.
            const char *opener = mp3_menu_items_root_opener;
            cur_page = MENU_PAGE_ROOT;
            mp3_menu_build_page(MENU_PAGE_ROOT);
            int row = mp3_menu_row_of(opener);
            if (row >= 0) mp3_sel = (uint8_t)row;
            if (mp3_sel >= mp3_menu_count) mp3_sel = (uint8_t)(mp3_menu_count - 1);
            {
                int max_pg = (mp3_menu_count > IG_VISIBLE_ITEMS) ? (mp3_menu_count - IG_VISIBLE_ITEMS) : 0;
                if (mp3_page > (uint8_t)max_pg) mp3_page = (uint8_t)max_pg;
                if (mp3_sel < mp3_page) mp3_page = mp3_sel;
                else if (mp3_sel >= mp3_page + IG_VISIBLE_ITEMS) mp3_page = mp3_sel - (IG_VISIBLE_ITEMS - 1);
            }
            sel = &mp3_sel;
            pg  = &mp3_page;
            b_armed = false;
            back_edge = true;
            nav_hold.dir = 0;
        }

        bool up_edge    = pressed_edge(prev_up,    up);
        bool down_edge  = pressed_edge(prev_down,  down);
        bool left_edge  = pressed_edge(prev_left,  left);
        bool right_edge = pressed_edge(prev_right, right);
        bool a_edge     = pressed_edge(prev_a,     a) && !back_edge;

        // Navigation: a press wraps, holding repeats and stops at the ends
        // (menu_nav_next, the Photos feel).
        int nsel = menu_nav_next(&nav_hold, *sel, mp3_menu_count, up_edge, down_edge, up, down);
        bool nav_moved = (nsel != *sel);
        if (nav_moved) {
            *sel = (uint8_t)nsel;
            *pg  = (uint8_t)menu_nav_page(nsel, *pg);
        }
        int max_page = (mp3_menu_count > IG_VISIBLE_ITEMS) ? (mp3_menu_count - IG_VISIBLE_ITEMS) : 0;
        if (*pg > (uint8_t)max_page) *pg = (uint8_t)max_page;

        ig_menu_item_t *it = &mp3_menu_items[*sel];

        // Adjust slider / value items
        if (left_edge  && it->dec) it->dec();
        if (right_edge && it->inc) it->inc();

        // A press
        if (a_edge) {
            menu_page_t open_page = menu_page_for_action(it->action);
            if (open_page != MENU_PAGE_ROOT) {
                // "... ->": swap this list over to the sub-page, in this loop.
                mp3_menu_items_root_opener = it->label;
                cur_page = open_page;
                mp3_menu_build_page(open_page);
                sub_sel = 0;
                sub_pg  = 0;
                sel = &sub_sel;
                pg  = &sub_pg;
                nav_hold.dir = 0;
            // Time & Battery → sub-screen: hand off the same list widget
            } else if (it->action == IG_ACT_TIME_BATTERY) {
                mp3_menu_hold_t hold = mp3_menu_hold_audio();
                run_settings_screen(list, hint_left, hint_right, MP3_MENU_ACCENT);
                // Restore the menu into the same list and reset hints
                draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, *sel, *pg);
                mp3_update_hints(it, hint_left, hint_right, cur_page != MENU_PAGE_ROOT);
                lv_work_pending = true;
                mp3_menu_release_audio(hold);   // redraw first, then let audio back in
#ifdef MP3_BG_RUNTIME_SELECT
            } else if (it->action == IG_ACT_MUSIC_BG) {
                mp3_menu_hold_t hold = mp3_menu_hold_audio();
                run_mp3_bg_screen(list, hint_left, hint_right, MP3_MENU_ACCENT);
                draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, *sel, *pg);
                mp3_update_hints(it, hint_left, hint_right, cur_page != MENU_PAGE_ROOT);
                lv_work_pending = true;
                mp3_menu_release_audio(hold);
                b = prev_b = 1;   // swallow the B that exited the sub-screen
#endif
#if ENABLE_ESP
            } else if (it->action == IG_ACT_BLUETOOTH) {
                mp3_menu_hold_t hold = mp3_menu_hold_audio();
                run_bt_screen(list, hint_left, hint_right, MP3_MENU_ACCENT);
                draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, *sel, *pg);
                mp3_update_hints(it, hint_left, hint_right, cur_page != MENU_PAGE_ROOT);
                lv_work_pending = true;
                mp3_menu_release_audio(hold);
                b = prev_b = 1;   // swallow the B that exited the sub-screen
#endif
            } else if (it->press_a) {
                it->press_a();
            }
        }

        // Note the redraw rather than doing it here: the LVGL half below runs
        // only when the audio budget allows, and an input handled inside a tight
        // window must still repaint once there is room.
        if (nav_moved || left_edge || right_edge || a_edge || back_edge)
            redraw_pending = lv_work_pending = true;

        prev_up=up; prev_down=down; prev_left=left; prev_right=right;
        prev_a=a; prev_b=b;

        // The controls above can be expensive -- Clear Queue writes the SD card,
        // Sort re-sorts the playlist, EQ / Audio Output reload DAC registers --
        // so give the pump another pass before spending anything on LVGL.
        pump = mp3_ui_audio_service();
        if (pump == MP3_PUMP_END) {
            g_mp3_ui_track_ended = true;
            break;
        }

        // Keep LVGL's clock on real time. Sub-millisecond remainders are CARRIED,
        // not dropped: without the old 5 ms sleep this loop runs far faster than
        // 1 kHz, and parking last_tick at `now` every pass would hand
        // lv_tick_inc() a steady 0 and stall the UI clock. Same fix, same reason,
        // as the playback loop's last_lvgl_update carry.
        uint64_t now        = time_us_64();
        uint64_t elapsed_us = now - last_tick;
        uint32_t dt_ms      = (uint32_t)(elapsed_us / 1000);
        if (dt_ms) {
            lv_tick_inc(dt_ms);
            last_tick = now - (elapsed_us % 1000);
        }

        // LVGL only when there is room before the next refill. MP3_PUMP_YIELD
        // means the decoder just fell behind and the playback loop would have
        // `continue`d past its own UI -- so do the same here.
        if (pump != MP3_PUMP_YIELD && mp3_ui_budget_ok(lv_work_pending)) {
            // Audio plays under this menu now, so the volume pot and the
            // headphone-jack detect have to keep working. Self-paced to 100 ms
            // internally; sits inside the budget gate for the same reason the
            // playback loop puts it at the top of its gated controls pass.
            read_volume(&i2s_config);

            if (redraw_pending) {
                draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, *sel, *pg);
                mp3_update_hints(&mp3_menu_items[*sel], hint_left, hint_right,
                                 cur_page != MENU_PAGE_ROOT);
                redraw_pending = false;
            }
            lv_timer_handler();

            // lv_timer_handler() only RENDERS when LVGL's own refresh timer is
            // due (LV_DISP_DEF_REFR_PERIOD, 60 ms). Gating it against the audio
            // budget as well means a keypress had to wait for that 60 ms timer
            // and this gate's ~40 ms open window to coincide -- three unrelated
            // periods beating against each other (plus the flush's vblank wait),
            // which is what made menu input feel laggy and, worse, INCONSISTENT.
            // Force the refresh instead: we are already inside the gate, so the
            // reserve guarantees there is room for it. Cheap when nothing is
            // dirty (_lv_disp_refr_timer early-outs on inv_p == 0).
            if (lv_work_pending) {
                lv_refr_now(NULL);
                lv_work_pending = false;
            }
        }

        watchdog_update();
        // Was sleep_ms(5). With a track running underneath, five idle
        // milliseconds are five the pump cannot use, so match the playback
        // loop's sleep_us(10); keep the old pacing when nothing is playing.
        if (g_mp3_audio_ctx) sleep_us(10);
        else                 sleep_ms(5);
        tight_loop_contents();
    }

    // Which row the cursor is on, for the next open's restore (see above).
    // Left while a sub-page was up (track ended, power): remember the root row
    // that opened it -- the items buffer holds the sub-page's rows right now.
    if (cur_page != MENU_PAGE_ROOT) {
        mp3_sel_label   = mp3_menu_items_root_opener;
        mp3_above_label = NULL;
    } else if (mp3_menu_count > 0) {
        mp3_sel_label   = mp3_menu_items[mp3_sel].label;
        mp3_above_label = (mp3_sel > 0) ? mp3_menu_items[mp3_sel - 1].label : NULL;
    }

    // Remove overlay — existing MP3 LVGL objects become visible again
    lv_obj_del(overlay);
    mp3_menu_items_free();

    // Was sleep_ms(20). Same settle, but service audio across it so closing the
    // menu doesn't cost the refill a fifth of a buffer period.
    //
    // NOT when we are leaving because the track ENDED: the context is still live
    // (it is only cleared at END_PLAYBACK) but the stream is at EOF, so pumping
    // it here just re-runs the replay path and books a phantom underrun against
    // replayed_chunk_count -- the counter printed at the end of every track.
    if (!g_mp3_audio_ctx || g_mp3_ui_track_ended) {
        sleep_ms(20);
    } else {
        uint64_t settle_start = time_us_64();
        while (time_us_64() - settle_start < 20000) {
            if (mp3_ui_audio_service() == MP3_PUMP_END) {
                g_mp3_ui_track_ended = true;
                break;
            }
            tight_loop_contents();
        }
    }
}
