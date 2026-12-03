#ifndef POKEWALKER_H
#define POKEWALKER_H

// ============================================================================
// pokewalker.h - the Pokewalker packet layer, and the Phase 1 "Test A" probe.
//
// docs/ir-and-pokewalker.md is the spec for all of this: framing in §5.1,
// session in §5.2, command list in §5.3, phase plan in §7.
//
// WHERE THIS SITS
//   RP2350 (here)          builds packets, computes the checksum, applies the
//                          0xAA whitening, drives the probe.
//   ESP32 (esp_link_ir.c)  is a dumb SIR modem: hardware IrDA encoding on
//                          UART2 -> GPIO32 -> FET -> IR LED. Nothing above the
//                          physical layer lives there.
//
// TRANSMIT ONLY, ON PURPOSE. The board's receiver is a TSOP77438, a 38 kHz
// demodulating remote-control part that physically cannot decode IrDA SIR
// (§0). There is no pw_recv() and there cannot be one until a PD12-21B front
// end is fitted (Phase 3). Everything here is written so that the receive half
// slots in later without changing the packet layer.
//
// THE TWO EASY WAYS TO GET THIS WRONG (both cost the same silent failure):
//
//   1. Checksum-vs-whitening ORDER. Build the packet in PLAINTEXT, compute the
//      checksum over the plaintext with the checksum field zeroed, and only
//      THEN XOR every byte on the way out. The XOR is a physical-layer thing;
//      the checksum is a protocol thing. pw_build_packet() and pw_tx_packet()
//      keep that split - the builder never whitens, the sender always does.
//
//   2. Checksum BYTE ORDER, which is a genuine unknown. pw_checksum() already
//      byte-swaps its result (that swap is part of the documented function),
//      and no source states whether the swapped value is then stored little-
//      or big-endian into header bytes 2-3. Guess wrong and the walker
//      silently ignores the packet - which looks EXACTLY like "the walker
//      cannot hear us", i.e. a false negative on Test A itself. So both
//      orderings are built (PW_CSUM_LE / PW_CSUM_BE) and the probe tries each
//      in turn. Do not collapse this to one until hardware has answered it.
//
// Header-only, no state except the probe's PRNG. Include AFTER esp_link.h.
// ============================================================================

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/watchdog.h"

#include "settings_esp_link.h"
#include "esp_link.h"

// ---- Framing (§5.1) --------------------------------------------------------
// 8-byte header, then optional payload:
//   0   1  command
//   1   1  argument/flags (0x01 from the game, 0x02 from the walker)
//   2   2  checksum
//   4   4  session ID
#define PW_HDR_LEN          8u
#define PW_OFF_CMD          0u
#define PW_OFF_ARG          1u
#define PW_OFF_CSUM         2u
#define PW_OFF_SESSION      4u
#define PW_OFF_PAYLOAD      8u

// The identity packet (0x22 and friends) is 0x68 = 104 payload bytes, the
// largest thing on the wire, so 112 total. That is why ESP_LINK_MAX_PAYLOAD
// was widened to 128 in Phase 0 - a whole walker packet fits in one link frame.
#define PW_MAX_PAYLOAD      104u
#define PW_MAX_PACKET       (PW_HDR_LEN + PW_MAX_PAYLOAD)   /* 112 */

// Argument byte: who is speaking.
#define PW_ARG_FROM_GAME    0x01u
#define PW_ARG_FROM_WALKER  0x02u

// Every byte on the wire is XOR 0xAA. Physical layer, below the checksum.
#define PW_WHITEN_XOR       0xAAu

// ---- Commands (§5.3) -------------------------------------------------------
#define PW_CMD_EEPROM_WRITE_LZ      0x00u  /* game->walker, 128 B to 0xYY00   */
#define PW_CMD_EEPROM_WRITE_LZ_HI   0x80u  /* ...same, to 0xYY80              */
#define PW_CMD_EEPROM_WRITE         0x02u  /* game->walker, direct, 128 B     */
#define PW_CMD_EEPROM_WRITE_HI      0x82u
#define PW_CMD_EEPROM_WRITE_ACK     0x04u  /* walker->game                    */
#define PW_CMD_EEPROM_READ          0x0Cu  /* game->walker: u16 addr + u8 len */
#define PW_CMD_EEPROM_READ_REPLY    0x0Eu  /* walker->game: the bytes         */
#define PW_CMD_IDENTITY_REQ         0x20u  /* game->walker                    */
#define PW_CMD_IDENTITY_REPLY       0x22u  /* walker->game, 104 B payload     */
#define PW_CMD_RESET_RTC            0x2Au  /* reset walker + set its clock    */
#define PW_CMD_GAME_IDENTITY_A      0x32u  /* game identity, 0x22's shape ... */
#define PW_CMD_GAME_IDENTITY_B      0x40u
#define PW_CMD_GAME_IDENTITY_C      0x52u
#define PW_CMD_GAME_IDENTITY_D      0x60u
#define PW_CMD_START_WALK           0x5Au  /* -> walk-start ANIMATION         */
#define PW_CMD_WALK_START_INIT      0x38u  /* same, but zeroes today's steps  */
#define PW_CMD_PING                 0x24u
#define PW_CMD_PONG                 0x26u
#define PW_CMD_CONNECT_COMPLETE     0x66u
#define PW_CMD_IDENTITY_ACK         0x34u
#define PW_CMD_GIFT_POKEMON         0xC2u
#define PW_CMD_GIFT_ITEM            0xC4u
#define PW_CMD_AWARD_ROUTE          0xC6u
// Session establishment (§5.2). The walker advertises 0xFC as a BARE BYTE (not
// a packet) every ~100 ms, 20 times, then errors out.
// Cleanly ends a connection: ROM:000014BC rxed_0xF4 -> the normal exit path,
// with commsErrorMessageId still 0, so NO error screen is shown. Session-checked
// (0xF4 < 0xF8) and writes nothing, which is what makes it the safe probe for
// the session sweep.
#define PW_CMD_DISCONNECT           0xF4u  /* game->walker, end the session   */
#define PW_CMD_ADVERTISE            0xFCu  /* walker->game, single byte       */
#define PW_CMD_SESSION_START        0xFAu  /* game->walker, carries our ID    */
#define PW_CMD_SESSION_REPLY        0xF8u  /* walker->game, carries its ID    */

// ---- Checksum byte order: ANSWERED 2026-08-26, no longer a question --------
// pw_checksum() returns an already-byte-swapped value (the swap is part of the
// documented function), and no *document* says which way that result is then
// stored into header bytes 2-3. Two independent IMPLEMENTATIONS do say, and
// they agree:
//
//   mamba2410/pokewalker-rce  src/arduino-send/pw_utils.cpp  (drives a REAL
//       walker over IrDA)          packet[2] = chk >> 8;  packet[3] = chk & 0xFF;
//   mamba2410/picowalker-core src/ir/ir.c                    (IS a walker, and
//       interoperates with a real DS game) stores its UNSWAPPED accumulator
//       little-endian -- which is the same two bytes.
//
// Cross-checked over 20000 random packets of 8/16/112 bytes: the two produce
// byte-identical wire bytes every time, and both equal PW_CSUM_BE below. So the
// LE variant is simply wrong; it is kept only so the losing branch is visible
// rather than deleted, and PW_CSUM_ORDER is not a knob to fiddle with.
#define PW_CSUM_LE          0u   /* WRONG - kept for the record only */
#define PW_CSUM_BE          1u   /* correct: [2] = high byte of the swapped value */

#ifndef PW_CSUM_ORDER
#define PW_CSUM_ORDER       PW_CSUM_BE
#endif

// ---- Checksum (§5.1) -------------------------------------------------------
// Transcribed verbatim from mamba2410's docs. This is NOT a normal sum: it is
// seeded 0x0002, odd bytes are added directly, even bytes are shifted <<8 with
// a manual carry, and the result is byte-swapped before it is returned. Every
// step of that is load-bearing - do not "clean it up".
//
// Computed over the WHOLE packet (header + payload) with the checksum field
// itself zeroed, and over the PLAINTEXT, before whitening.
static uint16_t pw_checksum(const uint8_t *p, size_t n) {
    uint16_t c = 0x0002u;
    for (size_t i = 1; i < n; i += 2) c += p[i];
    for (size_t i = 0; i < n; i += 2) {
        if ((uint32_t)(p[i] << 8) > (uint32_t)(UINT16_MAX - c)) ++c;   /* carry */
        c += (uint16_t)(p[i] << 8);
    }
    return (uint16_t)(((c << 8) & 0xFF00u) | ((c >> 8) & 0x00FFu));    /* swapped */
}

// ---- Whitening -------------------------------------------------------------
// XOR 0xAA, applied to the finished plaintext packet on the way to the LED.
// Its own function (rather than a loop inside the sender) because the receive
// path in Phase 3 needs exactly this, unchanged: the transform is its own
// inverse.
static void pw_whiten(uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) p[i] ^= PW_WHITEN_XOR;
}

// ---- Packet builder --------------------------------------------------------
// Writes a complete PLAINTEXT packet into `out` and returns its length, or 0
// if it would not fit. Does NOT whiten - pw_tx_packet() does that last.
//
// The session ID goes out little-endian. For Test A that choice cannot matter:
// 0xFA is the packet that ESTABLISHES the session, so the walker has nothing
// to compare it against and only the command byte and checksum are checked
// (§5.1). It becomes a real question at Test B, where a guessed session ID has
// to match what the walker computed - flag it there, not here.
static uint32_t pw_build_packet(uint8_t *out, uint32_t out_sz,
                                uint8_t cmd, uint8_t arg, uint32_t session,
                                const uint8_t *payload, uint32_t payload_len) {
    const uint32_t len = PW_HDR_LEN + payload_len;
    if (payload_len > PW_MAX_PAYLOAD || len > out_sz) return 0;

    memset(out, 0, len);
    out[PW_OFF_CMD] = cmd;
    out[PW_OFF_ARG] = arg;
    /* out[2..3] (the checksum) stays zero while the checksum is computed. */
    out[PW_OFF_SESSION + 0] = (uint8_t)(session      );
    out[PW_OFF_SESSION + 1] = (uint8_t)(session >>  8);
    out[PW_OFF_SESSION + 2] = (uint8_t)(session >> 16);
    out[PW_OFF_SESSION + 3] = (uint8_t)(session >> 24);
    if (payload_len && payload) memcpy(out + PW_OFF_PAYLOAD, payload, payload_len);

    const uint16_t csum = pw_checksum(out, len);
    if (PW_CSUM_ORDER == PW_CSUM_BE) {
        out[PW_OFF_CSUM + 0] = (uint8_t)(csum >> 8);
        out[PW_OFF_CSUM + 1] = (uint8_t)(csum     );
    } else {
        out[PW_OFF_CSUM + 0] = (uint8_t)(csum     );
        out[PW_OFF_CSUM + 1] = (uint8_t)(csum >> 8);
    }
    return len;
}

// ---- Transmit --------------------------------------------------------------
// Whitens a plaintext packet into a scratch buffer and hands it to the ESP's
// SIR encoder. esp_link_ir_tx() blocks until the last pulse has left the pin,
// so a true return means the bytes are genuinely in the air - which is the
// only feedback we get on a board with no usable receiver.
//
// The caller must have called esp_link_ir_enable() first; the enable is NOT
// done per packet because it reconfigures UART2 (and would add tens of ms
// inside a burst that has to fit the walker's ~2 s listening window).
static bool pw_tx_plaintext(const uint8_t *plain, uint32_t len) {
    if (!plain || len == 0 || len > PW_MAX_PACKET) return false;
    uint8_t wire[PW_MAX_PACKET];
    memcpy(wire, plain, len);
    pw_whiten(wire, len);                       /* last thing before the LED */
    return esp_link_ir_tx(wire, (uint8_t)len);
}

// Build + whiten + send, in the one order that is correct.
static bool pw_tx_packet(uint8_t cmd, uint8_t arg, uint32_t session,
                         const uint8_t *payload, uint32_t payload_len) {
    uint8_t plain[PW_MAX_PACKET];
    const uint32_t len = pw_build_packet(plain, sizeof(plain), cmd, arg, session,
                                         payload, payload_len);
    if (!len) return false;
    return pw_tx_plaintext(plain, len);
}

// ============================================================================
// Sending a Pokemon to the walker
//
// ⚠️ THE BIG SURPRISE: there is no "gift Pokemon packet". `0xC2` and friends are
// NOT in the walker's slave dispatcher at all (picowalker-core src/ir/actions.c,
// pw_action_slave_perform_request). A Pokemon is sent by WRITING IT INTO THE
// WALKER'S EEPROM with ordinary direct-write packets and then sending `0x5A`
// (walk start). That is the whole mechanism.
//
// ---- EEPROM direct write: the `extra` byte is NOT the direction byte --------
// For the four write commands the second header byte carries the ADDRESS HIGH
// BYTE, and the low byte comes from the command itself:
//
//   uint16_t addr = (packet->extra << 8) | (cmd & 0x80);      (actions.c:754)
//   bool cmp = ((cmd & 0x02) == 0) && (len < 0x88);           (actions.c:756)
//
// So: 0x02 -> raw write to 0xYY00, 0x82 -> raw write to 0xYY80, and 0x00/0x80
// are the LZ-compressed forms. Only 128-byte, 128-byte-aligned writes exist.
// Passing PW_ARG_FROM_GAME here would silently write to address 0x01xx.
// ============================================================================

// A route/stroll record, written to PW_EEPROM_ROUTE_INFO. Field offsets from
// picowalker-core src/types.h (dmitry: struct PokemonSummary / routeinfo).
#define PW_EEPROM_ROUTE_INFO        0x8F00u   /* 190 bytes: the stroll record  */
#define PW_EEPROM_RECEIVED_BITFIELD 0xB800u   /* bit 0x20 = holds an event poke */
#define PW_EEPROM_EVENT_POKE_BASIC  0xBA44u   /* pokemon_summary_t             */
#define PW_EEPROM_EVENT_POKE_EXTRA  0xBA54u

#define PW_EEPROM_WRITE_GRAIN 128u            /* the only write size that exists */

/* 16 bytes, little-endian throughout. */
typedef struct {
    uint16_t species;
    uint16_t held_item;
    uint16_t moves[4];
    uint8_t  level;
    uint8_t  flags1;    /* [0..5] variant (unown/spinda/arceus), [6] female */
    uint8_t  flags2;    /* [0] has form, [1] shiny                          */
    uint8_t  padding;
} pw_pokemon_summary_t;

static void pw_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

/* Serialise a summary into the 16-byte on-walker layout. */
static void pw_pack_summary(uint8_t out[16], const pw_pokemon_summary_t *s) {
    memset(out, 0, 16);
    pw_put16(out + 0x00, s->species);
    pw_put16(out + 0x02, s->held_item);
    for (uint32_t i = 0; i < 4; ++i) pw_put16(out + 0x04 + i * 2, s->moves[i]);
    out[0x0C] = s->level;
    out[0x0D] = s->flags1;
    out[0x0E] = s->flags2;
    out[0x0F] = s->padding;
}

/* One 128-byte direct EEPROM write. `addr` MUST be 128-byte aligned; the low
 * byte selects the command and the high byte rides in the header's `extra`
 * field. Returns false on a misaligned address rather than writing somewhere
 * unintended -- this is someone's walker. */
static bool pw_tx_eeprom_write128(uint32_t session, uint16_t addr,
                                  const uint8_t data[PW_EEPROM_WRITE_GRAIN]) {
    const uint8_t lo = (uint8_t)(addr & 0xFFu);
    if (lo != 0x00u && lo != 0x80u) return false;

    const uint8_t cmd   = (lo == 0x80u) ? PW_CMD_EEPROM_WRITE_HI : PW_CMD_EEPROM_WRITE;
    const uint8_t extra = (uint8_t)(addr >> 8);   /* NOT a direction byte here */
    return pw_tx_packet(cmd, extra, session, data, PW_EEPROM_WRITE_GRAIN);
}

/* Write an arbitrary buffer across as many 128-byte writes as it takes. `addr`
 * must be aligned; a trailing partial block is zero-padded, which is why the
 * caller must be sure it owns the whole final block. */
static uint32_t pw_tx_eeprom_write(uint32_t session, uint16_t addr,
                                   const uint8_t *data, uint32_t len) {
    uint32_t ok = 0;
    for (uint32_t off = 0; off < len; off += PW_EEPROM_WRITE_GRAIN) {
        uint8_t block[PW_EEPROM_WRITE_GRAIN];
        const uint32_t n = ((len - off) < PW_EEPROM_WRITE_GRAIN)
                         ? (len - off) : PW_EEPROM_WRITE_GRAIN;
        memset(block, 0, sizeof(block));
        memcpy(block, data + off, n);
        if (pw_tx_eeprom_write128(session, (uint16_t)(addr + off), block)) ++ok;
    }
    return ok;
}

#if (PW_PROBE_TEST || PW_PROBE_TEST_B) && ENABLE_ESP

// ============================================================================
// Phase 1, Test A - "does the walker hear us at all?" (§7 Phase 1)
//
// ---- THE ORACLE IS THE MESSAGE, NOT THE TIMING -----------------------------
// The first two runs of this probe tried to time an early-vs-late error with a
// stopwatch. That was unnecessary. Reading the walker's own state machine
// (mamba2410/picowalker-core, src/apps/app_comms.c + src/ir/actions.c) shows it
// has THREE distinct failure screens, and which one you get is the answer:
//
//   "no trainer found"   COMM_SUBSTATE_NO_PEER_FOUND. Reached from exactly one
//                        place: IR_ERR_ADVERTISING_MAX, i.e. it sent all 20
//                        advertisements and received NOT ONE BYTE.
//   anything else        ("cannot connect", or the taller two-line "cannot
//                        complete") means it received something and moved on to
//                        DETERMINE_ROLE / SLAVE_PERFORM_REQUEST.
//
// And the bar is even lower than "a valid packet": pw_action_listen_and_
// advertise() only tests `n_read > 0`, and pw_ir_recv_packet() sets n_read
// BEFORE it validates the checksum. So any bytes at all - even a corrupt packet
// - take the walker off "no trainer found". Test A is therefore a pure test of
// the physical layer, which is exactly what we want it to be.
//
// (That is picowalker's re-implementation, not the real ROM, so treat the
// mechanism as strong evidence rather than proof. The message SPLIT itself is
// real: those screens come from the walker's own message images.)
//
// ---- What the reference implementations settle --------------------------
// - Checksum byte order: BE. See PW_CSUM_ORDER above. No longer swept.
// - Session ID in 0xFA: arbitrary. pokewalker-rce sends literal zeros to a real
//   walker and it works, and picowalker skips the session check for 0xFA/0xFC
//   entirely. So a wrong session ID cannot be why a walker ignores us.
// - Cadence: the walker's loop is listen -> advertise -> listen, 20 times. It
//   is listening for most of each ~100 ms cycle, so a blind blast lands; but
//   there is no reason to leave gaps, so the burst is continuous.
//
// AIMING MATTERS: the IR12-21C is a RIGHT-ANGLE part - it fires out of the
// board's EDGE, not its face. Point that edge at the walker's IR window.
//
// Requires main.c's include order: gpio.h (gpio_read, read_io_expander_states,
// IOX_B_A/B) is included long before this header, and config_iox_ports() has
// already run by the time the probe is called.
// ============================================================================

#ifndef PW_PROBE_COUNTDOWN_S
#define PW_PROBE_COUNTDOWN_S 5u     /* time to pick the walker up and aim it */
#endif
#ifndef PW_PROBE_BURST_MS
#define PW_PROBE_BURST_MS 3000u     /* > the walker's ~2 s advertising phase */
#endif
#ifndef PW_PROBE_ANSWER_MS
#define PW_PROBE_ANSWER_MS 15000u   /* how long to wait for A/B */
#endif
#ifndef PW_PROBE_ROUND_GAP_S
#define PW_PROBE_ROUND_GAP_S 4u
#endif

// sleep_ms() in slices, feeding the dog. The probe runs at boot, where the
// watchdog is on the 750 ms STARTUP timeout, so any wait longer than that has
// to be sliced or it reboots the device mid-test.
static void pw_probe_wait_ms(uint32_t ms) {
    while (ms) {
        const uint32_t slice = (ms > 50u) ? 50u : ms;
        sleep_ms(slice);
        watchdog_update();
        ms -= slice;
    }
}

// Session IDs are arbitrary (see above) but a fresh one per round keeps the
// rounds independent. Local LCG seeded from the microsecond clock - same
// pattern as mp3.h's background PRNG.
static uint32_t g_pw_rand_state = 0;
static uint32_t pw_rand32(void) {
    if (g_pw_rand_state == 0) g_pw_rand_state = (uint32_t)time_us_64() | 1u;
    g_pw_rand_state = (g_pw_rand_state * 1664525u) + 1013904223u;
    return g_pw_rand_state;
}

#define PW_ANSWER_NO_TRAINER   0    /* A: "no trainer found" -> heard nothing */
#define PW_ANSWER_SOMETHING    1    /* B: any other screen    -> heard us     */
#define PW_ANSWER_NONE        (-1)

// Read the operator's verdict. The IO expander is read unconditionally rather
// than only when GPIO_IOX_nINT is asserted (the house pattern elsewhere): that
// pattern exists to save I2C bandwidth in hot loops, whereas here a single
// keypress must not be missed and the doorbell latch has no other consumer this
// early in boot.
static int pw_probe_ask(void) {
    absolute_time_t deadline = make_timeout_time_ms(PW_PROBE_ANSWER_MS);
    while (!time_reached(deadline)) {
        read_io_expander_states(0);
        if (!gpio_read(IOX_B_A)) return PW_ANSWER_NO_TRAINER;   /* active LOW */
        if (!gpio_read(IOX_B_B)) return PW_ANSWER_SOMETHING;
        sleep_ms(10);
        watchdog_update();
    }
    return PW_ANSWER_NONE;
}

#if PW_PROBE_TEST
/* ---- Test A only from here to the matching #endif -------------------------
 * Everything above (the wait/PRNG helpers, the countdown and answer constants,
 * pw_probe_ask) is shared with Test B, which is why the enclosing guard admits
 * either probe. */

// Transmit 0xFA continuously for PW_PROBE_BURST_MS. Returns the number of
// packets that the ESP confirmed it actually put on the wire.
//
// Each esp_link_ir_tx() blocks on the ESP until the last pulse has left the pin,
// so a success return means the bytes really were emitted -- and a FAILURE here
// means no light left the LED, which is the one outcome that must never be
// mistaken for "the walker didn't hear us". The 2026-08-26 run failed all 16
// transmits (ESP_ERR_INVALID_STATE, 259) and still printed a verdict; that is
// why this function reports failures loudly and bails out of the round.
static uint32_t pw_probe_burst(uint32_t session, uint32_t *out_failed) {
    uint32_t sent = 0, failed = 0;
    absolute_time_t end = make_timeout_time_ms(PW_PROBE_BURST_MS);

    while (!time_reached(end)) {
        const absolute_time_t t = get_absolute_time();
        const bool ok = pw_tx_packet(PW_CMD_SESSION_START, PW_ARG_FROM_GAME,
                                     session, NULL, 0);
        const uint32_t ms = (uint32_t)(absolute_time_diff_us(t, get_absolute_time()) / 1000);
        watchdog_update();

        if (ok) { ++sent; continue; }

        /* First failure: say what it looked like and stop. A ~800 ms cost is
         * the RP-side link timeout (the ESP never answered); a fast failure is
         * the ESP answering with an error. Those are different faults. */
        if (++failed == 1) {
            printf("[pw]   TX FAILED after %lu ms (%lu sent before it) -- %s\n",
                   (unsigned long)ms, (unsigned long)sent,
                   (ms >= 700u) ? "the ESP did not answer at all (link timeout)"
                                : "the ESP answered with an error");
            esp_link_dump_ir_stats();
            break;
        }
    }
    *out_failed = failed;
    return sent;
}

// One round at one baud. Returns true if the walker was heard.
static bool pw_probe_round(uint32_t round, uint32_t rounds, uint32_t baud) {
    const uint32_t session = pw_rand32();

    printf("[pw] --- round %lu of %lu: %lu baud (SIR pulse %lu ns)\n",
           (unsigned long)round, (unsigned long)rounds, (unsigned long)baud,
           (unsigned long)((3ull * 1000000000ull) / (16ull * baud)));
    printf("[pw] Aim the board's IR EDGE (not its face) at the walker's window, "
           "~5 cm. Press CONNECT on the walker at GO.\n");

    for (uint32_t s = PW_PROBE_COUNTDOWN_S; s > 0; --s) {
        printf("[pw]   %lu...\n", (unsigned long)s);
        pw_probe_wait_ms(1000);
    }
    printf("[pw]   GO -- press CONNECT NOW\n");

    /* Enable HERE, not before the countdown. The 2026-08-26 run left the SIR
     * encoder configured and idle for the whole 5 s countdown and the ESP came
     * back with its counters zeroed (bytes_tx 5 -> 0), i.e. it had restarted.
     * Keeping the encoder configured only for the burst removes that window
     * entirely -- and is what "IR is off unless something is using it" meant
     * anyway. If the failure survives this, the stats printed on failure will
     * show whether the ESP restarted again. */
    if (!esp_link_ir_enable(true, ESP_IR_INVERT, baud)) {
        printf("[pw]   ABORT: could not enable the SIR encoder on the ESP.\n");
        return false;
    }

    uint32_t failed = 0;
    const uint32_t sent = pw_probe_burst(session, &failed);

    esp_link_dump_ir_stats();
    esp_link_ir_enable(false, false, 0);

    printf("[pw]   session=%08lX, %lu packets EMITTED, %lu failed\n",
           (unsigned long)session, (unsigned long)sent, (unsigned long)failed);

    /* No transmit, no test. This is the guard the first run needed. */
    if (sent == 0) {
        printf("[pw]   *** ROUND VOID: nothing was transmitted, so the walker "
               "was never given anything to hear. This says NOTHING about the "
               "walker -- fix the ESP IR path first. ***\n");
        return false;
    }

    printf("[pw]   What does the WALKER say?  A = \"no trainer found\"   "
           "B = anything else (\"cannot connect\", or the taller two-line "
           "\"cannot complete\")\n");
    const int ans = pw_probe_ask();

    if (ans == PW_ANSWER_NO_TRAINER) {
        printf("[pw]   -> \"no trainer found\": the walker completed all 20 "
               "advertisements and received ZERO bytes.\n");
        return false;
    }
    if (ans == PW_ANSWER_SOMETHING) {
        printf("[pw]   -> a different screen: the walker RECEIVED our bytes and "
               "left its advertising loop.\n");
        return true;
    }
    printf("[pw]   -> no answer given; round inconclusive.\n");
    return false;
}

// Known-good and target rates for the threshold search. 57600 was confirmed
// received by a real walker on 2026-08-26; 115200 was not, at the same geometry.
#ifndef PW_PROBE_BAUD_TARGET
#define PW_PROBE_BAUD_TARGET 115200u
#endif
#ifndef PW_PROBE_BAUD_GOOD
#define PW_PROBE_BAUD_GOOD 57600u
#endif
#ifndef PW_PROBE_SEARCH_ROUNDS
#define PW_PROBE_SEARCH_ROUNDS 4u
#endif
// The emitter's series resistance today (2x120R in parallel), used only to turn
// the measured threshold into a suggested part value.
#ifndef PW_EMITTER_SERIES_R
#define PW_EMITTER_SERIES_R 60u
#endif

// The whole probe. Blocking, boot-time, serial-narrated; leaves IR disabled.
//
// Run 4 (2026-08-26) turned Test A from a yes/no into a MEASUREMENT: the walker
// received us at 57600, 19200 and 9600 but not at 115200. So the transmit chain
// is proven correct end to end and the only thing missing is optical energy in
// each 1.6 us pulse. This version finds the exact break point, because the ratio
// between it and 115200 is the engineering answer -- energy per pulse scales as
// 1/baud, and LED energy scales with current, so "we are short by 1.4x" converts
// straight into a resistor value.
static void pokewalker_probe_test_a(void) {
    printf("\n[pw] ==== Pokewalker Phase 1, Test A: the 115200 threshold ====\n");
    printf("[pw] Already established on hardware: the walker RECEIVES us at "
           "57600 and below, and not at 115200. That proves the whole transmit "
           "chain -- LED, FET, SIR encoding, polarity, the 0xAA XOR, the "
           "checksum and the packet layout -- and leaves only pulse energy.\n");
    printf("[pw] This run finds where the break actually is. Round 1 retries "
           "115200 at the BEST geometry you can manage; the rest binary-search "
           "between %lu and %lu.\n",
           (unsigned long)PW_PROBE_BAUD_GOOD, (unsigned long)PW_PROBE_BAUD_TARGET);
    printf("[pw] GEOMETRY MATTERS NOW, so stack the odds: emitter EDGE almost "
           "touching the walker's IR window, square on, room lights off.\n");

    const uint32_t rounds = 1u + PW_PROBE_SEARCH_ROUNDS;

    /* Round 1: the only rate that actually matters. If better geometry alone
     * carries it, there is nothing left to measure. */
    if (pw_probe_round(1, rounds, PW_PROBE_BAUD_TARGET)) {
        printf("[pw] *** TEST A PASSES AT %lu BAUD -- the walker hears a "
               "full-rate SIR packet. The transmit half of the Pokewalker link "
               "is DONE; what is still missing is only the receive half. ***\n",
               (unsigned long)PW_PROBE_BAUD_TARGET);
        printf("[pw] ==== Test A complete ====\n\n");
        return;
    }

    /* Binary search for the fastest rate the walker still hears. `lo` is always
     * a rate known to work, `hi` one known to fail. */
    uint32_t lo = PW_PROBE_BAUD_GOOD, hi = PW_PROBE_BAUD_TARGET;
    for (uint32_t r = 2; r <= rounds; ++r) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        printf("[pw] (searching: known good %lu, known bad %lu)\n",
               (unsigned long)lo, (unsigned long)hi);
        pw_probe_wait_ms(PW_PROBE_ROUND_GAP_S * 1000u);
        if (pw_probe_round(r, rounds, mid)) lo = mid; else hi = mid;
    }

    /* Energy per SIR pulse is 3/16 of a bit time, i.e. proportional to 1/baud,
     * and LED energy is proportional to drive current. So the shortfall ratio is
     * just target/threshold, and the series resistor scales inversely. */
    const uint32_t ratio_x100 = (PW_PROBE_BAUD_TARGET * 100u) / lo;
    const uint32_t r_new = (PW_EMITTER_SERIES_R * 100u) / ratio_x100;

    printf("[pw] ---- threshold ----\n");
    printf("[pw]   fastest rate the walker HEARS : %lu baud\n", (unsigned long)lo);
    printf("[pw]   fastest rate it does NOT hear : %lu baud\n", (unsigned long)hi);
    printf("[pw]   shortfall at %lu baud         : %lu.%02lux more pulse energy\n",
           (unsigned long)PW_PROBE_BAUD_TARGET,
           (unsigned long)(ratio_x100 / 100u), (unsigned long)(ratio_x100 % 100u));
    printf("[pw]   emitter series R %lu ohm -> about %lu ohm for that margin "
           "(peak current scales the same way; duty here is ~2%%, so the LED and "
           "the DMN2310 have plenty of headroom -- check the LED's peak-current "
           "rating before committing).\n",
           (unsigned long)PW_EMITTER_SERIES_R, (unsigned long)r_new);
    printf("[pw] Aim and distance move this number too -- re-run after any "
           "optical change and watch the threshold climb.\n");
    printf("[pw] ==== Test A complete ====\n\n");
}

#endif /* PW_PROBE_TEST */

#endif /* (PW_PROBE_TEST || PW_PROBE_TEST_B) && ENABLE_ESP */

#if PW_PROBE_TEST_B && ENABLE_ESP

// ============================================================================
// Phase 1, Test B - can a TX-ONLY device get past the session ID?
//
// ---- What the walker's own ROM says (Dmitry's H8 disassembly, read 2026-08-26)
//
// The session half the walker contributes is NOT generated. It is COPIED:
//
//   ROM:00000888  mov.l  @RandomSeed:16, er1
//   ROM:0000088E  mov.l  er1, @SuggestedOurSideSessionId:16     (configureSciAndSendPingByte)
//
// `RandomSeed` is the global LCG state:
//
//   ROM:000025D0 rand:  RandomSeed = RandomSeed * 0x19660D + 0x3C6EF35F
//
// and it is seeded EXACTLY ONCE, at power-on, from EEPROM 0x153:
//
//   ROM:00000378  mov.w #0x153, r0 ; jsr eepromReadToRamAlso ; jsr setRandomSeed
//
// **`0x153` appears exactly once in the entire ROM.** Nothing ever writes it.
// So the walker's contribution is a FIXED PER-DEVICE CONSTANT V, advanced only
// by however many rand() calls have happened since the battery last came out.
//
// Both halves are combined with XOR and the result is enforced for every
// command below 0xF8 (0xF8/0xFA/0xFC skip the check):
//
//   ROM:00000A9A  cmp.b #0xF8, r3l          ; r3l = command byte
//   ROM:00000A9C  bcc   session_id_checked   ; cmd >= 0xF8 skips the check
//   ROM:00000A9E  packet_shoudl_have_valid_Session_id:
//   ROM:00000AA6  bne   loc_182E             ; session mismatch -> ignored
//
// ---- What that means -------------------------------------------------------
// It is NOT 32 fresh bits per session. It is ONE unknown constant per walker,
// forever. Learn V once and every future session is predictable, because the
// LCG is known and its state only moves through rand() calls we can account
// for. A fresh battery insert with no rand() calls puts it back at exactly V.
//
// So this is not a brute-force problem, it is a "read one constant" problem --
// and the honest ways to read it are (a) guess a factory value, (b) clip onto
// the walker's M95512 SPI EEPROM and read 0x153 directly, (c) watch one real
// session with a receiver. Only (a) is testable from here, and it is a long
// shot; this probe exists to make that shot cheap rather than to bet on it.
//
// ---- Why the CONTROL round is the whole design -----------------------------
// A wrong session ID is simply IGNORED (`bne loc_182E`), so the walker times
// out much as it would having heard nothing coherent. Whether a CORRECT session
// produces a visibly different screen is NOT established -- so round 1 sends a
// deliberately wrong session to record what "wrong" looks like on this walker.
// Without that, a hit and a miss cannot be told apart, which is exactly the
// mistake the earlier Test A probes made.
//
// SAFE BY CONSTRUCTION: the only session-carrying command sent here is 0x20,
// the identity REQUEST. It is read-only. Nothing in this probe writes walker
// state, and it must stay that way -- this device is irreplaceable.
// ============================================================================

#ifndef PW_PROBE_B_SETTLE_MS
#define PW_PROBE_B_SETTLE_MS 60u    /* let the walker send its 0xF8 and settle */
#endif

// ---- Stage 1 (link qualification) knobs ------------------------------------
// 600 packets at 10 ms = 6.0 s of continuous blasting. 10 ms sits 80x above the
// walker's 122 us parse gap and 10x below its 97.6 ms give-up, so a clean link
// cannot fail this for timing reasons -- only corruption can.
//
// 6 s is chosen so the two outcomes are SECONDS apart on the operator's watch:
// an all-strikes abort lands at packet 20 (0.2 s) and a clean run lasts the
// whole 6 s. Run 2 used 2 s and asked for the verdict afterwards, which threw
// away the one number that mattered.
#ifndef PW_LINKCHECK_PACKETS
#define PW_LINKCHECK_PACKETS 600u
#endif
#ifndef PW_LINKCHECK_GAP_MS
#define PW_LINKCHECK_GAP_MS 10u
#endif

// ---- Stage 2 (sweep) range -------------------------------------------------
// V = EEPROM[0x153..0x156]. mamba2410's map puts a 4-byte always-zero field at
// 0x151 with the undocumented region starting at 0x155, and our four bytes
// straddle that boundary -- so the TOP TWO BYTES of V are probably 00 00,
// leaving 65536 candidates. THAT IS AN ASSUMPTION THIS SWEEP TESTS, not a fact:
// finishing the range with no hit means either the top half is non-zero or the
// seed had already been advanced. It does NOT mean TX-only is impossible.
#ifndef PW_SWEEP_LO
#define PW_SWEEP_LO 0x00000000u
#endif
#ifndef PW_SWEEP_HI
#define PW_SWEEP_HI 0x0000FFFFu     /* inclusive */
#endif
// Guesses per CONNECT press. 0 = the whole range in one press. Stage 2 prints a
// measured chunk size if the walker aborts, because the 20-strike CRC limit --
// not the timeout -- is what bounds a chunk.
#ifndef PW_SWEEP_CHUNK
#define PW_SWEEP_CHUNK 0u
#endif
#ifndef PW_SWEEP_PROGRESS
#define PW_SWEEP_PROGRESS 4096u
#endif

// ---- The walker's timing and give-up rules, in real units -------------------
// TMRW counts phiW, the 32.768 kHz watch clock, so ONE TICK = 30.5 us. That
// turns the four ROM constants that govern this test into numbers we can pace
// against:
//
//   parse gap     >= 4 ticks   = 122 us   ROM:0000093A cmp.w #4,e6
//                 the walker only parses a packet after this much SILENCE.
//   give-up       3200 ticks   = 97.6 ms  ROM:00000942 cmp.w #3200,e6
//                 silence longer than this ends the session. Measured from the
//                 last byte RECEIVED, refreshed before validation
//                 (ROM:00000928), so even an ignored guess keeps it alive.
//   rx overflow   136 bytes unparsed -> msg 8   ROM:000008FA cmp.b #0x88,r5l
//   CRC strikes   20, CUMULATIVE -> msg 2       ROM:00000A68 cmp.b #0x14,r0l
//
// ---- THE 20-STRIKE RULE IS THE CONSTRAINT THAT SHAPES THIS WHOLE TEST -------
// `NumPingsSent` is written in exactly three places in the entire ROM: zeroed
// once at session start (ROM:000008AA), read (ROM:00000A5E), incremented
// (ROM:00000A64). **NOTHING RESETS IT ON A GOOD PACKET.** So it is not "20
// consecutive bad packets", it is 20 bad packets EVER in one connection.
//
// Consequence: sweeping all 65536 guesses inside one connect press needs fewer
// than 20 CRC failures across 65536 packets -- a corruption rate under 0.031%.
// That is a demanding bar for a link that only just reaches 115200. Hence the
// sweep is CHUNKED: chunk size is bounded by 19/p, and this probe MEASURES p
// instead of assuming it.
//
// ---- WHY RUN 1 (2026-08-27) WAS A FALSE POSITIVE ---------------------------
// It marked a "hit" at guess 0x480 after 1153 packets. It was not a hit. The
// message table (Dmitry's header at ROM:0000728A showCommsErrorMessage) is:
//
//   1 = "No trainer found"                 4 = "No Pokemon held!"
//   2, 8 = "Cannot connect"                5 = "Cannot connect to trainer again"
//   3 = "Cannot complete this Connection"  6 = "Already received this event"
//                                          7 = "Could not receive..."
//
// Message 2 is set BOTH by the CRC-strike abort (ROM:00000A6E) AND by the
// ordinary end-of-blast timeout (ROM:0000096C). Both read "Cannot connect".
// The old probe told the operator to press A when the walker "drops out of the
// comms screen" -- but an ABORT does that too, just with an error on it. A real
// 0xF4 hit exits via maybe_shutDownIr_then_performActionAsRequested with
// commsErrorMessageId STILL 0 (zeroed at ROM:00000884): NO ERROR SCREEN AT ALL.
//
// So the detector was never "did the screen change", it is:
//
//   A = the walker left the comms screen with NO error message   -> HIT
//   B = an error message appeared                                -> ABORT
//
// Those are the only two things the operator has to tell apart, and they look
// completely different on the walker. Everything below is built on that split.
// ============================================================================

#define PW_B_NONE   0
#define PW_B_HIT    1   /* A: clean exit, no error message      */
#define PW_B_ABORT  2   /* B: an error message appeared         */

// One non-blocking read of the operator's two verdict buttons. Same active-low
// IO-expander pattern as pw_probe_ask(), but polled from inside the burst
// rather than blocking after it -- the whole point is knowing WHEN the walker
// changed state relative to what we were sending.
static int pw_poll_verdict(void) {
    read_io_expander_states(0);
    if (!gpio_read(IOX_B_A)) return PW_B_HIT;
    if (!gpio_read(IOX_B_B)) return PW_B_ABORT;
    return PW_B_NONE;
}

// Drain a verdict button that is still held, so one long press is not read
// again as the answer to the next question.
static void pw_wait_buttons_released(void) {
    for (uint32_t i = 0; i < 100u; ++i) {
        if (pw_poll_verdict() == PW_B_NONE) return;
        sleep_ms(10);
        watchdog_update();
    }
}

// ---- Stage 1: link qualification, as a CONTROLLED COMPARISON ---------------
// Run 2 (2026-08-27) failed this stage but told us nothing useful, because the
// operator answered AFTER the burst ended and the abort POINT is the entire
// measurement. Where it aborts separates the only two live hypotheses:
//
//   aborts at ~20 packets   -> EVERY packet fails CRC. Our bytes are wrong:
//                              checksum, whitening, framing or byte order.
//                              An optical fix would be wasted effort.
//   aborts at ~N packets    -> corruption rate is about 20/N. Real but partial
//                              loss: geometry, range and drive current.
//
// Judging "did it abort at 20 or at 200?" in the abstract is hard. Judging it
// against a CONTROL that is guaranteed to abort at 20 is easy. So stage 1 runs
// two rounds:
//
//   ROUND 1 (control): every packet carries a DELIBERATELY corrupted checksum.
//       The walker must take exactly 20 strikes and quit ~0.2 s in. This is a
//       POSITIVE CONTROL for three things at once -- that light is arriving at
//       all, that the 20-strike model is real, and what an immediate abort
//       looks like on this operator's reaction time.
//   ROUND 2 (real): identical packets with our real checksum.
//
// Then compare. round2 >> round1 means our packets are structurally correct and
// what is left is optical. round2 ~= round1 means our packets are being
// rejected wholesale and no amount of aiming will help.
//
// If ROUND 1 does not abort quickly, stop: either nothing is arriving (the
// walker will say "No trainer found") or the 20-strike reading of the ROM is
// wrong, and either way round 2 is uninterpretable.

// Build + whiten + send with a DELIBERATELY corrupt checksum. Structurally a
// perfect packet except for the one field the walker validates, so the control
// round measures the strike rule and nothing else.
static bool pw_tx_packet_badcrc(uint8_t cmd, uint8_t arg, uint32_t session) {
    uint8_t plain[PW_MAX_PACKET];
    const uint32_t len = pw_build_packet(plain, sizeof(plain), cmd, arg,
                                         session, NULL, 0);
    if (!len) return false;
    plain[PW_OFF_CSUM] ^= 0xFFu;   /* guaranteed CRC failure at the walker */
    return pw_tx_plaintext(plain, len);
}

// One burst. Returns the packet index at which the operator reported an error,
// or 0 if the burst ran to completion with no report. `*tx_ok` is false if the
// ESP failed to emit anything, which invalidates the round.
//
// `gap_ms` sits between the two ROM limits: far above the 122 us parse gap, far
// below the 97.6 ms give-up. Polling every 2 packets keeps the reported index
// much finer than human reaction time.
static uint32_t pw_probe_b_burst(const char *label, uint32_t packets,
                                 uint32_t gap_ms, bool bad_crc, bool *tx_ok) {
    printf("[pw] --- %s: %lu packets, %lu ms apart (~%lu s) ---\n",
           label, (unsigned long)packets, (unsigned long)gap_ms,
           (unsigned long)((packets * gap_ms) / 1000u));
    printf("[pw] *** PRESS B THE INSTANT AN ERROR MESSAGE APPEARS. The COUNT is "
           "the measurement -- answering afterwards throws it away. ***\n");

    for (uint32_t s = PW_PROBE_COUNTDOWN_S; s > 0; --s) {
        printf("[pw]   %lu...\n", (unsigned long)s);
        pw_probe_wait_ms(1000);
    }
    printf("[pw]   GO -- press CONNECT NOW\n");

    if (!pw_tx_packet(PW_CMD_SESSION_START, PW_ARG_FROM_GAME, 0u, NULL, 0)) {
        printf("[pw]   ABORT: the opening 0xFA did not go out.\n");
        *tx_ok = false;
        return 0;
    }

    const absolute_time_t t0 = get_absolute_time();
    uint32_t next_mark = 1000u, sent = 0, failed = 0;

    for (uint32_t i = 1; i <= packets; ++i) {
        const bool ok = bad_crc
            ? pw_tx_packet_badcrc(PW_CMD_DISCONNECT, PW_ARG_FROM_GAME, 0xDEADBEEFu)
            : pw_tx_packet(PW_CMD_DISCONNECT, PW_ARG_FROM_GAME, 0xDEADBEEFu, NULL, 0);
        if (ok) ++sent; else ++failed;
        pw_probe_wait_ms(gap_ms);

        if ((i & 1u) == 0u && pw_poll_verdict() == PW_B_ABORT) {
            printf("[pw]   >>> error reported at packet %lu of %lu\n",
                   (unsigned long)i, (unsigned long)packets);
            *tx_ok = (failed == 0);
            pw_wait_buttons_released();
            return i;
        }

        const uint32_t ms = (uint32_t)(absolute_time_diff_us(t0, get_absolute_time()) / 1000);
        if (ms >= next_mark) {
            printf("[pw]   ...%lu s (%lu sent)\n",
                   (unsigned long)(next_mark / 1000u), (unsigned long)sent);
            next_mark += 1000u;
        }
    }

    if (failed) {
        printf("[pw]   *** %lu transmits FAILED -- the ESP did not emit them. "
               "This round is VOID. ***\n", (unsigned long)failed);
        *tx_ok = false;
        return 0;
    }

    printf("[pw]   BURST ENDED with no error reported (%lu emitted).\n",
           (unsigned long)sent);
    *tx_ok = true;
    return 0;
}

// The two-round comparison. Returns true if the link is clean enough to sweep.
static bool pw_probe_b_linkcheck(uint32_t packets, uint32_t gap_ms) {
    bool tx_ok = false;

    printf("[pw]\n[pw] ===== STAGE 1: is the link good enough to sweep? =====\n");
    printf("[pw] Two rounds, one CONNECT press each. Round 1 is a CONTROL whose "
           "packets are guaranteed bad, so it MUST quit almost immediately; "
           "round 2 is the real thing. Comparing them is the whole test.\n");

    const uint32_t ctrl = pw_probe_b_burst("ROUND 1 (CONTROL, every checksum "
                                           "deliberately wrong)",
                                           packets, gap_ms, true, &tx_ok);
    if (!tx_ok) return false;

    if (ctrl == 0) {
        printf("[pw]\n[pw] >>> CONTROL DID NOT ABORT. Every one of those %lu "
               "packets had a bad checksum, so the walker should have quit at "
               "packet 20.\n", (unsigned long)packets);
        printf("[pw] That means the walker is NOT RECEIVING US AT ALL (it will "
               "say \"No trainer found\"), or you missed the moment. Fix aim and "
               "distance and re-run -- round 2 would be meaningless now.\n");
        return false;
    }
    printf("[pw]\n[pw] >>> CONTROL aborted at packet %lu. The walker IS hearing "
           "us and the 20-strike rule is confirmed. Your reaction-time offset is "
           "about %lu packets.\n",
           (unsigned long)ctrl, (unsigned long)((ctrl > 20u) ? (ctrl - 20u) : 0u));

    printf("[pw]\n[pw] Now the same burst with REAL checksums. PRESS CONNECT "
           "AGAIN when prompted.\n");
    pw_probe_wait_ms(2000);

    const uint32_t real = pw_probe_b_burst("ROUND 2 (REAL packets)",
                                           packets, gap_ms, false, &tx_ok);
    if (!tx_ok) return false;

    printf("[pw]\n[pw] ===== STAGE 1 RESULT =====\n");
    printf("[pw]   control (all-bad) aborted at : %lu\n", (unsigned long)ctrl);
    if (real == 0) {
        printf("[pw]   real packets              : survived all %lu\n",
               (unsigned long)packets);
        printf("[pw] >>> PASS. Fewer than 20 of %lu real packets were corrupt, "
               "so corruption is under %lu%%. Safe chunk is at least %lu "
               "guesses.\n", (unsigned long)packets,
               (unsigned long)((2000u + packets - 1u) / packets),
               (unsigned long)packets);
        return true;
    }

    printf("[pw]   real packets aborted at      : %lu\n", (unsigned long)real);
    if (real <= ctrl + (ctrl / 2u) + 10u) {
        printf("[pw] >>> STRUCTURAL FAILURE, NOT OPTICS. Real packets die at "
               "essentially the same point as packets we KNOW are malformed, so "
               "the walker is rejecting all of them. Aiming will not help.\n");
        printf("[pw] Suspects, in order: checksum byte order in the header "
               "(PW_CSUM_ORDER), the 0xAA whitening being applied twice or not "
               "at all, the direction byte, or extra/missing bytes on the wire "
               "splitting one packet into two at the walker's 122 us parse "
               "gap.\n");
    } else {
        const uint32_t pct = (real > 0u) ? ((2000u + real - 1u) / real) : 100u;
        printf("[pw] >>> OPTICAL: real packets last %lux longer than the "
               "control, so most of them ARE valid. Corruption is roughly %lu%% "
               "(20 strikes in %lu packets).\n",
               (unsigned long)(ctrl ? (real / ctrl) : 0u),
               (unsigned long)pct, (unsigned long)real);
        printf("[pw] A full 65536 sweep needs under 0.031%%, so improve the link "
               "(emitter EDGE almost touching, square on, lights off, lower the "
               "series resistor) or sweep in chunks of ~%lu with "
               "PW_SWEEP_CHUNK.\n", (unsigned long)real);
    }
    return false;
}

// ---- Stage 2: the session sweep --------------------------------------------
// Blast session guesses `lo`..`hi` inside one connection.
//
// PACING: our link's natural ~3.7 ms spacing clears the 122 us parse gap by 30x
// and stays 26x inside the 97.6 ms give-up, so no artificial delay is added. Do
// NOT tighten this loop without re-reading those two ROM checks -- 17 packets
// with no parse gap between them trips the 136-byte RX overflow (msg 8) and
// kills the connection outright.
//
// `*out_end` receives the guess that was in flight when the operator answered.
static int pw_sweep_range(uint32_t lo, uint32_t hi, uint32_t *out_end,
                          uint32_t *out_sent) {
    /* One 0xFA per connection, our half ZERO so the walker's final session id
     * is exactly V -- no sense adding a value of our own to the number we are
     * hunting. 0xFA skips the session check (cmd >= 0xF8) so it always lands. */
    if (!pw_tx_packet(PW_CMD_SESSION_START, PW_ARG_FROM_GAME, 0u, NULL, 0)) {
        printf("[pw]   ABORT: the 0xFA did not go out.\n");
        return PW_B_NONE;
    }
    pw_probe_wait_ms(PW_PROBE_B_SETTLE_MS);

    uint32_t sent = 0;
    const absolute_time_t t0 = get_absolute_time();

    for (uint32_t g = lo; ; ++g) {
        if (pw_tx_packet(PW_CMD_DISCONNECT, PW_ARG_FROM_GAME, g, NULL, 0)) ++sent;
        watchdog_update();

        /* Poll every 16 guesses (~60 ms) -- far finer than human reaction time,
         * which is what actually bounds the reported window. */
        if ((g & 0x0Fu) == 0u) {
            const int v = pw_poll_verdict();
            if (v != PW_B_NONE) { *out_end = g; *out_sent = sent; return v; }
        }

        if ((g - lo) && ((g - lo) % PW_SWEEP_PROGRESS == 0)) {
            const uint32_t ms = (uint32_t)(absolute_time_diff_us(t0, get_absolute_time()) / 1000);
            printf("[pw]   %08lX ... %lu sent, %lu ms, %lu/s\n",
                   (unsigned long)g, (unsigned long)sent, (unsigned long)ms,
                   (unsigned long)(ms ? (sent * 1000u) / ms : 0u));
        }
        if (g == hi) break;   /* written this way so hi == 0xFFFFFFFF terminates */
    }

    *out_end = hi;
    *out_sent = sent;
    return PW_B_NONE;
}

// Blocking, boot-time, serial-narrated; leaves IR disabled.
//
// SAFE BY CONSTRUCTION: the only session-carrying command this sends is 0xF4
// (disconnect). It is session-checked, it writes NOTHING, and on a hit it ends
// the connection through the walker's normal exit path. Nothing here can modify
// the walker -- keep it that way, this device is irreplaceable.
static void pokewalker_probe_test_b(void) {
    const uint32_t span = PW_SWEEP_HI - PW_SWEEP_LO + 1u;

    printf("\n[pw] ==== Pokewalker Test B: session sweep (v2) ====\n");
    printf("[pw] The walker's session half is EEPROM[0x153..0x156], copied from "
           "RandomSeed with no rand() call (ROM:00000888) and seeded ONCE at "
           "power-on (ROM:00000378). A fixed per-device constant V, not 32 "
           "fresh bits.\n");
    printf("[pw] PULL THE WALKER'S BATTERY AND REINSERT IT FIRST. Every wild "
           "encounter, item find and dowsing round calls rand() and pushes the "
           "seed forward; a fresh insert puts it back at exactly V.\n");
    printf("[pw] Then go STRAIGHT to the connect screen -- do not let it walk.\n");

    printf("[pw]\n[pw] THE DETECTOR -- these are the only two things to tell "
           "apart, and they look nothing alike:\n");
    printf("[pw]   A = the walker leaves the comms screen with NO ERROR MESSAGE "
           "-> HIT, we guessed V\n");
    printf("[pw]   B = an ERROR MESSAGE appears (\"Cannot connect\" / \"Cannot "
           "complete\" / \"No trainer found\") -> the walker gave up\n");
    printf("[pw] Run 1 conflated these and reported a false hit. An error "
           "message is NEVER a hit, no matter when it appears.\n");

    if (!esp_link_ir_enable(true, ESP_IR_INVERT, ESP_LINK_IR_SIR_BAUD)) {
        printf("[pw]   ABORT: could not enable the SIR encoder.\n");
        return;
    }

    /* Stage 1 gates stage 2. A sweep over a noisy link cannot finish and its
     * failure is indistinguishable from "V is not in this range" -- which is
     * precisely the confusion that wasted run 1. */
    if (!pw_probe_b_linkcheck(PW_LINKCHECK_PACKETS, PW_LINKCHECK_GAP_MS)) {
        esp_link_ir_enable(false, false, 0);
        printf("[pw] Stage 2 SKIPPED: the link has to qualify first.\n");
        printf("[pw] ==== Test B complete ====\n\n");
        return;
    }

    printf("[pw]\n[pw] --- Stage 2: sweeping %08lX..%08lX (%lu guesses) ---\n",
           (unsigned long)PW_SWEEP_LO, (unsigned long)PW_SWEEP_HI,
           (unsigned long)span);
    printf("[pw] The walker will NOT time out while we transmit: the give-up "
           "timer runs from the last byte RECEIVED and is refreshed before "
           "validation, so even ignored guesses keep it alive.\n");
    printf("[pw] PRESS CONNECT AGAIN NOW (stage 1 ended the session), then "
           "watch: A = clean exit, B = error message.\n");
    for (uint32_t s = 3; s > 0; --s) {
        printf("[pw]   %lu...\n", (unsigned long)s);
        pw_probe_wait_ms(1000);
    }

    uint32_t end = 0, sent = 0;
    const int v = pw_sweep_range(PW_SWEEP_LO, PW_SWEEP_HI, &end, &sent);

    esp_link_ir_enable(false, false, 0);
    printf("[pw] sweep ended: %lu guesses emitted of %lu\n",
           (unsigned long)sent, (unsigned long)span);

    if (v == PW_B_HIT) {
        /* Reaction time errs ONE WAY ONLY: the walker exited BEFORE the press,
         * so the true value is BELOW the marked guess. */
        const uint32_t back = 600u;
        const uint32_t lo = (end > PW_SWEEP_LO + back) ? (end - back) : PW_SWEEP_LO;
        printf("[pw] *** CLEAN EXIT REPORTED at guess %08lX -- candidate HIT. ***\n",
               (unsigned long)end);
        printf("[pw] Re-run with PW_SWEEP_LO=0x%08lX PW_SWEEP_HI=0x%08lX and a "
               "small PW_SWEEP_CHUNK to pin V exactly.\n",
               (unsigned long)lo, (unsigned long)end);
        printf("[pw] CONFIRM IT: a real V repeats. The same value must produce "
               "a clean exit again on a fresh battery insert. One clean exit is "
               "a candidate, not an answer.\n");
    } else if (v == PW_B_ABORT) {
        const uint32_t chunk = sent ? sent : 1u;
        printf("[pw] Walker ERRORED at ~guess %08lX (%lu into this chunk).\n",
               (unsigned long)end, (unsigned long)sent);
        printf("[pw] That is 20 CRC failures inside %lu packets. Sweep the rest "
               "in chunks of about %lu with PW_SWEEP_CHUNK, one CONNECT press "
               "each -- roughly %lu presses for the full space.\n",
               (unsigned long)sent, (unsigned long)chunk,
               (unsigned long)((span + chunk - 1u) / chunk));
        printf("[pw] Next chunk: PW_SWEEP_LO=0x%08lX\n", (unsigned long)(end + 1u));
    } else {
        printf("[pw] Swept the whole range with no verdict pressed. Either V is "
               "not in %08lX..%08lX (widen PW_SWEEP_HI -- the always-zero top "
               "half is an ASSUMPTION, not a fact), or rand() had already moved "
               "the seed before you connected.\n",
               (unsigned long)PW_SWEEP_LO, (unsigned long)PW_SWEEP_HI);
    }
    printf("[pw] ==== Test B complete ====\n\n");
}

#endif /* PW_PROBE_TEST_B && ENABLE_ESP */

#endif /* POKEWALKER_H */
