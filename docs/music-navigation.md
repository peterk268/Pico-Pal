# Music Navigation: Songs / Albums / Artists

Design for the browse layer in the music app: a metadata library, three (later
more) navigation screens, per-screen playback contexts, and boot restore.

Status: **phase 1 hardware-validated; phase 2 code complete, partly validated
(see the phase table); phases 3-6 not started.**

## Implementation status

| Phase | State | Notes |
|---|---|---|
| 1 — `music_lib.h`: tag readers, filename parser, group build, DB load/save | **DONE — hardware-validated 2026-08-20** | Self-test defines are back to 0. `MUSIC_LIB_SELFTEST 1` rebuilds+dumps the library at music launch; `MUSIC_LIB_SELFTEST_FORCE_RESCAN 1` alongside it bypasses the cache so scan+save runs every boot. Additive change in mp3.h: `track`/`disc` on `mp3_tags_t` + TRCK/TPOS in `parse_id3v2`. |
| 2 — `draw_row_list` refactor, view state, Back rows | **CODE COMPLETE — core hands-on tested 2026-08-21; the 6 follow-up fixes are NOT yet validated** | Pulled the `Navigation` menu row and the scan driver forward from phase 4 (see the phase 2 notes) — phase 2 was otherwise unreachable at runtime. Browsing, group entry/exit and the scan ran on real hardware; fixes 1-6 landed after that run and have only been built, not run. |
| 3 — playback context, `g_ctx_pos`, shuffle over context | not started | |
| 4 — `Rescan Library` menu row | not started | `Navigation` row + progress screen + scan driver already landed in phase 2; only the forced-rebuild action is left. |
| 5 — resume v3, shuffle v3, boot restore | not started | |
| 6 — build + hardware validation | not started | |

Update this table as phases land, and
record anything deliberately deferred or discovered on-device — a fresh session
should be able to read this file top to bottom and know exactly where to resume.

§9 is a parked speculative appendix (scaling past 4096 tracks) — not planned,
skip it unless that cap is actually being raised.

**Resuming in a new session:** read this whole document, §8 first — it holds the
findings that override the naive approach, and the plan is wrong without them.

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
context.** Tapping inside the context you're already playing from is a one-off
insert that leaves your order and your place in it alone — which is what the
code does today, and what you want kept.

| Action | Shuffle | Context | Order rebuilt? | Up-next afterwards |
|---|---|---|---|---|
| A-tap a track in **Songs**, already playing from Songs | on | unchanged | **no** | that track, then back to `g_true_shuffle_pos` — your existing all-songs shuffle continues |
| A-tap a track in **an album**, already playing from that album | on | unchanged | **no** | that track, then back to `g_true_shuffle_pos` in that album's order |
| A-tap a track in **an album** while playing from Songs | on | → that album | **yes**, over the album, anchored on it | shuffle over that album |
| A-tap a track in **Songs** while playing from an album | on | → Songs | see §3.4 | the restored all-songs order, if we still have it |
| A-tap a track anywhere | off | → that view's context | n/a | that view's order from that track |
| **Hold-A queue** a track from anywhere | on | **unchanged** | **no** | the queued track, then back to `g_true_shuffle_pos` in the old context |
| **Hold-A queue** a track from anywhere | off | **unchanged** | n/a | the queued track, then `g_ctx_pos + 1` in the old context |

Mechanically, "no rebuild" is the existing `g_manual_track_override` path
untouched: set the override, move `g_shuffle_pos` for display, leave
`g_true_shuffle_pos` alone. "Rebuild" is `build_shuffle_order(tapped_track)` over
the new context, which clears the override.

The shuffle-off queue row is the one that doesn't work today: a queued track
sets `current_index` and linear-next runs `current_index + 1`, which walks off
into whatever follows in the playlist. `g_ctx_pos` is what fixes it, and it
makes the "shuffling everything, grab one quick Drake song, land back where I
was" flow work identically with shuffle on or off.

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

### 4.2 `mp3_shuffle.bin` → `SHU3`

The file validates `hdr.count == g_track_count` today; that becomes
`ctx_count()` plus the context identity (nav + group hash), so an album's
shuffle order can never be applied to All Songs. Magic bump means old files are
discarded and rebuilt — the existing code already handles a magic mismatch by
returning false.

### 4.3 Restore behaviour

Music still lands on **Now Playing** first (unchanged). The restored view is
what's *behind* it, so pressing DOWN puts you exactly where you left off —
including an album you were browsing but never played from. The playback
context is restored independently from `ctx_nav` / `ctx_group_hash`, so what's
up-next is always what was up-next, regardless of where you were browsing.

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
