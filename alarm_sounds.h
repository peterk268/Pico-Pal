// alarm_sounds.h -- the sunrise alarm's sound picker: A on the Sound row picks
// the wake sound, A on Sleep Sound picks the sleep sound.
//
// One list, in this order:
//   built-in noises   (Sleep Sound only; generated, alarm_noise_fill)
//   /alarm            (the built-in Chime.mp3 lives here, plus the user's own)
//   the music library (music/ + the card root, as the Music app scans it)
// Only what the alarm can decode is listed: .mp3 / .wav / .flac (no .m4a).
//
// The file list IS the Archive scan (archive.h): arc_scan() with this kind
// reads, filters and name-sorts the three folders into s_arc_ent, and the
// letter jump is arc_letter_jump(). Only the view is ours -- /alarm grouped
// ahead of the music -- and the drawing, which uses the alarm screen's own
// dark palette rather than the Settings lists' white rows: this runs at night.
//
//   Up/Down   move (within the page)     A       choose and go back
//   L/R tap   page                       B       back, unchanged
//   L/R hold  jump a letter (repeats)    SELECT  preview on / off
//
// PREVIEW: SELECT plays the highlighted sound at the volume knob's level; while
// it is on, it follows the cursor once the cursor rests (ALARM_PV_SETTLE_US),
// so you can walk the list listening. Decoding goes through alarm_src_t, the
// same front end the sleep sound uses; feeding is the music app's zero-copy
// double buffer (see the Preview section).
//
// The choice lands in g_alarm_snd (alarm.h) and is saved by the alarm screen's
// B / START with everything else (alarm_save -> alarm_snd.bin).
//
// Include order: AFTER archive.h (arc_*) and alarm.h (which forward-declares
// alarm_pick_sound).
#pragma once

#define ALARM_PICK_ROWS      7
#define ALARM_PICK_Y_RULE    16
#define ALARM_PICK_Y_ROW0    21
#define ALARM_PICK_ROW_STEP  12     // 7 rows end at 105, above ALARM_Y_RULE2
#define ALARM_PICK_ROW_W     (DISP_HOR_RES - 2 * ALARM_ROW_PAD_X)

static bool    alarm_pick_is_file(const char *n) { return has_mp3_extension(n) ||
                                                          has_wav_extension(n) ||
                                                          has_flac_extension(n); }
static uint8_t alarm_pick_dir_unused(const char *n) { (void)n; return 0; }

// dirs[0] MUST stay ALARM_AUDIO_DIR: the view groups on it, and its paths then
// read "/alarm/<name>" -- the same spelling alarm_find_audio_file() resolves
// to, so the current choice is found in the list by plain strcmp.
static const arc_kind_t alarm_pick_kind = {
    { ALARM_AUDIO_DIR, MUSIC_DIR, "" }, 3, 0,
    alarm_pick_is_file, alarm_pick_dir_unused, alarm_pick_dir_unused,
    ALARM_COLOR_SELECT, "No sound files"
};

typedef struct {
    lv_obj_t *row[ALARM_PICK_ROWS];
    lv_obj_t *mark[ALARM_PICK_ROWS];   // the Music app's now-playing triangle
    lv_obj_t *page;
    lv_obj_t *hint;
} alarm_pick_ui_t;

static int s_pick_nb;   // built-in rows ahead of the files (0 for the wake list)

static inline int alarm_pick_total(void) { return s_pick_nb + s_arc_view_n; }

static const char *alarm_pick_name(int p) {
    if (p < s_pick_nb) return ALARM_NOISE_NAMES[p];
    return arc_name(arc_at(p - s_pick_nb));
}

static void alarm_pick_path(int p, char *out, size_t len) {
    const arc_entry_t *e = arc_at(p - s_pick_nb);
    arc_join(out, len, alarm_pick_kind.dirs[e->dir], arc_name(e));
}

// Row of `path` in the list, or -1.
static int alarm_pick_find(const char *path) {
    if (!path[0]) return -1;
    char *buf = (char *)malloc(ALARM_SND_PATH_MAX);
    if (!buf) return -1;
    int found = -1;
    for (int p = s_pick_nb; p < alarm_pick_total(); p++) {
        alarm_pick_path(p, buf, ALARM_SND_PATH_MAX);
        if (strcmp(buf, path) == 0) { found = p; break; }
    }
    free(buf);
    return found;
}

// The row playing now: the saved choice, or what "auto" resolves to.
static int alarm_pick_current(bool sleep) {
    const alarm_snd_state_t *st = g_alarm_snd;
    if (!sleep) return alarm_pick_find(st->wake_res);
    if (st->sleep_noise >= 0) return st->sleep_noise;
    return alarm_pick_find(st->sleep_res);
}

// ── Preview ───────────────────────────────────────────────────────
// Fed like the music app: two SRAM PCM buffers, the DMA reading one directly
// while the other is decoded (alarm_pp_*: pv->pcm + the driver's dma_buf), so
// there is no per-buffer copy. Unlike music's loop, this one runs LVGL, whose
// refresh waits for vblank, so a pass can take ~15 ms. alarm_pv_service() is
// therefore called right before each slow step with ALARM_PV_GUARD_US: if the
// playing buffer ends inside that window it feeds the next one NOW (waiting
// out the rest of the current one), so the slow step can never make it late.
#define ALARM_PV_GUARD_US   20000u    // > the longest UI step between services (vblank wait ~8 ms + draw)
#define ALARM_PV_SETTLE_US  400000u   // cursor rest before the preview follows it

typedef struct {
    bool          on;          // preview mode (SELECT toggles)
    int           item;        // row playing, -1 = none
    int           tried;       // row last started (or failed to), so a bad file isn't retried every pass
    bool          pending;     // the non-playing buffer holds decoded audio not yet fed
    bool          flip;        // alarm_pp_*: which buffer the next decode goes to
    bool          mounted;     // we mounted the card (and hold power) for files
    bool          logged;      // one-shot placement log done
    alarm_src_t   src;
    i2s_sample_t *pcm;         // SRAM, allocated before the scan
    uint64_t      play_end;    // when the buffer in flight runs out
    uint64_t      buf_us;      // one buffer's play time at src.rate
    uint64_t      moved_at;    // last cursor move while on
    uint8_t       retry;
} alarm_pv_t;

static void alarm_pv_mute(void) {
    set_volume(0, 0);
    current_volume_level = 0;   // read_volume() brings the knob level back
}

// Silence and close whatever is playing. Waits out the buffer in flight (at
// most one, ~139 ms) so the next source can retune the I2S clock cleanly.
static void alarm_pv_stop(alarm_pv_t *pv) {
    if (pv->item < 0 && pv->src.kind == ALARM_SRC_NONE) return;
    alarm_pv_mute();
    dma_channel_wait_for_finish_blocking(i2s_config.dma_channel);
    alarm_src_close(&pv->src);
    pv->item    = -1;
    pv->pending = false;
}

// Decode the next buffer into whichever one isn't playing; loops the file.
static void alarm_pv_decode(alarm_pv_t *pv) {
    i2s_sample_t *out = alarm_pp_buf(pv->pcm, pv->flip);
    uint32_t n = alarm_src_read(&pv->src, out, PCM_FRAME_COUNT);
    if (n == 0 && alarm_src_rewind(&pv->src))
        n = alarm_src_read(&pv->src, out, PCM_FRAME_COUNT);
    if (n == 0) {
        // A file that keeps reading nothing (bad card read, odd file): give
        // up quietly rather than retrying every pass.
        if (++pv->retry > 3) { printf("[pick] preview: no audio, stopping\n"); alarm_pv_stop(pv); }
        pv->pending = false;
        return;
    }
    pv->retry   = 0;
    pv->pending = true;
}

// Start the decoded buffer (waiting out the one in flight), then decode the
// next while it plays.
static void alarm_pv_feed(alarm_pv_t *pv) {
    alarm_pp_feed(alarm_pp_buf(pv->pcm, pv->flip), &pv->flip);
    pv->play_end = time_us_64() + pv->buf_us;
    pv->pending  = false;
    alarm_pv_decode(pv);
}

static void alarm_pv_start(alarm_pv_t *pv, int item) {
    alarm_pv_stop(pv);
    pv->tried = item;
    if (!pv->pcm) return;
    bool ok;
    if (item < s_pick_nb) {
        ok = alarm_src_open_noise(&pv->src, item);
    } else {
        if (!pv->mounted) {
            hold_power();               // streaming: a switch-off must come through us
            pv->mounted = sd_mount_retry("alarm preview");
            if (!pv->mounted) release_power();
        }
        char *path = (char *)malloc(ALARM_SND_PATH_MAX);
        ok = pv->mounted && path;
        if (ok) {
            alarm_pick_path(item, path, ALARM_SND_PATH_MAX);
            ok = alarm_src_open_file(&pv->src, path);
            printf("[pick] preview %s: %s\n", path, ok ? "playing" : "can't open");
        }
        free(path);
    }
    if (!ok) return;

    pv->item   = item;
    pv->retry  = 0;
    pv->flip   = false;
    pv->buf_us = (uint64_t)PCM_FRAME_COUNT * 1000000ull / (pv->src.rate ? pv->src.rate : 44100u);
    i2s_set_sample_freq(&i2s_config, pv->src.rate, false);
    gpio_write(IOX_AUDIO_EN, 1);
    alarm_pv_mute();
    alarm_pv_decode(pv);
    if (!pv->pending) return;
    if (!pv->logged) {
        // Everything the DMA or the decoder touches should be SRAM (0x20...):
        // PSRAM here means white lines / crackle with the display live.
        pv->logged = true;
        printf("[pick] preview: pcm @ %p, dma_buf @ %p, zero-copy %s, decoder @ %p\n",
               (void *)pv->pcm, i2s_config.dma_buf, alarm_pp_ok() ? "yes" : "NO",
               pv->src.mp3 ? (void *)pv->src.mp3 : pv->src.flac ? (void *)pv->src.flac :
               pv->src.wav ? (void *)pv->src.wav : (void *)pv->src.noise);
        print_mem_stats();
    }
    alarm_pv_feed(pv);   // the DMA is idle after the stop: starts at once
}

// Feed if the playing buffer ends within `guard_us`. Call before anything slow.
static void alarm_pv_service(alarm_pv_t *pv, uint32_t guard_us) {
    // Not while muted mid-move: the knob would un-mute the old sound's tail.
    if (pv->item < 0 || !pv->pending) return;
    read_volume();
    if (time_us_64() + guard_us >= pv->play_end) alarm_pv_feed(pv);
}

static void alarm_pv_end(alarm_pv_t *pv) {
    alarm_pv_stop(pv);
    if (pv->pcm) ALARM_PCM_FREE(pv->pcm);
    pv->pcm = NULL;
    if (pv->mounted) {
        f_unmount(sd_get_by_num(0)->pcName);
        if (!gpio_read(GPIO_SW_OUT)) sd_settle_for_power_off();
        release_power();
        pv->mounted = false;
    }
}

static void alarm_pick_hint(lv_obj_t *hint, const alarm_pv_t *pv) {
    lv_label_set_text(hint, pv->on ? "A: pick  SEL: stop  B: back"
                                   : "A: pick  SEL: play  B: back");
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT2);
}

static void alarm_pick_draw(alarm_pick_ui_t *ui, int sel, int cur) {
    const int total = alarm_pick_total();
    const int first = sel - sel % ALARM_PICK_ROWS;
    for (int i = 0; i < ALARM_PICK_ROWS; i++) {
        const int p = first + i;
        lv_obj_t *row = ui->row[i];
        lv_obj_add_flag(ui->mark[i], LV_OBJ_FLAG_HIDDEN);
        if (total == 0 && i == 0) {
            lv_label_set_text(row, alarm_pick_kind.empty);
            lv_obj_set_style_text_color(row, lv_color_hex(ALARM_COLOR_DIM), 0);
            ui_label_marquee(row, false, LV_LABEL_LONG_CLIP);
            lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        if (p >= total) { lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(row, alarm_pick_name(p));
        const uint32_t hex = (p == sel) ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER;
        lv_obj_set_style_text_color(row, lv_color_hex(hex), 0);
        ui_label_marquee(row, p == sel, LV_LABEL_LONG_CLIP);
        if (p == cur) {
            lv_obj_set_style_img_recolor(ui->mark[i], lv_color_hex(hex), 0);
            lv_obj_clear_flag(ui->mark[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    const int pages = (total + ALARM_PICK_ROWS - 1) / ALARM_PICK_ROWS;
    if (pages > 1) lv_label_set_text_fmt(ui->page, "%d/%d", sel / ALARM_PICK_ROWS + 1, pages);
    else           lv_label_set_text(ui->page, "");
    lv_obj_align(ui->page, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT1);
}

static void alarm_pick_build(alarm_pick_ui_t *ui, bool sleep) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, sleep ? "Sleep Sound" : "Wake Sound");
    lv_obj_set_style_text_color(title, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, ALARM_Y_NOW);
    alarm_make_rule(scr, ALARM_PICK_Y_RULE);

    for (int i = 0; i < ALARM_PICK_ROWS; i++) {
        const int y = ALARM_PICK_Y_ROW0 + i * ALARM_PICK_ROW_STEP;
        lv_obj_t *row = lv_label_create(scr);
        lv_obj_set_width(row, ALARM_PICK_ROW_W);
        lv_label_set_text(row, "");
        lv_obj_set_style_text_color(row, lv_color_hex(ALARM_COLOR_AMBER), 0);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, ALARM_ROW_PAD_X, y);
        ui->row[i] = row;

        // In the row's left margin, one pixel off its text edge, top-anchored
        // like the Music list (see MP3_PLAY_MARK_Y for why not centred).
        lv_obj_t *mk = lv_img_create(scr);
        lv_img_set_src(mk, &mp3_play_mark_img);
        lv_obj_set_style_img_recolor_opa(mk, LV_OPA_COVER, 0);
        lv_obj_align(mk, LV_ALIGN_TOP_LEFT,
                     ALARM_ROW_PAD_X + MP3_TRACK_MARK_NUDGE - (lv_coord_t)mp3_play_mark_img.header.w,
                     y + MP3_PLAY_MARK_Y);
        lv_obj_add_flag(mk, LV_OBJ_FLAG_HIDDEN);
        ui->mark[i] = mk;
    }

    alarm_make_rule(scr, ALARM_Y_RULE2);
    ui->page = lv_label_create(scr);
    lv_label_set_text(ui->page, "");
    lv_obj_set_style_text_color(ui->page, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(ui->page, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT1);

    ui->hint = lv_label_create(scr);
    lv_label_set_text(ui->hint, "");
    lv_obj_set_style_text_color(ui->hint, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(ui->hint, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT2);
}

// Returns true when the choice changed. The caller rebuilds its own screen.
static bool alarm_pick_sound(bool sleep) {
    if (!g_alarm_snd) {
        g_alarm_snd = (alarm_snd_state_t *)calloc(1, sizeof(alarm_snd_state_t));
        if (!g_alarm_snd) return false;
        alarm_snd_defaults(&g_alarm_snd->cfg);
        g_alarm_snd->sleep_noise = ALARM_NOISE_DEFAULT;
    }

    alarm_pick_ui_t ui;
    alarm_pick_build(&ui, sleep);
    lv_label_set_text(ui.row[0], "Loading...");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_refr_now(NULL);

    // The preview's PCM buffer is taken BEFORE the scan: a big music library's
    // name pool can eat the SRAM, and a PSRAM PCM buffer crackles (the copy
    // into dma_buf outruns the I2S FIFO's slack). Without it there's just no
    // preview.
    alarm_pv_t pv = { .item = -1, .tried = -1 };
    pv.pcm = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
    alarm_pick_hint(ui.hint, &pv);

    // A failed scan still leaves the built-ins to pick from.
    s_pick_nb = sleep ? ALARM_NOISE_COUNT : 0;
    s_arc_in_psram = true;    // keep SRAM for the preview's decoder (archive.h)
    if (arc_scan(&alarm_pick_kind)) {
        s_arc_view_n = 0;
        for (int pass = 0; pass < 2; pass++)          // /alarm first, then music
            for (int i = 0; i < s_arc_n; i++)
                if ((s_arc_ent[i].dir == 0) == (pass == 0))
                    s_arc_view[s_arc_view_n++] = (uint16_t)i;
    } else {
        s_arc_view_n = 0;
    }

    const int total = alarm_pick_total();
    const int cur   = alarm_pick_current(sleep);
    int sel = (cur >= 0) ? cur : 0;
    alarm_pick_draw(&ui, sel, cur);

    bool up=1, down=1, left=1, right=1, a=1, b=1, sl=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1, ps=1;
    int      lr_dir = 0;      // L/R held: direction (0 = none), as in archive.h
    bool     lr_fired = false;
    uint64_t lr_t0 = 0, lr_next = 0;
    uint64_t last_tick = time_us_64();
    int chosen = -1;

    // Seed from the live buttons so the A that opened this (still held) isn't
    // read as a fresh press on the first row.
    read_io_expander_states(0);
    pa = a = gpio_read(IOX_B_A);       pb = b = gpio_read(IOX_B_B);
    pu = up = gpio_read(IOX_B_UP);     pd = down = gpio_read(IOX_B_DOWN);
    pl = left = gpio_read(IOX_B_LEFT); pr = right = gpio_read(IOX_B_RIGHT);
    ps = sl = gpio_read(GPIO_B_SELECT);

    while (true) {
        watchdog_update();
        // Power switch off: leave now. The alarm screen has nothing to save
        // from here, and if we're holding power for the preview, alarm_pv_end
        // lets go of it.
        if (!gpio_read(GPIO_SW_OUT)) break;
        sl = gpio_read(GPIO_B_SELECT);   // direct GPIO, not on the IOX
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }
        if (pressed_edge(pb, b)) break;
        if (pressed_edge(pa, a) && total > 0) { chosen = sel; break; }

        if (pressed_edge(ps, sl) && total > 0 && pv.pcm) {
            pv.on = !pv.on;
            if (pv.on) alarm_pv_start(&pv, sel);
            else     { alarm_pv_stop(&pv); pv.tried = -1; }
            alarm_pick_hint(ui.hint, &pv);
        }

        const uint64_t now = time_us_64();
        bool ue = pressed_edge(pu, up),   de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool moved = false;

        if (total > 0 && (ue || de)) {     // wraps inside the page, like Archive
            const int first = sel - sel % ALARM_PICK_ROWS;
            const int last  = (first + ALARM_PICK_ROWS < total) ? first + ALARM_PICK_ROWS - 1 : total - 1;
            if (ue) sel = (sel == first) ? last  : sel - 1;
            if (de) sel = (sel == last)  ? first : sel + 1;
            moved = true;
        }

        // L/R: a TAP pages (on release); a HOLD jumps a letter among the
        // files, repeating. From the built-ins a hold steps onto the files.
        if (le || re) { lr_dir = le ? -1 : 1; lr_t0 = now; lr_fired = false; }
        if (lr_dir) {
            bool held = (lr_dir < 0) ? !left : !right;
            if (held && total > 0) {
                if ((!lr_fired && now - lr_t0 >= ARC_HOLD_US) || (lr_fired && now >= lr_next)) {
                    if (s_arc_view_n > 0) {
                        int v = sel - s_pick_nb;
                        sel = s_pick_nb + ((v < 0) ? 0 : arc_letter_jump(v, lr_dir));
                    }
                    lr_next  = (lr_fired ? lr_next : now) + ARC_REPEAT_US;
                    lr_fired = true;
                    moved = true;
                }
            } else if (!held) {
                if (!lr_fired && total > 0) {
                    const int first = sel - sel % ALARM_PICK_ROWS;
                    if (lr_dir > 0) sel = (first + ALARM_PICK_ROWS < total) ? first + ALARM_PICK_ROWS : sel;
                    else            sel = (first >= ALARM_PICK_ROWS) ? first - ALARM_PICK_ROWS : 0;
                    moved = true;
                }
                lr_dir = 0;
            }
        }

        if (moved) alarm_pick_draw(&ui, sel, cur);

        // Preview follows the cursor: silent the moment it moves (no waiting
        // on the DMA, so scrolling stays quick), the new row once it rests.
        if (pv.on) {
            if (moved) {
                // Muted rows don't resume on their own, so forget what was
                // tried: even moving straight back restarts it after the rest.
                if (pv.item >= 0) { alarm_pv_mute(); pv.pending = false; }
                pv.tried    = -1;
                pv.moved_at = now;
            }
            if (pv.tried != sel && now - pv.moved_at >= ALARM_PV_SETTLE_US)
                alarm_pv_start(&pv, sel);
        }
        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b; ps=sl;

        alarm_pv_service(&pv, ALARM_PV_GUARD_US);   // before the LVGL refresh
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        alarm_pv_service(&pv, ALARM_PV_GUARD_US);   // before the sleep + next pass
        sleep_ms(2);
    }

    bool changed = false;
    if (chosen >= 0 && chosen != cur) {
        alarm_snd_state_t *st = g_alarm_snd;
        if (chosen < s_pick_nb) {
            st->cfg.sleep_src = (uint8_t)(ALARM_SLEEP_FIRST_NOISE + chosen);
            st->sleep_noise   = (int8_t)chosen;
        } else if (sleep) {
            alarm_pick_path(chosen, st->cfg.sleep, sizeof(st->cfg.sleep));
            memcpy(st->sleep_res, st->cfg.sleep, sizeof(st->sleep_res));
            st->cfg.sleep_src = ALARM_SLEEP_FILE;
            st->sleep_noise   = -1;
        } else {
            alarm_pick_path(chosen, st->cfg.wake, sizeof(st->cfg.wake));
            memcpy(st->wake_res, st->cfg.wake, sizeof(st->wake_res));
        }
        g_alarm_has_sunrise = (st->wake_res[0] != '\0');
        g_alarm_has_sleep   = true;
        g_alarm_snd_dirty   = true;
        changed = true;
    }

    alarm_pv_end(&pv);
    arc_free();
    s_arc_in_psram = false;
    return changed;
}
