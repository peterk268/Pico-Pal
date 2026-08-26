# Music Navigation: Songs / Albums / Artists

Design for the browse layer in the music app: a metadata library, three (later
more) navigation screens, per-screen playback contexts, and boot restore.

Status: **phases 1, 4, 4.5.1 and 5 hardware-validated; phases 2-3 code complete
and partly validated; 4.5.2 built but never fired (see the phase table);
phase 6 in progress.** The two phase 5 audit defects are FIXED and the build is
clean; what remains of phase 6 is the on-device pass — read "Phase 6 notes
(2026-08-26)" for the test list.

## Implementation status

| Phase | State | Notes |
|---|---|---|
| 1 — `music_lib.h`: tag readers, filename parser, group build, DB load/save | **DONE — hardware-validated 2026-08-20** | Self-test defines are back to 0. `MUSIC_LIB_SELFTEST 1` rebuilds+dumps the library at music launch; `MUSIC_LIB_SELFTEST_FORCE_RESCAN 1` alongside it bypasses the cache so scan+save runs every boot. Additive change in mp3.h: `track`/`disc` on `mp3_tags_t` + TRCK/TPOS in `parse_id3v2`. |
| 2 — `draw_row_list` refactor, view state, Back rows | **CODE COMPLETE — core hands-on tested 2026-08-21; the 6 follow-up fixes are NOT yet validated** | Pulled the `Navigation` menu row and the scan driver forward from phase 4 (see the phase 2 notes) — phase 2 was otherwise unreachable at runtime. Browsing, group entry/exit and the scan ran on real hardware; fixes 1-6 landed after that run and have only been built, not run. |
| 3 — playback context, `g_ctx_pos`, shuffle over context | **CODE COMPLETE — MRU restore validated on hardware 2026-08-21; the rest not yet run** | Whole §3 landed, including the §3.4 shuffle MRU and the §3.5 context counter. Two deviations from §3 as written, both explained in the phase 3 notes: `mp3_shuffle.bin` bumped to `SHU3` here rather than in phase 5, and the shuffle-OFF queue row of the §3.3 table inverted on the user's call (the queue MOVES you; shuffle ON still detours). |
| 4 — `Rescan Library` menu row | **DONE — hardware-validated 2026-08-22** | `lib_mark_all_unresolved()` + `mp3_library_build(force, …)` + `mp3_apply_rescan()` + the menu row. The row sits under `Reset Audio`, not next to `Navigation` — see the phase 4 notes. |
| 4.5 — cache staleness self-healing | **4.5.1 hardware-validated 2026-08-24; 4.5.2 built but NOT exercised** | `g_track_mod` + `mod` on `lib_rec_t` + `LIB_DB_VERSION` 2, and `lib_needs_compaction()` driving a pressure rebuild through the phase 4 machinery. One deviation from §4.5 as written — the naive 3/4 threshold would rebuild a large-but-clean library on every launch forever, so a watermark rides in the DB header; see the phase 4.5 notes. |
| 5 — resume v**4**, boot restore | **DONE — hardware-validated 2026-08-24. The two defects from "Phase 5 audit (2026-08-26)" were FIXED in phase 6** (the queue's persisted contexts now load the library at boot; the trailing `RESUME_V*_BYTES` is an end-of-last-field constant with a legacy 132-byte fixup) — the fixes themselves are unexercised on hardware. Validated 2026-08-24, including the browsed-position restore across a power cycle. One fix (the `Navigation` row read `<Songs>` in a restored Albums view) and one design arc ending at resume **v4**: the browsed place is restored ALWAYS; the launch SCREEN restore is built but parked behind `MP3_RESTORE_LAUNCH_SCREEN` (default 0), so the build always launches on Now Playing. §4.3 is rewritten; read "How §4.3 was arrived at" before touching it — the conclusion reversed twice and both rejected versions look reasonable in isolation. | All three remaining pieces landed: §4.1's view/context fields on `mp3_resume_t` (+`RESUME_V2_BYTES`/`RESUME_V3_BYTES`), the finding-D cache-only load (`mp3_library_load_cached()`), and the queue's per-entry contexts. One deviation from §4.1 as written — `view_group_hash` doubles as the selected ROW on a group LIST screen, which §4.1 had no way to restore; see the phase 5 notes. ~~`g_ctx_override`~~ — phase 3 removed it entirely, nothing to persist. |
| 6 — build + hardware validation | **IN PROGRESS — both phase 5 audit defects fixed 2026-08-26, build clean; hardware pass not yet run** | Fixes A and B landed in `mp3.h`; see the phase 6 notes for what they were and for the on-device checklist that is all that is left. Test 7 is now runnable. |

Update this table as phases land, and
record anything deliberately deferred or discovered on-device — a fresh session
should be able to read this file top to bottom and know exactly where to resume.

§9 is a parked speculative appendix (scaling past 4096 tracks) — not planned,
skip it unless that cap is actually being raised.

**Resuming in a new session:** read this whole document, §8 first — it holds the
findings that override the naive approach, and the plan is wrong without them.

### Phase 6 notes (2026-08-26)

Phase 6 is the closing pass: fix what the phase 5 audit found, build clean, then
validate on device. **The two code fixes landed 2026-08-26 and the build is
clean; nothing in phase 6 has been run on hardware yet.**

**Fix A — the restored queue contexts now load the library.** `want_lib` in
`mp3_restore_view_ctx()` scanned only `view_nav` and `ctx_nav`; it now also scans
`g_resume.queue_nav[0..queue_len)`. One short loop, and the data is already in
`g_resume` at that point:

```c
bool want_lib = (g_resume.view_nav != MP3_NAV_SONGS) ||
                (g_resume.ctx_nav  != MP3_NAV_SONGS);
for (uint8_t k = 0; !want_lib && k < g_resume.queue_len && k < MP3_QUEUE_MAX; k++)
    want_lib = (g_resume.queue_nav[k] != MP3_NAV_SONGS);
```

`const` came off `want_lib` for the loop; nothing else moved. This is what makes
test 7 below runnable at all — see audit finding A for why it could never
resolve before.

**Fix B — the trailing byte constant is an end-of-field, and the writer emits an
exact length.** Confirmed against the real target ABI (`arm-none-eabi-gcc
-mcpu=cortex-m33 -mthumb`, `offsetof`/`sizeof` compile-time asserts): v1 **24**,
v2 **64**, v3 **128**, last data byte **129**, `sizeof` **132**. Three changes in
`mp3.h`:

1. `RESUME_END_OF(f)` = `offsetof(f) + sizeof(field f)`, and
   `RESUME_V4_BYTES = RESUME_END_OF(screen_now_playing)` = **129**, not `sizeof`.
   A new `RESUME_BYTES` alias names *the current full data length* — it is the
   one constant a v5 block re-points, and every future trailing constant should
   use `RESUME_END_OF` so the version gate keeps discriminating.
2. `mp3_save_resume()` writes `RESUME_BYTES` (129), not `sizeof(g_resume)` (132),
   so from now on a file's length is its data length and nothing else.
3. **The legacy fixup, which is the half that is easy to miss.** Cards already in
   the field carry 132-byte v4 files. Converting the constant alone does not save
   them: the day a v5 field is appended, `RESUME_V5_BYTES` = 130 and a legacy
   132-byte file still tests as carrying it. So the reader now charges a file of
   exactly `RESUME_LEGACY_PADDED_BYTES` (132) the length
   `RESUME_LEGACY_DATA_BYTES` (129) before any version gate looks at it. That is
   unambiguous *because* the writer no longer emits 132 — and a
   `_Static_assert(RESUME_BYTES < 132)` fires the day a real layout reaches 132
   bytes, which is exactly when the fixup would start swallowing a genuine field.
   A second assert pins `RESUME_LEGACY_DATA_BYTES` to the v4 layout.

The `f_read` gate was restructured slightly so the fixup can run between the read
and the length comparisons; `br` is zeroed first and the `FRESULT` is now held in
a local rather than tested inline, so a failed read cannot fall through on a
stale count.

**Build:** clean, no new warnings, links. `play_mp3_stream`'s frame did not grow
(`sub sp, #76`); both new functions stay inlined into it, so the music stack
ceiling is unmoved (still `drflac_open_with_metadata_private`).

**What is left: the on-device pass.** Everything below is untested on hardware.
Tests 1–7 are the §4.3 list (test 1's first two cases were validated 2026-08-24
and are struck there); test 8 covers fix B, which nothing else exercises.

1. Power off on the **Songs list** (not Now Playing) → come up on the Songs list
   at that row. The path with no library involvement at all.
2. Power off in **Albums with a renamed album** playing → the nav preference
   restores and the landing degrades per `mp3_restore_browse_pos()` (group list,
   row 0).
3. Power off with **shuffle ON inside an album** → the same order and the same
   place come back. This is the SHU3 path that could not once succeed before
   phase 5.
4. **Add one file** to the card, power on → restore silently degrades to Songs,
   and opening Albums then scans exactly that one file.
5. **Delete the album you were in**, power on → group list, row 0, no crash.
6. The **group LIST row** restore (`view_group_hash` doubling as the selected
   row) — power off sitting on an album row in Albums, not inside it.
7. **The queue context, fix A's test.** Queue a song from an album, **walk back
   to All Songs**, power off, power on, let it pop with shuffle OFF → the context
   moves into that album. Walking back to All Songs first is the whole point:
   that is the case finding A broke, and queueing while still standing in the
   album passes either way because `view_nav` covers it. UART tell: `[LIB]
   restored …` should appear with a library loaded even though nav and ctx are
   both Songs.
8. **Fix B's compatibility, on a card that already has a 132-byte
   `mp3_resume.bin`.** Power on with the OLD file present → it must still restore
   view, context and screen exactly as before (the 132→129 fixup). Then power
   cycle once more so the new writer replaces it, and confirm the file on the
   card is **129 bytes** and still restores. Checking the byte count is the only
   direct evidence fix B works, since both files behave identically today — the
   fix is about what happens when v5 arrives.

Still separately unexercised and NOT part of this list (they belong to their own
phases): the 4.5.2 `RECLAIM` / "Tidying Music Library" screen and its watermark
(phase 4.5 notes), the `MP3_SHUF_MRU_GROUPS` `1` path (§3.4), and the
`MP3_RESTORE_LAUNCH_SCREEN` `1` list landing (§4.3).

### Phase 1 notes (2026-08-20)

- Interning normalizes (trims + case-folds) **before** hashing and comparing.
  A host test caught `"Drake"` vs `"DRAKE  "` creating two artist groups —
  ID3 pads text frames with spaces often enough for that to be routine.
- `lib_scan_step()` walks a forward-only cursor, not a rescan-from-zero search,
  so driving it in small budgets is O(n) total rather than O(n²/budget).
- Group ids are stable (the cache file references them); display order lives in
  a separate derived `g_lib_order[]`, which is what pins "Unknown …" last.
- Measured library footprint at init: **156 KB** of the 384 KB explicit PSRAM
  pool, which reads 0 used beforehand.
- Not implemented on purpose: WAV `LIST`/`INFO` tags (WAVs effectively never
  carry them, and playback shows the filename too).
- **First on-hardware run found one bug:** `lib_cache_save()` copied the
  `hold_sd_busy=true` convention from the power-off savers and so tore the LCD
  down without restarting it. It only reproduced on the boot that actually wrote
  the cache. Fixed by dropping the teardown — see finding G.
- Real-card numbers (116 tracks, mixed MP3/FLAC): full scan **5.0 s** (~43 ms
  per file), cache load **19-31 ms** with zero file reads, 84 artists /
  25 albums, string pool 1771 / 65536 bytes, library 156 KB of the 384 KB PSRAM
  pool. Extrapolated to a full 4096-track card: ~3 min for the one-time scan,
  which is why it must never run at boot (finding D) and needs the progress
  screen + switch-off poll (finding F).
- **Validated on hardware 2026-08-20:** cache round-trip (scan → save → reload
  with 0 file reads), two consecutive forced full rescans each ending in a clean
  power-off, tags read correctly from MP3/FLAC, multi-disc ordering
  (Céline Dion 1.1 → 2.6 → untagged), UTF-8/Arabic filenames intact, and the
  filename parser carrying tagless files (Backstreet Boys grouped 5 tracks with
  only 1 tagged).

### Phase 2 notes (2026-08-21)

**Scope change, agreed up front:** phase 2 as written in §7 had no way to reach
Albums/Artists — the `Navigation` menu row and the scan driver were both filed
under phase 4, so the view layer would have been dead code until then. Both were
pulled forward. Phase 4 is now just `Rescan Library`.

What landed:

- `draw_row_list(list, num_rows, selected, text_cb, track_cb)` — the old
  `draw_track_list()` body with exactly the two planned expression changes, plus
  the marker pass resolving `track_cb(row)` and skipping rows that return -1.
  `draw_track_list()` survives as a thin wrapper over a raw `char[][]`, used by
  one caller: the "loading" skeleton at music start.
- `s_tl_view_stamp` / `s_tl_stamp_seen` in the recycle cache. **Defensive, not
  load-bearing** — the audit below corrected an earlier claim here. The recycle
  path retexts every row whose text differs, so content would be correct without
  it. What it buys is that a view switch can never be served by the recycle path
  at all, which removes a class of reasoning rather than a known bug. Cost is one
  full rebuild per view transition, and those are rare (group entry/exit, nav
  change). Keep it.
- `mp3_view_t g_view` + `mp3_rows_count/mp3_row_text/mp3_row_track`, and
  `mp3_draw_view()` — the single call every in-player redraw now goes through
  (five call sites converted).
- Finding J held: `g_view.sel` is the row, `g_selected_file` stays the playlist
  index and is re-derived by `mp3_view_sync_selected()`. A-tap and hold-A both
  test `g_selected_file >= 0`, so a Back/group row can never reach the player.
- Controls: A on a group row descends, landing on row 0 (`< Back`) — see fix 1
  below for why it is not the first track. A on Back pops out and restores the
  selection to the group row you came from. Both `goto STORE_PREV_BUTTONS` so
  the press is consumed.
- `mp3_library_ensure()` — the scan driver. Per-batch `watchdog_update()` and
  `GPIO_SW_OUT` poll (finding F), 8 files per batch (~350 ms). Playback is held
  with `paused = true` for the duration, which streams real silence via
  `i2s_dma_write_silence()` rather than starving the DMA. Progress screen only
  when ≥ 16 files need reading — below that it would just flash.
- The progress screen is a NEW overlay, deliberately not
  `mp3_show_fullscreen_message()`: that one `lv_obj_clean()`s the screen, which
  would destroy `mp3_list_obj` and the hint bars this file holds cached pointers
  to. It is a container on top of `lv_scr_act()`, deleted afterwards, followed by
  `mp3_tl_cache_drop()` + a stamp bump.
- `Navigation` row (`IG_ITEM_VALUE`, directly above Shuffle), staged via
  `g_nav_pending` / `g_nav_dirty` and applied by `mp3_apply_nav_change()` after
  `open_mp3_menu()` returns, at BOTH menu call sites (the SELECT+START combo and
  the twist gesture). `MP3_MENU_MAX` 24 → 25 — that is the exact FULL count with
  `ENABLE_ESP 1`; the shipped build has ESP off, so 24 rows are actually emitted.
- Label padding is measured, not counted — see the menu-column-align note. The
  shipped value is `"Navigation    "` (4 trailing spaces, 67px); fix 5 below has
  the reason it sits just under the 69–73px column instead of inside it.
- Finding E wired: `mp3_toggle_sort()` now calls `lib_remap()` and re-derives the
  selection. In Songs the row follows the index remap; in a group view the row
  number is unchanged (the group's k-th track is still its k-th), so the index is
  re-derived from the row instead. If `lib_remap()` drops to unbuilt (its permute
  scratch failed), the view falls back to Songs on the playing track.

**Bug caught in review before it ever ran, worth remembering:**
`mp3_apply_nav_change()` first only set `*show_now_playing = false` and left the
drawing to the loop's now-playing transition block. That block is edge-triggered
on `prev_now_playing`, so it fires when you come FROM Now Playing but does
nothing at all when you were already browsing the list — the nav would change and
the old screen's rows would stay up. It draws directly in that case.

### Phase 2 fixes from the first hands-on run (2026-08-21)

Reported as "snappy", with two problems and one request. Both problems were
real, and the second one predates this work.

1. **Entering a group hid the way out.** It landed on row 1 (the first track),
   and since the window's top row IS the selected row, that rotated "< Back" off
   the bottom of the screen. Entering now lands on row 0.

2. **A short list dropped a row and showed a wrap separator instead** — in a
   group, the dropped row was Back. `will_wrap` was
   `(start + base_slots) > num_file`, but when the whole list fits on screen
   `base_slots == num_file`, so that is TRUE for any `selected > 0`, and
   reserving the separator slot then costs one of the only `num_file` slots
   there are.

   **This was a pre-existing bug in Songs**, not something the browse layer
   introduced — it just needs ≤ 9 tracks on the whole card to show up there,
   which is why it was never hit. Groups are small by nature, so it was
   immediate. Lists longer than the screen are bit-for-bit unchanged.

   ⚠️ **The first fix here was wrong and is superseded by fix 6.** It gated
   `will_wrap` on `num_file > VISIBLE_ITEMS`, which stopped dropping the row but
   also threw the separator away on every short list. Read fix 6 for the shipped
   behaviour; do not re-apply this one.

3. **`Navigation` reads `<Songs>`** rather than a bare value, so the row looks
   like something you page through.

### Phase 2 fixes, second pass (2026-08-21)

4. **The now-playing auto-swap ate the screen you just picked.** Its 7 s runs off
   `last_nav_us`, which is only stamped by UP/DOWN/A — so it was still holding a
   timestamp from before the menu opened, and menu time counted as idle time. Pick
   Albums, watch it for two seconds, get bounced to Now Playing. Both post-menu
   blocks now stamp `last_nav_us` alongside `last_interaction_us`, which already
   existed for exactly this reason on the dim/check-in timers. Fixes every menu
   close, not just a Navigation change.

5. **The `Navigation` row marqueed on `<Albums>`.** Root cause is worth writing
   down because it affects any future menu row: `draw_options_list()` leaves the
   SELECTED row at the list's content width (`lv_list_add_text` sets
   `LV_PCT(100)`) while unselected rows are explicitly forced to
   `DISP_HOR_RES - 30`. So the selected row is the NARROWER of the two, at 130px
   — that is the scroll threshold, and it is why a row can fit until you select
   it. `< Albums >` was 134px. Dropping the spaces inside the arrows (−6px) and
   one space from the label (−3px) puts the widest case at 125px, which the
   `< Songs >` version had already proven safe on hardware. The degraded state
   drops the arrows entirely and reads just `Songs`: their absence is the signal
   that there is nothing to page to.

6. **Short lists lost their wrap separator** — a regression from fix 2, which
   removed it rather than paying for it. The right answer is to give a list
   shorter than the screen `num_file + 1` slots: every row AND the separator,
   neither at the other's expense. A list that EXACTLY fills the screen still
   can't have both and keeps the rows.

   The planner was verified by simulation over every list length 1–19 × every
   selection: no row is ever dropped, the slot count never exceeds
   `VISIBLE_ITEMS`, and the selected row still always lands on slot 0 — that last
   one is the invariant the row recycling depends on, so it is not optional.

### Phase 2 audit (2026-08-21, after hardware sign-off)

Swept for edge cases at the request of "this is a fundamental stage". One real
defect found and fixed; one documentation claim corrected. Everything else below
is recorded as *checked and safe* so it doesn't have to be re-derived.

**Fixed — the DAC held DC for the length of a scan.** The driver set
`paused = true` and relied on the pump's `if (paused) i2s_dma_write_silence()`.
But that line lives *inside* `mp3_audio_pump()`, and a blocking scan never calls
it. Every I2S feed is one-shot (`dma_channel_transfer_from_buffer_now`), nothing
re-arms it — so the channel finished its last buffer of real audio and stopped,
leaving the DAC holding that final sample as DC for the whole scan (potentially
minutes on a big card). The driver now pushes one explicit silence buffer before
scanning, so the last thing the DAC sees is zeros. The speaker was already muted
by `toggle_speakers_if_paused()`, which is why this never showed up on the
speaker path — it would have been a headphone-only artifact.

**Checked and safe:**

- **`g_selected_file == -1` is new to this phase** and every consumer handles it:
  the A-tap and hold-A paths guard on `>= 0`; `PLAY_RESULT_SELECTED` is reachable
  only past that guard, so the outer loop's shuffle lookup can never see it;
  `MP3_REMAP` skips negatives by construction; and the resume file never persists
  a selection, so `-1` cannot reach the SD card.
- **Scanning with the decoder's file open** — this is new (phase 1's selftest ran
  before playback started). `FF_FS_TINY 0` gives each `FIL` its own sector buffer
  so the two don't fight over a shared window, and `FF_FS_LOCK 16` leaves plenty
  of slots for the 2 in use. `lib_read_meta()` closes unconditionally, so the
  lock slots can't leak across a long scan.
- **Stack.** Measured from the disassembly, not guessed:
  `play_mp3_stream` 112 B → `mp3_play_single_track` 416 B →
  `mp3_apply_nav_change` 160 B → `lib_scan_step` **1248 B** → FatFs/SD ~240 B =
  **~2.2 KB of 8 KB**. The real ceiling on this path is pre-existing and much
  higher (`drflac_open_with_metadata_private` at 4836 B, ~5.6 KB with callers),
  and the two cannot overlap: the scan runs from the menu-return path, after the
  track is already open.
  ⚠️ When re-measuring, match `subw` as well as `sub`/`sub.w` — the wide
  immediate form is what large frames use, and missing it reported
  `lib_scan_step` as 36 B instead of 1248 B.
- **Marker overlay.** `mp3_clear_track_markers()` deletes the objects at the top
  of every draw, so the extra redraws this phase adds don't leak. Markers are
  children of the list's PARENT, not the list, so they don't perturb the
  `child_cnt` identity probe the recycle cache relies on.
- **Slot planner** verified by simulation over every list length 1-19 × every
  selection: no row ever dropped, never more than `VISIBLE_ITEMS` slots, exactly
  one separator at most, and the selected row always on slot 0.
- The view survives track changes on purpose (`g_view` is a file static), so a
  track ending while you browse an album leaves you in that album.

**Deliberately deferred from §5:** the interleaved one-file-per-audio-pump path
for small incremental updates. Small updates take the same paused path, just
without the progress screen. Revisit if adding a couple of songs proves annoying.

**Not touched (phase 3+):** playback context, `g_ctx_pos`, shuffle over a
context, the MRU of shuffle states, the Now Playing context counter (§3.5), and
all of §4's persistence. Tapping a track in an album plays it through today's
whole-playlist logic, which §8 records as a valid shippable state.

**Known cosmetic quirks in the real data, not bugs:**

- Albums is a long list of 1-track entries on a singles-heavy card. Phase 2
  should decide whether to hide single-track albums or show a per-row count.
- Files named `Title - Artist.mp3` (reversed) parse backwards — `All I Have To
  Give` and `Can't Decide` land in the artist list. Unfixable in code without
  guessing; tagging those files corrects it.

### Phase 3 notes (2026-08-21)

Playback context: what plays next is now **(nav, group)**, independent of what
you are browsing. Songs is the identity context, so with the library untouched
every path below is the same code it was before.

What landed:

- `g_ctx` + `g_ctx_pos` + the three accessors (`ctx_count` / `ctx_track_at` /
  `ctx_pos_of`), plus `ctx_nav_id()` / `ctx_group_hash()` for the identity. They
  sit with the view layer, and the shuffle block above them carries four forward
  declarations rather than moving ~150 lines of working code.
- **The shuffle order is filled from the context**, not `0..N-1`, and every
  bound that used to read `g_track_count` now reads a new `g_shuffle_n` (the
  number of entries actually built). The array is still allocated for the whole
  playlist, so growing the context never reallocs. Rows that don't resolve to a
  track are skipped rather than written as 0 — writing 0 would have duplicated
  track 0 into the order and silently dropped another track out of it.
- `shuffle_pos_of()` replaces the four open-coded "find x in the order" loops.
  **"Not found" is a normal result now** (a queued track can come from outside
  the context), and every caller leaves its cursor alone on -1 instead of
  falling through to 0.
- The §3.3 truth table, wired at `PLAY_RESULT_SELECTED`: `mp3_ctx_adopt_view()`
  returns whether the tap CHANGED the context, and only a change rebuilds. A tap
  inside the context you're already playing from is the old override path,
  untouched.
- The §3.4 MRU, all four slots, with slot 0 reserved for Songs. Verified by
  simulation over `S, A, B, C, D, C`: Songs is never evicted, the 4th group
  evicts the oldest group, and re-entering a held group moves it to the front.
  ⚠️ **The three group slots went behind `MP3_SHUF_MRU_GROUPS` on 2026-08-24,
  default off** — Songs keeps its slot, a group is reshuffled on arrival. See
  the ⚠️ block in §3.4.
- **The shuffle-off queue row of the truth table, which never worked.** Built
  first as "return to the old context", then **corrected on the user's call
  after the first read-through** to "the queue moves you there" — see the ⚠️ in
  §3.3 for the reasoning, which is the sharper one. Each queue entry now carries
  the screen it was queued from (`g_queue_ctx[]`, in lockstep with `g_queue[]`
  through add/remove/pop), and with shuffle OFF popping it calls
  `mp3_ctx_adopt_queued()`: the context moves and the cursor lands on that
  track, so NEXT is the next track in that album. Shuffle ON is untouched.
  `g_ctx_override`, which the return-home version needed, is gone entirely —
  there is no longer any state that says "the playing track is a one-off" with
  shuffle off, because it isn't one.
- **The Shuffle toggle adopts the browsed view** (`mp3_shuffle_adopt_view()`, on
  both the START handler and the menu row), which is what unsticks the context —
  see the table in §3.3. `mp3_view_ctx()` gained a bool return for the one screen
  that isn't a pool, and `mp3_ctx_adopt_view()` now refuses it too (unreachable
  from the A-tap, which can't fire on a group row, but honest).
- The queue's contexts are **not** in the resume file yet (phase 5), so restored
  entries read as "from Songs" — the old behaviour. The resume restore is the one
  path that fills `g_queue` without filling `g_queue_ctx`, so it clears them.
  (Defensive today: `main.c` calls `play_mp3_stream()` once and spins forever
  after it, so music is single-entry per boot and the array is already zero.
  Load-bearing the moment that stops being true.)
- §3.5: the Now Playing counter reads the context (`3 / 12`) whenever the
  context isn't Songs. A queued track from outside the context has no context
  position, so it falls back to the playlist numbers rather than inventing one.
- Finding E completed in `mp3_toggle_sort()`: `mp3_ctx_revalidate()` re-resolves
  the context group by name hash and re-derives the cursor, and the **Songs MRU
  slot is dropped** because its seed maps to the old index space. Group slots
  survive, as §8 E argues.

**Pulled forward from phase 5 on purpose: `mp3_shuffle.bin` → `SHU3`.** Phase 3
alone would otherwise have left a real bug in the gap. The file validated only
`count == g_track_count`; once an album's order can be the saved one, a card
where the album's track count happens to equal something plausible would restore
an ALBUM's permutation onto All Songs at boot. The header now carries
`{nav, group_hash}` and the identity is checked before the size. Until phase 5
restores the context at launch the context is always Songs there, so a power-off
inside an album simply reshuffles on the next boot — honest, and never wrong.

**Not persisted yet (phase 5):** the context itself, `g_ctx_pos`, and the
queue's per-entry contexts. `mp3_ctx_reset()` at music start puts every session
in Songs until phase 5 restores a saved one, and the MRU is session-only by
design.

**Checked while writing it:**

- Songs is byte-for-byte the old behaviour: `ctx_pos_of(i) == i`,
  `ctx_track_at(p) == p`, `ctx_count() == g_track_count`, so linear next is
  still `current_index + 1` and the shuffle order is still the whole playlist.
- `!lib_ready()` degrades every context to Songs inside `ctx_is_songs()`, so no
  caller has to special-case a failed library (finding I).
- Nothing writes `current_index` outside the outer loop and the resume block,
  which is what makes a single cursor-sync point per branch sufficient.
- `g_true_shuffle_pos` is clamped against `g_shuffle_n` before every array read,
  so a context that shrinks under a stale cursor can't index out of bounds.
- Repeat modes never reach the outer loop (the track loop re-opens the file), so
  they don't touch the context.

**Hardware pass, 2026-08-21:** the §3.4 MRU restore was confirmed working on
device. Two things came out of running it, both now rebuilt and **not yet
re-run**: the shuffle-off queue row (rejected, inverted — see §3.3) and the
sticky context on re-shuffle (the Shuffle toggle now adopts the view). The rest
of the §3.3 table is still unexercised.

**Hardware pass, 2026-08-24:** the group half of that MRU was *rejected* on
device — switching into an album and tapping a track replayed that track on NEXT,
and the restored order replayed the album's running order from a previous visit.
Group slots are now behind `MP3_SHUF_MRU_GROUPS` (default off) and arrival
reshuffles; Songs' slot and its validated restore are untouched. **Not yet
re-run** — and the flag's `1` path is a listening decision still to be made, see
§3.4.

### Phase 3 audit (2026-08-21)

Swept after the second hands-on run. **No leaks and no defects found**; the two
things below are recorded so they don't have to be re-derived, and one comment
that was wrong has been corrected in the source.

**Allocation: nothing new.** Phase 3 added no `malloc` and no `free`. The only
heap object in this area is still `g_shuffle_order`, allocated once at
`g_track_count` ints and never resized — the order is now *filled* from the
context (`g_shuffle_n` entries) but the buffer stays whole-playlist sized on
purpose, so growing the context can never realloc or overflow. Everything else
phase 3 added is static: `g_queue_ctx` 72 B, `g_shuf_mru` 80 B, `g_ctx` 8 B,
plus two ints. ~170 B of BSS.

**Stack: went DOWN, not up.** Measured from `RP2350_GBC.dis` (matching `subw`
as well as `sub`, per the phase 2 warning): `play_mp3_stream` 112 → **76 B**,
`mp3_play_single_track` 416 → **380 B**. Every context/MRU helper is either
fully inlined or frameless (`ctx_count`, `ctx_pos_of`, `mp3_ctx_adopt_view`,
`mp3_shuf_mru_save` allocate no locals at all); `build_shuffle_order` is 68 B.
The real ceiling on this path is still `drflac_open_with_metadata_private`
(4836 B), which phase 3 doesn't touch.

**`g_queue_ctx` lockstep with `g_queue` — checked exhaustively.** Only four
places touch `g_queue[]`: add and remove in `mp3_queue_toggle()` (both shift
the contexts identically), `mp3_queue_pop()` (shifts both), the resume restore
(clears the contexts), and `MP3_REMAP` in `mp3_toggle_sort()` — which rewrites
*indices* only, and contexts are `{nav, name hash}`, so a re-sort can't
invalidate them. `mp3_queue_clear()` just zeroes the length; entries past
`g_queue_len` are never read.

**Corrected:** the comment on that resume `memset` claimed it was load-bearing
against re-entering music in one power session. It isn't — `main.c` calls
`play_mp3_stream()` once and spins forever afterwards, so music is single-entry
per boot. The clear is defensive, and stays for the day that changes.

**Known, accepted, not worth code:**

- **Toggling Shuffle *and* Navigation in the same menu visit** adopts the screen
  you were on when you pressed Shuffle, not the one the nav change lands you on
  (that change is deferred to menu close, by design). The landing screen is the
  group LIST, which isn't a pool anyway, so the outcome is the same either way.
- **The Now Playing counter can fall back mid-track.** Adopt a context the
  playing track isn't in (Shuffle pressed while browsing a different album) and
  the counter reverts to the playlist numbers until the next track starts, since
  that track genuinely has no position in the new pool.
- **A group name whose FNV-1a hash is 0** would be treated as unresolvable by
  `lib_group_pos_by_hash()`, so that one album's context wouldn't restore. 1 in
  2^32, and it degrades to Songs rather than misbehaving.

### Phase 5 notes (2026-08-24)

Resume v3 and boot restore. **Validated on hardware 2026-08-24, first run** —
restoring into an album worked immediately. Two things came out of that run: one
fix (the `Navigation` menu row) and one **design reversal** (the browsed position
is no longer restored at all). Both are below.

What landed:

- **`mp3_resume_t` v3, then v4.** The §4.1 block, appended after `queue_len`,
  ordered `uint32`/`int` before the `uint8`s per finding H; then a single
  `screen_now_playing` byte appended for §4.3. Measured layout: v2 **64 bytes**,
  v3 **128**, v4 **132**, with `RESUME_V2_BYTES` = 64 and `RESUME_V3_BYTES` = 128
  landing exactly on their respective file sizes. So a pre-phase-5 card loads as
  "Songs, no view", and a card written this morning (v3) still restores its view
  and context and lands on Now Playing — its own behaviour, unchanged.
- **The trailing `_BYTES` constant is `sizeof`, and every appended block moves
  it.** v3 shipped with `RESUME_V3_BYTES` as `sizeof` plus a comment saying to
  convert it to an `offsetof` when v4 arrived — and v4 arrived hours later, which
  is exactly why the comment was there. `RESUME_V4_BYTES` now carries the same
  warning. Get this wrong and every existing file silently stops restoring.
- **`g_resume_has_view`.** A v1/v2 file leaves the appended fields zeroed, which
  reads as a perfectly valid "Songs" session — indistinguishable from what a real
  Songs session writes. The flag is what separates them, and it is the reason a
  card that has never seen phase 5 does no library work at boot at all.
- **`mp3_resume_fill_view()`** is forward-declared beside `mp3_save_resume()` and
  defined ~2000 lines down with the view layer. Same trick the shuffle block uses
  for `ctx_nav_id()`: the writer is far above the state it writes.
- **`mp3_library_load_cached()`** — the finding-D boot path. `lib_init()` +
  `lib_cache_load()` + `lib_resolve_from_cache()` + `lib_build_groups()`, and
  **no `lib_scan_step()` anywhere**, so it can never read a tag file.
- **`mp3_restore_view_ctx()`**, called at the `mp3_ctx_reset()` site — which is
  before the resume block, and that ordering is now load-bearing in a second way
  (see the shuffle point below). It restores the NAV and the CONTEXT only.
- **`mp3_view_show_now_playing()`** sets the view's position from the playing
  track, at the start site where `current_index` is finally known. The restore
  itself cannot do this job — it has to run before the resume block. This is the
  FALLBACK path (no saved place), and the function the planned hold-SELECT jump
  should call.
- **`mp3_restore_browse_pos()`** rebuilds the saved place, on every path. It
  degrades inward rather than bouncing to Now Playing — a vanished album pops you
  to the group LIST, because you were browsing and the browser still exists.
- **`g_resume_view_pos_ok` / `g_resume_land_on_list` are two separate flags** on
  purpose: what the list HOLDS and what is in FRONT of it are independent
  questions, and collapsing them into one is exactly how attempts (1) and (2) in
  the §4.3 history each went wrong.
- **`mp3_apply_now_playing_theme()` now runs for BOTH landing screens.** The list
  branch of the startup draw was unreachable before this (the app always started
  on Now Playing), so it set only the hint text; it needs the theme for solid
  bars and an opaque list background.
- **Queue contexts** are restored in the existing queue loop, indexed by the
  SURVIVING `g_queue_len` rather than the file's slot `k`. An entry dropped for
  pointing at a track that no longer exists has to take its context with it, or
  every later entry's context lands on the wrong track.

**Deviation from §4.1: `view_group_hash` carries two meanings.** §4.1 stored
"hash of the group NAME" for the group you are inside, and `view_sel_track` for
the selected row. That leaves the group LIST screen unrestorable — a group row
has no playlist index, so `view_sel_track` is `-1` there and you would always
come back to row 0 of Albums instead of the album you were sitting on. The field
now holds *the group this screen is about*: the group you are in when
`view_in_group`, the group row you were on when not. Both are display positions
into the same table, both resolve through `lib_group_pos_by_hash()`, and it cost
no extra field.

**The stale-cache rule is all-or-nothing, deliberately.** If even one track fails
to resolve from `music_db.bin`, the whole load is discarded
(`lib_mark_all_unresolved()`) and the restore falls back to Songs. Accepting a
partial load would be the worse bug: the unresolved files would be in no album,
**and** `lib_ready()` would be true, so the later `mp3_library_ensure()` returns
immediately and never scans them — a library quietly missing songs for the rest
of the session. The cost of the discard is that adding a single file to the card
costs you the boot restore once, until the next explicit Albums open rebuilds the
cache. The re-read on that open is ~30 ms on a path the user is already waiting
on.

**Restoring the context before `shuffle_load_state()` is what unlocks SHU3.**
Phase 3 bumped the shuffle file to carry `{nav, group_hash}` and noted that until
phase 5 the context at that point was always Songs, so an album's saved order was
always discarded. It isn't any more: a power-off inside a shuffled album now
comes back to the same permutation and the same place in it. The identity check
still does its job in the failure case — a context that degraded to Songs will
not accept the album's order.

**`g_ctx_pos` is restored, then refined.** `mp3_ctx_sync_pos(current_index)` at
music start still runs and still wins whenever the resumed track is in the
restored context (the normal case). The saved `ctx_pos` only survives when the
resumed track is NOT in the context — a queued one-off from elsewhere — which is
exactly the case the file exists for, since the cursor there has to stay where
the CONTEXT was rather than follow the track.

**Cost.** No new allocation: the boot load is the same 156 KB explicit-PSRAM
library phase 1 measured, taken earlier (and only when the last session was not
in Songs). It does not compete with the PCM double-buffer, which is
`malloc`/SRAM at `PCM_FORCE_PSRAM 0`. Stack: every new function inlined into
`play_mp3_stream`, whose frame went **76 → 84 B** (`mp3_save_shutdown` 72 B,
unchanged); the music ceiling is still `drflac_open_with_metadata_private`.

**Known and accepted, not worth code:**

- **A resumed track index that no longer exists, with a cache that still
  resolves.** Delete files from the card such that the saved `track_index` is out
  of range, and the resume block is skipped (`current_index` stays 0) while the
  view and context still restore — the remaining files all still resolve, so the
  cache is not stale. You come back playing track 0 with an album still queued
  behind it. Odd-looking, not wrong: it is the same "playing track is outside the
  context" state a queued one-off produces, and Now Playing falls back to the
  playlist counter for it.
- **Changing Sort while music is off** shifts what `view_sel_track` means, the
  same exposure `track_index` has always had. Inside a group it degrades to the
  `< Back` row rather than to a wrong song, because the restore searches the
  group's membership for that index instead of trusting a row number.

### Phase 5 audit (2026-08-26) — two defects, BOTH FIXED IN PHASE 6

Full read-through of the phase 5 code against §4.1/§4.3/§8. Everything else
checked clean (see the list at the end). Two real defects, both latent — neither
is reachable by the paths validated on 2026-08-24, which is how they survived.
**Both were fixed in phase 6 on 2026-08-26** — the fixes are described in the
phase 6 notes; this section is kept as the reasoning behind them, and as the
record of what audited clean. Neither fix has been run on hardware.

**A. The restored queue contexts can never resolve — phase 6 test 7 failed as
written. FIXED 2026-08-26.** `want_lib` in `mp3_restore_view_ctx()` is decided from the VIEW and
CONTEXT navs only:

```c
const bool want_lib = (g_resume.view_nav != MP3_NAV_SONGS) ||
                      (g_resume.ctx_nav  != MP3_NAV_SONGS);
```

but a queue entry carries its OWN nav, and `queue_nav[k]` can be `ALBUMS` while
both of those are `SONGS` — queue a track from an album, walk back to All Songs,
power off. Then `mp3_library_load_cached()` never runs; `mp3_library_ensure()`
has exactly one caller (`mp3_apply_nav_change()`), so `lib_ready()` stays false
unless the user opens Albums by hand; and when the entry pops,
`mp3_ctx_adopt_queued()`'s `if (nav == MP3_NAV_SONGS || !lib_ready())` degrades
the context to Songs. That is the only reason `queue_nav`/`queue_hash` are in
the file format at all. The common case works only incidentally: you usually
queue from an album *while standing in it*, so `view_nav` covers you.

One line, and the data is already loaded at that point:

```c
bool want_lib = (g_resume.view_nav != MP3_NAV_SONGS) ||
                (g_resume.ctx_nav  != MP3_NAV_SONGS);
for (uint8_t k = 0; !want_lib && k < g_resume.queue_len && k < MP3_QUEUE_MAX; k++)
    want_lib = (g_resume.queue_nav[k] != MP3_NAV_SONGS);
```

**B. The `sizeof` → `offsetof` warning on the trailing `RESUME_V*_BYTES` is
necessary but NOT sufficient. FIXED 2026-08-26.** The struct has **3 bytes of trailing padding**
the warning does not account for. Measured on the host (same alignment rules as
`arm-none-eabi`): V1 24, V2 64, V3 128, `sizeof` **132**, last data byte **129**.
`f_write` writes `sizeof`, so a v4 file on the card is 132 bytes while its real
data ends at 129. **If v5 appends anything ≤ 3 bytes — another `uint8_t` flag is
the obvious next move, and that is exactly what v4 was — `sizeof` stays 132.**
Converting `RESUME_V4_BYTES` to `offsetof(…, <v5 field>)` = 129 is correct, but
the new `RESUME_V5_BYTES = sizeof` = 132 then matches every existing v4 file, so
`g_resume_has_v5` reads true on a file that never carried the field. The version
gate silently stops discriminating.

Survivable today only by luck: `g_resume` is a zero-initialised static, so the
padding on disk is zeros and the phantom field reads 0. That makes the failure
invisible, not absent. Fix by `static_assert`ing the trailing constant against
the last field's `offsetof` + `sizeof`, or by writing/comparing an explicit byte
count instead of `sizeof`.

**Checked and found clean** (so phase 6 need not re-derive any of it): the
V1/V2/V3 byte constants land exactly on 24/64/128 as claimed;
`mp3_library_load_cached()` contains no `lib_scan_step()` and its all-or-nothing
discard is correct; the `mp3_ctx_reset()` → `mp3_restore_view_ctx()` → resume
ordering, with playlist build and sort both ahead of it; all four writers of
`g_view.nav` sync `g_nav_pending`; the unguarded context restore is safe because
`lib_group_pos_by_hash()` guards on `lib_ready()` and `hash != 0` internally;
`mp3_restore_browse_pos()` degrades inward and searches group membership rather
than trusting a row number; `show_now_playing = !(land_on_list && pos_ok)` can
never land on an unrestored list; `MP3_MENU_MAX` 27 is the exact max (27
`MP3_PUT` sites, every `#if` body on, one runtime conditional); the queue
contexts are written by the surviving `g_queue_len`;
`mp3_apply_now_playing_theme()` runs before either landing draw;
`mp3_queue_clear()` leaving `g_queue_ctx` stale is harmless; and
`play_mp3_stream()` never returns while `start_filename` is always NULL, so the
re-entry and explicit-launch paths that would collide with the restore do not
exist.

### Phase 5 fix from the first hands-on run (2026-08-24)

**The `Navigation` menu row read `<Songs>` while standing in a restored Albums
view.** The row renders `g_nav_pending`, not `g_view.nav` — it is the STAGED
value the row cycles, applied by `mp3_apply_nav_change()` after the menu closes
(phase 2's deferred pattern). The restore set `g_view.nav` and left the staged
value at its `MP3_NAV_SONGS` initialiser, so the row lied, and cycling it once
would have appeared to do nothing (it would have staged Albums, which is where
you already were, and `mp3_apply_nav_change()` early-returns on
`want == g_view.nav`).

`g_nav_pending = g_view.nav` in `mp3_restore_view_ctx()`. **This is a bug class,
not a one-off:** every site that moves `g_view.nav` must sync the staged value —
the sort-toggle fallback, the failed-rescan fallback and `mp3_apply_nav_change()`
itself all already did, and the restore was the one new writer that didn't.

### How §4.3 was arrived at — three attempts, don't re-litigate

The conclusion reversed twice in one afternoon. The final answer is none of the
first two, and the reasoning that settles it is short:

1. **Restore the browsed position, always land on Now Playing.** Built and
   hardware-validated. Rejected: DOWN showed Radiohead while Drake played, on
   every power cycle where the user had browsed away.
2. **Never restore the position; derive the list from the playing track.**
   Coherent, and it fixed (1). Rejected: it threw away real state, and an iPod —
   the explicit target — remembers where you were.
3. **Restore the position always; restore the SCREEN too.** Shipped — then the
   screen half was parked behind `MP3_RESTORE_LAUNCH_SCREEN` (default 0) after
   use, because launching into a track list looks dull next to Now Playing. The
   position half is unconditional and is the part that matters.

**The diagnosis that unlocked it:** the fault in (1) was never "browse position
vs. now-playing". It was that the app **forced Now Playing to the front
regardless of what was on screen**, so a restored position could only ever appear
behind a screen it disagreed with. An iPod remembers your position *and* wakes
into the screen you left. Fix the second half and the objection to the first
disappears.

**The argument that killed (2):** in-session, the 7 s auto-swap already leaves
`g_view` alone, so DOWN after a swap returns you to your browse position.
Resetting on a power cycle would make the switch less consistent than the timer.

**What (2) left behind, and keep:** `mp3_view_show_now_playing()` is still the
fallback for "no saved place", and is the function the planned hold-SELECT jump
should call. `lib_group_pos_of_track()` was already in `music_lib.h` for exactly
this, comment and all.

**What phase 6 still has to exercise here:**

1. ~~Power off inside `Albums > X` on a track → DOWN lands on that track inside
   that album.~~ ~~Browse to a DIFFERENT album, let it auto-swap, power off →
   Now Playing, and DOWN returns you to that other album.~~ **Both validated
   2026-08-24.** The second was the case that reversed twice, and it now matches
   what DOWN does in-session right after the auto-swap. The list-landing path is
   only reachable with `MP3_RESTORE_LAUNCH_SCREEN` 1 and is unexercised.
2. Power off on the Songs list (not Now Playing) → come up on the Songs list at
   that row. This is the path that has no library involvement at all.
3. Power off in Albums with a track playing whose album has since been renamed →
   the nav preference restores and the landing degrades per
   `mp3_restore_browse_pos()` (group list, row 0).
4. Power off with shuffle ON inside an album → the same order and place come back
   (the SHU3 path that has never once succeeded before this phase).
5. Add one file to the card, power on → restore silently degrades to Songs, and
   opening Albums then scans exactly that one file.
6. Delete the album you were in, power on → group list, row 0, no crash.
7. Queue a song from an album, power off, power on, let it pop with shuffle OFF →
   the context moves into that album (this is the `g_queue_ctx` persistence, and
   it is the piece with no prior on-device coverage at all). **Was BROKEN when you
   walk back to All Songs before powering off — finding A of the phase 5 audit
   below, fixed 2026-08-26. Run it that way round; queueing while still standing
   in the album passes even with the bug present.**

### Phase 4.5 notes (2026-08-24)

Both halves landed. `LIB_DB_VERSION` 1 → 2 covers both, so every existing card
takes one full rescan on the first boot after this — expected, and the progress
screen explains itself.

**§4.5.1, the mod-stamp key.** As designed, no surprises:

- `g_track_mod` in `mp3.h`, `psram_malloc()` per finding A (`g_track_crt`'s
  plain `malloc` is SRAM-first, and a second 16 KB there would take more than
  half of ALAC's ~28 KB of headroom). NULL is survivable: every read is guarded
  and `lib_resolve_from_cache()` falls back to `r->mod`, i.e. today's
  creation-only behaviour.
- Filled at both capture sites (`mp3_scan_dir` and `mp3_prefetch_consider`),
  permuted alongside `g_playlist`/`g_track_crt` in `mp3_sort_playlist()`, freed
  with `psram_free` in `mp3_prefetch_discard()`.
- `mod` on `lib_rec_t` (sizeof 20 → 24), written by `lib_cache_save()`, compared
  next to `crt` in `lib_resolve_from_cache()`.

**§4.5.2, the pressure rebuild — with one addition the plan needed.** The plan
said "past 3/4 of the cap, take the `lib_mark_all_unresolved()` path". Taken
literally that is a trap: a card with ~800 *genuinely live* albums sits
permanently over the mark with nothing dead to reclaim, so every music launch
would trigger a full rebuild, the rebuild would reclaim nothing, and the next
launch would do it again — a permanent 60-second startup cost, caused by the
guard meant to protect the user.

The fix is a **compaction watermark**: `gc_pool` / `gc_artists` / `gc_albums` in
the DB header, recording table and pool usage as of the last build that started
from nothing. `lib_needs_compaction()` needs *both* conditions per axis:

1. usage is past the high-water mark (`LIB_GC_POOL_HI` 48 KB, `LIB_GC_GROUP_HI`
   768) — there is a cliff worth avoiding, and
2. usage has grown by `LIB_GC_*_DELTA` (8 KB of names / 128 groups) **since the
   last full build** — so a rebuild has something plausible to reclaim.

(2) is what makes it safe. Right after a rebuild the delta is 0, so the trigger
is armed but silent. The worst case on an all-live library is one full scan per
8 KB of new naming, which at that point is the correct response anyway.

Watermark bookkeeping: `s_lib_full_build` is set by `lib_mark_all_unresolved()`
and by both `lib_cache_load()` failure paths (no file / unreadable — nothing
carried over means this IS a full build), cleared on a successful cache load.
`lib_cache_save()` refreshes the stored watermark only when that flag is set,
and clears it only once the write actually landed — a failed save leaves the
card holding the old watermark, so the next save must still write the new one.
Values read back from the header are clamped to the live counts, so a truncated
or hand-edited file can't park the watermark above usage and disarm the check
permanently.

**The wording split.** `force` drove both "always show the progress screen" and
the "Rescanning Library" text. Those separated: `show_progress` is now
`force || reclaim || total >= MP3_LIB_PROGRESS_MIN`, and the text comes from a
three-value `mp3_lib_prog_kind_t` — `FIRST` ("Building Music Library" /
"Reading tags. This happens once."), `RESCAN` ("Rescanning Library" /
"Re-reading every tag on the card."), `RECLAIM` ("Tidying Music Library" /
"Clearing out albums that are no longer on the card."). A garbage-collection
rebuild gets the overlay for the same reason a rescan does — a minute of frozen
player needs an explanation — without claiming the user pressed anything.

**Not done here:** the selftest path (`lib_selftest()`) still calls
`lib_cache_load()` / `lib_resolve_from_cache()` raw, with no compaction check.
That is deliberate — it is a bench tool that exists to exercise the raw path.

**Hardware results (2026-08-24).**

**§4.5.1 is validated.** An album tag edited in place was picked up on the next
launch with no trip to `Rescan Library` — the case that was previously a
permanent cache hit. Deleting an album's files afterwards also behaved.

The user-visible shape of a one-file update, confirmed and **kept as-is on the
user's call**: no progress overlay, just a brief pause in the music. Both halves
are deliberate and neither should be "fixed":

- No overlay because one file is under `MP3_LIB_PROGRESS_MIN` (16). The
  threshold exists so the automatic path doesn't flash a screen nobody asked
  for, and a whole screen for a sub-second read is worse than the pause.
- The pause is the `paused = true` + explicit `i2s_dma_write_silence()` in
  `mp3_library_build()`. The scan blocks without reaching the audio pump, so
  nothing re-arms the DMA; without that silence buffer the DAC would hold the
  last sample as DC for the length of the scan.

**§4.5.2 has never actually fired, and the deleted-album test did NOT exercise
it.** An album vanishing from the list after its files are deleted is
`lib_build_groups()` hiding count-0 groups — phase 1 behaviour. The group's table
slot and pooled name are still there, just invisible; nothing was reclaimed.
That is the correct outcome: `lib_needs_compaction()` needs usage past 48 KB of
names / 768 groups AND growth since the last full build, and burning a full
rescan to reclaim one album's ~30 bytes would be the bug, not the fix. So 4.5.2
is validated only in the sense that it correctly stayed dormant.

Still unexercised, for whoever picks this up:

1. The `RECLAIM` progress screen ("Tidying Music Library") has never been seen.
   The UART tells are `[LIB] pool pressure:` / `[LIB] group pressure:` followed
   by `[LIB] compacting: full rebuild to reclaim dead groups`. Temporarily
   lowering `LIB_GC_POOL_HI` / `LIB_GC_POOL_DELTA` is the only practical way to
   reach it on a normal card.
2. The watermark's whole purpose — NOT re-firing on a large-but-clean library —
   needs the same artificial threshold to test: trigger a compaction, let it
   finish and save, then relaunch and confirm it does *not* trigger again.

Known and harmless: deleting files leaves `pending == 0`, so no scan and
therefore no `lib_cache_save()` runs, and `music_db.bin` keeps the deleted
tracks' records until some later scan rewrites it. Orphan records can never match
an absent path, and the next save drops them.

---

### Phase 4 notes (2026-08-22)

`Rescan Library`: force a full re-read of every track's tags. Everything else
(the progress overlay, the batched scan driver, the watchdog/power-switch
ownership) already landed in phase 2, so this phase is the forced-rebuild path
through it plus one row.

What landed:

- **`lib_mark_all_unresolved()`** (`music_lib.h`, the counterpart to
  `lib_resolve_from_cache()`). It throws away the interned group tables, the
  name pool and the maps — **not just the per-track entries**. Clearing only the
  entries would leave a renamed or deleted album behind as a group nothing points
  at, and that is precisely the case the row exists for. The cache FILE is
  deliberately untouched: `lib_cache_save()` overwrites it only once the new scan
  finishes, so a rescan cut short by a power-off leaves the last GOOD
  `music_db.bin` rather than nothing.
- **`mp3_library_build(force, …)`** — `mp3_library_ensure()` is now a one-line
  wrapper over it with `force = false`, so the lazy path is unchanged. With
  `force = true` it skips `lib_cache_load()` / `lib_resolve_from_cache()`
  entirely and scans every file. It also **clears `g_lib_unavailable`**: an
  explicit rescan is the retry path, so a library that failed to build once (a
  transient card error, a full PSRAM pool) can't stay dead for the session while
  the user stands there pressing the row.
- **The progress screen always shows on a forced rescan**, ignoring
  `MP3_LIB_PROGRESS_MIN`. That threshold exists to stop the AUTOMATIC path
  flashing an overlay nobody asked for; here the overlay is the only
  acknowledgement the row gets, and an explicit action with no visible effect
  reads as broken. Its wording swaps too — "this happens once" is a lie on the
  second press.
- **`mp3_apply_rescan()`** — staged via `g_rescan_dirty` and run from the
  player loop after `open_mp3_menu()` returns, at BOTH menu call sites, and
  **before** the `g_nav_dirty` block so that rescanning and switching screen in
  one menu visit lands on the freshly built groups. All of finding I lives here:
  - The browsed group is captured **by name hash before** the rebuild and
    re-resolved after — a rebuild renumbers display positions. Gone → pop out to
    the group list.
  - The group LIST screen gets the same treatment: its *selection* is a group
    too, so the cursor follows the album by name instead of sliding onto whatever
    sorted into that row.
  - Build failed → `Songs` on the playing track, `g_nav_pending` reset.
  - `mp3_ctx_revalidate(current_index)` for the playback context.
- **Shuffle:** `g_shuffle_needs_rebuild = true` only when shuffle is ON *and* the
  context is a group. `g_shuffle_order` was filled from that group's membership,
  which the rescan can change; Songs is untouched because a rescan reads tags and
  never reorders `g_playlist`.
- **The shuffle MRU is deliberately NOT cleared.** `mp3_shuf_mru_restore()`
  already rejects a slot whose `count != ctx_count()`, so a group that changed
  size self-invalidates; one that changed membership but kept its size restores a
  same-seed permutation of a near-identical pool, which is harmless. The Songs
  slot is a permutation of playlist indices, which a rescan doesn't touch — this
  is the opposite of the sort toggle (finding E), where the Songs slot is exactly
  the one that must go.
- **Row placement: under `Reset Audio`, not beside `Navigation`** (user's call).
  New and replaced files are already picked up incrementally, so a forced rescan
  is only ever needed for tags edited *in place* — rare enough to park with the
  other maintenance action rather than high in the list. `MP3_MENU_MAX` 25 → 26,
  which is again the exact FULL count with `ENABLE_ESP 1`.
- Wired to **A only** (`inc`/`dec` NULL). It can block for a minute on a big
  card; a stray L/R must not start it. The value column shows `...` once staged,
  three characters wide because the SELECTED row marquees past 130px (phase 2
  fix 5).

**Known limitation, by design:** the rescan re-reads the tags of the tracks
already in `g_playlist`. It does **not** re-enumerate the card, so files copied
on since music launched are not picked up until music is relaunched. Fixing that
means re-running the playlist scan, which would invalidate `current_index`,
`g_now_playing_index`, the queue and the shuffle order mid-playback — a much
larger change than this row.

**Hardware-validated 2026-08-22** — reported working on the first run, no
follow-up fixes.

**Why the row exists at all**, since the incremental path already covers most of
it (asked and answered 2026-08-22). Add / delete / replace a file on a computer
and power-cycle: the cache is keyed on path hash + FAT **creation** date, so a
new file has no record and a replaced one has a new date — both are misses and
are re-read automatically. The row buys nothing there. It covers two things
nothing else does:

1. **Tags edited in place.** Creation date doesn't change when a tag is
   rewritten, so if the tagger fits the new tag in the existing padding rather
   than rewriting the file, that file is a cache HIT forever and the wrong
   grouping sticks permanently. (Taggers that write temp-file-then-rename do get
   a fresh creation date and are already caught.) This is the case the user will
   actually hit.
2. **Dead groups are never reclaimed.** `lib_build_groups()` hides count-0 groups
   from the display, so a deleted album *looks* gone — but its slot in
   `g_lib_tab` and its name in the 64 KB pool stay, get written back into
   `music_db.bin` and get reloaded next boot. Group ids are deliberately stable
   because the cache references them, so nothing incremental can compact them.
   Past 1024 groups per kind or 64 KB of names, `lib_intern()` returns
   `LIB_INVALID` and new albums silently fall into "Unknown". A forced rebuild is
   currently the only exit.

Both cases are fixable automatically, and that work is now **phase 4.5** (§4.5).
The row stays either way — it is the manual escape hatch for when the automatic
heuristics are wrong on a card we can't see.

---

## 1. The library database

### 1.1 Why a database at all

Albums and Artists need per-track metadata that only exists inside the files.
Reading tags means opening every track on the card — 20–60 s for a full library.
That cost is paid **once, ever**, and cached on the card.

### 1.2 In-memory shape (PSRAM, ~180 KB)

```c
typedef struct {                  // 8 B x 4096 = 32 KB, parallel to g_playlist
    uint16_t artist_id;           // index into g_lib_artists
    uint16_t album_id;            // index into g_lib_albums
    uint16_t track_no;            // (disc << 8) | track, 0 = untagged
    uint16_t _pad;
} lib_entry_t;

typedef struct {                  // 8 B x 1024 x 2 tables = 16 KB
    uint32_t name_off;            // offset into the shared string pool
    uint16_t count;               // tracks in this group
    uint16_t first;               // start index into the group's row array
} lib_group_t;
```

`path_hash` and `crt` live only in the **file** and in a temporary match map
that is freed once resolution finishes (audit finding B), so the live cost is
8 B/track rather than 20.

Plus a 64 KB shared string pool (deduped on insert) and two `uint16_t` row
arrays (`g_lib_artist_rows`, `g_lib_album_rows`, 4096 entries each = 16 KB) that
hold every playlist index grouped and pre-sorted, so a group's track list is a
zero-copy slice `rows[first .. first+count)`.

All allocated with **`psram_malloc()`**, never plain `malloc` — see audit
finding A in §8. Freed on music exit. Not on the stack — 8 KB core stacks.

### 1.3 Cache file: `music_db.bin`

Header (magic `MDB1` + version + counts + pool size), then the `lib_entry_t`
array, the two group tables, and the string pool. Row arrays are **not** stored;
they're re-derived by an in-RAM sort at load (microseconds, zero SD reads).

Entries are keyed by **path hash**, never by playlist index. That's the crux:
playlist indices shift whenever the Sort pref flips or a file is added, so an
index-keyed cache would force a full rescan on every `Sort: Name ⇄ Newest`
toggle. Path-keyed, the cache survives re-sorts untouched.

### 1.4 Load / refresh algorithm

```
load music_db.bin  ->  build an open-addressed hash map of path_hash -> entry
for each playlist index i:
    h = hash(g_playlist[i])
    e = map[h]
    if e found AND e.crt == g_track_crt[i]:  resolve i from cache   (0 SD reads)
    else:                                    mark i as "needs scan"
if any needs scan: run the scanner over just those, then rewrite music_db.bin
prune entries whose path_hash no longer appears in the playlist
```

This is the "count + signature" behaviour you asked for, but exact rather than
heuristic: **add, delete, rename, and swap-same-count are all detected**, and a
one-file change costs one file read, not a full rebuild. A card that hasn't
changed does zero SD reads.

64-bit hashes make a collision across 4096 tracks statistically negligible
(32-bit would have been ~0.2 %, and the failure mode would be one song showing
another's artist — not worth it for 8 KB).

`Rescan Library` in the music menu forces a full rebuild from scratch (also the
way to reclaim string-pool garbage left by many incremental prunes).

### 1.5 Per-format tag reading

One entry point, `lib_scan_file(path, artist, album, &track_no)`, dispatching on
extension. **No decoder is opened** — each parser walks the file header only:

| Format | Source | Notes |
|---|---|---|
| MP3 | ID3v2 text frames via the existing `parse_id3v2()`, ID3v1 (last 128 B) fallback | needs `TRCK` added to `mp3_tags_t` + `parse_id3v2` — additive, harmless |
| FLAC | manual metadata-block walk to `VORBIS_COMMENT`, existing `flac_vorbis_copy_tag()` | must skip `PICTURE`/`PADDING` by length or album art gets read |
| M4A | new minimal `moov/udta/meta/ilst` atom walk for `©ART`, `©alb`, `trkn` | deliberately **not** `m4a_open()` — that allocates packet buffers, stsc tables and an anchor index we don't need |
| WAV | filename parse only | WAVs effectively never carry tags (matches playback) |

Bounded scratch (≤16 KB) malloc'd and freed per file.

### 1.6 Filename parsing ("Drake - …")

No regex library on the target, so an explicit small parser, applied **only when
the tag is missing** — tags always win, parsing supplements:

1. take the basename, drop the extension
2. strip a leading track number: `01 - `, `03. `, `7) `, `12_`
3. split on the **first** ` - ` (also en dash ` – ` / em dash ` — `, and `_-_`)
4. left = artist, right = title; trim, collapse runs of spaces
5. reject if the left side is empty or absurdly long → fall through

`Drake - God's Plan (Official Audio).mp3` → artist `Drake`. Anything that
doesn't parse becomes `Unknown Artist` / `Unknown Album`, which are real
selectable groups pinned to the **bottom** of the list.

Group dedupe is case-insensitive and whitespace-trimmed (`drake` == `Drake  `),
keeping the first-seen spelling for display.

### 1.7 Sort rules

| List | Order |
|---|---|
| Albums / Artists list | name A→Z, `Unknown …` pinned last |
| Inside an album | track number, then filename (untagged tracks sort after numbered ones) |
| Inside an artist | album name, then track number, then filename |
| All Songs | **unchanged** — the existing `Sort: Name / Newest` pref |

The `Newest` pref deliberately does not touch group views, per your call.
Artist-grouped-by-album is one line to change if you'd rather have flat A→Z.

---

## 2. Navigation / view layer

### 2.1 View state

```c
typedef enum { MP3_NAV_SONGS = 0, MP3_NAV_ALBUMS, MP3_NAV_ARTISTS,
               MP3_NAV_COUNT } mp3_nav_t;   // MP3_NAV_PLAYLISTS slots in later

typedef struct {
    uint8_t  nav;        // which screen
    bool     in_group;   // false = album/artist LIST, true = that group's tracks
    uint16_t group;      // group id, valid when in_group
    int      sel;        // selected row on the current screen
} mp3_view_t;
```

Every screen is "a list of rows". Three row providers behind one interface:

```c
static int         mp3_rows_count(void);        // rows on the current screen
static const char *mp3_row_text(int row);       // what the row says
static int         mp3_row_track(int row);      // playlist index, or -1 for Back/group rows
```

- **Songs**: identity over `g_playlist` — byte-for-byte today's behaviour.
- **Albums / Artists list**: rows are group ids, text is the group name.
- **Group tracks**: row 0 is the `< Back` row, rows 1..n are the group's slice.

### 2.2 `draw_track_list` refactor

The existing function has a lot of hard-won behaviour in it (wrap separator, row
recycling, marquee re-seed, marker overlay). It is **not** rewritten. It's split:

```c
void draw_row_list(lv_obj_t *list, uint16_t num_rows, uint16_t selected,
                   const char *(*text_cb)(int row), int (*track_cb)(int row));
```

which is the current body with exactly two expressions changed —
`basename_from_path(filenames[slot[k]])` becomes `text_cb(slot[k])`, and the
marker pass asks `track_cb(slot[k])` for the playlist index before testing
`g_now_playing_index` / `mp3_queue_pos()`. `draw_track_list()` stays as a thin
wrapper that installs a basename provider, so every existing call site is
untouched.

One addition to the recycle cache: a `s_tl_view_stamp` bumped on any view
change, so a view switch that happens to have the same row count and selection
can't reuse stale rows.

### 2.3 Controls

| Input | Songs | Album/Artist list | Inside a group |
|---|---|---|---|
| UP / DOWN | move selection (unchanged, incl. hold-to-page) | same | same, `< Back` is row 0 |
| A tap | play selected | enter the group | on `< Back`: pop to the group list. On a track: play it |
| A hold | queue / clear queue | **disabled** (nothing to queue) | disabled on `< Back`, normal on tracks |
| B | play/pause (unchanged everywhere) | | |
| LEFT / RIGHT | seek / prev-next track (unchanged) | | |
| START | shuffle (unchanged) | | |

Top bar and bottom hint bar are identical on every screen, as you asked.

### 2.4 Switching screens

A new **`Navigation`** row in the START+SELECT music menu, `IG_ITEM_VALUE`,
LEFT/RIGHT cycles `Songs → Albums → Artists`, placed **directly above Shuffle**.
Also a `Rescan Library` action row (shows the track count as its value).

Both follow the established deferred pattern: the menu action only sets a dirty
flag, and the mp3 loop acts on it *after* `open_mp3_menu()` returns, because
`mp3_list_obj` is shared between the track list and Now Playing and must not be
redrawn under the overlay. On a navigation change the loop drops
`show_now_playing = false` so you land on the screen you just picked, and lets
the existing now-playing transition block do the actual draw.

---

## 3. Playback context — the hard part

### 3.1 The model

A context is just **(nav, group)** — never a copied list, so it survives a
rescan by re-resolving the group. Derived accessors:

```c
static int ctx_count(void);              // tracks in the context
static int ctx_track_at(int pos);        // context position -> playlist index
static int ctx_pos_of(int track_index);  // playlist index -> context position, -1 if outside
```

`MP3_NAV_SONGS` with no group is the identity context, so **Songs behaves
exactly as it does today** — that's the regression floor for this whole feature.

Two "true position" cursors, mirroring how `g_true_shuffle_pos` already works:

- `g_true_shuffle_pos` — position in the shuffle order (shuffle ON)
- `g_ctx_pos` — linear position in the context (shuffle OFF) — **new**

`current_index` stays what it is: the playlist index of the track actually
playing, which may sit *outside* the context when a queued track is in flight.

### 3.2 Shuffle over a context

`build_shuffle_order_from_seed()` currently fills `g_shuffle_order` with
`0..g_track_count-1` and shuffles. It changes to fill from the **context's**
playlist indices and use `ctx_count()` everywhere `g_track_count` appears in the
shuffle functions. The array still holds playlist indices, so every downstream
consumer (`current_index = g_shuffle_order[pos]`) is unchanged.

The `for (i < g_track_count) if (g_shuffle_order[i] == x)` lookups become
`ctx_count()`-bounded and must explicitly tolerate "not found" (a queued
out-of-context track), leaving the cursor alone instead of falling through.

### 3.3 The behaviour you specified, as a truth table

The governing rule: **an A-tap only rebuilds the shuffle order if it changes the
context** — and after 2026-08-24 (see the ⚠️ below the table) switching into an
album or artist *always* counts, because by default a group keeps no remembered
order to come back to. So there are two outcomes: **arrive in a group → the order
is anchored on the track you tapped** (a fresh shuffle, or that group's
remembered order if `MP3_SHUF_MRU_GROUPS` is on — either way you start where you
pointed); **anywhere else — All Songs, or the context you are already playing
from — the tap is the one-off it always was**, leaving your order and your place
in it alone.

| Action | Shuffle | Context | Order rebuilt? | Up-next afterwards |
|---|---|---|---|---|
| A-tap a track in **Songs**, already playing from Songs | on | unchanged | **no** | that track, then back to `g_true_shuffle_pos` — your existing all-songs shuffle continues |
| A-tap a track in **an album**, already playing from that album | on | unchanged | **no** | that track, then back to `g_true_shuffle_pos` in that album's order |
| A-tap a track in **an album** while playing from Songs | on | → that album | **yes**, over the album, anchored on it | shuffle over that album |
| A-tap a track in **an album** you have shuffled BEFORE | on | → that album | **yes** — reshuffled, anchored on it ⚠️ *changed, see §3.4* | a NEW shuffle of that album, from the tapped track (with `MP3_SHUF_MRU_GROUPS`: its remembered order, from the tapped track) |
| A-tap a track in **Songs** while playing from an album | on | → Songs | see §3.4 | the restored all-songs order, continuing where it left off |
| A-tap a track anywhere | off | → that view's context | n/a | that view's order from that track |
| **Hold-A queue** a track from anywhere | on | **unchanged** | **no** | the queued track, then back to `g_true_shuffle_pos` in the old context |
| **Hold-A queue** a track from anywhere | off | **→ where it was queued FROM** ⚠️ superseded, see below | n/a | the queued track, then the next track *in that* context |

Mechanically, an order that was BUILT or POSITIONED on the tap sets `anchored`,
which skips everything below it; otherwise the tap is the original one-off — set
`g_manual_track_override`, move `g_shuffle_pos` for display only, leave
`g_true_shuffle_pos` alone. The switch is `mp3_shuf_mru_restore()`, which by
default answers `true` only for Songs. A tapped track that isn't in the restored
order at all falls back to the one-off, since there is no honest position to move
to.

⚠️ **Corrected twice on 2026-08-24, by the user, after hearing it run** — first
in the wrong direction, which is worth recording because the wrong version is the
obvious one.

The complaint was that switching to a different album, tapping a track and
pressing NEXT replayed that same track. The cause: a one-off **never consumes the
tapped track from the order**, so it comes back round within at most N−1 tracks —
and replays *immediately* whenever it happens to sit at `true_pos + 1`. That is
roughly 1-in-6 in a 7-track album and 1-in-500 in All Songs, which is exactly why
album shuffle felt broken while All Songs felt fine.

The first fix made *every* tap that did not rebuild move the position. **That was
too wide**, and the user's reason is the sharp one: jumping your place inside a
500-long order replays **everything between where you were and where you tapped**,
whereas the one-off costs exactly **one** repeat. One repeat beats hundreds, so
wherever a run of yours is actually in progress the one-off is protecting
something real — "play this quick thing without wrecking my shuffle".

The second fix moved the position only on **arrival** in a group, which is where
the bug lived: All Songs and the album you were already in kept the one-off. That
is still the behaviour — but the user then asked the right follow-up question:
*if we are landing on the tapped track anyway, what is the restored order still
doing there?* Nothing good, by default. It replays an album's running order you
have already heard, and its `true_pos` — the half worth restoring — is overwritten
by the tap on arrival. So the group MRU went behind `MP3_SHUF_MRU_GROUPS`, off
(§3.4), and arrival simply reshuffles — which folds the "move" case into the
rebuild it always should have been. With the flag on, "move" is exactly what
still happens: same anchor, different order underneath it.

That leaves the rule keyed on **whether you just arrived in a group**:

- **All Songs, or the context you are already playing from** — there is a run in
  progress, and the price of protecting it is a single repeated track. One-off,
  exactly as before.
- **A group you just switched INTO** — nothing of yours is in progress there.
  Fresh shuffle, anchored on the tap (or its remembered order, still anchored on
  the tap, with `MP3_SHUF_MRU_GROUPS` on).

Returning to **Songs** still restores its remembered order *and* place, which is
the entire point of the MRU and the one thing §3.4 does unconditionally.

The hold-A queue is deliberately **not** changed by any of this: it is still the
detour that leaves your order and your place intact, everywhere. So the two
gestures split cleanly — **tap = go here, queue = detour** — and "play this
without losing my place" keeps a gesture even on arrival in an album, where the
tap no longer offers it.

The shuffle-off queue row is the one that doesn't work today: a queued track
sets `current_index` and linear-next runs `current_index + 1`, which walks off
into whatever follows in the playlist. `g_ctx_pos` is what fixes it.

⚠️ **Corrected in phase 3, by the user, after seeing it run.** The row above
originally read "context unchanged", making shuffle-off symmetric with shuffle-on
so that "grab one quick Drake song, land back where I was" worked the same both
ways. On device that was wrong, and the reason is worth keeping: with shuffle
OFF, queueing a song from an album is how you say *"carry on in this album when
this song is done"* without cutting the current song short. Teleporting back to
Songs afterwards defeats the only reason to queue it from there.

So the rule is now **asymmetric on purpose**:

- **Shuffle ON** — a queue entry is a *detour*. Context unchanged, the entry is
  the existing `g_manual_track_override` one-off, and your order and your place
  in it survive. This is the flow the MRU also serves.
- **Shuffle OFF** — a queue entry is a *move*. Playing it adopts the context it
  was queued from and lands the cursor ON that track, so NEXT is the following
  track in that album.

Queueing from the Songs list is unaffected either way: that context is Songs, so
adopting it is a no-op and you continue after the queued track exactly as the
app did before any of this.

**What adopts the context, and what doesn't.** The line is *explicit statements
about what you want to play* versus *browsing*:

| Action | Adopts the view? |
|---|---|
| A-tap a track | **yes** — and only a change rebuilds the order (§3.3) |
| **Shuffle toggle** (START, or the menu row) | **yes** — see below |
| Hold-A queue, shuffle **off** | **yes**, deferred to when that entry plays |
| Hold-A queue, shuffle **on** | no — a detour, by design |
| Changing `Navigation`, entering/leaving a group, scrolling | no |
| A track ending | no |

**The Shuffle toggle was added to that list after the second hands-on run.**
Without it the context is *sticky in a way you cannot escape*: shuffle an album,
walk back to All Songs, re-roll, and you get another roll of that album — and
the only thing that would have moved you is an A-tap, which cuts the playing
song short. Since pressing Shuffle is an explicit statement about which pool you
want, the screen you are on is the right evidence of intent, exactly as it is
for an A-tap.

Two details that fall out of it:

- **The album/artist LIST screen is not a pool** and is excluded. It shows names,
  not tracks, so shuffling there leaves the context alone rather than quietly
  meaning "Songs". `mp3_view_ctx()` returns false for it.
- **The adopt happens before `g_shuffle_enabled` flips.** `mp3_shuf_mru_save()`
  is guarded on that flag, so adopting after the flip would silently fail to
  bank the order you are leaving whenever you toggle shuffle OFF.

Only the context moves at press time; the order is still rebuilt at the next
track change, which the outer loop does *before* it advances — so the new order
is built over the new context and NEXT is drawn from it.

### 3.4 Coming back to a context you already shuffled

The rule in §3.3 has one consequence worth heading off. Shuffle all songs → go
into an album and tap a track (context switches, album shuffled) → later
navigate back to Songs and tap a track. That's a context change, so by the rule
it reshuffles all songs from a new seed — and you lose the session's history
exactly the way you didn't want to.

Proposal: a **4-entry MRU of shuffle states**, `{nav, group_hash, seed,
true_pos}`, ~40 bytes in RAM. On leaving a context its state is saved; on
entering a context we look it up and, if found and the track count still
matches, restore that seed and position instead of building a new order. The
order is derived from the seed, so this is free — no arrays copied.

The key is the full context identity `{nav, group_hash}`, so every artist and
every album is its own slot. Shuffle Drake, switch to another artist and tap a
track: different context, so that artist's order is built fresh. Go back to
Drake: his order and position come back.

Slot policy: **All Songs holds a reserved slot**, and the remaining three are an
MRU over groups. Browsing through more than three artists evicts the oldest
group, which then rebuilds fresh on return — but the all-songs shuffle, the one
you'd most miss, can never be aged out behind a run of album browsing.

Restoring composes cleanly with the override: tapping a track in a restored
context plays that track, then resumes at the remembered `true_pos`. So "go grab
one album, come back to my all-songs shuffle" continues where it left off rather
than reshuffling.

Session-only, in RAM. The **active** context's shuffle still persists across
power cycles in `mp3_shuffle.bin` as it does today; the other three MRU slots are
rebuilt fresh after a reboot. Persisting the whole MRU is ~40 bytes appended to
the resume file if you want it later — I'd leave it out of v1.

Fallback if this turns out to be over-thought: drop the MRU and accept the
reshuffle on return. Everything else in §3.3 stands either way.

#### ⚠️ Superseded 2026-08-24: the group slots are behind `MP3_SHUF_MRU_GROUPS`, default OFF

The fallback above is what ships, for groups. **Songs keeps its remembered order;
an album or artist you switch INTO is reshuffled**, anchored on the track you
tapped. The group half is not deleted, though — it is a compile-time flag in
`mp3.h`, because the trade-off below is genuinely unsettled and the option needs
to stay live:

```c
#define MP3_SHUF_MRU_GROUPS 0   // 0 = groups reshuffle on arrival (default)
                                // 1 = albums/artists remember their order too
```

| | `0` (default) | `1` |
|---|---|---|
| Slots | 1 — Songs only | 4 — Songs reserved + 3-deep group MRU |
| Arrive in a group | fresh shuffle, anchored on the tap | remembered order, **positioned on the tap** |
| Cost | can replay what you already heard in that group | can revisit a track you played earlier in that group |
| Arrive in Songs | remembered order + place, tap is a one-off | identical |

Both settings compile and both were built. `MP3_SHUF_MRU_SLOTS` follows the flag,
`mp3_shuf_mru_save()` returns early for a group when it's `0`, and
`mp3_shuf_mru_restore()` is `false` for one by construction — so with the flag
off the group path costs nothing at runtime, not even the 60 bytes of slots.

**What the flag does NOT bring back is the bug.** At `1` the tap still takes the
position on arrival; restoring the remembered *place* and letting the tap ride as
a one-off on top is the combination that made NEXT replay the tapped track on
hardware, and it is gone in both settings.

Two reasons for defaulting it off, the first of which only became true when §3.3
changed the same day:

1. **The tap took over the position, so the remembered place no longer survives
   for a group.** Restoring bought exactly one thing after that — the same
   permutation — while the `true_pos` half, the part that made restoring worth
   doing, was overwritten by the tap on arrival. All cost, no benefit.
2. **It sounded wrong.** Finish shuffling an album, go play another, come back to
   the first, and a remembered seed hands you the identical running order you
   already heard that morning. Switching albums should sound like a new shuffle,
   because that is what it is.

Songs is different on both counts and keeps its slot: there the tap is still a
one-off, so the remembered `true_pos` rides through untouched — which is the
whole point of the MRU, and the case §3.4 was written for ("go grab one album,
come back to my all-songs shuffle"). The reserved-slot policy is now the *only*
policy, so nothing can age it out either.

The open question, and the reason the flag exists: a **long artist context**. 80
tracks under one artist gets reshuffled on return exactly like a 7-track album,
and there a fresh permutation can repeat a lot of what you heard — the same
argument that keeps Songs' slot. Not keyed on a track-count threshold, because
that would be a magic number picked without evidence; it is one flag, decided by
listening. The gesture that means "don't lose my place" (hold-A queue) is
unchanged in every context and at either setting.

### 3.5 Now Playing counter

`draw_now_playing()` shows `current_index + 1 / g_track_count`. Inside an album
that reads `37 / 1893`, which is not useful. Proposal: show the **context**
position (`3 / 12`) whenever the context isn't Songs. One-line revert if you
don't like it — flagging it because it's the only Now Playing change here.

---

## 4. Persistence and boot restore

### 4.1 `mp3_resume.bin` → v3

Appended after the v2 queue fields (same additive pattern, so v1/v2 files still
load and simply restore into Songs):

```c
uint8_t  view_nav;          // MP3_NAV_*
uint8_t  view_in_group;
uint32_t view_group_hash;   // hash of the group NAME
int      view_sel_track;    // playlist index of the selected row (-1 = Back/none)
uint8_t  ctx_nav;
uint32_t ctx_group_hash;
int      ctx_pos;           // linear position in the context
```

Group **name hashes**, not ids: ids are assigned in DB-build order and shift on
any rescan. On load, the hash is resolved against the group table; unresolvable
(the album was deleted) falls back cleanly to Songs.

**Built in phase 5, then partly superseded.** `view_group_hash` also carries the
selected group ROW when `view_in_group` is false. But
`view_in_group` / `view_group_hash` / `view_sel_track` are **write-only** as of
the §4.3 revision below: the boot view is derived from the playing track, not
from where you were browsing. They stay in the format and stay filled — see the
phase 5 notes.

### 4.2 `mp3_shuffle.bin` → `SHU3`

The file validates `hdr.count == g_track_count` today; that becomes
`ctx_count()` plus the context identity (nav + group hash), so an album's
shuffle order can never be applied to All Songs. Magic bump means old files are
discarded and rebuilt — the existing code already handles a magic mismatch by
returning false.

### 4.3 Restore behaviour

**Settled 2026-08-24.** A power cycle should be invisible. Music comes up with
**the same screen in front and the same place in the list behind it**, and those
are two independent restores:

- **The browsed place is restored ALWAYS** — the Songs row, the group list row,
  or the track inside a group. `mp3_restore_browse_pos()`.
- **Which screen is in FRONT of it is a separate question**, answered by resume
  v4's `screen_now_playing` — and **parked behind `MP3_RESTORE_LAUNCH_SCREEN`,
  default 0**, so the shipped build always launches on Now Playing. See below.

The list falls back to showing the playing track (`mp3_view_show_now_playing()`)
only when there is no saved place to reconstruct: a pre-v3 file, a cache too
stale to resolve the album, or a playlist that shrank past the saved row.

**Why the place is restored even when Now Playing was in front.** Within a
session the 7 s auto-swap to Now Playing *does not touch `g_view`* — browse to an
album, let it swap, press DOWN, and you are back where you were browsing. If a
power cycle threw that away, the power switch would behave differently from the
timer that had fired seconds earlier. That inconsistency is what reads as a bug;
the "screen disagrees with the audio" objection does not, because the same
disagreement already exists in-session and has never bothered anyone.

**Navigation stays a preference** — Songs/Albums/Artists is restored on every
path.

**`MP3_RESTORE_LAUNCH_SCREEN` is 0 on purpose (2026-08-24, after using it).**
Restoring the launch screen works, and was pulled back anyway: a track list is a
**dull first frame** next to the Now Playing screen and its art, and Now Playing
is what you want when you switch the thing on. The 7 s auto-swap means a restored
list would have turned into Now Playing seconds later regardless — so the feature
only ever bought a worse launch. The define gates the READ only; `screen_now_playing`
is still written either way, so flipping it to 1 needs no format change and no
rescan.

**This was a one-line change because the two restores were kept apart.** What the
list HOLDS and what is in FRONT of it are separate flags
(`g_resume_view_pos_ok` / `g_resume_land_on_list`), so forcing Now Playing did not
disturb the browsed position at all. Had they been collapsed into one flag — which
attempts (1) and (2) in the history below both effectively did — this would have
meant re-deriving the whole restore.

**The deliberate way back is the `Jump to Now Playing` menu row** (built
2026-08-24, directly under `Navigation`). Nothing resets the browse position any
more — it survives scrolling away, the 7 s auto-swap and a power cycle — so there
has to be one obvious action that says "take me back to my song". A visible row
was chosen over the originally planned hold-SELECT for discoverability, at the
same implementation cost.

- **Conditional**: emitted only when `mp3_jump_np_available()`, i.e. the
  selection is not already the playing track. It never appears saying nothing.
- **Follows the playback CONTEXT, not the screen you are browsing.** The rule:
  *go to whatever the Now Playing counter is counting.* If the screen says 1/7,
  that 7 is the context (§3.5), so the jump shows that album and its seven
  tracks — and it changes the nav to get there. Landing on the same song in All
  Songs while "1/7" is displayed answers a question nobody asked and hides what
  comes next. `mp3_view_jump_now_playing()`.
- **The test is deliberately the same one the counter uses**, which is what keeps
  them from ever disagreeing: a track with a position in its context gets context
  numbers and gets the group; a queued one-off from outside the context has
  neither, so the counter falls back to playlist numbers and so does the jump
  (All Songs, on the track). `!ctx_is_songs()` already implies `lib_ready()`, so
  the group path needs no extra guard.
- **The row appears whenever the jump would MOVE you** — not only when the
  selection differs. Sitting on the playing track in All Songs while it plays as
  3/12 of an album still offers the row, because the album is somewhere to go.
- **Shows the LIST**, not the Now Playing screen: the point is to see where it
  put you. The row's name refers to the track it jumps to.
- **Staged and applied after `open_mp3_menu()` returns**, like `Navigation` and
  `Rescan Library`, because it redraws `mp3_list_obj` — and applied *after*
  `g_nav_dirty`, so changing screen and jumping in one visit lands in the new
  nav's group.
- **It closes the menu** via `s_mp3_menu_close_req`, a new exit condition
  alongside B. An action that navigates has to get out of the way to show its
  result.
- **Rendered as `Now Playing` + `Jump`, two columns.** It shipped first as a
  single `"Jump to Now Playing"` label and looked wrong beside its neighbours:
  `draw_options_list()` renders each row as one `"%s  %s"` label, so the menu's
  two "columns" are nothing but hand-tuned trailing spaces and a row with no
  value getter is just a long run of text. Padded to 3 trailing spaces to match
  `"Clear Queue   "` — also 11 visible characters, one internal space, two
  capitals — so it lines up with that row's value. No `->` suffix: here that
  means "opens a sub-screen", and this closes the menu.

The playback context is still restored independently from `ctx_nav` /
`ctx_group_hash`, so what's up-next is always what was up-next, on every path.

**`mp3_view_select_track_in_songs()` now sets `g_nav_pending` itself.** The menu's
Navigation row renders the staged value, and this was the fourth site that moves
`g_view.nav`; three of its callers already set it right before calling. Making it
structural is what stops the next caller from re-introducing the `<Songs>`-while-
in-Albums bug.

**Known and accepted:** the conditional row makes `mp3_menu_count` vary between
opens, so the preserved menu cursor can land one row off after the row appears or
disappears (it is guarded against overrun, never out of range). A one-row drift in
a rare transition, self-correcting the moment you move — not worth pinning the
cursor to a label instead of an index.

---

## 4.5 Cache staleness self-healing

Scheduled to start **2026-08-24**. Two independent fixes, one DB version bump
between them. Sequenced BEFORE phase 5 on purpose: the finding-D restore loads
the cache with **no scan behind it to correct anything**, and falls back to Songs
silently — so a stale or garbage-laden cache there either restores you into the
wrong album or drops you to Songs for a reason you cannot see. Fix the cache the
restore is built on before building the restore. It also means bumping
`LIB_DB_VERSION` once rather than twice.

### 4.5.1 Key the cache on the modification stamp too

The hit test in `lib_resolve_from_cache()` is `path hash + crt`, where `crt` is
the FAT **creation** stamp. Editing a tag in place doesn't change creation, so
that file stays a cache hit forever and the wrong grouping sticks permanently —
the one case phase 4's row exists to work around by hand.

FatFs hands us the modification stamp for free in the same `FILINFO` the
`fcrdate` capture already reads (`fno.fdate` / `fno.ftime`, packed the same way:
`(fdate << 16) | ftime`). Work:

- New `g_track_mod`, parallel to `g_playlist`, filled at **both** capture sites —
  the in-app playlist scan and the launcher prefetch's.
- **`psram_malloc()`, not `malloc`.** `g_track_crt` is
  `malloc(MP3_MAX_TRACKS * 4)` = 16 KB, and per finding A that wrapped malloc is
  SRAM-first, so it fits and therefore lives in SRAM for the whole session. A
  second 16 KB array there would take more than half of what ALAC has free
  (~28 KB). The explicit PSRAM pool has room — the library is ~130 KB of 384 KB.
- Lockstep with `g_playlist` through `mp3_sort_playlist()`'s permute, exactly as
  `g_track_crt` already is, and the same lifecycle in
  `mp3_prefetch_discard()` (`psram_free`, guarded on non-NULL — an allocation
  failure must degrade to today's creation-only behaviour, not fail the launch).
- `mod` field on `lib_rec_t`, written by `lib_cache_save()`, compared alongside
  `crt` in `lib_resolve_from_cache()`.
- `LIB_DB_VERSION` 1 → 2. Every existing card takes one full rescan on the first
  boot after this, which is correct and self-explanatory.

Result: an in-place tag edit behaves exactly like a replaced file does today —
one file re-read, automatically, at the next library load.

### 4.5.2 Rebuild when the group table or name pool fills up

`lib_build_groups()` hides count-0 groups from the display, so a deleted album
*looks* gone — but its slot in `g_lib_tab` and its name in the 64 KB pool are
never reclaimed, and both are written back into `music_db.bin` and reloaded next
boot. Group ids are deliberately stable because the cache records reference them,
so nothing incremental can compact them. Past `LIB_MAX_GROUPS` (1024 per kind) or
`LIB_POOL_BYTES` (64 KB), `lib_intern()` returns `LIB_INVALID` and new albums
silently fall into "Unknown", permanently.

Fix: at library load, if `g_lib_tab_n[k]` or `g_lib_pool_use` is past some
fraction of its cap (start at 3/4), take the `lib_mark_all_unresolved()` path
instead of the cache — the phase 4 machinery, just triggered by pressure rather
than by the menu row. ~10 lines in `mp3_library_build()`, no memory cost, no
format change.

Note the interaction with §4.5.1: the rebuild it triggers is a full scan, so on
the automatic path it wants the progress screen. `mp3_library_build()` currently
ties the always-show-progress rule to `force`, which is also what selects the
"Rescanning Library" wording — a pressure-triggered rebuild is not a user
rescan, so either the wording or the flag needs splitting. Decide when writing
it; don't let a garbage-collection rebuild claim the user pressed something.

**As built (2026-08-24), this section is out of date on one point:** a bare 3/4
threshold rebuilds a large-but-clean library on every launch, forever. The
shipped check also requires growth since the last full build, tracked by a
watermark in the DB header. Read the phase 4.5 notes above before touching
`lib_needs_compaction()`.

---

## 5. The scan, on-device

The first Albums/Artists open with no cache runs the full build. Constraints:
music holds the SD mounted with power latched and the watchdog armed, so the
scanner must `watchdog_update()` per file and honour the switch-off poll, the
same way `load_cart_rom_file()` and the launcher prefetch do.

- **Full build (> 32 files to read):** pause playback, show a progress screen
  (`mp3_show_fullscreen_message` + a per-file counter). Honest, and it avoids
  fighting the decoder for the card. A one-time 20–60 s operation.
- **Incremental (≤ 32 files):** interleave one file per audio-pump cycle using
  the existing `mp3_ui_audio_service()` pattern, so adding a few songs never
  interrupts playback.

Interleaving the *full* build is possible but risky: each tag read is an open +
seek + 16 KB read landing on top of a decode loop whose margin is already set by
the 1-in-16 slow SD read. Not worth the underrun risk for a once-ever operation.

---

## 6. Extensibility

Adding Playlists later is: one enum value, one group-table source (`.m3u`
parsing instead of tags), and a row provider. The view layer, context model,
persistence, and menu row all already handle "some nav screen with groups".
Nothing in this design is hardcoded to three screens.

---

## 7. Build order

| Phase | Contents | Verifiable by |
|---|---|---|
| 1 | `music_lib.h`: tag readers, filename parser, group build, DB load/save | UART dump of artists/albums; no UI changes |
| 2 | `draw_row_list` refactor + view state + Back rows | browsing works; playback still whole-playlist |
| 3 | Playback context: `g_ctx_pos`, shuffle over context, queue isolation | the §3.3 truth table |
| 4 | `Rescan Library` menu row (the rest landed in phase 2) | forced full rebuild |
| 4.5 | Cache staleness: mod-stamp key + pool-pressure guard | edit a tag in place, relaunch, grouping updates itself — DONE, awaiting hardware |
| 5 | resume v3 + shuffle v3 + boot restore | power-cycle in each state |
| 6 | build clean, hardware validation pass | on-device |

Phases 1–2 are independently useful and can't regress playback. Phase 3 is the
one that touches running audio.

### Notes carried in from prior work
- `MP3_MENU_MAX` must equal the exact FULL row count — `MP3_PUT` silently drops overflow.
- No `display_freeze` / `display_resume` in this feature.
- Big buffers on the heap, never the stack.
- Don't add `onSeek`/`onTell` to the dr_mp3 stream.

---

## 8. Audit findings

Second pass over the plan against the live code. Ten amendments; A, D, F and J
were outright bugs in the plan as written.

### A. `malloc` would have taken SRAM, not PSRAM — and ALAC has 9 KB to spare

The plan said "plain `malloc` like `g_playlist` (lands in PSRAM)". That
reasoning is wrong. `sfe_mem_malloc()` asks the **SRAM** heap first and only
falls back to PSRAM "on genuine exhaustion" — `g_playlist` lands in PSRAM purely
because 1 MB cannot fit in SRAM. A 32 KB or 64 KB library allocation *would* fit,
so it would have been served from SRAM.

That matters because SRAM is the scarce resource here. Measured (2026-07-31):

| Codec | free SRAM | largest hole |
|---|---|---|
| M4A ALAC | **28 KB** | **9 KB** |
| MP3 | 61 KB | 25 KB |

The library would have taken a third of ALAC's remaining headroom and its 64 KB
pool couldn't have been served at all. **Every library allocation uses
`psram_malloc()`** (the dedicated 384 KB heap carved off the top of PSRAM, which
currently reads 0/381 used — `PCM_FORCE_PSRAM` is 0, so nothing else is in it).
On NULL, **degrade per finding I — do not fall back to `malloc`.** Reading
`psram_malloc()` shows two different NULLs: it falls back to `sfe_mem_malloc()`
itself when no explicit heap exists (PSRAM absent), but returns NULL when the
heap exists and is *full*. Catching that second NULL with a `malloc` retry would
push 64 KB straight into the SRAM this finding exists to protect.

Caveat on the pool's existence: the carve is gated on `USE_I2S_32BIT`
(`c31625d`), and that define has to survive propagation into an INTERFACE-library
source. If it ever doesn't, `SFE_PSRAM_EXPLICIT_BYTES` is 0, no heap is created,
and `psram_malloc()` silently becomes SRAM-first `malloc` — reintroducing this
exact bug with no error. Phase 1 asserts the pool is non-NULL at library init
and logs its size, so a propagation slip fails loudly instead of silently
eating ALAC's headroom.

### B. Live footprint halved

Only `artist_id` / `album_id` / `track_no` are needed after resolution.
`path_hash` + `crt` are match keys: read from the file into a temporary map,
used, freed. Live cost drops 80 KB → 32 KB; total library ~130 KB of PSRAM.

### C. The scan's scratch buffer must also be PSRAM

`mp3_skip_id3v2()` mallocs up to 16 KB for ID3 text and gets away with it
because at track-open time no decoder is live. **Our scan runs with a decoder
open**, where the largest ALAC hole is 9 KB — a 16 KB SRAM request fails. The
scanner allocates one PSRAM scratch buffer at scan start and reuses it for every
file. (Slower reads than SRAM, irrelevant for header parsing.)

### D. Boot restore into an album needs the DB at launch — but must never scan

§4.3 restores you into `Artists > Drake`, which requires the group tables at
music startup. But §5 only builds the DB on first Albums/Artists open. Left
unresolved, a restore would either fail or — much worse — kick off a 60 s scan
during boot.

Resolution: at music start, **if the restored view is not Songs**, attempt a
*cache-only* load (a file read plus in-RAM hashing; no per-file reads, so a few
hundred ms at worst). If the cache is missing, stale for that group, or the
group no longer resolves, **fall back silently to Songs**. A full scan is only
ever triggered by an explicit user action — opening Albums/Artists, or Rescan.

### E. Flipping `Sort` interacts with both the library and the shuffle MRU

`mp3_toggle_sort()` permutes `g_playlist` and remaps every stored index through
`newpos`. Two additions:

- The library's per-track array is parallel to `g_playlist`, so it permutes with
  it — exactly like `g_track_crt` already does. The group row arrays hold
  playlist indices and get remapped **in place, without re-sorting**: within-group
  order is by album/track/filename, which doesn't depend on the playlist's sort
  order, so remapping preserves it.
- `build_shuffle_order()` is already called there with a **fresh seed**, so a
  sort toggle discards shuffle history today. The saved **Songs** MRU slot must
  therefore be dropped on a sort toggle (its seed no longer maps to the same
  songs). Group slots stay valid, per the point above.

### F. A 60-second scan with the power switch latched would look bricked

Music runs `hold_power()` + `watchdog_enable(WATCHDOG_TIMEOUT_MS*2)` (4 s). The
`GPIO_SW_OUT` poll lives in `mp3_play_single_track`'s UI loop — a blocking
scanner never reaches it. So during a full scan, flipping the switch off would
do **nothing**, and the 4 s watchdog would reboot us mid-scan.

The scan loop therefore carries its own per-file `watchdog_update()` and
switch-off poll (`mp3_save_shutdown()` → `release_power()` → `watchdog_reboot`
fallback), exactly the pattern `load_cart_rom_file()` and the launcher prefetch
already use. The idle-dim timer, the check-in prompt, and the 7 s Now Playing
auto-swap are all suppressed for the duration.

### G. Writing `music_db.bin` safely

Write to `music_db.tmp`, then `f_rename()` over the real file, so an interrupted
write can never leave a half-valid DB (the magic/version check would catch most
of it; the rename makes it structural). Chunked writes with a watchdog pet per
chunk.

**Corrected on hardware (2026-08-20): no `shutdown_lcd()`/`start_lcd()` wrap.**
The plan originally said to use the teardown "that every other SD write in the
music path uses". That was wrong twice over. Every teardown call site in this
codebase passes `hold_sd_busy=true`, meaning it is on a power-off path that
deliberately never restarts the LCD — so copying the pattern mid-session parked
the video engine for the rest of the session and the watchdog rebooted a few
seconds later. And restarting it instead would mean doing a shutdown/start pair
mid-session, which is what `display_freeze()` does and is known-unstable. The
teardown is only cosmetic (it suppresses the core1 render XIP-thrash glitch), so
the write simply doesn't take it; by phase 4 it runs under the progress screen.

### H. Resume-file versioning

`RESUME_V1_BYTES` is `offsetof(queue)`. v3 adds `RESUME_V2_BYTES =
offsetof(view_nav)`, so a v2 file (queue but no view) still loads and restores
into Songs. Appended fields are ordered `uint32`/`int` before `uint8` so the
raw-struct dump has no ambiguous padding.

### I. Degradation and empty states

- Library alloc or DB build fails → the `Navigation` row shows only `Songs` and
  says so; music is otherwise unaffected.
- Every file untagged and unparseable → one `Unknown Artist` group. Never an
  empty screen.
- A group emptied by a rescan while you're inside it → pop to the group list.
- The active playback context's group disappearing on rescan → fall back to
  Songs, keeping the currently playing track.

### J. `g_selected_file` must stay a playlist index

It's read by the `PLAY_RESULT_SELECTED` path, the queue hold, the sort remap and
the resume save. If it became a row number, every one of those breaks silently.
So: **`g_view.sel` is the row; `g_selected_file` remains the playlist index of
the selected row**, or `-1` on a `< Back` or group row.
`mp3_select_relative()` moves `g_view.sel` and re-derives `g_selected_file`.
Guards: A-tap and hold-A both no-op when `g_selected_file < 0`, so a group row
can never reach the player.

### Checked and found safe

- `draw_track_list`, `g_selected_file` and `g_playlist[]` have **no callers
  outside `mp3.h`** — the launcher, alarm, settings app and photo viewer touch
  none of them. The blast radius is one file.
- The Settings-app menu scope (`MENU_SCOPE_PREFS`) doesn't get the new rows;
  they're `full`-only, like `Sort` and `Clear Queue`.
- The 7 s Now Playing auto-swap composes fine: `g_view` is independent of
  `show_now_playing`, so bouncing to Now Playing and pressing DOWN returns you
  to the same album at the same scroll position.
- Play/queue markers work unchanged in group views — `g_now_playing_index` is a
  playlist index and the row→track callback resolves it.
- The wrap separator and the `< Back` row coexist: Back is row 0 of the row set,
  so wrapping past the last track lands on Back, which reads correctly.
- Phase 2 without phase 3 is a valid shippable state: browsing works, and
  tapping a track plays it via today's whole-playlist logic.

---

## 9. Appendix: scaling beyond 4096 tracks (speculative — NOT planned)

Parked idea, recorded 2026-08-20 so the numbers don't have to be re-derived.
**Nothing here is scheduled and none of it is needed for phases 2-6**, which are
all sized for the current `MP3_MAX_TRACKS` of 4096. Read this only if someone
actually decides to raise that cap.

The prompt was "we have ~6.7 MB of PSRAM free, could we do 20k songs?". The
answer is that PSRAM is not the binding constraint — two time costs are.

### What it would cost in memory at 20k

| Structure | At 20k | Note |
|---|---|---|
| `g_playlist` (fixed 256 B per path) | **5.12 MB** | 
| library (with raised group caps + pool) | ~740 KB |
| cache-load transient | ~530 KB | exceeds the 384 KB explicit pool |
| `g_track_crt` + shuffle order | 160 KB |

~6.5 MB of ~6.7 MB free, before the 1 MB ROM-list prefetch — so it *just*
doesn't fit, and 5.12 MB of it is padding.

**Packing the playlist is the one change that matters**: a `uint32` offset array
plus a packed char pool takes 20k paths to ~1.5 MB, a 3.6 MB saving. It also
makes sorting *faster*, because `mp3_sort_playlist()`'s cycle permutation
currently `memcpy`s 256 bytes per element and would instead permute 4-byte
offsets. Note the coupling: this touches the `g_playlist` layout, so it gets
more expensive to do the more code phases 2-5 build on top of it. That is a
reason to decide deliberately, not a reason to do it now.

### What would actually block it

1. **Tag scan ≈ 14 minutes** (43 ms/file × 20,000, measured). One-time, but it
   can no longer be atomic: a power-off at minute 13 loses the lot. It would
   need to persist a partial DB every few hundred files and resume from there.
2. **FAT32 directory enumeration.** 20k files in one flat directory with long
   filenames is a pathology — a 100-char LFN burns ~9 directory slots, so
   enumeration alone reads megabytes before a single tag is parsed. `mp3_scan_dir`
   is currently **non-recursive** (`if (fno.fattrib & AM_DIR) continue;`), so a
   20k library would have to be one flat folder. Recursive subdirectory support
   (`music/Artist/Album/`) fixes the speed and the organization together.
3. **The sort.** An index qsort over 20k paths is ~286k `strcmp`s against PSRAM,
   likely 1-3 s and blocking. Since the DB is keyed by path hash anyway, the
   sorted order could be cached in it and the qsort skipped entirely on later
   boots.
4. **The cache-load transient stops fitting**, so the inverted streaming resolve
   sketched in the §8 notes (hash map over playlist paths + stream records in
   8 KB chunks, ~24 KB peak instead of 530 KB) becomes required rather than
   optional.
5. **UI navigability.** At 9 visible rows and ~18 rows/s hold-scroll, 20k rows is
   ~18 minutes end to end. Albums/Artists helps, but an alphabet jump becomes
   close to mandatory.

### Latent type cliff

`g_lib_rows` is `uint16_t`, so the library hard-caps at **65535 tracks** —
20k is fine, 70k silently corrupts. Group ids and the cache-record map index are
`uint16_t` too, with the same ceiling. Cheap to widen, but it should be a
deliberate change rather than a surprise.
