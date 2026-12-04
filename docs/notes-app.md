# Notes

A home-screen app for quick notes (and maybe journaling) on plain `.txt` files,
typed with the D-pad and four buttons on a new tiled on-screen keyboard. USB and
Bluetooth keyboards follow on the v6 hardware.

Sources: Peter's design pages "#147 Note Taking" (2026-08-28), "On Screen
Keyboard" (2026-10-27 and 2026-10-29) and "Notes Selector" (2026-11-29), his
written brief of 2026-12-01, and his answers to the first draft's questions the
same day. **The design is settled; every point is listed under
[Decisions](#decisions-2026-12-01).** Peter's verdict on the mockups: "exactly
as I drew".

## Status

| Phase | State | Notes |
|---|---|---|
| 0: design, icon, mockups | **DONE 2026-12-01** | This doc, revised with Peter's answers. `images/notes.png` from `tools/gen_notes_icon.py` (revised once: no margin line, shorter pad). Pixel-exact mockups from `tools/mockup_notes.py` → `docs/notes-app/`. |
| 1: launcher slot + empty app | **BUILT 2026-12-01, not HW-tested** | `APP_NOTES = 4`, icon embedded, `main.c` dispatch, Hide Apps row, `/notes` on fresh cards. `notes_app.h` opens to the empty chrome (top bar, white pane, bottom bar); B, the power switch and low battery exit home. Firmware builds clean. |
| 2: storage + note model, host-tested | **DONE 2026-12-01 (host)** | `notes_model.h` + `notes_fs.h`; `tools/notes_host/run_tests.sh` passes 337 checks under ASan + UBSan against the real FatFs on a RAM disk. Two planted bugs were both caught. Nothing in it has run on the device yet. |
| 3: picker | **BUILT 2026-12-01; used in the phase 5 HW runs, no full pass yet** | §3 in `notes_app.h`. Covers cards, paging, page dots, Start to sort (remembered), folders in and out (the top bar always reads `Pico Pal`, §3.1), and the Note/Folder chooser on `+`. Hints are `Select: Menu` / `Start: Sort` (§3.3). Select (the item menu) is phase 6. |
| 4: editor (line select, date edit) | **BUILT 2026-12-01; used in the phase 5 HW runs, no full pass yet** | §4 in `notes_app.h`. Covers A on a note, Note in the chooser, the faux-bold title, grey `@` date, word-wrapped lines (LVGL's own breaker), the yellow highlight, scrolling and paging, the date editor, and saving (B, Start in date edit, 30 s autosave, power switch / low battery). A blank new note is discarded. Select in line select is phase 6. |
| 5: on-screen keyboard | **BUILT 2026-12-01, 2 HW runs** | Logic in `notes_kb.h`, host-tested: tiles, the origin rule, Shift / caps lock / auto-capitals, Select tap vs hold, hold repeats. Drawing in `notes_app.h`: the tray is one object drawn in a single pass. Wired into the editor (new notes open typing; A on a line types at its end; caret blinks) and into the picker's new-folder name field. Select → `Hide Keyboard`, or Select held, closes it. HW run 1: "works surprisingly well"; the tray's white frame removed, bottom pad raised. HW run 2: hold-repeat on the cursor keys works (the chatter fix, §5.4); hold A on a typed key added (§5.2). |
| audit 2026-12-02 | **fixed, not HW-tested** | Before phase 6. (1) **Low battery** used to park straight from the poll, with the watchdog armed and nothing saved: the watchdog rebooted out of the park and up to 30 s of typing was lost. It now runs gameplay's sequence (§2.4). (2) ⏎ on an empty new-folder name made a folder called `Untitled`; it now does nothing (§3.5). (3) After `Hide Keyboard` (or a join), the editor could stay scrolled with blank rows under the note's end; the view is now held to the note (§4.2). |
| 6: menu, delete/move, hardware pass | **BUILT 2026-12-02, not HW-tested** | §6, as built in §6.1. The item menus in the picker and the editor: Rename (the naming flow on the folder's own card), Archive / Unarchive, Move to Folder (a sub-page of target folders in tree order), Delete (asked first; a folder that isn't empty is asked twice, with deep counts). Also from the audit's decisions: the night profile ticks inside Notes (§7), and Select does nothing on the Archive's own card. New fs helpers are host-tested (431 checks). **Left for the hardware pass:** the idle decision (Decisions, open) and Peter's OK on the new wording. |
| 7: USB + BT keyboards (v6 hardware) | DONE 2026-12-04; BT + USB HW-OK on the mockup (ESP 1.64) | §9. `ENABLE_BT_KEYBOARD` (both v6 boards), `ENABLE_USB_KEYBOARD` (mockup only, 5 V on VBUS by hand). Parser gate: `tools/kb_host/run_tests.sh`. ESP 1.64. |

Keep this table current as phases land, and record anything found on the device.

## Mockups

![All Notes mockups](notes-app/mockups.png)

Drawn by `tools/mockup_notes.py` at the real 160x144 with the real LVGL font
files (it parses `ext/lvgl/src/font/lv_font_*.c` and uses LVGL's own advance and
kerning maths), so text widths, key sizes and line counts are what the firmware
will produce. The bars' text sits where the device puts it: 19 px in from
each edge (see §3.3). Before 2026-12-01 the script used 5 px, which made the
first hint check wrong.
Each screen is also saved on its own at 2x (what the panel shows) in
`docs/notes-app/`. Re-run the script after any geometry change in this doc.

---

## 1. What it is

- **Purpose:** quick notes, a to-do list, maybe a journal. Part of the "get away
  from your phone" idea: a small, focused device you write on.
- **Plain text.** Every note is a `.txt` file on the SD card, readable and
  editable on any computer via USB or Wi-Fi Transfer. Before the v6 keyboards,
  that is also the fast way to get long text onto the device.
- **Very simple.** No rich text, no search, no sync in v1. Markdown and to-do
  lists are later ideas (§9).

## 2. Storage

### 2.1 Where

- Root folder **`/notes`**, lowercase like `music`, `alarm` and `settings`. The
  app creates it on entry if it's missing, and `sd_boot_gate()` adds it next to
  the other folders it makes on a freshly formatted card.
- **Folders are real directories** under `/notes`. That's free from the
  filesystem and shows up the same way on a computer. They can nest; the full
  path is capped at `FF_MAX_LFN`.
- The picker lists `*.txt` files and subdirectories. Anything whose name starts
  with `.` is skipped (`.`, `..`, macOS `._` AppleDouble files, hidden files),
  same as `photo_viewer.h:429` and `mp3.h:3488`.

### 2.2 File format

```
Groceries
@Sun Nov 29th 2026
Milk, eggs, bread
Coffee beans - the good ones from the market
```

- UTF-8. Line 1 is the **title**. Line 2 is the **created date**, written
  `@<Wkd> <Mon> <D><st|nd|rd|th> <YYYY>`. Everything after that is the body.
- The weekday is always derived from the date, never stored on its own, so it
  can't disagree with it. (Nov 28 2026 is a Saturday, Nov 29 is a Sunday.)
- **Reading** accepts LF or CRLF and skips a UTF-8 BOM. **Writing** uses LF and
  ends the file with a single newline. Trailing empty lines are dropped on save.
- A file dropped in from a computer **without** a parseable `@` line opens fine:
  line 2 is then just a body line, and the picker shows the file's FAT creation
  date in the same `@` format (from the vendored `fcrdate`/`fcrtime` FatFs delta
  the Music sort already uses). The app never inserts an `@` line on its own.

### 2.3 Filenames come from the title

- On save the filename becomes `<title>.txt`. The picker reads the title from
  line 1 of the file, not from the filename, so the filename only has to be
  *valid*, not pretty.
- Sanitising: drop FAT-illegal characters `\ / : * ? " < > |` and control
  characters, collapse runs of spaces, trim leading and trailing spaces and
  dots, cap at 64 bytes (cut at a UTF-8 boundary). Example: `Meeting: Q3?` →
  `Meeting Q3.txt`.
- An empty title (the placeholder never typed over) saves as `Untitled`.
- Collision: if `<name>.txt` exists and isn't this note, use `<name> (2).txt`,
  then `(3)` and so on. That's the same convention as Settings > Archive
  (`archive.h`). Folders follow the same sanitise and collision rules without
  the extension.
- If the title changed since the file was opened, the save is also a rename.

### 2.4 Saving safely

- **Write, mark, swap** (`notes_fs_save`). FatFs `f_rename` won't replace an
  existing target, so:
  1. write `<final>.part` and close it
  2. rename it to `<final>.done`, which marks it complete
  3. unlink the old file
  4. rename `.done` → `<final>`
- **Recovery:** `notes_fs_list()` cleans up the folder it lists. A `.part` is a
  half-written save and is deleted. A `.done` is complete and is promoted,
  replacing any old copy.
- The only thing a crash can leave behind is a duplicate, never a loss: a crash
  between steps 2 and 3 *while the title is changing* leaves the old-title file
  beside the new one.
- Only names ending `.txt.part` / `.txt.done` are touched, so a user's own
  `.part` file is safe.
- **When it saves:** leaving a note (B), the power switch going off, low
  battery, before any sleep, and an **autosave 30 s after the first edit since
  the last save** so a hang or watchdog reboot loses at most 30 s of typing.
  (Counting from the *last* edit would never save during steady typing.)
  Unchanged notes are never rewritten, so opening and reading a note doesn't
  touch its file.
- **Switch-off:** button LEDs off, backlight off (`set_sd_busy`), the save and
  the step total with only the power LED lit, then `sd_settle_for_power_off()`
  and `release_power()`, so the power LED goes out last (`notes_lights_down`,
  `notes_power_off`).
- **Low battery** is gameplay's sequence (`main.c`):
  - the system's `Battery low` screen first, while the backlight is still on (`shutdown_screen`)
  - then the same lights down, save and step total
  - then `release_power()`, `watchdog_disable()`, `shutdown_peripherals(true)` and `battery_dead_park()`

  With the switch still on, the release doesn't drop the rail, so the device
  parks until the switch goes off or a charger turns up. **Never call
  `battery_dead_park()` from a polling loop:** it sleeps 50 s at a time, so the
  save and `watchdog_disable()` must come first. Until the 2026-12-02 audit
  Notes did call it from its poll, and the watchdog rebooted the device out of
  the park before anything was saved.
- Any SD write must run at full clock (`underclock_cpu(false)` first; see the
  Steps sleep gotcha in `step_app.h`).
- **Size cap:** a note is held in RAM while it's open. Cap it at **64 KB**
  (about 10,000 words). A bigger file shows `Too large` in the picker's date
  line and doesn't open.

### 2.5 Listing and sorting

- On entering a folder: `f_readdir`, and for each `.txt` read only the first
  ~160 bytes to get the title and `@` date. That's one small read per file, a
  few ms each, so 100 notes is well under half a second. No index file is needed
  at these sizes. Cap at 512 entries per folder.
- **Sort: Date** (default) = created date, **newest first**; ties by name.
  **Sort: Name** = A to Z, case-insensitive. **Folders are listed before notes**
  in both modes, in name order.
- The created date is the `@` line, because that's what the user sees and can
  edit. Folders and files without an `@` line use their FAT creation date.
- The sort mode is remembered in `/notes/.notes` (a one-byte file).
  - It's kept out of sight by its leading dot: the picker skips dot-names, and
    so do Macs. The FAT hidden attribute isn't available (`FF_USE_CHMOD` is
    0).
  - `system.bin` has no spare bytes left (see the Hide Apps memory).
- Re-saving a file that has no `@` line gives it a new FAT creation date
  (every save writes a fresh file), so it moves up in Date sort. Notes made on
  the device always carry their `@` line, so this only affects files written
  on a computer.
- The **Archive** folder (2.6) is pinned **last** in `/notes`, after every
  other folder and note, so it never crowds page 1.

### 2.6 Archive

Peter asked for this on 2026-12-01. It works the same way as Settings > Archive
(`archive.h`): **archiving is a move, not a hidden flag.**

- **Archive** = `f_rename` the note into **`/notes/Archive/`**. A same-volume
  rename only rewrites the directory entry, so it's instant for any size and
  FatFs keeps the timestamps. The `@` date travels inside the file anyway.
- **The folder structure is mirrored:** `/notes/Life/Groceries.txt` archives to
  `/notes/Archive/Life/Groceries.txt`, so **Unarchive puts it back in `Life`**
  (recreating `Life` if it was deleted). This is deliberately different from
  `archive.h`, which always restores to the top folder: for games the folder
  doesn't matter, but for notes the folder *is* the category.
- **Folders can be archived too.** If the mirror folder already exists (a note
  from `Life` was archived earlier), archiving `Life` **merges** into it, child
  by child, instead of making `Life (2)`. Unarchiving merges back the same way.
  Two *notes* with the same name get ` (2)`, as in 2.3.
- When something leaves the archive, the folders it emptied are removed, up to
  and including `Archive`. A folder holding only a Mac's `.DS_Store` counts as
  empty.
- In the picker, **Archive is an ordinary folder** you can enter and read
  (pinned last, with its name in grey). It's created on the first archive and
  removed again when it's empty. Notes inside it open as usual. The archive
  action there reads **Unarchive**.
- Where the action lives: the item options in the picker and the editor menu
  (§3.4, §6).
- Not added to Settings > Archive: its flat one-folder list doesn't fit notes
  with folders, and archiving belongs where the notes are.

---

## 3. Picker

Mockups 1 to 6.

### 3.1 Layout

The standard ROM-picker chrome: `create_top_bar()` (time/battery with the
step-count fade, same as the ROM picker) and `create_bottom_bar()`. The top
bar's left label **always reads `Pico Pal`**: at `/notes`, inside a folder and
in a note, as in every other app. (Peter, 2026-12-02: it used to show the
folder's name inside a folder, mockup 5, and kept it in the editor; he didn't
like seeing it. The run-time width fit, `nu_fit_title`, went with it.)

The body is the ROM list's **9 rows** (row = 11 px, the `UI_FONT_10` line
height, starting at y = 22), split the way Peter drew it:

| Rows | What |
|---|---|
| 0.5 | padding |
| 2 | cell 1 (the `+` cell on page 1) |
| 1 | gap |
| 2 | cell 2 |
| 1 | gap |
| 2 | cell 3 |
| 0.5 | padding |

Cells: y = 27, 60, 93; 22 px tall; x = 6 to 153; radius 4; fill `0xF0F0F0`; no
border.

- **Page 1:** the `+` cell, then 2 items. **Every later page:** 3 items. The `+`
  is only ever on page 1. Pages = `1 + ceil(max(0, n - 2) / 3)`.
- **Page dots** in the bottom rule, reusing `ui_page_dots_create()` and
  `ui_page_dots_update()` from the ROM picker as they are.
- **Selection = a black 1 px outline with 1 px of air around the cell** (LVGL
  `outline_width 1`, `outline_pad 1`, radius 6). It's the same mark as the
  keyboard's selected tile, so "black outline = what you're on" holds across the
  whole app. Peter's sketch used corner brackets; the outline is cheaper and
  matches the keyboard.

### 3.2 Cells

| Cell | Line 1 | Line 2 |
|---|---|---|
| `+` | a large `+` (the `UI_FONT_28` glyph, centred) | |
| Note | the title, left, black; `LV_LABEL_LONG_CLIP` when idle, `ui_label_marquee()` when selected | `@Sun Nov 29th 2026`, right-aligned, grey `0x909090` |
| Folder | folder glyph (`LV_SYMBOL_DIRECTORY`, amber) + name; Archive's glyph and name in grey | note count, right-aligned grey: `4 notes` (`1 note`); notes directly inside, not subfolders |

Title at the cell's y+1, date at y+11. That gives 2 px of air above the caps,
2 px under the date, and descenders on line 1 never touch line 2.

### 3.3 Bottom bar

- **The bar has 122 px for both hints.** Its labels sit 5 px inside the bar's
  content area, and the default theme pads every bar by 13 px plus a 1 px
  border, so text runs from x = 19 to x = 141. (The archive memory has the same
  122 px.)
- **The designed `Start: Sort Date` + `Select: Menu` is 140 px and would
  overlap** (`Start: Sort Name` is 82 px). The first mockups drew the bars with
  5 px insets and hid this.
- **Peter's pick (2026-12-01): left `Select: Menu` (63 px), right `Start: Sort`
  (50 px)**, 9 px apart. Select is on the left because it's the left-most of
  the two buttons. The bar doesn't say which sort is on; the order of the cards
  shows it. (Peter's pages had sorting on Select; he moved it to Start so
  Select can open the item menu.)
- `Select: Menu` is hidden while the `+` cell is selected, where Select does
  nothing.

### 3.4 Controls

| Button | Action |
|---|---|
| Up / Down | move between cells; past the last cell, go to the next page's first (and the reverse); hold repeats via `menu_nav_next()` |
| Left / Right | previous / next page |
| A | `+` → the new-item chooser (3.5); note → open it (§4); folder → enter it |
| B | up one folder; at `/notes`, back to the home screen |
| Start | toggle the sort, re-sort, keep the cursor on the same item |
| Select | the item menu for the selected note or folder (§6, mockup 6); nothing on `+` |

Re-entering a folder or coming back from a note restores the cursor to that
item.

### 3.5 New note or folder (mockup 2)

A on `+`: the `+` moves up to line 1 (10 px) and line 2 shows **`Note`  
`Folder`**, with Note selected. Left/Right picks, A confirms, B cancels.

The picked option is a **blue pill** (`0x1E88E5`, white text). That's the same
two-level language as the keyboard: **black outline = outer focus (cell or
tile), blue = inner focus (option or key).**

- **Note** → opens the editor on a new note with the template (§4.1) and the
  keyboard up on the title line.
- **Folder** → the keyboard slides up over the bottom of the picker (the `+`
  cell stays visible, since page 1's first cell sits above the keyboard tray),
  and the cell's line 1 becomes the name field. ⏎ creates the folder and
  selects it. **B with the name empty cancels**; otherwise B is backspace, as
  everywhere on the keyboard.
  - Only a *fresh* B press cancels: a held B that has just emptied the name
    stops there instead of carrying on into a cancel.
  - **⏎ with the name empty does nothing.** Otherwise it made a folder called
    `Untitled`, and ⏎ is the P tile's centre key, one stray A away. A blank
    new note isn't saved either (4.1).
  - The name is capped at 64 bytes, the most a folder name keeps (2.3), and a
    long name scrolls to keep the caret in view.
  - Select does nothing while naming.
  - If the card refuses, the bar reads `Save failed`.

---

## 4. Editor

Mockups 7, 8, 11 and 12.

### 4.1 Layout

- Top bar: the standard one.
- **Line 1, title:** `UI_FONT_10` in **faux bold**, left-aligned, one ordinary
  11 px row. The 28 px Steps font was tried in the first mockups and only fits
  about 8 characters, so Peter chose 10 px bold, with **no added flash**
  (mockup 12):
  - The label draws its text a **second time, 1 px to the right**, from its own
    `LV_EVENT_DRAW_MAIN_END` handler:
    - `lv_obj_init_draw_label_dsc()`
    - shift the content area +1 x
    - `lv_draw_label()`
  - **Both passes use `letter_space 1`,** so the thickened strokes keep the
    regular face's gaps.
  - **`LV_EVENT_REFR_EXT_DRAW_SIZE` returns 1,** so the extra column is
    invalidated with the label.
  - The caret goes 1 px further right than on a regular line.
  - Zero font data; one tiny event callback.
- **Line 2, `@Sun Nov 29th 2026`:** right-aligned, 10 px, grey `0x909090`,
  the same as on the picker cards. Red was tried 2026-12-01 and rejected
  ("doesn't look good").
- **Body:** `UI_FONT_10`, soft-wrapped at 150 px (5 px side margins), word
  boundaries first, characters for a single word longer than the line.
- A **"line"** always means a line of the *file* (a paragraph). If it wraps over
  three screen rows, all three highlight together.
- Bottom bar while the keyboard is hidden: **`A: Edit` / `B: Back`**. While the
  keyboard is up, the keyboard **replaces** the bottom bar (§5.1).
- **New-note template:** line 1 is empty and shows a grey (bold) **`Title`
  placeholder**. It isn't real text, so the first keypress replaces it instead
  of needing five backspaces. Line 2 is **today's date from the RTC, set
  automatically**. Below it is one empty body line, so there's always somewhere
  to go.
- **A new note nobody typed into is discarded**, not saved as `Untitled`.
  (Changing only the date doesn't count as typing.)

### 4.2 Line select mode (keyboard hidden)

Opening an existing note lands here, with the **keyboard hidden** and the title
line selected.

| Button | Action |
|---|---|
| Up / Down | move the highlighted line (hold repeats); the view scrolls to keep it on screen. Stops at the first and last line: no wrap-around inside a note |
| Left / Right | a screen (9 rows) up / down; the line it lands on goes to the top (my default; not on Peter's pages) |
| A | edit the line: keyboard up, caret at the **end** of the line (phase 5). On the `@` line: date edit (4.4) |
| B | save if changed, back to the picker, with the cursor on the note under its (possibly new) name |
| Select | menu (§6) |

The highlight is a **yellow highlighter, `0xFFE45C`**, with black text, to
match the icon. The Notes menus use the same colour for their selected row.

- **The screen:** nine whole rows, y = 22..123 on screen (the picker's body),
  plus a 3 px sliver of the next row. Only the visible rows are built, as one
  label each, and they're rebuilt on input, never per frame.
- **The view stays on the note:** it never leaves blank rows under the note's
  last line while part of the note is scrolled off above. This matters after
  `Hide Keyboard`, when 5 rows become 9, and after a join shortens the note.
- **When a save fails:** the bottom bar reads `Save failed` / `B: Retry` and
  the note stays open. A later save that works (B, or the autosave) clears it.
  A note that won't open leaves you in the picker with `SD read failed`, the
  ROM picker's wording.

### 4.3 Editing rules

- **⏎** splits the line at the caret; the rest goes on a new line below and the
  caret moves there.
- **On the title line, ⏎ goes to the body** instead, because the `@` line must
  stay line 2. It lands on the first body line if that's empty; otherwise it
  opens a new empty line above the body text.
- **Backspace** at the start of a line joins it onto the line above.
  Exceptions:
  - The first body line never joins into the `@` line (or, in a file with no
    `@` line, into the title).
  - If that first body line is *empty* with lines below it, Backspace removes
    it.
  - An empty title does nothing.
- **↑ / ↓** (keyboard keys) move to the previous or next line, caret at its
  end, skipping the `@` line.
- **↓ on the last line appends a new empty line** (Peter's rule), unless the
  last line is already empty, so blanks can't pile up.
  - This applies to the keyboard's ↓ key only. The D-pad in line select mode
    does **not** create lines, so browsing never leaves stray blanks.
  - Adding that line doesn't count as a change; the save trims it anyway.
- **← / →** move the caret by one character. Characters are UTF-8 code points,
  not bytes: a note typed on a computer can contain `é`.
- **Caret:** a 1 px black bar that blinks every 500 ms. The blink only toggles
  the hidden flag; it never re-lays out the text (see the per-frame label lesson
  in the Steps memory).
- **Rendering:** only the rows on screen are LVGL objects, about 12 at most,
  re-bound as the view scrolls. Never one label per paragraph for the whole
  note.

### 4.4 Date edit (mockup 11)

A on the `@` line edits it in place, like Time & Battery (`run_settings_screen`
in `sd.h`). This is a visible modal picker opened with A, so per the D-pad
convention memory it's the one place where Left/Right moves and Up/Down changes:

- Fields in display order: **month, day, year**. The weekday follows the date
  and isn't a field.
- Left/Right picks the field, Up/Down changes it (hold repeats), and the day
  clamps to the month's length.
- The selected field is a blue pill; the rest of the date stays grey.
- **Start saves, B exits**, with the same `Start: Save` / `B: Exit` bottom bar
  as Time & Battery.
  - Start writes the note to the card at once, the way Time & Battery's Start
    sets the clock at once.
  - B drops the draft.
  - On a new note nobody has typed into yet, nothing is written: it's still
    blank (2.4, 4.1).
- No "set to today" shortcut: a new note already starts on today, and changing
  it is just Up/Down and Left/Right (Peter: "it's fine").

---

## 5. On-screen keyboard

Mockups 8 to 10. This is the core of the app, and the reason the whole thing
works with a D-pad.

### 5.1 Layout

Eight tiles: four 3x1 number tiles on top, four 3x3 letter tiles below.

```
 1 2 3    4 5 6    7 8 9    ← 0 →

 Q W E    R T Y    U I O    P ! ?
 A S D    F G H    J K L    : ⏎ ↑
 Z X C    V B N    M , .    - ⇧ ↓
```

Geometry, all exact:

| | px |
|---|---|
| key | 11 wide x 12 tall, 1 px between keys |
| tile | 35 wide (3 keys) |
| between tiles | 4 |
| left / right margin | 4 → 4 + 4x35 + 3x4 + 4 = **160** |
| tray | 61 tall, y = 83 to 143: 3 pad, 12 number row, 4 gap, 38 letters, 4 pad (2 until the first hardware run, which left a letter tile's outline touching the black bezel; then 3; 4 at Peter's ask) |

- The tray **replaces the bottom bar** while it's up, which buys back almost
  two lines of text. That leaves y = 22 to 82 for text: 5 rows of 11 px plus a
  sliver. At the top of a note that's the title, the date and 3 body rows.
- **Colours (Peter's):** grey tray (`0xB0B0B0`), white keys, black characters.
  The selected tile gets a black outline (1 px, 1 px of air, radius 4). Inside a
  tile, the selected key is blue (`0x1E88E5`) with a white character. Peter's
  small sketch drew the blue key as an outline; the mockup uses a fill because
  a 1 px outline on an 11 px key is hard to see. Easy to switch.
- **Font:** `UI_FONT_10`, each character centred in its key. The 2026-10-29
  page asked for "a new smaller monospace font for keys". The mockups show it
  isn't needed: once every character is centred in its own key, proportional vs
  monospace stops mattering, and the 10 px face fits an 11x12 key with room to
  spare. Keys show **lowercase** when Shift is off and capitals when it's on.
- **Symbols:** ←, →, ↑, ↓ and ⏎ are FontAwesome glyphs already compiled into
  `UI_FONT_10` (`LV_SYMBOL_LEFT/RIGHT/UP/DOWN/NEW_LINE`). Shift has no glyph, so
  it ships as a 7x7 `LV_IMG_CF_ALPHA_4BIT` image (hollow = off, solid = on),
  the same technique as the page dots (`ui_page_dot_on_map` in `sd.h`). Mind
  the recolor gotcha in the page-dots memory.
- **One LVGL object for the whole keyboard,** drawn in its `LV_EVENT_DRAW_MAIN`
  callback: 48 rects plus 48 glyphs. Not 96 objects. A focus change just
  invalidates the old and new key areas.
- **The tray lives on the screen, not in the app's container.** The container
  is a theme card, and its 2 px light-grey border is drawn *after* its children
  (`border_post`). On the white UI that's invisible, but it framed the grey
  tray in a white line (Peter, first hardware run). On the screen, the tray
  draws above that border; the border elsewhere is unchanged.

### 5.2 Two levels: tile select, then key select

**Tile select ("macro" mode)**

| Button | Action |
|---|---|
| D-pad | move between the 8 tiles; clamped, no wrap |
| A | enter the tile with its **centre key** selected (`G`, `K`, `S`, `⏎`, `2`, `5`, `8`, `0`) |
| B | backspace; hold repeats |
| Start | space |
| Select | menu (§6), opened on release (5.5) |

**Key select (inside a tile)**

| Button | Action |
|---|---|
| D-pad | move between the tile's keys, **clamped at the tile edge** |
| A | type the key, then back to tile select **on the origin tile**, at once, on the press. **Hold A and the key repeats:** after 0.4 s the focus goes back onto it and it repeats every 250 ms (the same character it first typed; 150 ms was "a bit too fast"); letting go returns to the origin. Any other button within the 0.4 s cancels the repeat, so typing that rolls into the next press is unaffected (Peter asked, 2026-12-01) |
| B | back to tile select without typing |
| Start | space, then back to tile select on the origin tile |

### 5.3 The origin rule

Whenever the keyboard opens, and **after every typed character**, focus returns
to the **origin tile: R T Y / F G H / V B N**. So every key always has the same
path, and muscle memory builds up. Peter's example: **P = Right, Right, A, Left,
Up, A.** Two Rights reach the P tile, A lands on ⏎ in the centre, Left goes to
`:`, Up goes to `P`, A types it.

Clamping (rather than wrapping) inside a tile is what makes this work blind:
pressing Left twice from the centre still lands on the left column, so
over-pressing is harmless.

### 5.4 Special keys

- **Shift** has four states (`NK_SHIFT_*` in `notes_kb.h`). Tapping it goes
  off → on → caps lock → off.
  - **On:** capitals *and* the symbol layer below, for one key. Glyph: a
    solid arrow.
  - **Caps lock:** capitals until it's tapped again. Numbers stay numbers. Glyph:
    a solid arrow on a bar.
  - **Auto:** armed by auto-capitals, for one capital letter, with no symbols,
    so a `3` at the start of a line stays a `3`. Glyph: a solid arrow.
  - **Off:** a hollow arrow. The keys show capitals whenever Shift is on,
    locked or auto.
- **Auto-capitals:** Shift arms itself at the start of the title, at the start
  of every new line, and after a sentence end plus a space: `. `, `! ` or `? `
  (`note_autocap_here`). Tapping Shift while it's auto-armed turns it off and
  keeps it off at that spot. (The first draft also had Backspace cancel it.
  Built: Backspace doesn't, so deleting back to a sentence start re-arms it,
  as on a phone.)
- **Shifted characters:** without these the layout has no apostrophe, so `I'm`
  and `don't` couldn't be typed. Shift changes these keys:

  | Key | 1 2 3 4 5 6 7 8 9 0 | `,` | `.` | `-` | `:` |
  |---|---|---|---|---|---|
  | + Shift | `! @ # $ % ^ & * ( )` | `'` | `"` | `/` | `;` |

  The number row follows a US keyboard so it can be guessed. `!` and `?`
  don't change.
- **← → ↑ ↓ keep you in key select**, because cursor moves come in runs, and
  **holding A on one repeats it** (the menus' 400 ms / 150 ms timing). Every
  other key, Shift included, returns you to the origin tile. Holding B in tile
  select repeats backspace the same way.
  - The first hardware run saw no repeat on A. The logic repeats correctly in
    a host replay at the device's loop rate. The likely cause is this board's
    A contact chattering mid-hold (project_button_handoff_gate): one bounce
    read as a release cancelled the hold and restarted the 400 ms wait.
  - Fix: a "release" shorter than 40 ms (`NK_CHATTER_US`) is a bounce. The hold
    goes on, and the contact closing again isn't a new press. A gap is measured
    when the button closes again, so a loop that missed the gap can't turn a
    real release into a bounce. Any other button ends the hold at once.
  - **Confirmed on hardware** (second run, 2026-12-01): the cursor-key repeat
    works.
- **⏎, ↑, ↓:** see §4.3.

### 5.5 Select: tap vs hold

- **Tap:** Select opens the menu **on release**.
- **Hold on its own for 0.45 s:** the keyboard closes at once, while Select is
  still held, the same as the menu's `Hide Keyboard`; letting go afterwards
  does nothing. 0.45 s is Music's Select-hold (`SELECT_HOLD_JUMP_MS`), so the
  two feel alike. (Peter, 2026-12-02.) While naming a folder, Select does
  nothing, held or tapped (3.5).
- **Any other button held with Select** makes it neither: no menu on release,
  no hide. That button does what it always does.
- A Select already down when the keyboard comes up (or when a menu closes)
  counts as neither.
- **The Select+A chord is gone** (Peter, 2026-12-02). It typed a key and stayed
  on it, for `ll` or `!!!`; holding A on the key (5.2) does that more smoothly.
  A with Select held is now just A.

### 5.6 Closing the keyboard

B is backspace in tile select, so closing goes through Select: **hold it**
(5.5), or tap it for the menu, where **`Hide Keyboard` is the first row**
(Select, then A). That returns to line select
on the same line. Leaving the note (B in line select) saves.

- The menu uses the shared menu look (`draw_options_list`, the yellow accent,
  `A: Select` / `B: Back`). While it's open, the tray steps aside and the
  bottom bar comes back for the hints.
- B in the menu returns to typing. In phase 5, `Hide Keyboard` is its only row;
  phase 6 adds the note's own rows (§6).

### 5.7 Input layer (for the v6 keyboards)

Every input source produces the same **edit ops**: `INSERT(codepoint)`,
`BACKSPACE`, `NEWLINE`, `CARET_LEFT/RIGHT`, `LINE_UP/DOWN`, `SHIFT`. The
on-screen keyboard is one producer. A USB or Bluetooth keyboard (§9) becomes a
second producer, and the editor doesn't change.

---

## 6. Menu (Select)

The shared menu list (`ui_menu_list_create`, `ig_menu_item_t`), sized
**exactly** to its row count (see the menu-row-caps memory). The selected row
uses the Notes yellow `0xFFE45C` (the per-app accent, like `IG_MENU_ACCENT`).
The hints are the existing menus' `A: Select` / `B: Back` (mockup 6).

| Where | Rows |
|---|---|
| Picker, Select on a note | `Archive` (`Unarchive` inside Archive), `Move to Folder ->`, `Delete` |
| Picker, Select on a folder | `Rename`, `Archive` (`Unarchive`), `Move to Folder ->`, `Delete` |
| Picker, Select on the `+` cell or the Archive's own card | nothing, and `Select: Menu` is hidden (Decisions, 2026-12-02) |
| Editor, Select | `Hide Keyboard` (only while it's up), `Archive Note` (`Unarchive Note` inside Archive), `Move to Folder ->`, `Delete Note` |

- **`Move to Folder ->`** is left out when there's nowhere to move to (a root
  with no folders but the Archive).
- **A new note nobody has typed into** isn't on the card and won't be, so the
  editor's menu offers only `Delete Note` (and `Hide Keyboard`). That drops the
  note without asking, since there's nothing to lose.
- **Select** opens the menu on a press in the picker and in line select; while
  typing it's a Select tap, on release (§5.5).

### 6.1 As built (2026-12-02, not HW-tested)

- **Delete asks first.** The body shows two centred rows at y = 40 (the middle
  of the 9-row body):
  - the question in black: `Delete this note?` / `Delete this folder?`
  - the item's title in grey, marqueed when it's long

  The bar reads **`A: Delete` / `B: Cancel`** (47 + 46 px). Cancel goes back
  to where you were.
- **A folder that isn't empty is asked a second time,** naming what goes with
  it:
  - `Delete 12 notes too?` or `Delete 3 files too?`, or both:
    `Delete 12 notes + 3 files?` (143 px at 999 + 999, inside the 150)
  - The counts are deep (`notes_fs_count_contents`), because delete removes
    everything below, while a folder card's `4 notes` only counts the notes
    directly inside. "Files" are anything else a computer put there, such as
    pictures.
  - Dot-files (`.DS_Store`) and empty subfolders don't count: a folder holding
    only those is asked once.
- **`Move to Folder ->`** is a menu page (`notes_fs_move_targets`), with B
  stepping back to the item menu like every `... ->` page:
  - It lists `/notes` first, then every folder in tree order: case-insensitive,
    with a folder's subfolders before its next sibling (`Life`,
    `Life/Recipes`, `Life (2)`).
  - It leaves out the Archive and everything in it, the folder the item is
    already in, and, for a folder, the folder itself and everything below it.
  - A `#` in a folder name is doubled for the row, because the menu list draws
    with LVGL recolor on, where a single `#` starts a colour command.
- **Rename** reuses the 3.5 naming flow, on the folder's own card:
  - The renamed card leads the body for the duration, because the keyboard
    covers the page's third card.
  - The field starts as the folder's current name, caret at the end.
  - ⏎ renames (an empty name does nothing), and B on an empty name cancels:
    hold B to clear the name, then tap B.
  - A clash takes ` (2)`, and at `/notes` the name `Archive` is reserved
    (`notes_fs_rename_folder`).
- **From the editor:**
  - Archive and Move save the note first.
  - Archive, Move and Delete then close the editor, back to the list with the
    cursor on the row the note had.
  - A switch-off or low battery inside any of these screens still runs lights
    down → save → power off.
- **After any change** the list is re-read with the cursor on the row the item
  had, so the next item takes it.
  - When a change inside the Archive prunes away the folder on screen,
    `notes_fs_existing_dir` backs up to the nearest folder still there.
  - The cursor then lands on the item, if it came out there (an unarchive to
    `/notes`), or else on the `+` cell.
- **Failures** take the whole bar:
  - In the picker, `Archive failed`, `Unarchive failed`, `Move failed`,
    `Delete failed` or `Rename failed` (up to 79 px; it won't fit beside
    `Start: Sort`, so that hint is blanked).
  - In the editor the same messages sit beside `B: Back`. A save that fails
    first reads `Save failed`.
- **Stack:** the item menu's strings and the editor's Move buffers are on the
  heap, and the picker's helpers are `noinline`. Inlined, they had put
  `run_notes_app`'s frame at 2968 B for the whole session; it's 432 B now, and
  the deepest Notes chain is about 3.5 KB of the 8 KB stack.

---

## 7. System integration

- **Launcher slot:** `APP_NOTES = 4`, **right after Photos** (Peter,
  2026-12-01). Steps → 5, G-Meter → 6, Cart → 7, Transfer → 8, Settings → 9,
  `APP_COUNT` → 10. Inserted, not appended, on purpose; the same call Peter made
  for Cart (see the hidden-apps-16bit memory). One boot per card reads a stale
  `last_used_app` and hidden-apps bits shifted by one app, then re-saves. The
  mask clamp `(1u << APP_COUNT) - 1` becomes `0x3FF`, which still fits the
  16-bit two-byte field. **Do not touch offset 281.**
- **Tables to extend:** `launcher_app_names[]` (`"Notes"`), the launcher
  label/hint/`fallback_col` (`0xF2B01E`, inside the icon's gradient) and icon
  wiring in `sd.h`; `embed(launcher_icon_notes_png "${IMG_DIR}/notes.png")` in
  `tools/embed_pngs.cmake`; a `hide_app_rows[]` row in `settings_app.h`. Hide
  Apps goes to 9 rows, still one screen.
- **Dispatch (`main.c`):** `if (chosen == APP_NOTES) { donate_game_ram_to_heap(); run_notes_app(); while (1) ...; }`.
  Header-only `notes_app.h`, like the other apps.
- **RAM:** the Steps / G-Meter trick of reusing the idle GB framebuffers as
  LVGL's buffers. The note buffer and the folder listing live on the heap (game
  RAM is donated). Nothing big in `.bss`.
- **Power:** power held and the watchdog armed for the whole session, like
  every app. Switch-off and low battery save first (§2.4).
  `night_profile_tick(true)` runs on the battery tick (`nu_poll_system`), as
  in `main.c`, so day/night brightness switches while Notes is open (built
  2026-12-02).
- **Idle:** follow the system idle check-in. Saving comes before any sleep.
  **Not built**: Notes never sleeps or dims today. To be decided in the
  phase 6 hardware pass (see Decisions, open).

---

## 8. Host tests

**Run `tools/notes_host/run_tests.sh` after any change to `notes_model.h` or
`notes_fs.h`.** It takes a few seconds and exits 1 on a failure.

- **`notes_model.h`** is pure C, with no LVGL, FatFs or hardware. It holds:
  - the line buffer and its edit ops (`note_apply`, the one entry point for
    every input source)
  - UTF-8 stepping
  - `@` date parse/format, weekday, ordinals and date-editor stepping
  - filename sanitising and `(2)` collision naming
  - auto-capitals and the Shift map
  - the picker list and both sorts
- **`notes_kb.h`** is the keyboard's logic, also pure C: tiles, the origin
  rule, clamping, the Shift states, auto-capitals with the veto, Select tap vs
  Select held, and the B / A hold repeats. The caller passes in button levels and
  the time; every effect goes out through one `apply()` callback, so the
  editor and the folder-name field each decide what an op means. The test
  plays Peter's "P = Right, Right, A, Left, Up, A" and the rest key by key.
- **`notes_fs.h`** is the FatFs layer: list, read, crash-safe save, recovery,
  folders, move, delete, archive/unarchive with merge, and the sort pref. It
  also holds the item menu's helpers (§6.1), all tested:
  - the Move list, with its tree order and every exclusion
  - the deep counts for the Delete question
  - backing up from a folder the Archive pruned away
- **The test** compiles both against the firmware's own FatFs (project
  `ffconf.h` and the vendored creation-date delta) on a 16 MB RAM disk, with
  ASan + UBSan. Beyond the per-rule checks it runs:
  - a 200k random-op fuzz of the editor, checking every invariant after each
    op plus a save/load round trip
  - a 400-step random archive / unarchive / move / re-save shuffle that must
    end with the exact same set of notes by content
- **Word wrap is not in the model:** the editor breaks rows with LVGL's own
  `_lv_txt_get_next_line()`, so its rows match what a wrapped label would
  draw.

---

## 9. Later

- ~~**USB keyboard** (v6 OTG host) and **Bluetooth keyboard** (HID host on the
  ESP32), both through the §5.7 op layer.~~ Built 2026-12-04 (phase 7):
  - **Shared parser** `kb_hid.h`: 8-byte HID boot reports -> key events (US
    layout, Shift, Caps Lock, 450/40 ms repeat; Ctrl/Alt/GUI chords type
    nothing). Tests: `tools/kb_host/run_tests.sh`.
  - **Glue** `ext_keyboard.h`. USB: Notes turns port 0 from device into host at
    run time (`stdio_usb_deinit`, `tud_deinit`, `tusb_rhport_init` HOST), so USB
    serial is gone until the reboot Notes exits with. Host sources are added
    by hand in CMakeLists.txt (linking `tinyusb_host` would compile USB serial
    out). BT: ESP Classic HID host (link 0x26-0x28, ESP 1.63), one remembered
    keyboard in `/settings/bt_keyboard.bin`, SSP passkey shown on screen.
  - **Notes:** editor Select menu -> `Keyboard ->` (USB Keyboard / paired BT
    keyboard / Pair Bluetooth Keyboard / Forget Keyboard). Typing on a
    keyboard hides the on-screen tray; A brings the tray back, B finishes.
    With a keyboard connected the tray never comes up by itself: not on a new
    note, not on A on a line, not on the way back from `Keyboard ->`.
  - Real v6 USB needs the ESP's USB_5V boost command, so `ENABLE_USB_KEYBOARD`
    is on for the mockup only.
- **Markdown:** `#` headings drawn bigger, and `- [ ]` / `- [x]` drawn as
  checkboxes that A toggles. That's the to-do list. Files stay plain text.
  Markdown needs `[` and `]`, which the keyboard doesn't have yet.
- **To-do sync** with "Tasktic" (TickTick?) over Wi-Fi or BT via the ESP. Big:
  HTTPS, auth, conflict handling.
- **Propping it up** for typing ("on a stand or something?", 2026-08-28): an
  accessory/mechanical question, not firmware. More relevant once physical
  keyboards land.

---

## Decisions (2026-12-01)

Peter's answers to the first draft, all folded into the sections above:

1. **Closing the keyboard:** Select → menu → `Hide Keyboard` (first row).
   **← → ↑ ↓ stay in their tile**; every other key returns to the origin.
2. **Title:** 10 px, **faux bold with no added flash** (§4.1). Not 28 px or
   20 px.
3. **Shifted characters:** as in the §5.4 table.
4. **Auto-capitals:** yes.
5. **Keyboard replaces the bottom bar** while it's up: yes.
6. **Selected line:** yellow highlighter `0xFFE45C`.
7. **Picker:**
   - Folders show an item count.
   - The top bar always reads `Pico Pal`, inside folders and notes too
     (changed 2026-12-02; it used to show the folder name).
   - **Start = sort** and **Select = item menu** (swapped from the pages),
     hinted **`Select: Menu` (left) / `Start: Sort` (right)**, in the
     buttons' physical order. The first wording, `Start: Sort Date`, didn't fit
     the bar's 122 px (§3.3).
8. **Editor:**
   - Hints `A: Edit` / `B: Back`.
   - A new note gets today's date automatically.
   - No "today" shortcut in date edit.
   - The `@` date stays **grey**. Red was tried and rejected the same day.
9. **Unarchive** goes back to the original folder.

Icon, revised the same day: **no red margin line**, and the pad is 4 px
shorter.

New questions found while building go here, with a proposal each.

### Decided 2026-12-02 (from the audit; Peter: "go with your suggestions")

1. **Day/night brightness inside Notes:** `night_profile_tick(true)` on the
   battery tick, the way `main.c` does it. Late-night journaling is a real
   use. Built (§7).
2. **Select on the Archive card:** does nothing, and `Select: Menu` is
   hidden, as on `+`. Rename, Archive and Move don't apply to it, and Delete
   would wipe the whole archive. Built (§6).

### Open

1. **Idle in Notes.** Notes never sleeps or dims, so a note left open keeps
   the screen on until the battery dies (the autosave keeps the text safe).
   *Proposal (accepted for now):* decide in the phase 6 hardware pass. The
   cheapest version is the Music always-on dim-on-idle; a sleep would save
   first.
2. **Phase 6 wording, mine, for Peter to approve on the device:**
   - the Delete questions `Delete this note?` / `Delete this folder?` /
     `Delete 12 notes too?`
   - `/notes` as the Move list's top row
   - the `... failed` messages

   All are measured to fit; none is in a mockup yet.
