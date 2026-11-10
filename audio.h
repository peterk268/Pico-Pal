#define DAC_I2C_ADDR 0b0011000

// Without MCLK, the TLV320DAC3101 can derive its internal clocks from BCLK, but this requires careful PLL configuration. With MCLK, the clocking is more straightforward and flexible. For simplicity and better compatibility.
// MCLK use is cleaner and more robust, need additional pin tho but that's fine.
// Without MCLK, headphone detect doesn't work for some reason.
#define USE_MCLK 1
#if ENABLE_DRC
#define DAC_MCLK_FS_RATIO 384 // 384×Fs MCLK: MDAC=3, DOSR=128 → 384 DSP cycles/sample (RC=12 for PRB 25)
#else
#define DAC_MCLK_FS_RATIO 256 // 256×Fs MCLK: MDAC=2, DOSR=128 → 256 DSP cycles/sample
#endif
#if USE_I2S_32BIT
#define DAC_BCLK_FS_RATIO 64  // 32-bit I2S: 64 BCLKs per stereo frame
#else
#define DAC_BCLK_FS_RATIO 32  // 16-bit I2S: 32 BCLKs per stereo frame
#endif

#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
#include "startup_chime.h"   /* power-on chime PCM (mono s16 @ 44100) */
/* Playback trim for the chime, Q8 (256 == the table's own level). The table is
 * mastered near full scale so it keeps its headroom on disk; this is the knob
 * to turn if the power-on beep is too loud or too quiet on hardware. */
#ifndef STARTUP_CHIME_GAIN_Q8
#define STARTUP_CHIME_GAIN_Q8 60
#endif
#endif

uint16_t current_volume_level = 0;
#if ENABLE_ESP
// Q8 amplitude gain (256 == unity, 0 == silence) applied to PCM sent over BT.
// Over Bluetooth the DAC that normally does volume is powered off, so read_volume()
// folds the volume pot into this software gain instead. Read by the BT audio tee
// (gb_bt_audio_push() below for GBC, mp3.h for Music). See [[project_bt_audio_plan]].
volatile uint16_t g_bt_gain_q8 = 256;
// g_bt_streaming ("BT owns the audio path") now lives in global.h -- read_volume()
// below needs it, and so does the top bar's BT indicator over in sd.h, which is
// included earlier than this file.
#endif
bool is_muted = false;
bool headphones_present = false;
bool prev_headphones_present = false;
#if ENABLE_HEADSET_BUTTONS
// True only for a TRRS headset (mic contact present, P0 R67 D6-D5 == 11) — the
// only kind that can carry an inline remote. Gates the whole button poll.
bool g_headset_has_mic = false;
#endif
bool audio_pause_active = false;
static uint8_t *vol_lut_spk = NULL;
static uint8_t *vol_lut_hp  = NULL;
void set_volume(uint8_t l_volume, uint8_t r_volume);
void dac_i2c_write(uint8_t page, uint8_t reg, uint8_t data);
void dac_i2c_read(uint8_t page, uint8_t reg, uint8_t *data, size_t length);
void set_3d(uint8_t msb_3d, uint8_t lsb_3d);

// Audio output mode enum and extern (defined here, instantiated in mp3.h)
typedef enum { AUDIO_AUTO = 0, AUDIO_SPK_HP } audio_output_mode_t;
extern audio_output_mode_t audio_mode;

#define ADC_MIN_CLIP   4     // below this → treat as 0
#define ADC_MAX_CLIP   4050   // above this → treat as full scale
#define DAC_MAX_VOL_SPK 92  // 127 is max, 92 is unity 0dB
#define DAC_MAX_VOL_HP  92  //100 // 127 is max
#define ANALOG_GAIN     115 // 127 max, full pass through.. 110 nice with 92 same max dB as my prev combo of 80 DAC and 127 Analog -- -8.4dB, 115 at -6dB
#define MUTE_THRESH     1
#define UNMUTE_THRESH   12
#define USE_LINEAR_VOLUME_SCALING 0
#define RAMPED_AUDIO_EXPONENT 0.4f // if this is changed you need to change the unmute threshold.

// Human audible reaction time is ~160ms, so we'll stay under this value for headphone detection polling.
// We'll stay well under for volume polling too for smoother volume changes.
// Who knows what kind of drugs people will be on to reduce that reaction time.
#define VOL_POLL_US        100000  // 100ms = 10Hz
#define HP_POLL_US         100000  // 100ms = 10Hz

#define VOL_LUT_SIZE 256

uint8_t g_analog_gain = ANALOG_GAIN;  // runtime-editable analog gain ceiling
bool    g_3d_enabled  = true;          // mirrors set_3d(0x15,0x00) called in setup_dac

// Channel mode (user pref) vs g_mono_audio (what the hardware is actually doing).
// CH_AUTO is for people who don't like the built-in speakers' narrow stereo: the
// two drivers sit only ~70mm apart, so the stereo image is cramped rather than
// wide, and folding it to mono can just sound better. Headphones (and BT, an
// external sink) still get the real image. Resolved by apply_channel_mode().
typedef enum { CH_STEREO = 0, CH_MONO = 1, CH_AUTO = 2, CH_MODE_COUNT } channel_mode_t;
channel_mode_t g_channel_mode = CH_STEREO;
bool    g_mono_audio  = false;         // effective state: true = (L+R)/2 to both channels
void apply_channel_mode(void);         // re-resolves g_mono_audio from g_channel_mode

// DAC data-path setup (page 0, reg 0x3F): D7/D6 power L/R DAC, D5-D4 pick the
// LEFT DAC's source, D3-D2 the RIGHT DAC's, D1-D0 = volume soft-step (00).
// 01 = "own" channel, 11 = the (L+R)/2 mono mix, so mono is a free hardware
// downmix — no per-sample CPU work on the decode path. See apply_channel_mode().
#define DAC_DATAPATH_STEREO  0xD4   // 1101 0100: L<-L, R<-R
#define DAC_DATAPATH_MONO    0xFC   // 1111 1100: L<-(L+R)/2, R<-(L+R)/2

// ========== EQ Presets & Speaker Gain ==========
typedef enum { EQ_FLAT=0, EQ_BASS_PLUS, EQ_TREBLE_PLUS, EQ_V_CURVE, EQ_VOCAL, EQ_PRESET_COUNT } eq_preset_t;
typedef enum { SPK_GAIN_6DB=0, SPK_GAIN_12DB, SPK_GAIN_18DB, SPK_GAIN_24DB } spk_gain_t;

eq_preset_t g_eq_preset = EQ_FLAT;
spk_gain_t  g_spk_gain  = SPK_GAIN_12DB;

// PRB 25 signal chain (datasheet Figure 6-11): biquad A of BOTH channels is the
// 3D difference-path filter ((L-R) -> BQA_L -> BQA_R -> 3D PGA -> mixed back),
// NOT the main signal path. The main path per channel is BQB->BQC->BQD->BQE->BQF,
// so EQ must start at BQB — writing BQA only colors the stereo side signal (and
// does nothing at all when 3D is off), which made shelf presets inaudible.
// PRB 11 (no 3D) keeps all six biquads in the main path, so BQA is correct there.
#if ENABLE_DRC
#define DAC_L_EQ_BASE     0x0C   // L channel, main-path BQB starts at Page 8 reg 0x0C
#define DAC_R_EQ_BASE     0x4C   // R channel, main-path BQB starts at Page 8 reg 0x4C
#else
#define DAC_L_EQ_BASE     0x02   // L channel, BQA starts at Page 8 reg 0x02
#define DAC_R_EQ_BASE     0x42   // R channel, BQA starts at Page 8 reg 0x42
#endif
// 3D PGA gain regs are at 0x40-0x41 on Page 8 — don't overwrite them.

#if ENABLE_EQ
#define EQ_CHAN_BYTES     20   // 2 stages × 5 coefficients × 2 bytes (first two main-path biquads)

// [preset][fs_idx 0=44100 1=48000][20 bytes: 2 stages × 10 bytes]
// Format: Q1.15 fixed-point (value = int16/32767, range [-1.0, +1.0])
// Per stage: N0H,N0L, N1H,N1L, N2H,N2L, D1H,D1L, D2H,D2L (MSB first)
// Chip implicit scaling: N1 = b1/2, D1 = -a1/2, D2 = -a2  (chip multiplies back)
// All-pass stage: N0=0x7FFF, rest=0x0000
// Boost filters overflow Q1.15 (b0n > 1.0), so all presets use CUT-based designs,
// and eq_makeup_half_db[] below adds loudness-matching digital gain so a preset
// "boosts its focus" instead of just sounding quieter:
//   Bass+   = high-shelf CUT -6dB @ 2kHz   Q=0.707  → treble cut, bass stands out
//   Treble+ = low-shelf  CUT -6dB @ 800Hz  Q=0.707  → bass cut, treble stands out
//   V-Curve = peaking CUT -5dB @ 800Hz Q=1 + peaking CUT -5dB @ 3kHz Q=1  → wide mid scoop
//   Vocal   = low-shelf CUT -5dB @ 300Hz + high-shelf CUT -4dB @ 5kHz  → vocal range prominent
// (Regenerate with RBJ cookbook formulas; verify DC/Nyquist gains by hand.)
#define AP 0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00  // all-pass stage
static const uint8_t eq_coeffs[EQ_PRESET_COUNT][2][EQ_CHAN_BYTES] = {
  // EQ_FLAT
  {{ AP, AP }, { AP, AP }},
  // EQ_BASS_PLUS: high-shelf CUT -6dB @ 2kHz Q=0.707  (2nd stage = all-pass)
  { { 0x44,0xC0, 0xCB,0x73, 0x2A,0xA5, 0x6A,0x6B, 0xA4,0xDF, AP },
    { 0x44,0x5F, 0xCA,0x77, 0x2C,0x14, 0x6C,0x28, 0xA2,0x50, AP } },
  // EQ_TREBLE_PLUS: low-shelf CUT -6dB @ 800Hz Q=0.707  (2nd stage = all-pass)
  { { 0x7C,0x7A, 0x8B,0xF5, 0x6C,0xAE, 0x73,0xC7, 0x96,0x4F, AP },
    { 0x7C,0xC2, 0x8B,0x02, 0x6E,0x23, 0x74,0xC3, 0x94,0xA7, AP } },
  // EQ_V_CURVE: stage 1 = peaking CUT -5dB @ 800Hz Q=1.0, stage 2 = peaking CUT -5dB @ 3kHz Q=1.0
  { { 0x7C,0x0D, 0x89,0xCB, 0x71,0xE7, 0x76,0x35, 0x92,0x0C, 0x73,0xDF, 0xA4,0xBD, 0x54,0xB2, 0x5B,0x43, 0xB7,0x6F },
    { 0x7C,0x5A, 0x88,0xFF, 0x72,0xF8, 0x77,0x01, 0x90,0xAE, 0x74,0x9D, 0xA1,0xC9, 0x57,0x59, 0x5E,0x37, 0xB4,0x0B } },
  // EQ_VOCAL: stage 1 = low-shelf CUT -5dB @ 300Hz, stage 2 = high-shelf CUT -4dB @ 5kHz
  { { 0x7E,0xE3, 0x84,0x6F, 0x78,0x6A, 0x7B,0x89, 0x88,0xA2, 0x5A,0x43, 0xD5,0xC4, 0x1D,0xDC, 0x48,0x27, 0xCC,0x0B },
    { 0x7E,0xFA, 0x84,0x13, 0x79,0x04, 0x7B,0xE6, 0x87,0xF4, 0x59,0x7F, 0xD2,0x8F, 0x20,0x3B, 0x4C,0x88, 0xC8,0x19 } },
};
#undef AP

// Loudness-match makeup gain per preset, in 0.5dB DAC digital-volume steps.
// Computed as the preset's broadband loudness loss under an A-weighted pink
// program spectrum (fs=44100), so each preset keeps the perceived volume of
// Flat: the focus band ends up louder instead of everything else just quieter.
// Only takes effect once apply_eq_preset() has written the preset to the DAC;
// set_volume() clamps the post-makeup total at 0dB so it can't digitally clip.
static const uint8_t eq_makeup_half_db[EQ_PRESET_COUNT] = {
    0,  // Flat
    2,  // Bass+   +1.0dB
    5,  // Treble+ +2.5dB
    5,  // V-Curve +2.5dB
    2,  // Vocal   +1.0dB
};
static uint8_t g_eq_makeup_active = 0;  // 0.5dB units, set by apply_eq_preset()

#if ALLOW_48KHz_PERFECT_PITCH
static inline int eq_fs_idx(void) { return enabled_48khz ? 1 : 0; }
#else
// No clock switch (fractional dividers): pick the EQ coefficient set from the live I2S rate.
static inline int eq_fs_idx(void) { return (i2s_config.sample_freq >= 48000) ? 1 : 0; }
#endif

void apply_eq_preset(eq_preset_t preset) {
    if (preset >= EQ_PRESET_COUNT) preset = EQ_FLAT;
    g_eq_preset = preset;
    const uint8_t *c = eq_coeffs[preset][eq_fs_idx()];

    // The DAC's coefficient RAM is LOCKED while the DAC is running, so plain
    // writes during playback are silently dropped (this used to leave the EQ
    // stuck at the all-pass coeffs loaded before power-up — i.e. silently flat).
    // Adaptive/double-buffer mode (enabled in setup_dac) fixes it:
    // per datasheet Table 6-12, writes to the page-8 (buffer-A) addresses are
    // auto-routed to whichever buffer is NOT currently in use, regardless of D1.
    // So: write both filter stages (20 bytes, starting at the first MAIN-PATH
    // biquad — BQB under PRB 25, see DAC_L_EQ_BASE note) to the inactive buffer...
    for (int b = 0; b < EQ_CHAN_BYTES; b++) dac_i2c_write(8, DAC_L_EQ_BASE + b, c[b]);
    for (int b = 0; b < EQ_CHAN_BYTES; b++) dac_i2c_write(8, DAC_R_EQ_BASE + b, c[b]);
#if EQ_DEBUG_READBACK
    // While running in adaptive mode, host reads hit the same not-in-use buffer
    // the writes above went to, so this readback verifies the writes landed.
    // Must happen BEFORE the switch below (after it, reads hit the other buffer).
    uint8_t dbg_r1_pre = 0xEE, dbg_rb[4] = {0xEE, 0xEE, 0xEE, 0xEE};
    dac_i2c_read(8, 0x01, &dbg_r1_pre, 1);
    dac_i2c_read(8, DAC_L_EQ_BASE, dbg_rb, 4);
#endif
    // ...then switch buffers at the next sample boundary (glitch-free; D0 self-clears).
    dac_i2c_write(8, 0x01, 0x05);  // page 8 reg 1: D2=1 adaptive | D0=1 buffer switch
#if EQ_DEBUG_READBACK
    sleep_ms(2);  // > 1 sample frame, switch should have occurred and D0 self-cleared
    uint8_t dbg_r1_post = 0xEE;
    dac_i2c_read(8, 0x01, &dbg_r1_post, 1);
    printf("[EQ] preset=%d fs=%d reg1 pre=0x%02X post=0x%02X wrote=%02X%02X%02X%02X read=%02X%02X%02X%02X\n",
           preset, eq_fs_idx(), dbg_r1_pre, dbg_r1_post,
           c[0], c[1], c[2], c[3], dbg_rb[0], dbg_rb[1], dbg_rb[2], dbg_rb[3]);
#endif
    // Re-apply the current volume so this preset's loudness-match makeup gain
    // takes effect (or is removed when switching back to Flat).
    g_eq_makeup_active = eq_makeup_half_db[preset];
    set_volume(current_volume_level, current_volume_level);
}
#else
static inline void apply_eq_preset(eq_preset_t preset) { g_eq_preset = preset; }
#endif


void set_spk_driver_gain(spk_gain_t gain) {
    if (gain > SPK_GAIN_24DB) gain = SPK_GAIN_24DB;
    g_spk_gain = gain;
    uint8_t v = 0x04 | ((uint8_t)gain << 3);  // bit2=unmute, bits[4:3]=gain
    dac_i2c_write(1, 0x2A, v);
    dac_i2c_write(1, 0x2B, v);
}

void detect_headphones() {
    uint8_t data;
    dac_i2c_read(0, 0x43, &data, 1);
    headphones_present = (data & 0x60) != 0;
#if ENABLE_HEADSET_BUTTONS && HS_BUTTON_DEBUG
    // EXPERIMENT: does R67 move when a key the press comparator ignores is held?
    // The type bits are derived from the mic-line impedance, which 240R/470R do
    // change — if they flip 11 -> 01 that is the trigger the press flag never
    // gives us, and one muted hs_sar_read_raw() on it could then separate the two
    // keys. Hold each key for ~1s (this only runs at the 10Hz HP poll) and watch:
    //   type unchanged at 11  -> the impedance change isn't visible here either;
    //                            clicks are the only mechanism, stop digging.
    //   type flips to 01/00   -> promising, AND it means the g_headset_has_mic
    //                            gate in hs_button_poll() would eat those presses.
    static uint8_t prev_r67 = 0xFF;
    if (data != prev_r67) {
        printf("[HS] R67=0x%02X type=%u%u\n", data, (data >> 6) & 1, (data >> 5) & 1);
        prev_r67 = data;
    }
#endif
#if ENABLE_HEADSET_BUTTONS
    // D6-D5: 01 = headset without mic (plain TRS), 11 = headset WITH mic (TRRS).
    // Only the latter can have an inline remote, and it's what gates every extra
    // I2C read the button poll does — a plain pair of headphones costs nothing.
    g_headset_has_mic = (data & 0x60) == 0x60;
#endif
}

#if ENABLE_DRC
// DRC Control Registers (Page 0). Layout verified against SLAS666B (Oct 2018)
// tables 6-79/6-80/6-81 -- the previous comment here had CTRL1's enables and
// CTRL2/CTRL3's fields wrong, and the constants matched the wrong layout:
//   0x44 = DRC Ctrl 1: D7 rsvd | D6=enable LEFT | D5=enable RIGHT
//                      | D4-D2=threshold (000=-3dB .. 111=-24dB, 3dB steps)
//                      | D1-D0=hysteresis (00=0dB .. 11=3dB)
//   0x45 = DRC Ctrl 2: D7 rsvd | D6-D3=HOLD time (0000=disabled) | D2-D0 rsvd
//   0x46 = DRC Ctrl 3: D7-D4=attack rate | D3-D0=decay rate
// Speaker limiter: -12dBFS threshold, 1dB hysteresis (both a deliberate tuning
// choice -- TI's generic recommendation is the gentler -24dB/3dB).
//
// Three real bugs came out of the mismapping, all on the speaker path:
//   - 0x4D left D5 clear, so DRC ran on the LEFT CHANNEL ONLY. The right
//     speaker was unlimited -> channel imbalance on loud passages.
//   - CTRL2 0x82 wrote 1s into both reserved fields (D7 and D2-D0). Its hold
//     nibble landed on 0000, which happens to be what TI recommends, so the
//     only real damage was the reserved bits.
//   - attack/decay live in CTRL3, not CTRL2, so the intended "fast attack,
//     moderate decay" never got written: 0x00 is the FASTEST possible setting
//     for BOTH, which is exactly what the datasheet warns causes audible
//     artifacts ("high attack rates can cause audible artifacts"; "if the decay
//     rates are programmed too high, then sudden gain changes can cause
//     audible artifacts").
//
// Attack/decay are NOT TI's example values (0xB6). That example pairs slow
// rates with a -24dB threshold AND +12dB of digital makeup gain, so its DRC is
// a broad loudness leveler that only occasionally engages. This design is the
// other shape: digital volume tops out at unity (DAC_MAX_VOL_SPK 92 = -0.5dB,
// no makeup, and set_volume() clamps EQ makeup at 0dB), so the DRC here can
// only ever ATTENUATE -- it wants LIMITER time constants: fast enough to catch
// a peak, slow enough on release not to pump.
//
// RATE SCALING -- the datasheet PROSE is 10x small; the TABLES are right.
// Rate = BASE / 2^N, with attack BASE = 4 dB/sample (2^2) and decay
// BASE = 0.015625 dB/sample (2^-6). Both are exact powers of two, which is the
// tell. The rev-B changelog settles it outright: "Changed Page 0, Register 70,
// bit D3-D0 decay rate value for 0000 from DR = 1.5625e-3 to DR = 0.015625" --
// TI corrected that value UPWARD by 10x in Oct 2018, so the small one is the
// retracted reading. It also closes the range: decay endpoint 1111 =
// 0.015625/2^15 = 4.7683e-7 matches the quoted minimum on that base and no
// other. Every DERIVED figure in the prose -- both "recommended" values and the
// two enumerated attack endpoints -- carries the same decimal-exponent slip.
//
// So, per 12dB of gain change at 44.1kHz:
//   0x20 -> 0.27ms attack / 17.4ms decay   decay 0000 is the FASTEST of all 16
//                                          settings, and the reset default;
//                                          exactly what the warnings above are
//                                          about. (Was briefly set here on the
//                                          10x-small reading -- it is not 2.7/174.)
//   0x53 -> 2.2ms attack  / 139ms decay    this file's stated intent
//   0xB6 -> 139ms attack  / 1.11s decay    TI's example: an AGC, not a limiter
#define DRC_ATTACK_2MS   0x5   // 0.125 dB/sample  -> 12dB of reduction in 2.2ms
#define DRC_DECAY_139MS  0x3   // 1.9531e-3/sample -> 12dB released in 139ms
#define DRC_CTRL1_ON   0x6D   // enable BOTH channels | threshold -12dBFS (011) | hysteresis 1dB (01)
#define DRC_CTRL1_OFF  0x0D   // both enables clear | threshold + hysteresis preserved
#define DRC_CTRL2      0x00   // hold disabled (TI: "set to 0 to minimize audible artifacts")
#define DRC_CTRL3      ((DRC_ATTACK_2MS << 4) | DRC_DECAY_139MS)  // 0x53

void setup_drc(void) {
    dac_i2c_write(0, 0x44, DRC_CTRL1_ON);
    dac_i2c_write(0, 0x45, DRC_CTRL2);
    dac_i2c_write(0, 0x46, DRC_CTRL3);
}
void enable_drc(void)  { dac_i2c_write(0, 0x44, DRC_CTRL1_ON); }
void disable_drc(void) { dac_i2c_write(0, 0x44, DRC_CTRL1_OFF); }
#endif

// DRC and 3D are speaker-only voicing, but they live in the DAC digital path
// that BOTH outputs share -- there is one DAC per channel feeding the class-D
// amp and the headphone driver alike. So they can only ever follow the JACK,
// never audio_mode: in SPK+HP both outputs are live and headphones win, the
// same rule apply_channel_mode() resolves CH_AUTO with.
//
// Everything that changes either input re-runs this, because the two paths that
// used to own the decision both had holes that left the SPEAKER RUNNING WITH NO
// LIMITER:
//   - read_volume()'s jack-edge handler sat inside `if (audio_mode ==
//     AUDIO_AUTO)`, so in SPK+HP the state stayed frozen at whatever boot chose
//     -- boot with headphones in, and the speaker came up unlimited and dry.
//   - its unplug branch is additionally gated on !is_muted (don't power the amp
//     while muted). Unplugging at zero volume passed the edge with the DSP still
//     in its headphone state, and nothing ever restored it.
// Register writes are harmless while muted or while the amp is down, so this is
// deliberately NOT gated on either -- it just makes the state correct, and the
// mute/power logic decides separately when sound actually comes out.
void apply_speaker_dsp(void) {
#if ENABLE_ESP
    if (g_bt_streaming) return;   // codec parked in soft reset -- see apply_channel_mode()
#endif
    if (headphones_present) {
#if ENABLE_DRC
        disable_drc();  // HP doesn't need compression -- preserve full dynamic range
#endif
        set_3d(0x00, 0x00);  // spatial widening distorts the headphone stereo image
    } else {
#if ENABLE_DRC
        enable_drc();
#endif
        set_3d(g_3d_enabled ? 0x15 : 0x00, 0x00);
    }
}

void mute_dac() {
    dac_i2c_write(0, 0x40, 0x0C); // Mute DAC
}
void unmute_dac() {
    dac_i2c_write(0, 0x40, 0x00); // Unmute DAC
}

void mute_drivers() {
    dac_i2c_write(1, 0x28, 0x00); // HP_L Driver muted
    dac_i2c_write(1, 0x29, 0x00); // HP_R Driver muted
    dac_i2c_write(1, 0x2A, 0x00); // SP_L Driver muted
    dac_i2c_write(1, 0x2B, 0x00); // SP_R Driver muted
}

void unmute_drivers() {
    dac_i2c_write(1, 0x28, 0x06); // HP_L Driver unmuted.. no 3d effect because it sounds bad
    dac_i2c_write(1, 0x29, 0x06); // HP_R Driver unmuted
    // bits 3-4 control gain. 00 = 6dB, 01 = 12dB, 10 = 18dB, 11 = 24dB
    set_spk_driver_gain(g_spk_gain); // SP_L and SP_R with configurable gain
}

void power_on_drivers() {
    if(headphones_present) {
        dac_i2c_write(1, 0x1F, 0b11010100); // Headphone drivers powered on
    } else {
        dac_i2c_write(1, 0x20, 0b11000110); // Class-D Amplifier powered on
    }
}
void power_off_drivers() {
    if(headphones_present) {
        dac_i2c_write(1, 0x1F, 0x00); // Headphone drivers powered off
    } else {
        dac_i2c_write(1, 0x20, 0x00); // Class-D Amplifier powered off
    }
}

#if ENABLE_HEADSET_BUTTONS
// MARK: - Headset inline-remote buttons (music only)
//
// The DAC's headset block (P0 R67, already armed for jack detection) also flags
// button presses on the mic contact: P0 R44 D5 is a sticky "a button went down"
// bit (cleared by reading it) and P0 R46 D5 is the live held state. That flag is
// BINARY — it says a key was pressed, never which one.
//
// So the three keys are told apart by COUNTING CLICKS, not by measuring them:
// 1 = play/pause, 2 = next, 3 = prev, dispatched once the burst goes quiet.
//
// Reading which key it was is a dead end on this part, and it was tried on
// hardware (2026-07-27) before settling for this — don't re-attempt it:
//   - The press comparator only trips on a near-short. Measured: the 0R
//     play/pause key raises the flag every time; the 240R and 470R keys never
//     raise it at all, so nothing even tells us to go and look.
//   - Making them trip needs a much larger MICBIAS series resistor to drag them
//     under the threshold, which in the same stroke squashes them into adjacent
//     SAR codes. The two requirements move in opposite directions; there is no
//     series value that satisfies both.
//   - Polling the SAR instead of the flag doesn't rescue it either: the only ADC
//     on that pin is the one behind "pin volume control", and its enable bit
//     (R116 D7) IS the volume hijack — it drives DAC volume from the pin, so a
//     0R key reads as +18dB. Each sample must therefore be bracketed by a mute,
//     which is affordable once per press but becomes a ~6% duty cycle of silence
//     at any poll rate fast enough to catch one.
// The one untested lever is whether R67's headset-type bits move when those keys
// are pressed (see HS_BUTTON_DEBUG in detect_headphones) — that would give the
// trigger the press flag doesn't, at which point a single muted SAR read on the
// trigger could classify the key. hs_sar_read_raw() is kept for that experiment.
//
// No interrupt pin is involved — the DAC's GPIO1 isn't routed to the RP2350, and
// TI explicitly supports polling these flags. This runs off the music loop's
// existing controls tick and only when a TRRS headset is actually plugged in.
typedef enum {
    HS_BTN_NONE = 0,
    HS_BTN_PLAYPAUSE,
    HS_BTN_NEXT,
    HS_BTN_PREV,
} hs_button_t;

// Click-and-hold gestures: hold the 2nd click to fast-forward, the 3rd to
// rewind. Unlike the click events this is a LEVEL, not an edge — it stays set
// for as long as the key is down, because the music loop feeds it into the same
// btn_right/btn_left hold-to-seek path the physical buttons use (adaptive step,
// repeat interval, per-codec seeking) rather than duplicating any of it.
typedef enum { HS_SEEK_NONE = 0, HS_SEEK_FWD, HS_SEEK_REV } hs_seek_t;
hs_seek_t g_hs_seek = HS_SEEK_NONE;

#define HS_BTN_POLL_US 30000  // 30ms: HW debounce is 16ms, presses are >100ms

// R116 during the measurement: D7=1 volume-by-pin (powers the SAR), D5-D4=00 no
// hysteresis, D2-D0=111 fastest throughput. D6 picks the SAR clock — MCLK when
// we have one (16.9MHz at 384fs => ~2.8kHz, ~0.36ms/conversion), else the
// internal RC oscillator (~1.4kHz, ~0.7ms). Settle covers two conversions.
#if USE_MCLK
#define HS_SAR_CTRL_ON   0xC7
#define HS_SAR_SETTLE_US 1000
#else
#define HS_SAR_CTRL_ON   0x87
#define HS_SAR_SETTLE_US 2000
#endif

// How long after a release to keep waiting for another click before acting on
// the burst. Sets the play/pause latency, so it's kept tight — the cost of tight
// is that a slow triple-click dispatches as "next" at the second click.
#define HS_CLICK_WINDOW_US 250000

// How long the final click of a burst must stay down to become a seek instead
// of a click. Comfortably longer than a click's own press (~100ms) so ordinary
// double/triple-clicking never trips it. Seeking then starts SEEK_HOLD_TIME_MS
// after that, since the gesture drives the normal hold-to-seek path — and a
// gesture released in between simply lands on that path's tap action, which is
// the same next/prev the click count would have produced. Nothing to special-case.
#define HS_HOLD_US 300000

// Dead time after a TRRS headset is first seen. Sliding the plug in drags the
// sleeve contact across the mic ring, which shorts it exactly like the remote's
// key does — and a couple of contact bounces followed by a >HS_HOLD_US short is
// the "hold the 2nd click" gesture, i.e. a fast-forward that latched on plug-in.
// For this long the press flag is still read (to drain whatever the insertion
// left in the sticky bit) but nothing is counted.
#define HS_PLUG_GRACE_US 1000000

// Reference for the SAR codes this board produces, kept with the experiment
// below. The SAR spans 0..AVDD/2 (1.65V) over 128 codes (~12.9mV/code) and the
// mic node is MICBIAS divided by the pressed key:
//     code ~= 128 * Vbias * Rkey / ((Rseries + Rkey) * 1.65)
// v5 has a 10k series resistor on MICBIAS (2.5V), so with a CTIA remote:
//     play/pause 0R -> 0mV -> code 0   (measured: 0, and it is the only key
//     next     240R -> 59mV -> code ~4  the press comparator ever flags)
//     prev     470R -> 112mV -> code ~9
//     no key  ~2.2k -> 451mV -> code ~35
// Note the 10k is NOT the problem and should stay: the working key is a hard
// short, which reads 0mV at any series value, and 10k draws less MICBIAS current
// than the standard 2.2k would.
#if HS_BUTTON_DEBUG
// One SAR conversion on the mic pin, muted throughout (see the note above for
// why the mute is not optional). Debug-only now that clicks are counted rather
// than measured — it's the instrument for the R67 experiment, not a control path.
static uint8_t hs_sar_read_raw(void) {
    bool was_muted = is_muted;
    if (!was_muted) mute_dac();

    dac_i2c_write(0, 0x74, HS_SAR_CTRL_ON);
    sleep_us(HS_SAR_SETTLE_US);
    uint8_t v = 0;
    dac_i2c_read(0, 0x75, &v, 1);
#if HS_BUTTON_DEBUG
    // Second look, one settle later. The two agreeing means the code is real;
    // disagreeing means it was still settling (raise HS_SAR_SETTLE_US) — worth
    // knowing before blaming the window boundaries for a misread key.
    {
        uint8_t v2 = 0;
        sleep_us(HS_SAR_SETTLE_US);
        dac_i2c_read(0, 0x75, &v2, 1);
        printf("[HS] sar raw=%u then %u\n", v & 0x7F, v2 & 0x7F);
    }
#endif
    dac_i2c_write(0, 0x74, 0x00);  // volume back under register control...

    set_volume(current_volume_level, current_volume_level);  // ...and restored
    if (!was_muted) unmute_dac();
    return v & 0x7F;
}
#endif  // HS_BUTTON_DEBUG

// Latched click event, written by hs_button_service() and drained by
// hs_button_take(). The two are deliberately split: the service has to run on a
// steady cadence to catch every press, while the loop that acts on events runs
// in bursts. If a second event lands before the first is taken the newer one
// wins — losing a stale action beats acting on it late.
static hs_button_t g_hs_pending = HS_BTN_NONE;

static inline hs_button_t hs_button_take(void) {
    hs_button_t e = g_hs_pending;
    g_hs_pending = HS_BTN_NONE;
    return e;
}

// Count clicks on the one button the DAC can see, and dispatch the burst once it
// goes quiet: 1 = play/pause, 2 = next, 3 = prev. Nothing is measured, so no
// mute — the press path is silence-free now.
//
// MUST be called on a steady ~HS_BTN_POLL_US cadence, from somewhere the audio
// pipeline can't starve. The press flag is a single sticky bit, so it cannot
// represent two presses: whatever happens between two calls arrives as ONE press
// and the clicks get undercounted (a double-click reading as a pause).
static void hs_button_service(void) {
    static bool     armed      = true;   // false while a press is still held
    static bool     holding    = false;  // this press became a seek gesture
    static uint8_t  clicks     = 0;
    static uint64_t down_us    = 0;
    static uint64_t last_up_us = 0;
    static uint64_t next_us    = 0;
    static bool     had_mic    = false;  // headset seen on the previous call
    static uint64_t plug_us    = 0;      // when it was first seen

    // Bail-outs have to drop the seek too, or an unplug mid-gesture leaves the
    // music loop seeking against a button nobody is holding.
    if (!g_headset_has_mic) {
        armed = true; holding = false; clicks = 0; g_hs_seek = HS_SEEK_NONE;
        had_mic = false;
        return;
    }
#if ENABLE_ESP
    // Over BT the DAC (and with it the detect block) is powered down, and the
    // audio isn't going to the jack anyway. Clearing had_mic gives the hand-back
    // the same grace as a plug-in, since MICBIAS comes back up with the codec.
    if (g_bt_streaming) {
        holding = false; g_hs_seek = HS_SEEK_NONE; had_mic = false;
        return;
    }
#endif

    uint64_t now = time_us_64();
    if (!had_mic) {          // rising edge: a bouncing insertion restarts it
        had_mic = true;
        plug_us = now;
    }
    if ((int64_t)(now - next_us) < 0) return;
    next_us = now + HS_BTN_POLL_US;

    // 0x2C = sticky flags (cleared by this read), 0x2D reserved, 0x2E = live state.
    // One burst read gets both; the other sticky bits it clears (driver short
    // circuit, DRC threshold) are not used anywhere else. The sticky bit is what
    // catches a tap that lands entirely between two polls.
    uint8_t f[3];
    dac_i2c_read(0, 0x2C, f, 3);
    bool went_down = (f[0] & 0x20) != 0;
    bool held_now  = (f[2] & 0x20) != 0;

    // Plug-in grace: the read above already cleared the sticky bit, so the
    // insertion's fake presses die here. A short still live when the grace ends
    // is harmless — counting only starts from a fresh sticky edge.
    if ((int64_t)(now - plug_us) < HS_PLUG_GRACE_US) {
        armed = true; holding = false; clicks = 0; g_hs_seek = HS_SEEK_NONE;
        g_hs_pending = HS_BTN_NONE;
        return;
    }

    if (armed && went_down) {                       // press
        armed   = false;
        down_us = now;
    }

    // Held past the threshold with clicks already banked -> seek gesture. Only
    // the 2nd and 3rd press qualify; holding the 1st does nothing (that's the
    // slot Apple gives Siri, and there's nothing here that wants it).
    if (!armed && held_now && !holding && (int64_t)(now - down_us) >= HS_HOLD_US) {
        if (clicks == 1)      { holding = true; g_hs_seek = HS_SEEK_FWD; }
        else if (clicks == 2) { holding = true; g_hs_seek = HS_SEEK_REV; }
        if (HS_BUTTON_DEBUG && holding)
            printf("[HS] hold after %u clicks -> %s\n", clicks,
                   g_hs_seek == HS_SEEK_FWD ? "fast-forward" : "rewind");
    }

    if (!armed && !held_now) {                      // release
        armed = true;
        if (holding) {
            // The gesture already did its work through the seek path. Swallow the
            // burst so it can't also dispatch a click action behind it.
            holding   = false;
            g_hs_seek = HS_SEEK_NONE;
            clicks    = 0;
            return;
        }
        if (clicks < 255) clicks++;
        last_up_us = now;
        if (HS_BUTTON_DEBUG) printf("[HS] click %u\n", clicks);
    }

    // Nothing dispatches while a key is still down: without the armed check a
    // click-then-hold would fire play/pause in the middle of the hold.
    if (!armed || clicks == 0 || (int64_t)(now - last_up_us) < HS_CLICK_WINDOW_US)
        return;

    hs_button_t evt = clicks == 1 ? HS_BTN_PLAYPAUSE
                    : clicks == 2 ? HS_BTN_NEXT
                    : clicks == 3 ? HS_BTN_PREV
                                  : HS_BTN_NONE;    // 4+ = fumbled, ignore
    if (HS_BUTTON_DEBUG && evt == HS_BTN_NONE)
        printf("[HS] %u clicks -> ignored\n", clicks);
    clicks = 0;
    if (evt != HS_BTN_NONE) g_hs_pending = evt;
}
#endif  // ENABLE_HEADSET_BUTTONS

// ---- Volume knob after the audio rail comes back ------------------------
// The volume pot is powered from the audio LDO, which IOX_AUDIO_EN gates --
// the same rail Battery Saving and sleep cut. Right after it comes back up the
// wiper is still charging towards the knob's voltage, so an early read comes
// back LOW. That used to lock audio off: the low read muted (level <=
// MUTE_THRESH), and unmuting needs level >= UNMUTE_THRESH, so with the knob
// anywhere below that the DAC stayed muted until something re-inited it
// ("audio didn't come back until I toggled Battery Saving again").
// Two guards: read_volume() makes no volume/mute decision for
// POT_SETTLE_MIN_US after a rail rise (g_audio_en_rise_us, gpio.h), and the
// rail-up re-sync sites call audio_volume_resync(), which waits for the knob
// to read the same twice and takes volume AND mute state from that.
#define POT_SETTLE_MIN_US    40000u
#define POT_SETTLE_MAX_US   300000u
#define POT_SETTLE_STEP_US    5000u
#define POT_STABLE_COUNTS       24u

static inline uint16_t pot_read_raw(void) {
    adc_select_input(GPIO_AUD_POT_ADC - 40);
    return read_adc();   // 0..4095
}

static inline bool pot_settling(uint64_t now) {
    return (now - g_audio_en_rise_us) < POT_SETTLE_MIN_US;
}

// Clip the raw reading (in place: the BT gain uses the clipped value too) and
// map it to a DAC volume -- the one mapping both read paths use.
static uint8_t pot_adc_to_dac_vol(uint16_t *adc_val) {
    if (*adc_val < ADC_MIN_CLIP) *adc_val = 0;
    else if (*adc_val > ADC_MAX_CLIP) *adc_val = ADC_MAX_CLIP;
#if USE_LINEAR_VOLUME_SCALING
    return (uint8_t)((*adc_val * DAC_MAX_VOL) / ADC_MAX_CLIP);
#else
    uint8_t idx = (uint8_t)((*adc_val * (VOL_LUT_SIZE - 1)) / ADC_MAX_CLIP);
    uint8_t *vol_lut = headphones_present ? vol_lut_hp : vol_lut_spk;
    return vol_lut[idx];
#endif
}

void read_volume() {
    static uint64_t next_vol_us = 0;
    static uint64_t next_hp_us  = 0;
    uint64_t now = time_us_64();

    // While BT owns audio the codec is held in SOFT RESET (see dac_bt_release()),
    // but IOX_AUDIO_EN stays high so its LDO -- and therefore the volume pot -- is
    // still powered. So: the pot is readable, the chip is not. Everything below
    // that touches I2C has to be skipped, or it lands on a chip in reset and (via
    // power_on_drivers()) switches the class-D amp back on behind BT's back.
#if ENABLE_ESP
    const bool bt_owns = g_bt_streaming;
#else
    const bool bt_owns = false;
#endif

    // No knob-driven decision while the pot is still settling after a rail
    // rise (see pot_settling): an early read is LOW and would mute.
    const bool settling = pot_settling(now);

    // Volume reading every 100ms
    if (!settling && (int64_t)(now - next_vol_us) >= 0) {
        next_vol_us = now + VOL_POLL_US;

        uint16_t adc_val = pot_read_raw();
        const uint8_t dac_vol = pot_adc_to_dac_vol(&adc_val);   // also clips adc_val

#if ENABLE_ESP
        // Software volume for BT (the DAC that normally does volume is in reset
        // while streaming). Linear amplitude map from the same pot the DAC path
        // reads, so one knob works either way -- and it runs UNCONDITIONALLY,
        // including while streaming, which is the whole point of leaving the pot's
        // LDO up: the knob stays live over BT instead of being frozen at whatever
        // position it happened to be in when the hand-off ran.
        uint32_t g = ((uint32_t)adc_val * 256u) / ADC_MAX_CLIP;
        g_bt_gain_q8 = (g > 256u) ? 256u : (uint16_t)g;
#endif


        // dac_vol is pure arithmetic; only the write is gated.
        if (!bt_owns && abs((int)dac_vol - (int)current_volume_level) > 1) {
            current_volume_level = dac_vol;
            set_volume(current_volume_level, current_volume_level);
        }
    }

    // Nothing past here is safe with the codec in reset: jack detect reads a block
    // that reset disabled (so it would report "unplugged" and trip the AUTO routing
    // writes below), and the mute/driver logic would re-power the amps.
    if (bt_owns) return;

    // Headphone detection every 50ms
    if ((int64_t)(now - next_hp_us) >= 0) {
        next_hp_us = now + HP_POLL_US;
        
        detect_headphones();
    }
    
    // --- Mute logic with one-time calls and hysteresis ---
    // don't turn off the drivers when headphones in because pop is audible and class ab headphone amp
    // doesn't consume any idle power due to 100uF dc blocking caps in hp path..
    // (Not while the pot settles: current_volume_level may be a re-sync's 0.)
    if (settling) {
        // nothing
    } else if (current_volume_level <= MUTE_THRESH && !is_muted) {
        mute_dac();
        if (!headphones_present) power_off_drivers();
        is_muted = true;
    } 
    else if (current_volume_level >= UNMUTE_THRESH && is_muted && !audio_pause_active) {
        power_on_drivers();
        unmute_dac();
        is_muted = false;
    }

    // Speaker-only DSP follows the jack in EVERY audio_mode, so it is resolved
    // before (and independently of) the amp-power decision below. See
    // apply_speaker_dsp() for the two holes this closes.
    if (headphones_present != prev_headphones_present) apply_speaker_dsp();

    // Auto-detect mode: turn off speaker when HP plugged in, turn on when unplugged
    // SPK+HP mode: respect user's choice to keep both on
    if (audio_mode == AUDIO_AUTO) {
        if (headphones_present && !prev_headphones_present) {
            dac_i2c_write(1, 0x20, 0x00); // Class-D Amplifier powered off
        } else if (!headphones_present && prev_headphones_present && !is_muted) {
            // we don't want to turn on the amp if we're muted.. we'll let the unmute logic handle that
            dac_i2c_write(1, 0x20, 0b11000110); // Class-D Amplifier powered on
        }
    }

    // Channels = Auto: mono on the speaker, stereo on headphones. Independent of
    // audio_mode — in SPK+HP both outputs are live, and headphones win there.
    if (g_channel_mode == CH_AUTO && headphones_present != prev_headphones_present) {
        apply_channel_mode();
    }

    // Update the previous state for next check
    prev_headphones_present = headphones_present;
}

// Re-sync volume AND mute state with the knob after a DAC re-init on a rail
// rise (Battery Saving exit, sleep wake, BT hand-back). The re-init wiped the
// chip's volume, and the cached level/mute flags no longer describe it; this
// sets both from a SETTLED knob reading (see pot_settling above) instead of
// zeroing the cache and letting the first, possibly early, read decide.
// Blocks at most POT_SETTLE_MAX_US from the rail rise -- usually ~45 ms.
void audio_volume_resync(void) {
    const uint64_t rise = g_audio_en_rise_us;
    while (time_us_64() - rise < POT_SETTLE_MIN_US) sleep_us(1000);
    const uint64_t t0 = time_us_64();
    const uint16_t first = pot_read_raw();
    uint16_t prev = first, cur = first;
    while (time_us_64() - rise < POT_SETTLE_MAX_US) {
        sleep_us(POT_SETTLE_STEP_US);
        cur = pot_read_raw();
        if (abs((int)cur - (int)prev) <= (int)POT_STABLE_COUNTS) break;
        prev = cur;
    }
    uint16_t adc_val = cur;
    const uint8_t v = pot_adc_to_dac_vol(&adc_val);

    current_volume_level = v;
    set_volume(v, v);
    if (v <= MUTE_THRESH) {
        // The knob really is at the bottom: same state read_volume()'s mute
        // branch leaves (setup_dac() had unmuted everything).
        mute_dac();
        if (!headphones_present) power_off_drivers();
        is_muted = true;
    } else {
        is_muted = false;   // setup_dac() left the DAC and drivers on
    }
#if AUDIO_EXIT_DIAG
    printf("[AUDIO resync] pot first=%u settled=%u after %lu us (%lu us since rail rise) -> vol=%u muted=%d\n",
           (unsigned)first, (unsigned)cur, (unsigned long)(time_us_64() - t0),
           (unsigned long)(time_us_64() - rise), (unsigned)v, (int)is_muted);
#else
    (void)t0;
#endif
}

#if AUDIO_EXIT_DIAG
// Battery-save exit diagnostic (settings.h AUDIO_EXIT_DIAG). "Audio didn't
// come back after Battery Saving, but did after toggling it again" -- the
// second toggle re-inits the whole DAC, so this snapshots every layer of the
// output path right after the exit and twice more, to show which one stuck:
//   front end  BT owns audio? mute flag, volume level (and the raw pot ADC --
//              the pot is powered by the same LDO battery save cuts), jack
//   DAC        P0 R64 mute, R65/66 digital volume, R60 processing block,
//              R63 datapath; P1 R31 HP power, R32 class-D, R35 routing,
//              R36-39 analog volumes, R40-43 driver gains
//   game       RMS of the last PCM buffer the core produced (is it silent?)
// Nothing is printed unless the flag is on. One line per snapshot.
static uint64_t g_audio_diag_due_us[2];

static void audio_path_dump(const char *tag)
{
    adc_select_input(GPIO_AUD_POT_ADC - 40);
    const uint16_t pot = read_adc();
    uint64_t sq = 0;
    const int16_t *pcm = (const int16_t *)stream;
    for (uint32_t i = 0; i < AUDIO_SAMPLES * 2; i++) sq += (uint64_t)((int32_t)pcm[i] * pcm[i]);
    unsigned rms = 0;
    for (const uint64_t m = sq / (AUDIO_SAMPLES * 2); (uint64_t)rms * rms < m; rms++) { }
#if ENABLE_ESP
    const bool bt = g_bt_streaming;
#else
    const bool bt = false;
#endif
    uint8_t p0[5] = {0}, p1[13] = {0};
    if (!bt) {   // the codec is held in soft reset while BT owns audio
        dac_i2c_read(0, 0x40, &p0[0], 1);
        dac_i2c_read(0, 0x41, &p0[1], 1);
        dac_i2c_read(0, 0x42, &p0[2], 1);
        dac_i2c_read(0, 0x3C, &p0[3], 1);
        dac_i2c_read(0, 0x3F, &p0[4], 1);
        for (int i = 0; i < 13; i++) dac_i2c_read(1, (uint8_t)(0x1F + i), &p1[i], 1);
    }
    printf("[AUDIO %s] bt=%d muted=%d vol=%u pot=%u hp=%d mode=%d | R64=%02X R65=%02X R66=%02X "
           "R60=%02X R63=%02X | P1 R31=%02X R32=%02X R35=%02X R36-39=%02X %02X %02X %02X "
           "R40-43=%02X %02X %02X %02X | pcm_rms=%u\n",
           tag, (int)bt, (int)is_muted, (unsigned)current_volume_level, (unsigned)pot,
           (int)headphones_present, (int)audio_mode, p0[0], p0[1], p0[2], p0[3], p0[4],
           p1[0], p1[1], p1[4], p1[5], p1[6], p1[7], p1[8], p1[9], p1[10], p1[11], p1[12], rms);
}

// Called from the game loop every frame: the delayed snapshots.
static inline void audio_path_dump_tick(void)
{
    static const char *const tags[2] = { "exit+0.3s", "exit+1.5s" };
    for (int i = 0; i < 2; i++) {
        if (g_audio_diag_due_us[i] && time_us_64() >= g_audio_diag_due_us[i]) {
            g_audio_diag_due_us[i] = 0;
            audio_path_dump(tags[i]);
        }
    }
}
#endif

#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
/* Power-on chime. play_startup_chime() fires the WHOLE chime as one DMA
 * transfer; startup_chime_finish() joins it and hands dma_buf back at the
 * gameplay size.
 *
 * TWO CONSTRAINTS SHAPE THIS, both learned on hardware.
 *
 * 1. The I2S DMA must never read PSRAM. [[dma-priority-whitelines]] -- DMA
 *    channels time-share bus read masters, and a QMI/PSRAM read in flight cannot
 *    be preempted (priority only wins ties), so the latency-critical scanline
 *    DMA queues behind it and misses the DPI FIFO deadline. That is a white
 *    line, and it is why the music PCM double-buffer lives in SRAM.
 *
 * 2. It must be ONE transfer. Chunked streaming was tried and failed audibly: a
 *    single buffer has NO refill slack -- output stops the instant a transfer
 *    ends and stays stopped until something notices -- and the launcher's frames
 *    run well past LAUNCHER_FRAME_TARGET_US during the wallpaper fade, so every
 *    chunk boundary became a gap. Polling harder cannot fix a zero-slack design
 *    (and LV_BUF_LINES == DISP_VER_RES, so the flush callback fires only once a
 *    frame anyway). Double-buffering would fix it but needs memory that does not
 *    exist here: measured, the homescreen has ~16KB of SRAM free with a LARGEST
 *    HOLE OF 8KB -- the wallpaper's own 46KB buffer is already spilling to
 *    PSRAM. Nothing can be allocated at this point, full stop.
 *
 * Both are satisfied by borrowing i2s_config.dma_buf: it is SRAM (malloc'd in
 * i2s_init() at boot, when SRAM is still empty), it is idle at the homescreen
 * because no app has dispatched, and main.c sizes it to PCM_FRAME_COUNT frames
 * so the entire chime fits in it. Zero allocation at play time.
 *
 * The cost of that borrow is the chime's LENGTH: it has to fit dma_buf, which is
 * why the sound was scaled to ~139ms. The static assert below is what keeps that
 * honest -- lengthen the chime and the build fails rather than the audio
 * silently truncating.
 */
_Static_assert(STARTUP_CHIME_SAMPLES <= PCM_FRAME_COUNT,
               "startup chime is longer than dma_buf can hold in one transfer: "
               "either shorten it (assets/startup_sound/make_beep.py) or raise "
               "the boot dma_trans_count in main.c");

static bool startup_chime_running = false;

/* True only for a pointer into the SRAM window (0x20xxxxxx); PSRAM is 0x11xxxxxx.
 * malloc success says nothing about which pool served it, so placement is
 * verified, never assumed -- a PSRAM source here is a white line, not a warning. */
static inline bool startup_chime_in_sram(const void *p)
{
    return (((uintptr_t)p) >> 24) == 0x20u;
}

/* Feed the chime by blocking on the PIO FIFO. Fallback only -- reads the table
 * straight from flash, so it needs no buffer at all and can never point the DMA
 * at PSRAM; it just costs the caller the full ~139ms. */
static void startup_chime_play_blocking(void)
{
    for (uint32_t i = 0; i < STARTUP_CHIME_SAMPLES; i++) {
        int32_t v = ((int32_t)startup_chime_pcm[i] * STARTUP_CHIME_GAIN_Q8) >> 8;
#if USE_I2S_32BIT
        i2s_sample_t frame[2];
        frame[0] = frame[1] = (i2s_sample_t)(v << 16);
        i2s_write(&i2s_config, frame, 2);
#else
        /* Legacy 16-bit mode packs BOTH channels into one FIFO word -- a shape
         * i2s_write() cannot express (int16_t elements would push two half-filled
         * words and desync L/R), so go to the FIFO directly. */
        pio_sm_put_blocking(i2s_config.pio, i2s_config.sm,
                            ((uint32_t)(uint16_t)v << 16) | (uint16_t)v);
#endif
    }
    watchdog_update();
}

void play_startup_chime(void)
{
    /* The DAC is unmuted and the class-D amp is powered by setup_dac(), but the
     * digital volume has never been written -- read_volume() is what maps the pot
     * onto it. Without this the chime plays at whatever the codec powers up at,
     * ignoring the knob. */
    read_volume();

    /* Volume all the way down -> no startup sound at all. */
    if (is_muted || current_volume_level <= MUTE_THRESH)
        return;

#if USE_I2S_32BIT
    i2s_sample_t *dst = (i2s_sample_t *)i2s_config.dma_buf;
    const bool buf_ok = dst
                     && i2s_config.dma_trans_count >= STARTUP_CHIME_SAMPLES * 2u
                     && startup_chime_in_sram(dst);
    if (buf_ok) {
        for (uint32_t i = 0; i < STARTUP_CHIME_SAMPLES; i++) {
            int32_t v = ((int32_t)startup_chime_pcm[i] * STARTUP_CHIME_GAIN_Q8) >> 8;
            /* Sample in the top half (int16 << 16), the convention the MP3 path
             * uses. Mono source, so L and R get the same word. */
            dst[2u * i] = dst[2u * i + 1u] = (i2s_sample_t)(v << 16);
        }
        /* Safe to drive the channel directly: this only runs at the homescreen,
         * before any app has dispatched, so no other audio is in flight, and
         * read-increment is still on from i2s_init(). Later users re-arm read
         * address and count themselves. */
        dma_channel_transfer_from_buffer_now(i2s_config.dma_channel, dst,
                                             STARTUP_CHIME_SAMPLES * 2u);
        startup_chime_running = true;
        return;
    }
    printf("[chime] dma_buf @%p len=%u unusable as a one-shot SRAM source -- blocking\n",
           (void *)dst, (unsigned)i2s_config.dma_trans_count);
#endif

    startup_chime_play_blocking();
}

/* Join the chime and hand dma_buf back at the GAMEPLAY size.
 *
 * BOTH halves matter. The join is because i2s_resize_dma() and every app feeder
 * assume nothing is in flight on the shared channel. The resize is because
 * main.c sizes dma_buf to PCM_FRAME_COUNT at boot purely for this chime, and
 * gameplay's i2s_dma_write() copies dma_trans_count words out of the much
 * smaller gb_stream_int32 -- leaving it oversized would read off the end of that
 * buffer. Music and the alarm size it up for themselves, so restoring the small
 * gameplay size here is right for everyone.
 *
 * Idempotent, and safe to call on paths where the chime never played. */
void startup_chime_finish(void)
{
    if (startup_chime_running) {
        dma_channel_wait_for_finish_blocking(i2s_config.dma_channel);
        startup_chime_running = false;
    }
    if (i2s_config.dma_trans_count != AUDIO_SAMPLES * I2S_DMA_WORDS_PER_FRAME)
        i2s_resize_dma(&i2s_config, AUDIO_SAMPLES * I2S_DMA_WORDS_PER_FRAME);
    watchdog_update();
}
#endif /* ENABLE_SOUND && ENABLE_STARTUP_SOUND */

static void build_lut(uint8_t *lut, uint8_t max_vol) {
    for (int i = 0; i < VOL_LUT_SIZE; i++) {
        float x = (float)i / (float)(VOL_LUT_SIZE - 1);
        float y = powf(x, RAMPED_AUDIO_EXPONENT) * (float)max_vol;
        int v = (int)(y + 0.5f);
        if (v < 0) v = 0;
        if (v > max_vol) v = max_vol;
        lut[i] = (uint8_t)v;
    }
}

bool volume_lut_init(void) {
    if (vol_lut_spk && vol_lut_hp) {
        return true; // already initialized
    }

    vol_lut_spk = (uint8_t *)malloc(VOL_LUT_SIZE * sizeof(uint8_t));
    vol_lut_hp  = (uint8_t *)malloc(VOL_LUT_SIZE * sizeof(uint8_t));
    if (!vol_lut_spk || !vol_lut_hp) {
        return false; // allocation failed
    }

    build_lut(vol_lut_spk, DAC_MAX_VOL_SPK);
    build_lut(vol_lut_hp,  DAC_MAX_VOL_HP);

    return true;
}


// The DAC has no page 0xFF: "don't know which page the chip is on", so the next
// access always writes the select.
#define DAC_PAGE_UNKNOWN 0xFF
uint8_t current_page = 0;
void dac_i2c_page_select(uint8_t page) {
    if (current_page == page) return;

    uint8_t page_buffer[2] = {0x00, page};
    const int r = i2c_write_blocking(DAC_I2C_PORT, DAC_I2C_ADDR, page_buffer, 2, false);
    sleep_us(50);
    // Only cache a select the chip actually took. I2C is bounded (gpio.h), so a
    // glitched transfer now RETURNS an error instead of hanging -- and caching
    // the page anyway desynced us from the chip: every following write for that
    // page skipped the select and landed on the OTHER page's registers (page-1
    // driver power, class-D, pop reduction and gains written into page 0), which
    // is silence until the next full setup_dac(). Unknown forces a re-select.
    current_page = (r == 2) ? page : DAC_PAGE_UNKNOWN;
}

void dac_i2c_write(uint8_t page, uint8_t reg, uint8_t data) {
    dac_i2c_page_select(page);

    uint8_t data_buffer[2] = {reg, data};
    i2c_write_blocking(DAC_I2C_PORT, DAC_I2C_ADDR, data_buffer, 2, false);
}

void dac_i2c_read(uint8_t page, uint8_t reg, uint8_t *data, size_t length) {
    dac_i2c_page_select(page);

    i2c_write_blocking(DAC_I2C_PORT, DAC_I2C_ADDR, &reg, 1, true);
    i2c_read_blocking(DAC_I2C_PORT, DAC_I2C_ADDR, data, length, false);
}

void set_speaker_gain(uint8_t gain_l, uint8_t gain_r) {
    dac_i2c_write(1, 0x26, 0x80 | (127 - (gain_l & 0x7f)));
    dac_i2c_write(1, 0x27, 0x80 | (127 - (gain_r & 0x7f)));
}
void set_headphone_gain(uint8_t gain_l, uint8_t gain_r) {
    dac_i2c_write(1, 0x24, 0x80 | (127 - (gain_l & 0x7f)));
    dac_i2c_write(1, 0x25, 0x80 | (127 - (gain_r & 0x7f)));
}
void set_gain(uint8_t gain) {
    set_headphone_gain(gain, gain);
    set_speaker_gain(gain, gain);
}

void set_volume(uint8_t l_volume, uint8_t r_volume) {
    float lRange = -63.5f + ((l_volume / 127.0f) * 87.5f); // scale 0-127 to -63.5..24 dB
    float rRange = -63.5f + ((r_volume / 127.0f) * 87.5f);

#if ENABLE_EQ
    // EQ loudness-match makeup: lift by the active preset's broadband cut so
    // presets don't read as "just quieter". Clamped so makeup alone can never
    // push the digital volume above 0dB (no clipping headroom is stolen); it
    // simply tapers away over the last few clicks of the wheel. Level 0 stays
    // untouched — it's used as the "minimum before mute" state.
    if (g_eq_makeup_active) {
        float mk = g_eq_makeup_active * 0.5f;
        if (l_volume > 0) lRange = fminf(lRange + mk, fmaxf(lRange, 0.0f));
        if (r_volume > 0) rRange = fminf(rRange + mk, fmaxf(rRange, 0.0f));
    }
#endif

    int lInt = (int)floorf(lRange);
    int rInt = (int)floorf(rRange);

    if ((lRange - lInt) >= 0.5f) lInt = (lInt << 1) | 1;
    else lInt = lInt << 1;

    if ((rRange - rInt) >= 0.5f) rInt = (rInt << 1) | 1;
    else rInt = rInt << 1;

    dac_i2c_write(0, 0x41, (uint8_t)lInt);
    dac_i2c_write(0, 0x42, (uint8_t)rInt);
}

void set_3d(uint8_t msb_3d, uint8_t lsb_3d) {
    dac_i2c_write(8, 0x40, msb_3d);
    dac_i2c_write(8, 0x41, lsb_3d);
}

// Stereo <-> mono. The DAC does the (L+R)/2 sum itself (reg 0x3F data-path
// mux), so this is one I2C write and costs nothing per sample. Safe to flip
// while the DAC is running — it's a digital mux ahead of the volume soft-step.
//
// Over BT the codec is parked in soft reset, so the same choice has to be made
// again in the PCM tee that feeds the ESP (esp_link_spi_audio_set_mono) — and
// the I2C write has to be skipped, since reset would discard it anyway.
//
// AUTO resolves against the live headphone/BT state; read_volume() re-runs this
// on the insert/remove edge and the BT streaming edges do the same.
void apply_channel_mode(void) {
    bool mono = (g_channel_mode == CH_MONO) ||
                (g_channel_mode == CH_AUTO && !headphones_present
#if ENABLE_ESP
                 && !g_bt_streaming
#endif
                );
    g_mono_audio = mono;
#if ENABLE_ESP
    esp_link_spi_audio_set_mono(mono);
    if (g_bt_streaming) return;   // codec parked in soft reset — don't touch I2C
#endif
    dac_i2c_write(0, 0x3F, mono ? DAC_DATAPATH_MONO : DAC_DATAPATH_STEREO);
}

void set_channel_mode(channel_mode_t mode) {
    g_channel_mode = (mode < CH_MODE_COUNT) ? mode : CH_STEREO;
    apply_channel_mode();
}

// MCLK-less clocking for TLV320DAC3101:
// PLL_CLKIN = BCLK, CODEC_CLKIN = PLL_CLK
// PLL multiplies BCLK by 32 (P=1, R=1, J=32, D=0).
// Fs = (32 * BCLK) / (NDAC * MDAC * DOSR).
// Use DAC_BCLK_FS_RATIO=32 for 16-bit stereo I2S (common), or 64 for 32-bit-slot I2S.

static void dac3101_clock_from_bclk_autotrack(void)
{
    // Muxing: PLL_CLKIN=BCLK (D3-D2=01), CODEC_CLKIN=PLL_CLK (D1-D0=11)
    // => 0b0000_0111 = 0x07  (see reg 0x04 table)
    dac_i2c_write(0, 0x04, 0x07);  // :contentReference[oaicite:5]{index=5}

    // Program PLL multipliers first (J, D), then power up PLL (datasheet sequence)
    // J = 32
    dac_i2c_write(0, 0x06, 32);    // :contentReference[oaicite:6]{index=6}

    // D = 0 (write reg 0x07 then 0x08 immediately)
    dac_i2c_write(0, 0x07, 0x00);  // D[13:8]
    dac_i2c_write(0, 0x08, 0x00);  // D[7:0]  :contentReference[oaicite:7]{index=7}

    // PLL Power up, P=1, R=1
    // bit7=1 (PLL on)
    // P=1 => bits6-4 = 001
    // R=1 => bits3-0 = 0001
    // => 0b1001_0001 = 0x91
    dac_i2c_write(0, 0x05, 0x91);  // :contentReference[oaicite:8]{index=8}

    sleep_ms(12); // PLL_CLK typically available ~10ms after powering PLL :contentReference[oaicite:9]{index=9}

    // Now set the clock dividers to match Fs = BCLK/DAC_BCLK_FS_RATIO
    // MDAC = 2 (powered)  -> 0x80 | 2 = 0x82
    // DOSR = 128          -> 0x00, 0x80
    // NDAC depends on selected BCLK ratio:
    //   ratio 32: NDAC=4  -> 0x84
    //   ratio 64: NDAC=8  -> 0x88
#if (DAC_BCLK_FS_RATIO == 32)
    const uint8_t ndac_reg = 0x84;
#elif (DAC_BCLK_FS_RATIO == 64)
    const uint8_t ndac_reg = 0x88;
#else
#error "DAC_BCLK_FS_RATIO must be 32 or 64"
#endif

    // MDAC = 2 (powered)  -> 0x80 | 2 = 0x82
    // DOSR = 128          -> 0x00, 0x80
    dac_i2c_write(0, 0x0B, ndac_reg);
    dac_i2c_write(0, 0x0C, 0x82);  // :contentReference[oaicite:11]{index=11}
    dac_i2c_write(0, 0x0D, 0x00);
    dac_i2c_write(0, 0x0E, 0x80);  // :contentReference[oaicite:12]{index=12}
}

// IOX_AUDIO_EN rising -> DAC out of reset and initialised, worst case. RESET is
// released by the DVDD LDO's power-good, then a 100k/47nF RC. The LDO's soft-start
// (100nF on NR/SS, SS_CTRL = GND) is 8.9-20ms, PG lets go ~90% of the way
// up, the RC adds ~5.6ms, and the DAC then needs <=1ms to load its defaults:
// ~25ms worst case. Before that rework (RESET tied to the enable) this still
// helps, because it lets DVDD finish ramping before the first write.
#define DAC_POWERUP_MS 30

void setup_dac() {
    // Most callers are far past this already (boot runs the SD + RTC + IMU steps
    // in between), so it usually costs nothing.
    const int64_t wait_us = (int64_t)(g_audio_en_rise_us + DAC_POWERUP_MS * 1000ull - time_us_64());
    if (wait_us > 0) sleep_us((uint64_t)wait_us);

    // The chip has just come out of a power cycle (or a reset we don't track),
    // so whatever page the cache remembers says nothing about it. Select explicitly.
    current_page = DAC_PAGE_UNKNOWN;
    dac_i2c_write(0, 0x01, 0x01); // Soft-reset the DAC
    sleep_ms(20); // Wait for reset to complete

#if USE_MCLK
    // MCLK-based clocking.
    // Fs = MCLK / (NDAC * MDAC * DOSR)
    // For 256fs MCLK, use NDAC=1, MDAC=2, DOSR=128.
#if (DAC_MCLK_FS_RATIO == 256)
    dac_i2c_write(0, 0x0b, 0x81); // NDAC = 1 (powered)
    dac_i2c_write(0, 0x0c, 0x82); // MDAC = 2 (powered)
#elif (DAC_MCLK_FS_RATIO == 384)
    dac_i2c_write(0, 0x0b, 0x81); // NDAC = 1 (powered)
    dac_i2c_write(0, 0x0c, 0x83); // MDAC = 3 (powered)
#else
#error "Unsupported DAC_MCLK_FS_RATIO. Add matching NDAC/MDAC/DOSR settings."
#endif
    dac_i2c_write(0, 0x0d, 0x00); // DOSR default
    dac_i2c_write(0, 0x0e, 0x80); // DOSR default
#else
    dac3101_clock_from_bclk_autotrack();
#endif

#if USE_I2S_32BIT
    dac_i2c_write(0, 0x1b, 0b00110000); // Interface Control: I2S, 32-bit
#else
    dac_i2c_write(0, 0x1b, 0b00000000); // Interface Control: I2S, 16-bit
#endif

#if ENABLE_DRC
    dac_i2c_write(0, 0x3c, 0x19); // PRB 25: Filter A, Stereo, 5 biquads, IIR, DRC, 3D, Beep
#else
    dac_i2c_write(0, 0x3c, 0x0b); // PRB 11: Filter B, Stereo, 6 biquads, IIR
#endif

    dac_i2c_write(0, 0x74, 0x00); // VOL/MICDETECT SAR ADC off: volume stays under
                                  // register control (the pot). hs_sar_read_raw()
                                  // borrows it for a couple of ms per remote press.
#if ENABLE_HEADSET_BUTTONS
    // Headset detection on + 16ms debounce on button presses (D1-D0=10). Insertion
    // debounce (D4-D2) stays at its validated 16ms. Without a debounce here a
    // bouncing remote contact can latch several press events per click.
    dac_i2c_write(0, 0x43, 0x82);
    // MICBIAS to 2.5V so the remote's resistor ladder has something to divide.
    // D3=0 leaves it auto-managed: the DAC only powers it once a headset is
    // actually detected, so an empty jack costs nothing. Without this the mic
    // line floats and neither the "with microphone" type nor any button reads.
    dac_i2c_write(1, 0x2E, 0x02);
#else
    dac_i2c_write(0, 0x43, 0x80); // Headset detection enabled
#endif

    set_3d(0x15, 0x00); // 3D on by default; disabled below if headphones detected

#if ENABLE_DRC
    // PRB 25: init the 5 main-path biquads BQB-BQF (5 × 10 bytes) as all-pass before
    // DAC powers on. L: regs 12-61, R: regs 76-125 — clear of the 3D PGA gain regs at
    // 0x40-0x41. BQA (the 3D difference-path filter) keeps its reset all-pass values.
    static const uint8_t flat_5bq[50] = {
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,  // BQA
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,  // BQB
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,  // BQC
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,  // BQD
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,  // BQE
    };
    for (int b = 0; b < 50; b++) dac_i2c_write(8, DAC_L_EQ_BASE + b, flat_5bq[b]);
    for (int b = 0; b < 50; b++) dac_i2c_write(8, DAC_R_EQ_BASE + b, flat_5bq[b]);
#elif ENABLE_EQ
    // PRB 11: init BQA only (10 bytes) as all-pass.
    static const uint8_t flat_bqa[10] = {
        0x7F,0xFF, 0x00,0x00, 0x00,0x00, 0x00,0x00, 0x00,0x00,
    };
    for (int b = 0; b < 10; b++) dac_i2c_write(8, DAC_L_EQ_BASE + b, flat_bqa[b]);
    for (int b = 0; b < 10; b++) dac_i2c_write(8, DAC_R_EQ_BASE + b, flat_bqa[b]);
#endif

#if ENABLE_EQ
    // Enable adaptive (double-buffered) coefficient RAM BEFORE the DAC powers up,
    // so apply_eq_preset() can update biquads while the DAC is running. Without
    // this, the coefficient RAM is locked during playback and every EQ change is
    // silently ignored — the filter stays at the all-pass values written above
    // and the EQ does nothing. Buffer A now holds these flat coeffs; buffer B is
    // at its all-pass reset default — both start flat.
    dac_i2c_write(8, 0x01, 0x04);  // page 8 reg 1: D2=1 adaptive filtering enable
#endif

    // --- Power up phase ---
    // Power on DAC and mute
    dac_i2c_write(1, 0x23, 0x44); // DAC_L & R mix routing
    // DAC data path set up, l and r dac powered on. Honours the mono pref so a
    // re-init (BT disconnect, power-save exit) doesn't silently snap back to stereo.
    dac_i2c_write(0, 0x3F, g_mono_audio ? DAC_DATAPATH_MONO : DAC_DATAPATH_STEREO);
    set_volume(0x00, 0x00); // set DAC volume to minimum
    mute_dac(); // DAC muted

    // Power on the drivers
    dac_i2c_write(1, 0x1f, 0b00010100); // Headphone drivers off, Vout set to 1.65V
    dac_i2c_write(1, 0x21, 0x4E); // Headphone pop reduction - Power on = 1.22s, Step time = 4 ms
    dac_i2c_write(1, 0x22, 0x70); // Speaker pop reduction - 30.5ms power up wait time
    dac_i2c_write(1, 0x1F, 0b11010100); // Headphone drivers powered on
    dac_i2c_write(1, 0x20, 0b11000110); // Class-D Amplifier powered on

    // Wait for drivers to stabilize and ramp up
    sleep_ms(10);

    // Unmute drivers and dacs after power up ramp
    unmute_drivers();

    set_gain(ANALOG_GAIN); // max analog gain - volume ceiling controlled via DAC digital volume

#if ENABLE_DRC
    setup_drc();
#endif

    // Settle speaker-only DSP against the jack state we just read. This also
    // honours g_3d_enabled, which the unconditional set_3d(0x15, 0x00) further
    // up cannot -- a restored "3D off" setting no longer needs mp3.h's
    // settings-load path to undo it.
    detect_headphones();
    apply_speaker_dsp();
    // Now that the jack state is known, settle the data-path mux (matters for
    // CH_AUTO, where the 0x3F write above could only use the previous state).
    apply_channel_mode();

    unmute_dac(); // Unmute DAC
}


// Did the last setup_dac() actually land? Reads back one register from each
// stretch of it: R27 (early, page 0), P1 R33 (middle, page 1 -- catches page-1
// writes that went to page 0) and R64 (the final unmute). Each of these has
// exactly one writer in setup_dac(), so the expected values are exact.
// Only valid straight after setup_dac(), before anything mutes again.
static bool dac_config_ok(void) {
    current_page = DAC_PAGE_UNKNOWN;   // read back through an explicit page select
    uint8_t iface = 0xFF, hp_pop = 0xFF, dac_mute = 0xFF;
    dac_i2c_read(0, 0x1B, &iface, 1);
    dac_i2c_read(1, 0x21, &hp_pop, 1);
    dac_i2c_read(0, 0x40, &dac_mute, 1);
#if USE_I2S_32BIT
    const uint8_t want_iface = 0b00110000;
#else
    const uint8_t want_iface = 0b00000000;
#endif
    const bool ok = iface == want_iface && hp_pop == 0x4E && dac_mute == 0x00;
    if (!ok)
        printf("W DAC read-back: R27=0x%02X (want 0x%02X) P1R33=0x%02X (want 0x4E) "
               "R64=0x%02X (want 0x00)\n", iface, want_iface, hp_pop, dac_mute);
    return ok;
}

// setup_dac() for the moment right after IOX_AUDIO_EN comes back up -- the one
// time the shared I2C bus is known to glitch (the rail's inrush; see the
// 2026-10-27 boot hang in gpio.h). A write lost there used to leave the DAC
// half-configured and silent until the next sleep/wake. Verify, and redo the
// whole init (it starts with a soft reset) if it didn't take.
#define DAC_RAIL_UP_RETRIES 2
void setup_dac_after_rail_up(void) {
    setup_dac();
    for (int i = 0; i < DAC_RAIL_UP_RETRIES && !dac_config_ok(); i++) {
        printf("W DAC init didn't take after rail-up -- retry %d\n", i + 1);
        setup_dac();
    }
}

void check_dac() {
    uint8_t data;
    dac_i2c_read(0, 0x25, &data, 1);
    printf("DAC Status Register: 0x%02X (binary: 0b", data);
    for (int i = 7; i >= 0; i--) {
        printf("%d", (data >> i) & 1);
    }
    printf(")\n");

    dac_i2c_read(1, 0x20, &data, 1);
    printf("DAC Status Register: 0x%02X (binary: 0b\n", data);

    dac_i2c_read(0, 0x1B, &data, 1);
    printf("\nDAC Status Register: 0x%02X (binary: 0b\n", data);
}

bool dac_advanced_block = true;
static inline void dac_select_processing_block(uint8_t block)
{
    bool was_muted = is_muted;
    if (!was_muted) mute_dac();
    sleep_us(500);
    dac_i2c_write(0, 0x3C, block);
    sleep_us(500);
    if (!was_muted) unmute_dac();
}

static inline void alternate_eq(void)
{
    dac_advanced_block = !dac_advanced_block;
#if ENABLE_DRC
    dac_select_processing_block(dac_advanced_block ? 0x19 : 0x01); // PRB 25 ↔ PRB 1
#else
    dac_select_processing_block(dac_advanced_block ? 0x0B : 0x01); // PRB 11 ↔ PRB 1
#endif
}

#if ENABLE_ESP
// MARK: - Bluetooth audio DAC hand-off (Phase 2)
// (g_bt_streaming is declared near the top of this file -- read_volume() needs it.)

// Hand the audio path to BT: shut the codec down WITHOUT cutting IOX_AUDIO_EN.
//
// That pin is wired to both the audio LDO's enable AND the codec's RESET, and the
// volume pot is fed from that LDO -- so dropping it took the knob down with the
// chip, and BT volume had to be latched at its last rail-up value. Keeping the rail
// up keeps the pot readable, and read_volume() drives g_bt_gain_q8 live instead.
//
// The chip goes off over I2C instead. There is no dedicated power-down bit on the
// TLV320DAC3101 -- P0 R1 D0 is a self-clearing SOFT RESET, the I2C equivalent of
// strobing the RESET pin, and reset IS the low-power state: the defaults leave the
// PLL down (R5 D7=0), NDAC/MDAC unpowered (R11/R12 D7=0), both DAC channels off
// (R63) and the HP drivers and class-D amp powered down (P1 R31/R32). One write,
// nothing to miss. What survives is the analog reference/AVDD LDO block, which is
// what stops the HP common-mode collapsing into a thump -- leave it alone.
//
// Mute and ramp the drivers down first, or the reset lands mid-signal and pops.
static inline void dac_bt_release(void)
{
    mute_dac();
    power_off_drivers();          // de-pop ramp on the HP driver
    sleep_ms(20);
    dac_i2c_write(0, 0x01, 0x01); // soft reset == RESET pin; drops to low-power defaults
}

// Set by the doorbell when the ESP's BT ring has drained and wants a top-up.
// Consumed by the Music refill path (mp3.h); the GBC path pushes one buffer per
// emulated frame and paces off the reported ring level instead, so it ignores it.
volatile bool g_bt_refill_wanted = false;

// --- GBC-over-BT ring pacing state (see gb_bt_audio_push below) -------------
// Declared up here so bt_stream_dropped() can wipe it: everything in it
// describes ONE streaming session, and carrying a stale ring level into the next
// connection would cap the first sends at a free space that no longer exists.
volatile uint32_t g_bt_pace_until_us = 0;   // absolute deadline for the loop metronome
volatile bool     g_bt_ring_paced    = false; // false => main.c uses its timer fallback
static uint32_t   s_bt_free_est      = 0;   // ring free space, frames, as last measured
static bool       s_bt_free_known    = false;
static uint32_t   s_bt_last_status_us = 0;  // last valid MISO status (drives the peek)
static uint32_t   s_bt_last_txn_us   = 0;   // last audio transaction (lag baseline)
static uint8_t    s_bt_bad_state     = 0;   // consecutive non-STREAMING state bytes

// Drop every trace of the current streaming session WITHOUT touching the codec.
// Split out of bt_stream_dropped() because the sleep/power-save hand-down
// (bt_link_suspend) needs exactly this half: it is on its way to cutting the
// audio rail, so re-initialising the DAC here would be undone microseconds later
// and the wake path re-inits it anyway.
static inline void bt_session_reset(void)
{
    // Clear the streaming flag FIRST: setup_dac() ends in apply_channel_mode(),
    // which skips the I2C write while it thinks BT still owns the (reset) DAC.
    g_bt_streaming     = false;
    g_bt_refill_wanted = false;
    // Session-scoped pacing state: the next connection starts from a clean slate
    // (unknown ring level, no deadline, no half-counted bad-state strike).
    g_bt_ring_paced    = false;
    g_bt_pace_until_us = 0;
    s_bt_free_known    = false;
    s_bt_free_est      = 0;
    s_bt_last_txn_us   = 0;
    s_bt_bad_state     = 0;
}

// Restore local audio output after the BT stream drops (disconnect / stop): re-init
// the codec, exactly like extreme_powersave_exit(). Shared by bt_audio_service()
// (GBC/boot, UART-detected) and the Music refill path (MISO-detected). Clears both
// BT flags.
//
// Unchanged from when the hand-off cut the rail: setup_dac() opens with the same
// P0 R1 soft reset dac_bt_release() left the chip in, so a full re-init is exactly
// what a reset-parked chip needs and there is no second wake path to keep in sync.
// (Reset wipes the register file, so EQ/DRC/3D have to be reprogrammed regardless.)
//
// NOT the sleep path: that one wants the session cleared but the codec left alone
// (bt_link_suspend -> bt_session_reset), since the rail is about to go down.
static inline void bt_stream_dropped(void)
{
    bt_session_reset();
    // The hand-off no longer touches this pin, but other paths (extreme powersave,
    // in-game menu, boot) do cycle it -- idempotent re-assert on a rare path.
    gpio_write(IOX_AUDIO_EN, 1);
    sleep_ms(10);                           // LDO settle before DAC I2C
    setup_dac();                            // re-init (was parked in soft reset)
    detect_headphones();
    prev_headphones_present = !headphones_present;  // force routing re-eval

    // The re-init WIPED the register file, digital volume included -- but every
    // path that maintains volume is CHANGE-driven: read_volume() only writes when
    // the pot moves more than a step from current_volume_level, and the mute /
    // driver logic only acts on a transition. So the cached values silently agree
    // with a chip that no longer holds them, and there is NO AUDIO until the user
    // happens to turn the wheel. So set volume + mute state from the knob now
    // (audio_volume_resync, as extreme_powersave_exit() does after its own
    // setup_dac()), then let read_volume() settle the routing.
    audio_volume_resync();
    read_volume();
    printf("[bt] disconnected -> DAC re-inited, audio to speaker\n");
}

// Hand the audio out over to BT: park the codec in soft reset (the rail stays up
// -- the volume pot hangs off it) and arm the session state both tees read.
// Called on every not-streaming -> STREAMING edge, whichever path spotted it:
// the doorbell (GBC/Music) or the wake-side reconnect below.
static inline void bt_take_over_audio(void)
{
    dac_bt_release();                       // codec into reset, rail (and pot) stay up
    g_bt_streaming      = true;
    g_bt_refill_wanted  = true;             // prime the first Music top-up
    g_bt_ring_paced     = false;            // no ring reading yet -> timer fallback
    s_bt_free_known     = false;
    s_bt_bad_state      = 0;
    s_bt_last_status_us = time_us_32();
    apply_channel_mode();                   // BT sink is stereo under CH_AUTO
    printf("[bt] streaming -> DAC in reset, audio to BT\n");
}

// MARK: - BT across sleep and extreme battery save
//
// Every sleep loop and MODE_POWERSAVE share one property: the app stops
// producing audio. Left alone, the ESP keeps a live A2DP link up over that --
// radio powered, sink held "connected", ring draining into padded silence -- and
// on a sleep that lasts hours the ESP is then the single largest consumer on the
// board while doing nothing at all. So the entry points hand the link DOWN
// (bt_link_suspend) and the exits bring it back UP (bt_link_resume).
//
// The asymmetry is deliberate: suspend is synchronous and bounded (a few hundred
// ms, and it is on a path that is already tearing the panel and the SD card
// down), while resume is a STATE MACHINE serviced from the app loops. A cold ESP
// needs ~500ms before it can answer UART and a sink can take seconds to accept a
// reconnect; blocking the wake -- or a power-save toggle mid-game -- for that
// would be worse than the few seconds of speaker audio the async path costs.
//
// If the sink never comes back, nothing is stuck: the DAC was re-inited by the
// wake path and audio simply stays local, exactly as if BT had never connected.
enum { BT_WAKE_IDLE = 0, BT_WAKE_BOOTING, BT_WAKE_CONNECTING };

static uint8_t  s_bt_saved_mac[6]    = {0};
static bool     s_bt_have_saved_mac  = false;  // sink to reconnect on wake
static bool     s_bt_esp_powered_off = false;  // we cut IOX_ESP_EN
static uint8_t  s_bt_wake_phase      = BT_WAKE_IDLE;
static uint32_t s_bt_wake_ready_us   = 0;      // ESP boot deadline (no UART before)
static uint32_t s_bt_wake_give_up_us = 0;      // reconnect window deadline
static uint32_t s_bt_wake_poll_us    = 0;      // next status poll
static uint32_t s_bt_wake_retry_us   = 0;      // next re-issued connect
static uint8_t  s_bt_wake_no_reply   = 0;      // consecutive silent status polls
static uint32_t s_bt_wake_hard_us    = 0;      // ceiling on the progress extension
// How long THIS job may keep trying. The sleep/power-save wake uses the full
// ESP_BT_RESUME_WINDOW_MS; the Bluetooth menu's auto-connect sweep shortens it
// per device so three unreachable slots don't hold the radio up for a minute
// (bt_request_connect_ex). Reset to the default by every plain resume.
static uint32_t s_bt_wake_window_ms  = ESP_BT_RESUME_WINDOW_MS;

// Cut the ESP's power -- and ONLY that: no link teardown, no BT bookkeeping, so a
// sink remembered across battery-save stays remembered. The tail of
// bt_link_suspend_full() below, which calls it, and on its own the way back down
// for a caller that raised the ESP just for its link (Play Cartridge, in
// cart_app.h). A no-op when already down, or on a build that never cuts it.
static inline void bt_esp_power_down(void)
{
#if ESP_SLEEP_POWER_DOWN
    if (s_bt_esp_powered_off) return;
    // Cut the ESP's power, then take IOX P16 back from the event line and return
    // it to its other role: the ESP's GPIO0 BOOT STRAP, an OUTPUT driven high.
    // Both halves are mandatory --
    //   - an unpowered ESP stops driving the pin, and a floating IOX INPUT
    //     chatters. A Port1 input change latches nINT, and NOTHING in the sleep
    //     loop clears a Port1-sourced latch (it only ever reads Port0), so the
    //     line would stay low forever: no further falling edge, no button wake.
    //   - the strap must read HIGH when EN rises again or the ESP boots into the
    //     ROM UART download loader instead of its app.
    // Order matters: EN first, so we are never driving the pin against a live ESP
    // still driving GPIO0. That leaves it floating for the two I2C writes in
    // between, which is exactly what the latch clear at the end is for.
    g_esp_event_pending      = false;       // an unread doorbell dies with it
    g_esp_event_line_enabled = false;       // esp_event_poll() no-ops while down
    gpio_write(IOX_ESP_EN, 0);              // ESP32 off
    gpio_write(IOX_ESP_BOOT, 1);            // strap level into the output register
    config_iox_port(1, IOX_PORT1_CONFIG);   // ...then bit6 back to OUTPUT
    iox_clear_port1_latch();                // drop any nINT the float just latched
    s_bt_esp_powered_off = true;
#endif
}

// Tear the BT link down and (by default) power the ESP32 off. Safe to call from
// any sleep/power-save entry, including when BT was never connected or the ESP is
// already down -- it is a no-op then bar the power cut.
//
// `remember_sink` = should the wake try to get this sink back? The alarm passes
// false ON PURPOSE: it wakes into the sunrise, whose alarm sound is played
// through the DAC, and taking audio back over to BT would park that DAC in reset
// and silence the alarm. Everything else passes true.
//
// `graceful` = tell the sink we are going, or just cut the radio's power under
// it? TESTED ON HARDWARE, and the intuitive answer is the wrong one for the paths
// that are LEAVING BT BEHIND. A sink that is told to disconnect treats the session
// as over and goes idle -- slower page scan, sniff, or not connectable until
// something wakes it -- and since our model is that WE page THEM
// (bt_auto_connect_start), that idle state is paid straight out of the next
// reconnect. A sink whose source simply vanishes does the opposite: it holds the
// link through its supervision timeout and keeps re-paging the device it lost, so
// it is still wide awake when we come back for it.
//
// So: graceful=true where the LINK ITSELF is what is ending and we keep running
// afterwards (sleep, power-save, the menu's Disconnect) -- leaving a sink hanging
// there is a bug, not a trade. graceful=false where the RADIO is going away
// (launching an app with no audio for it to carry), which is indistinguishable
// from the power-off case the sink already handles best. Same reasoning as the
// power-off note in bluetooth.h.
//
// graceful=false skips BOTH UART round trips, so it also cannot learn the peer
// MAC -- it only makes sense with remember_sink=false.
static inline void bt_link_suspend_full(bool remember_sink, bool graceful)
{
    // A reconnect still in flight is cancelled -- but its sink is NOT forgotten
    // (below): sleeping again moments after a wake would otherwise drop the device
    // we were in the middle of getting back, and the ESP may not even be answering
    // yet to tell us about it.
    bool reconnect_pending = (s_bt_wake_phase != BT_WAKE_IDLE);
    s_bt_wake_phase = BT_WAKE_IDLE;
    if (s_bt_esp_powered_off) return;       // already down (re-entry / nested sleep)

    // Any doorbell edge still unread dies with the link: leaving it set would send
    // the first post-wake bt_audio_service() into a UART round trip against an ESP
    // that is still cold-booting, for an event that no longer means anything.
    g_esp_event_pending = false;

    // Remember the sink BEFORE disconnecting -- the status goes to READY with an
    // all-zero peer the moment the link drops, so afterwards there is nothing to
    // reconnect to.
    watchdog_update();                      // two UART round trips follow (graceful)
    esp_link_bt_status_t st;
    if (!reconnect_pending) s_bt_have_saved_mac = false;
    if (!remember_sink)     s_bt_have_saved_mac = false;
    if (graceful && esp_link_bt_get_status(&st) &&
        (st.state == ESP_LINK_BT_CONNECTING ||
         st.state == ESP_LINK_BT_CONNECTED  ||
         st.state == ESP_LINK_BT_STREAMING)) {
        if (remember_sink) {
            for (int i = 0; i < 6; ++i) {
                if (st.mac[i]) { s_bt_have_saved_mac = true; break; }
            }
            if (s_bt_have_saved_mac) memcpy(s_bt_saved_mac, st.mac, 6);
        }

        // Only an ESTABLISHED link is worth waiting on. A pending CONNECTING
        // attempt has no A2DP session to close: there is nothing on the sink side
        // left hanging, and the ESP cannot even leave CONNECTING until its own
        // page attempt times out -- so waiting there burns the ENTIRE budget,
        // every time, for nothing. That is the common case at app launch (the
        // boot auto-connect sweep is still paging a sink that isn't there when the
        // launcher dispatches a non-audio app), and it is what made every such
        // launch visibly stall. Abort the page and go.
        const bool established = (st.state == ESP_LINK_BT_CONNECTED ||
                                  st.state == ESP_LINK_BT_STREAMING);
        esp_link_bt_disconnect();
        watchdog_update();
        // Let the ESP close A2DP properly rather than yanking its power mid-link:
        // a clean disconnect puts the sink back in its idle/pairable state instead
        // of leaving it waiting on a device that vanished. Bounded -- a sink that
        // never answers must not hold the sleep up. Status is polled BEFORE the
        // sleep so a link that drops immediately (the usual outcome) costs one
        // round trip instead of a fixed 50ms.
        for (uint32_t waited = 0; established && waited < ESP_BT_SUSPEND_WAIT_MS;
             waited += 50) {
            if (esp_link_bt_get_status(&st) && st.state < ESP_LINK_BT_CONNECTING) break;
            sleep_ms(50);
            watchdog_update();
        }
        printf("[bt] suspend: disconnected%s\n",
               s_bt_have_saved_mac ? " (will retry on wake)" : "");
    } else if (!graceful) {
        printf("[bt] release: ESP off, sink dropped without a disconnect\n");
    }

    bt_session_reset();   // stop both tees; the DAC is re-inited by the wake path

    bt_esp_power_down();
}

// Sleep / power-save / alarm: the link ends but the device keeps running, so the
// sink is told properly (see the `graceful` note above).
static inline void bt_link_suspend_ex(bool remember_sink) {
    bt_link_suspend_full(remember_sink, true);
}
static inline void bt_link_suspend(void) { bt_link_suspend_ex(true); }

// Bring the link back after a sleep / power-save exit. Returns immediately: the
// ESP boot wait, the event-line handover and the reconnect are all driven by
// bt_link_service() from the app loops.
static inline void bt_link_resume_ex(uint32_t window_ms)
{
    if (!s_bt_esp_powered_off && !s_bt_have_saved_mac) return;  // nothing suspended

    // NO run_mode test here, deliberately. "Don't come back up while still in
    // power-save" is a property of the SLEEP-WAKE caller, not of resuming, and
    // testing it here silently broke the power-save EXIT: ig_set_mode_normal()
    // assigns run_mode AFTER calling extreme_powersave_exit(), so the mode still
    // read MODE_POWERSAVE at the moment we were asked to bring the link back, and
    // we returned without ever re-powering the ESP. The guard now lives in
    // wakeup_and_start_peripherals(), which is the only caller that can wake INTO
    // power-save.
    s_bt_wake_window_ms = window_ms ? window_ms : ESP_BT_RESUME_WINDOW_MS;

    uint32_t now = time_us_32();
    if (s_bt_esp_powered_off) {
        gpio_write(IOX_ESP_EN, 1);          // strap (P16) is already high, driven
        s_bt_esp_powered_off = false;
        s_bt_wake_ready_us   = now + ESP_BT_BOOT_MS * 1000u;
    } else {
        s_bt_wake_ready_us   = now;
    }
    // Armed from HERE, not from the first service call: an app that never services
    // the wake (the launcher, a menu left open) would otherwise keep it pending
    // indefinitely and fire a connect hours later, at a sink the user has walked
    // away from. bt_link_service() re-arms it once the reconnect actually starts.
    s_bt_wake_give_up_us = s_bt_wake_ready_us + s_bt_wake_window_ms * 1000u;
    s_bt_wake_hard_us    = s_bt_wake_give_up_us + ESP_BT_CONNECT_GRACE_MS * 1000u;
    s_bt_wake_phase      = BT_WAKE_BOOTING;
}

static inline void bt_link_resume(void) { bt_link_resume_ex(ESP_BT_RESUME_WINDOW_MS); }

// Drive the post-wake bring-up. Called from the app loops (via bt_audio_service()
// for GBC, and the Music loop); a single compare in the common idle case.
static inline void bt_link_service(void)
{
    if (s_bt_wake_phase == BT_WAKE_IDLE) return;

    // Someone else already got there. The doorbell path (bt_audio_service /
    // bt_music_doorbell) sees the ESP's own STREAMING transition and hands audio
    // over the instant it lands, which is usually BEFORE this poll's next turn --
    // and without this the poll then ran bt_take_over_audio() a second time on an
    // already-live stream: a redundant de-pop ramp + 20ms sleep + I2C at a codec
    // in reset, and worse, it wiped the ring pacing state mid-stream. (Tell in the
    // log: two "[bt] streaming -> DAC in reset" lines back to back.)
    if (g_bt_streaming) { s_bt_wake_phase = BT_WAKE_IDLE; return; }

    uint32_t now = time_us_32();

    // Whole-window expiry, checked in every phase (see bt_link_resume).
    if ((int32_t)(now - s_bt_wake_give_up_us) >= 0) {
        // A connect the ESP says is STILL IN PROGRESS is progress, not failure.
        // Sinks that were asleep -- AirPods coming out of a case are the normal
        // case -- routinely need longer than one window to answer a page, and
        // expiring on the clock alone CANCELS an attempt that was about to
        // succeed (the tell is "[bt] suspend: disconnected" right after the
        // give-up: we tore down a live CONNECTING state). Extend while the ESP
        // reports progress, bounded by a hard ceiling so a sink stuck half-way
        // can never hold the radio up forever.
        esp_link_bt_status_t pst;
        if ((int32_t)(now - s_bt_wake_hard_us) < 0 &&
            esp_link_bt_get_status(&pst) &&
            (pst.state == ESP_LINK_BT_CONNECTING || pst.state == ESP_LINK_BT_CONNECTED)) {
            s_bt_wake_give_up_us = now + ESP_BT_RESUME_POLL_MS * 1000u;
            return;
        }
        printf("[bt] wake: sink did not come back, staying on the speaker\n");
        s_bt_wake_phase = BT_WAKE_IDLE;
        return;
    }

    if ((int32_t)(now - s_bt_wake_ready_us) < 0) return;    // ESP still cold-booting

    if (s_bt_wake_phase == BT_WAKE_BOOTING) {
        // The ESP app is up, so hand P16 back to it as the event-line doorbell.
        // Safe against a bus fight: the ESP configures GPIO0 as an output LAZILY,
        // on its first esp_link_event_signal(), and it signals nothing until we
        // give it something to do -- which is the connect below.
        if (!g_esp_event_line_enabled) esp_event_line_enable();
        g_esp_event_pending = false;

        if (!s_bt_have_saved_mac) { s_bt_wake_phase = BT_WAKE_IDLE; return; }

        // ESP_BT_BOOT_MS is an ESTIMATE of the ESP's cold boot, and being even
        // slightly short here cost a full 500ms connect timeout inside the game
        // loop -- one second at FPS 32 on hardware, right on the line below.
        // Worse, the connect was aimed at an ESP whose BT STACK may still be
        // coming up (ESP_BT_STACK_READY_MS is 4s against this 500ms), and the
        // ESP answers those with a flat refusal: esp_link_bt_connect() returns
        // false immediately while s_bt_state == ESP_LINK_BT_OFF.
        //
        // So probe first, and ONLY issue the connect once the ESP is both
        // answering and out of OFF. One cheap round trip, and it must be
        // BT_GET_STATUS rather than the connect itself -- see ESP_BT_COLD_PROBE_MS
        // for why probing with the connect is unsafe (a slow reply reads as a
        // dead ESP, and re-sending restarts a page already in flight).
        //
        // Same shape as the scan path's bt_esp_power_up_blocking() wait, just
        // asynchronous: a miss re-arms at the poll cadence instead of blocking.
        esp_link_bt_status_t bst;
        if (!esp_link_bt_get_status_ex(&bst, ESP_BT_COLD_PROBE_MS) ||
            bst.state == ESP_LINK_BT_OFF) {
            s_bt_wake_ready_us = now + ESP_BT_RESUME_POLL_MS * 1000u;
            return;                 // still BOOTING; the give-up above still bounds this
        }

        printf("[bt] wake: reconnecting to %02x:%02x:%02x:%02x:%02x:%02x\n",
               s_bt_saved_mac[0], s_bt_saved_mac[1], s_bt_saved_mac[2],
               s_bt_saved_mac[3], s_bt_saved_mac[4], s_bt_saved_mac[5]);
        esp_link_bt_connect(s_bt_saved_mac);    // full timeout: the ESP is up now
        s_bt_wake_phase      = BT_WAKE_CONNECTING;
        s_bt_wake_no_reply   = 0;
        s_bt_wake_poll_us    = now + ESP_BT_RESUME_POLL_MS  * 1000u;
        s_bt_wake_retry_us   = now + ESP_BT_RESUME_RETRY_MS * 1000u;
        s_bt_wake_give_up_us = now + s_bt_wake_window_ms * 1000u;
        s_bt_wake_hard_us    = s_bt_wake_give_up_us + ESP_BT_CONNECT_GRACE_MS * 1000u;
        return;
    }

    // Poll (slowly -- one UART round trip) until the sink is streaming again.
    if ((int32_t)(now - s_bt_wake_poll_us) < 0) return;
    s_bt_wake_poll_us = now + ESP_BT_RESUME_POLL_MS * 1000u;

    esp_link_bt_status_t st;
    if (esp_link_bt_get_status(&st)) {
        s_bt_wake_no_reply = 0;
        if (st.state == ESP_LINK_BT_STREAMING) {
            bt_take_over_audio();
            s_bt_wake_phase = BT_WAKE_IDLE;
            return;
        }
        // Fell back to idle: the attempt failed (sink asleep / out of range).
        // Re-issue, but slowly -- an attempt that is still in flight reports
        // CONNECTING/CONNECTED and must be left alone.
        if (st.state <= ESP_LINK_BT_READY && (int32_t)(now - s_bt_wake_retry_us) >= 0) {
            esp_link_bt_connect(s_bt_saved_mac);
            s_bt_wake_retry_us = now + ESP_BT_RESUME_RETRY_MS * 1000u;
        }
    } else if (++s_bt_wake_no_reply >= 3) {
        // The ESP itself isn't answering (never booted, link wedged). Every poll
        // then costs a full UART timeout INSIDE the game loop -- a visible hitch
        // once a second for the whole window. Three strikes and we stop: there is
        // nothing on the other end to reconnect to.
        printf("[bt] wake: ESP not responding, giving up on the reconnect\n");
        s_bt_wake_phase = BT_WAKE_IDLE;
    }
    // The overall give-up is handled at the top, so it applies in every phase.
}

// MARK: - BT connect engine, as used by the Bluetooth menu
//
// The Bluetooth menu (bluetooth.h) drives connects through the SAME state machine
// the sleep/power-save wake uses -- it already knows how to re-power a cold ESP,
// wait out its boot, hand P16 back as the event line, retry, and give up. The
// menu only adds WHICH device and HOW LONG to try.
//
// The ESP is powered ON only while it has something to do: a connect job, a scan,
// or a live link. There is no "Bluetooth is on but idle" state to get stuck in --
// the radio is the single largest consumer on the board.

// Is a connect job (menu-issued or post-sleep) still in flight?
static inline bool bt_link_busy(void) { return s_bt_wake_phase != BT_WAKE_IDLE; }

// Is the ESP powered? Every UART call costs a full timeout when it is not, so
// callers MUST gate their status polls on this.
static inline bool bt_esp_is_powered(void) { return !s_bt_esp_powered_off; }

// Bring the ESP's power back up and wait until its LINK answers -- and no
// further. Since ESP fw 1.43 the link is up ~0.8 s before the Bluetooth stack
// (the ESP brings BT up in the background), so a caller that never touches BT --
// the cart port: the Cart app and Play Cartridge -- starts that much sooner than
// it did behind bt_esp_power_up_blocking(). Safe/no-op if already powered. False
// if a cold ESP never answered; its first real command fails the same way.
static inline bool bt_esp_power_up_link_blocking(void)
{
    if (!s_bt_esp_powered_off) {
        if (!g_esp_event_line_enabled) esp_event_line_enable();
        return true;
    }
    gpio_write(IOX_ESP_EN, 1);              // strap (P16) already high, driven
    s_bt_esp_powered_off = false;
    // Polled rather than a fixed ESP_BT_BOOT_MS sleep: a PING the ESP gets
    // before its UART is up is simply lost, and the first answer means the app
    // is running -- which is also what makes the P16 handover below safe.
    const bool up = esp_link_wait_ready(ESP_LINK_READY_MS);
    // Only now hand P16 back to the ESP as the doorbell: it configures GPIO0 as
    // an output lazily (first signal), so there is no bus fight against the strap.
    if (!g_esp_event_line_enabled) esp_event_line_enable();
    g_esp_event_pending = false;
    return up;
}

// Wait for the ESP's Bluetooth stack (controller + Bluedroid + A2DP) to leave
// ESP_LINK_BT_OFF, polled every 100 ms up to `budget_ms`. Since fw 1.43 the link
// answers before the stack is up, so anything that needs BT itself waits here.
// A stack that is already up costs one round trip. Callers have already seen the
// link answer, so NO answer is a link that went away, not a stack still
// starting: three of those in a row end the wait instead of sitting out the
// whole budget one reply timeout at a time.
static inline bool bt_esp_wait_stack(uint32_t budget_ms)
{
    uint8_t silent = 0;
    for (uint32_t waited = 0; waited < budget_ms; waited += 100) {
        esp_link_bt_status_t st;
        if (esp_link_bt_get_status(&st)) {
            if (st.state != ESP_LINK_BT_OFF) return true;
            silent = 0;
        } else if (++silent >= 3) {
            return false;
        }
        sleep_ms(100);
        watchdog_update();
    }
    return false;
}

// Bring the ESP's power back up and wait until its Bluetooth stack is ready,
// synchronously. Only for the paths that need BT RIGHT NOW (the pair scan): the
// connect job below waits asynchronously instead. Safe/no-op if already powered.
static inline void bt_esp_power_up_blocking(void)
{
    const bool was_off = s_bt_esp_powered_off;
    const bool up = bt_esp_power_up_link_blocking();
    if (!was_off || !up) return;            // already up, or nothing to wait for

    // The link answering says nothing about the BT stack, which finishes coming
    // up AFTER it and reports OFF until it does -- an inquiry issued into that
    // window is simply dropped, which on screen is indistinguishable from
    // "nothing found". The reconnect path never tripped over this because it
    // re-issues its connect every few seconds; a scan gets ONE shot, so wait for
    // the stack here.
    bt_esp_wait_stack(ESP_BT_STACK_READY_MS);
}

// Start a connect attempt at `mac`, powering the ESP up first if it is off.
// Asynchronous: bt_link_service() (already called from every app loop) drives it
// and hands audio over on success. `window_ms` = how long to keep trying.
static inline void bt_request_connect_ex(const uint8_t mac[6], uint32_t window_ms)
{
    memcpy(s_bt_saved_mac, mac, 6);
    s_bt_have_saved_mac = true;
    s_bt_wake_phase     = BT_WAKE_IDLE;     // supersede any job already running
    bt_link_resume_ex(window_ms);
}

static inline void bt_request_connect(const uint8_t mac[6])
{
    bt_request_connect_ex(mac, ESP_BT_RESUME_WINDOW_MS);
}

// Abandon a connect job that is still in flight -- the Bluetooth menu's B-cancel.
//
// The windows are long ON PURPOSE (a sink coming out of a case routinely needs
// more than one, which is what ESP_BT_CONNECT_GRACE_MS exists for), so the menu's
// blocking wait can otherwise sit there for ESP_BT_MENU_TRY_MS + the grace with
// the controls dead and no way out. This is the way out.
//
// Two things have to happen beyond dropping the phase:
//   - TELL THE ESP. A page it has already started runs to its own timeout
//     regardless of what we stop doing, and until it does, the ESP sits in
//     CONNECTING -- where the next connect request is ignored and the auto-connect
//     sweep reads "still busy". esp_link_bt_disconnect() aborts it.
//   - FORGET THE SINK. s_bt_saved_mac is what a later bt_link_resume() dials, so
//     leaving it set would have a post-sleep wake quietly reconnect the device the
//     user just explicitly gave up on.
//
// Deliberately does NOT power the ESP down: the caller is still sitting on the
// Bluetooth screen (which may connect to something else next), and that screen's
// exit already enforces the "never leave the radio idle" invariant.
static inline void bt_link_cancel_connect(void)
{
    if (s_bt_wake_phase == BT_WAKE_IDLE) return;
    s_bt_wake_phase     = BT_WAKE_IDLE;
    s_bt_have_saved_mac = false;
    if (!s_bt_esp_powered_off) esp_link_bt_disconnect();
    printf("[bt] connect cancelled\n");
}

// Drop the link and power the ESP off: the menu's "Disconnect", the end of a
// failed auto-connect sweep, and entering an app that has no audio to send.
//
// bt_link_suspend_full() deliberately leaves the codec in reset (its sleep caller
// is about to cut the rail and the wake re-inits), so a disconnect that stays
// AWAKE has to bring local audio back itself -- otherwise the speaker is dead
// until the next reboot. `remember_sink=false`: this is a deliberate teardown,
// nothing should quietly reconnect afterwards.
//
// `graceful=false` (bt_link_release) is for LEAVING BT BEHIND rather than ending
// a session the user is watching: entering an app with no audio for the radio to
// carry. Announcing that disconnect puts the sink to sleep and makes the next
// auto-connect wait for it to wake up, so the radio just goes away instead. See
// the `graceful` note on bt_link_suspend_full().
static inline void bt_link_power_down_ex(bool graceful)
{
    bool was_streaming = g_bt_streaming;
    bt_link_suspend_full(false, graceful);
    if (was_streaming) bt_stream_dropped();   // codec back, audio to the speaker
}

static inline void bt_link_power_down(void) { bt_link_power_down_ex(true); }
static inline void bt_link_release(void)    { bt_link_power_down_ex(false); }

// THE INVARIANT, re-checked from the app loops: the ESP is powered only while it
// has a job.
//
// Every DELIBERATE teardown enforces this at its own exit -- the sweep giving up
// (bt_auto_service), the BT screens closing, a non-audio app launch, the boot
// dispatch in main.c. A connect that simply GAVE UP had no such exit:
// bt_link_service() drops the phase to IDLE without touching power, and
// bt_auto_service() only powers down when it owns a sweep. So a reconnect that
// failed OUTSIDE a sweep -- the sleep / power-save resume with the sink sitting
// in its case, which is the ordinary way that ends, not an edge case -- left the
// radio up with no link and no job for the rest of the session, until the next
// app dispatch or a trip through the BT menu.
//
// Called AFTER bt_link_service() + bt_auto_service() have both had their turn,
// so it cannot race the sweep re-arming for its next candidate (the phase is IDLE
// in between those two calls by design).
//
// Same predicate the Bluetooth screen's exit uses, plus the scan flag. Ordered so
// the common case -- radio already down -- costs a single bool read.
static inline void bt_enforce_radio_invariant(void)
{
    if (!(bt_esp_is_powered() && !g_bt_streaming && !bt_link_busy()
          && !g_bt_scanning && !bt_sweep_running()))
        return;

    // KEEP THE SINK. bt_link_power_down() means "a deliberate teardown, nothing
    // should quietly reconnect afterwards", so bt_link_suspend_full() drops
    // s_bt_have_saved_mac -- via BOTH `!remember_sink` and `!reconnect_pending`,
    // the latter being true here because the phase went IDLE just above us.
    //
    // That is right for Disconnect and for launching a silent app. It is WRONG
    // here: this fires after a reconnect GAVE UP, which is not the user ending
    // the session. Letting it forget the MAC killed auto-reconnect for the rest
    // of the session -- the next wake reached the BOOTING phase, found no saved
    // sink and returned without ever issuing a connect. The pre-invariant code
    // left the sink intact (it simply never powered down), and every later wake
    // retried it; that is the behaviour being preserved here.
    const bool     had_mac = s_bt_have_saved_mac;
    uint8_t        mac[6];
    if (had_mac) memcpy(mac, s_bt_saved_mac, 6);

    bt_link_power_down();

    if (had_mac) { memcpy(s_bt_saved_mac, mac, 6); s_bt_have_saved_mac = true; }
}

// MARK: - GBC-over-BT: ring-paced audio out
//
// THE METRONOME IS THE ESP, NOT US. On the DAC path the loop is paced by
// i2s_dma_write's drain-wait: the DREQ pulls samples at a real 44.1 kHz and the
// emulator can only run as fast as the DMA frees the buffer. Over BT the DAC is
// powered down, so that clock is gone -- and the ESP's A2DP media task becomes
// the real consumer, pulling from its 12288-frame ring at true real time off its
// OWN crystal (see the long note in esp_link_spi.h).
//
// The old GBC path ignored that: it blind-sent every frame's PCM and paced the
// loop from an RP-side timer at the nominal buffer period. Two free-running
// clocks with no feedback can only diverge -- run a hair fast and the ring pins
// full, where the ESP silently DROPS every tail we overflow; a hair slow and it
// drains to empty and the ESP pads silence. Either way it degrades over minutes
// with nothing reporting it.
//
// So do what Music does: the ring's reported free space IS the flow control.
// Every send reads it back off MISO, and the next frame's deadline is re-derived
// from that MEASURED level -- it predicts when to run the next frame, it never
// generates audio timing, so error cannot accumulate.
//
// State lives above bt_stream_dropped() so a disconnect can wipe it:
//   g_bt_pace_until_us  - absolute deadline main.c's metronome sleeps to
//   g_bt_ring_paced     - have a real reading? if not, main.c uses its timer
//   s_bt_free_est/known - ring free space, frames
//   s_bt_last_txn_us    - baseline for undoing the one-transaction status lag
//   s_bt_last_status_us - drives the keepalive peek
//   s_bt_bad_state      - consecutive non-STREAMING state bytes

// Fold one MISO status reading into the pacing state. `sent` is what went out in
// the transaction that produced `f`.
//
// THE READING IS ONE TRANSACTION OLD and that lag has to be undone, or the loop
// oscillates instead of settling. The ESP prepares its status right AFTER
// servicing a transaction, and we clock it out on the NEXT one -- so `f` is the
// free space as of the PREVIOUS send, missing both what the sink has drained
// since and the frames we just pushed. Music can ignore that (its chunks go
// back-to-back, so nothing drains in between), but here the transactions are a
// whole frame apart, and feeding that stale level straight into the sleep makes
// each frame correct for the error of the frame before it: a unit-delay loop at
// gain 1, which rings forever instead of damping. Extrapolating the drain across
// the measured gap puts the estimate back in the present, and the correction then
// settles in a single frame.
static inline void bt_ring_status_seen(uint16_t f, uint8_t st, uint32_t sent)
{
    uint32_t now = time_us_32();

    if (f != 0xFFFFu) {
        // Drain since the reading was taken: the A2DP media task pulls at the
        // stream rate off its own clock, so elapsed time IS frames consumed.
        uint32_t gap_us = s_bt_last_txn_us ? (now - s_bt_last_txn_us) : 0;
        if (gap_us > ESP_SPI_AUDIO_GB_PEEK_GAP_US)
            gap_us = ESP_SPI_AUDIO_GB_PEEK_GAP_US;   // long quiet stretch: don't over-credit
        uint32_t drained  = (uint32_t)((uint64_t)gap_us * AUDIO_SAMPLE_RATE / 1000000ull);
        uint32_t free_now = (uint32_t)f + drained;
        free_now = (free_now > sent) ? (free_now - sent) : 0;
        if (free_now > ESP_SPI_AUDIO_RING_FRAMES) free_now = ESP_SPI_AUDIO_RING_FRAMES;

        s_bt_free_est   = free_now;
        s_bt_free_known = true;

        uint32_t fill    = ESP_SPI_AUDIO_RING_FRAMES - free_now;
        uint32_t wait_us = 0;
        if (fill > ESP_SPI_AUDIO_GB_TARGET_FILL) {
            // Ahead of the sink: sleep off exactly the surplus, so the ring
            // settles back onto the target instead of pinning at either end.
            wait_us = (uint32_t)((uint64_t)(fill - ESP_SPI_AUDIO_GB_TARGET_FILL)
                                 * 1000000ull / AUDIO_SAMPLE_RATE);
            if (wait_us > ESP_SPI_AUDIO_GB_MAX_WAIT_US)
                wait_us = ESP_SPI_AUDIO_GB_MAX_WAIT_US;
        }
        // Behind target -> deadline in the past -> the loop free-runs and catches
        // up on its own. No "borrow": the shortfall is already lost time.
        g_bt_pace_until_us  = now + wait_us;
        g_bt_ring_paced     = true;
        s_bt_last_status_us = now;
    } else if (s_bt_free_known) {
        // No status this transaction: assume the frames we sent simply landed, so
        // we still can't overrun. The next valid reply re-measures from scratch.
        s_bt_free_est = (s_bt_free_est > sent) ? (s_bt_free_est - sent) : 0;
    }
    s_bt_last_txn_us = now;   // every transaction moves the extrapolation baseline

    // Disconnect shows up here, on the state byte the ESP stamps into every audio
    // reply -- NOT on the doorbell, whose toggle-edge is lossy. One glitched or
    // stale byte must not tear the path down, so require two in a row.
    if (st != 0xFFu) {
        if (st != ESP_LINK_BT_STREAMING) {
            if (++s_bt_bad_state >= 2) {
                bt_stream_dropped();      // audio back to the speaker (clears the strike)
                bt_on_stream_lost();      // ...and decide the radio's fate (bluetooth.h)
            }
        } else {
            s_bt_bad_state = 0;
        }
    }
}

// Push ONE emulated frame's PCM to the ESP ring and set the loop's next deadline.
// Called in place of the DAC write while BT owns the audio (main.c). Cheap in the
// steady state: a frame (~738) fits inside one chunk, so it is ONE CS burst plus
// a bounded sleep that main.c takes at the bottom of the loop, where the frame's
// remaining slack (SD autosave, LCD) has already been spent.
static inline void gb_bt_audio_push(const int16_t *pcm, uint32_t nframes)
{
    if (!pcm || nframes == 0) return;

    uint32_t off            = 0;
    uint32_t wait_budget_us = ESP_SPI_AUDIO_GB_MAX_WAIT_US;

    while (off < nframes) {
        uint32_t rem = nframes - off;
        uint32_t nf  = (rem > ESP_SPI_AUDIO_CHUNK_FRAMES) ? ESP_SPI_AUDIO_CHUNK_FRAMES : rem;
        // NEVER offer more than the ring said it can hold: the ESP drops the tail
        // it cannot fit and reports nothing, so anything past `free` is lost audio.
        // Unknown level (first send of a session) offers a full chunk; the reply
        // corrects us.
        if (s_bt_free_known && nf > s_bt_free_est) nf = s_bt_free_est;

        if (nf == 0) {
            // No room at all. This is the back-pressure that paces us -- wait for
            // the ESP to drain, but never past the budget: a wedged link must not
            // freeze the game. Whatever is left over is dropped (the ring already
            // holds a full target's worth, so nothing audible is missing yet).
            uint32_t need_us = (uint32_t)((uint64_t)rem * 1000000ull / AUDIO_SAMPLE_RATE);
            if (need_us > wait_budget_us) need_us = wait_budget_us;
            if (need_us == 0) break;
            sleep_us(need_us);
            wait_budget_us -= need_us;
            // Credit the drain we just waited out rather than spending an SPI
            // transaction to re-read it; the next send's reply re-measures anyway.
            s_bt_free_est += (uint32_t)((uint64_t)need_us * AUDIO_SAMPLE_RATE / 1000000ull);
            continue;
        }

        uint16_t f = 0xFFFFu; uint8_t st = 0xFFu;
        size_t sent = esp_link_spi_audio_send_chunk_s16(pcm + (size_t)off * 2, nf,
                                                        g_bt_gain_q8, &f, &st);
        off += (uint32_t)sent;
        bt_ring_status_seen(f, st, (uint32_t)sent);   // updates free_est + deadline

        if (sent == 0) break;        // no progress (link down / scratch alloc failed)
        if (!g_bt_streaming) break;  // status byte just tore the stream down
    }
}

// GBC + boot-reconcile doorbell handler.
//
// While streaming, a doorbell is only the ESP asking for a refill, which the GBC
// path does not need (it pushes every frame) -- so it costs NOTHING here. It used
// to trigger a UART status round-trip, rate-limited to 300 ms, and that rate limit
// CONSUMED the edge it skipped: since fw 1.19 rings a doorbell every ~23 ms of
// drain, the one edge that mattered -- the disconnect -- was almost always the one
// swallowed, and with the stream down no further doorbells ever came to retry.
// g_bt_streaming then stayed true forever: DAC parked in reset, game audio gone
// until reboot. Disconnect now comes off the MISO state byte of every audio
// transaction (bt_ring_status_seen), the same way Music has always caught it.
//
// Before streaming, a doorbell may be a connect edge -> one UART GET_STATUS.
static inline void bt_audio_service(void)
{
    // Post-sleep / post-power-save bring-up, if one is pending. Must come first:
    // while the ESP is still cold-booting there is nothing to ask over UART, and
    // this is what re-arms the doorbell the block below reads.
    bt_link_service();
    bt_auto_service();          // step the auto-connect sweep (bluetooth.h)
    bt_enforce_radio_invariant();   // a give-up must not leave the radio up

    if (g_esp_event_pending) {
        g_esp_event_pending = false;            // consume the edge
        if (!g_bt_streaming) {
            esp_link_bt_status_t st;
            if (esp_link_bt_get_status(&st) && st.state == ESP_LINK_BT_STREAMING) {
                bt_take_over_audio();
            }
        }
    }

    // Keepalive. The state byte only arrives on audio transactions, and there are
    // frames that push none (battery-save mode, frame-skip). Poke a header-only
    // peek so a disconnect during a quiet stretch is still caught.
    if (g_bt_streaming &&
        (uint32_t)(time_us_32() - s_bt_last_status_us) >= ESP_SPI_AUDIO_GB_PEEK_GAP_US) {
        uint16_t f = 0xFFFFu; uint8_t st = 0xFFu;
        esp_link_spi_audio_send_chunk_s16(NULL, 0, g_bt_gain_q8, &f, &st);
        s_bt_last_status_us = time_us_32();     // don't spin if the ESP says nothing
        bt_ring_status_seen(f, st, 0);
    }
}

// Music-app doorbell handler. While streaming, a doorbell is the ESP asking for a
// ring refill: just flag it (NO UART) -- the refill path reads ring-free + BT
// state off MISO to pace the top-up AND to catch a disconnect. Before streaming,
// it's a connect edge: one UART GET_STATUS to take audio over to BT.
static inline void bt_music_doorbell(void)
{
    bt_link_service();          // pending post-sleep bring-up (no-op otherwise)
    bt_auto_service();          // step the auto-connect sweep (bluetooth.h)
    bt_enforce_radio_invariant();   // a give-up must not leave the radio up

    if (!g_esp_event_pending) return;
    g_esp_event_pending = false;

    if (g_bt_streaming) { g_bt_refill_wanted = true; return; }

    esp_link_bt_status_t st;
    if (!esp_link_bt_get_status(&st)) return;
    if (st.state != ESP_LINK_BT_STREAMING) return;   // still connecting / other
    bt_take_over_audio();
}
#endif // ENABLE_ESP
