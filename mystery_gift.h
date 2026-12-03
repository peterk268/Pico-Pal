/**
 * mystery_gift.h — Virtual Gen-2 Mystery Gift partner ("Pete") over emulated CGB IR.
 *
 * Emulates the OTHER Game Boy in a Pokémon Gold/Silver/Crystal Mystery Gift
 * IR exchange, entirely in software behind the RP register (0xFF56). No IR
 * hardware involved: walnut_cgb.h calls mg_rp_read()/mg_rp_write() from its
 * FF56 handlers and the peer bit-bangs the same pulse-position protocol the
 * ROM does (engine/link/mystery_gift.asm in the pret disassembly).
 *
 * What the player gets per exchange (game enforces 5/day):
 *   - Gift item from "Pete": item index 0x22 = RARE CANDY (a real entry of the
 *     ROM's MysteryGiftItems table that the games' own RNG can never roll).
 *   - Trainer House opponent (Viridian City): "Pete" with the team configured
 *     below. Gen 2's party block carries only level/species/moves — DVs come
 *     from the CAL trainer class, so shininess cannot be expressed in battle.
 *
 * How to use in-game: unlock Mystery Gift (girl on Goldenrod Dept. Store 5F),
 * pick MYSTERY GIFT on the main menu, then PRESS A ("Press A to link"). The
 * game becomes the IR sender; this peer answers as receiver. Gift is collected
 * at the Goldenrod Pokémon Center counter the next in-game day.
 *
 * Timing model: all times are in emulated CPU cycles (the same accumulation
 * domain as DIV/TIMA, valid in single and double speed). The clock is derived
 * lazily from (DIV<<8)|div_count on each FF56 access, so the CPU hot loop is
 * untouched. Wrap-safe via signed 32-bit deltas.
 *
 * Protocol timing notes (units: cycles; 1 TIMA tick @65536Hz = 64 cycles):
 *   - ROM data bits are pulse-position coded: next-pulse spacing 12 ticks = 0,
 *     24 ticks = 1 (this core reloads TIMA to TMA with no +1 quirk), receiver
 *     threshold delta < 0x12 ticks (1152 cycles).
 *   - We DECODE the game's bits from LED falling edges (they are TIMA-anchored
 *     in the ROM's send loop, so halt-wake jitter from the core's LCD-chunked
 *     halt fast-forward stays within +/-290 cycles — inside the 384 margin).
 *   - We ENCODE with exact spacings 768/1536. Two asymmetries versus the ROM,
 *     both because the ROM samples some edges via halt (worst sampling gap
 *     ~660 cycles with this core's halt chunking):
 *       1. pulses the ROM detects via halt (message preamble, terminator,
 *          first data pulse, hello pulses) are widened to >=768 cycles;
 *       2. the FIRST bit of each message is measured by the ROM against a
 *          slow-timer anchor taken at its (late) detection of the first data
 *          pulse, so first-bit spacing is 1000 (bit 0) / 2048 (bit 1) to keep
 *          both sides of the 1152 threshold safe for any anchor lateness.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

#define ENABLE_MYSTERY_GIFT 1

#ifndef MG_LOG_ENABLE
#define MG_LOG_ENABLE 1
#endif
#if MG_LOG_ENABLE
#define MG_LOG(...) printf(__VA_ARGS__)
#else
#define MG_LOG(...) ((void)0)
#endif

/* ------------------------------------------------------------------ */
/* Pete's identity and team (edit freely)                              */
/* ------------------------------------------------------------------ */

/* Partner data block (20 bytes, wMysteryGiftPartnerData layout).
 * [1..2] trainer ID is randomized per session so the game's
 * "one gift per person per day" list never blocks a retry. */
static uint8_t mg_partner_blk[20] = {
	2,										/* game version: 2 = Silver          */
	0x50, 0x50,								/* trainer ID (randomized at hello)  */
	/* "Pete" + terminator, NAME_LENGTH=11 (Gen 2 charmap) */
	0x8F, 0xA4, 0xB3, 0xA4, 0x50, 0x50, 0x50, 0x50, 0x50, 0x50, 0x50,
	248,									/* pokédex caught count              */
	0,										/* sent decoration? 0 = sent an item */
	0x22,									/* which item: 0x22 = RARE CANDY     */
	0,										/* which decoration (unused)         */
	0,										/* backup item: none pending         */
	0,										/* pad                               */
};

/* Party block (38 bytes, wMysteryGiftTrainer layout): per mon
 * {level, species, move1..4}, 0xFF terminator, zero pad.
 * Species/move IDs from pokegold constants. */
static const uint8_t mg_party_blk[38] = {
	62, 0x5E, 0xF7, 0x5E, 0x5F, 0xC2,	/* Gengar: Shadow Ball, Psychic, Hypnosis, Destiny Bond   */
	60, 0xF5, 0x39, 0x3A, 0xF0, 0x9C,	/* Suicune: Surf, Ice Beam, Rain Dance, Rest              */
	64, 0x9D, 0x35, 0x09, 0x59, 0xE7,	/* Typhlosion: Flamethrower, ThunderPunch, EQ, Iron Tail  */
	61, 0xB5, 0x55, 0x56, 0x07, 0xDB,	/* Ampharos: Thunderbolt, T-Wave, Fire Punch, Safeguard   */
	66, 0xF9, 0xB1, 0x5E, 0x39, 0x69,	/* Lugia: Aeroblast, Psychic, Surf, Recover               */
	63, 0xC5, 0xB9, 0xEC, 0x5C, 0x6D,	/* Umbreon: Faint Attack, Moonlight, Toxic, Confuse Ray   */
	0xFF, 0,
};

/* ------------------------------------------------------------------ */
/* Protocol constants (cycles)                                         */
/* ------------------------------------------------------------------ */

#define MG_W_WIDE		1024	/* halt-sampled pulses: preamble/terminator/hello */
#define MG_W_P0			768		/* first data pulse (halt-detected)               */
#define MG_W_DATA		256		/* other data pulses (busy-polled)                */
#define MG_SP_BIT0		768		/* data pulse spacing, bit 0                      */
#define MG_SP_BIT1		1536	/* data pulse spacing, bit 1                      */
#define MG_SP_FIRST0	1000	/* first-bit spacing, bit 0 (anchor slack)        */
#define MG_SP_FIRST1	2048	/* first-bit spacing, bit 1 (anchor slack)        */
#define MG_GAP_PRE		2560	/* preamble OFF -> first data pulse ON            */
#define MG_GAP_EMPTY	768		/* empty msg: extra gap before terminator         */
#define MG_HELLO_SP		3584	/* hello pulse ON -> ON                           */
#define MG_LEAD_LONG	7680	/* block/hello/ack lead-in quiet (ROM: 60 halts)  */
#define MG_LEAD_MSG		3072	/* between our block messages                     */

/* Decode windows for the game's transmissions */
#define MG_RX_BIT_MIN	384
#define MG_RX_THRESH	1152	/* < = bit 0, >= = bit 1 (mirrors ROM's 0x12 ticks) */
#define MG_RX_BIT_MAX	2400
/* The LAST bit of a message is timed by the terminator pulse, which the ROM
 * holds ON for ~4 timer interrupts — its falling edge is ~512+ cycles late,
 * so it cannot be classified like the data pulses. Instead we classify the
 * terminator's RISING edge against the reconstructed 768-cycle pulse grid
 * (origin = min over the message's falling edges of off_i - 768*g_i): the
 * bit-0 and bit-1 hypotheses are a full 768 apart while halt-wake jitter is
 * bounded near ~520, so a threshold at 600 is worst-case safe. */
#define MG_RX_TERM_THRESH	600
#define MG_RX_TERM_MIN	(-300)
#define MG_RX_TERM_MAX	1500
#define MG_RX_PRE_MIN	2500	/* preamble OFF -> first OFF sanity window */
#define MG_RX_PRE_MAX	6500
#define MG_HELLO_GAP_MIN 1600	/* hello pulse pair ON-to-ON */
#define MG_HELLO_GAP_MAX 7000
#define MG_IDLE_QUIET	3000	/* required quiet before a hello in idle */

#define MG_PREFIX		0x5A	/* MESSAGE_PREFIX  */
#define MG_REGION_PFX	0x96	/* REGION_PREFIX   */
#define MG_REGION_CODE	0x90	/* REGION_CODE USA */
#define MG_ACK_OK		0x6C	/* MG_OKAY status  */
#define MG_ACK_BADSUM	0x6D	/* MG_OKAY | MG_WRONG_CHECKSUM */

/* ------------------------------------------------------------------ */
/* State machine                                                       */
/* ------------------------------------------------------------------ */

enum { MGW_HELLO = 0, MGW_MSG, MGW_TX };	/* zero-init = idle, listening */

enum {
	MGOP_RECV_PFX, MGOP_RECV_EMPTY, MGOP_RECV_ANY, MGOP_RECV_90,
	MGOP_SEND_90, MGOP_SEND_96, MGOP_SEND_EMPTY, MGOP_SEND_PAYLOAD,
	MGOP_SEND_HELLO, MGOP_WAIT_HELLO,
};

/* One round of the exchange, mirroring the ROM sender's control flow
 * (peer plays IR_RECEIVER; the player presses A so the game is IR_SENDER).
 * Step 19 (trailing WAIT_HELLO) only runs after round 0; round 1 ends the
 * session at step 18. */
static const uint8_t mg_script[20] = {
	MGOP_RECV_PFX, MGOP_RECV_EMPTY, MGOP_SEND_HELLO, MGOP_SEND_90, MGOP_SEND_EMPTY,
	MGOP_WAIT_HELLO, MGOP_RECV_ANY, MGOP_RECV_EMPTY, MGOP_SEND_HELLO, MGOP_SEND_96,
	MGOP_SEND_EMPTY, MGOP_WAIT_HELLO, MGOP_RECV_90, MGOP_RECV_EMPTY, MGOP_SEND_HELLO,
	MGOP_SEND_PAYLOAD, MGOP_SEND_EMPTY, MGOP_WAIT_HELLO, MGOP_RECV_EMPTY, MGOP_WAIT_HELLO,
};

enum {
	MGTX_NONE = 0, MGTX_BLKMSG, MGTX_ACK,
	MGTX_HELLO_INIT, MGTX_HELLO_REPLY_IDLE, MGTX_HELLO_REPLY_STEP,
};

typedef struct {
	/* lazy clock, extended from (DIV<<8)|div_count */
	uint32_t clk;
	uint16_t last_phase;
	uint8_t  clk_ok;

	/* session/script position */
	uint8_t  session;		/* 0 = idle */
	uint8_t  round;			/* 0 = partner data, 1 = party data */
	uint8_t  step;
	uint8_t  sub;			/* message index within a block step */
	uint8_t  wait;			/* MGW_* */

	/* game LED edge tracking */
	uint8_t  led;
	uint32_t t_off;
	uint8_t  have_off;

	/* hello pulse-pair detector */
	uint8_t  h_have_p1;
	uint32_t h_p1_on;
	uint8_t  h_p2_pending;

	/* message receiver */
	uint8_t  rx_state;		/* 0 off, 1 pre-ON, 2 pre-OFF, 3 first-OFF, 4 bits */
	uint8_t  rx_len;
	uint32_t rx_pre_off;
	uint32_t rx_prev_off;
	uint16_t rx_nbits;
	uint8_t  rx_byte;
	uint16_t rx_g;			/* grid offset of last data pulse, in 768-cycle units */
	uint32_t rx_base;		/* grid origin estimate: min(off_i - 768*g_i)        */
	uint8_t  rx_buf[80];

	/* block being sent/received */
	uint8_t  blk_data[80];
	uint8_t  blk_dlen;

	/* transmitter (on-the-fly pulse program) */
	uint8_t  tx_kind;		/* 0 none, 1 message, 2 hello pulses */
	uint8_t  tx_ctx;		/* MGTX_* */
	uint8_t  tx_buf[80];
	uint8_t  tx_len;
	uint16_t tx_pulses;
	uint16_t tx_idx;
	uint32_t tx_on;
	uint16_t tx_w;
	uint8_t  tx_abort;		/* reset session once this program finishes */
} mg_state_t;

static mg_state_t mg;

/* ------------------------------------------------------------------ */

static void mg__reset(const char *why)
{
	if (mg.session || mg.tx_kind)
		MG_LOG("MG: reset (%s) r%u s%u.%u\n", why, mg.round, mg.step, mg.sub);

	uint8_t  led = mg.led;
	uint32_t t_off = mg.t_off;
	uint8_t  have_off = mg.have_off;
	uint32_t clk = mg.clk;
	uint16_t lp = mg.last_phase;
	uint8_t  cok = mg.clk_ok;

	memset(&mg, 0, sizeof(mg));

	mg.led = led;
	mg.t_off = t_off;
	mg.have_off = have_off;
	mg.clk = clk;
	mg.last_phase = lp;
	mg.clk_ok = cok;
	/* mg.wait == MGW_HELLO: idle, listening for a hello */
}

static inline void mg__clk_update(uint16_t phase)
{
	if (!mg.clk_ok) {
		mg.clk_ok = 1;
		mg.last_phase = phase;
		return;
	}
	mg.clk += (uint16_t)(phase - mg.last_phase);
	mg.last_phase = phase;
}

/* ---- transmitter -------------------------------------------------- */

static uint16_t mg__tx_width(uint16_t idx)
{
	if (mg.tx_kind == 2)
		return MG_W_WIDE;
	if (idx == 0 || idx == (uint16_t)(mg.tx_pulses - 1))
		return MG_W_WIDE;			/* preamble / terminator */
	if (idx == 1)
		return MG_W_P0;				/* first data pulse: halt-detected */
	return MG_W_DATA;
}

static void mg__tx_start_msg(uint32_t base, uint32_t lead,
			     const uint8_t *data, uint8_t len, uint8_t ctx)
{
	if (len)
		memcpy(mg.tx_buf, data, len);
	mg.tx_len = len;
	mg.tx_kind = 1;
	mg.tx_ctx = ctx;
	mg.tx_pulses = len ? (uint16_t)(8u * len + 2u) : 2u;
	mg.tx_idx = 0;
	mg.tx_on = base + lead;
	mg.tx_w = MG_W_WIDE;
	mg.wait = MGW_TX;
}

static void mg__tx_start_hello(uint32_t base, uint8_t ctx)
{
	mg.tx_kind = 2;
	mg.tx_ctx = ctx;
	mg.tx_pulses = 2;
	mg.tx_idx = 0;
	mg.tx_on = base + MG_LEAD_LONG;
	mg.tx_w = MG_W_WIDE;
	mg.wait = MGW_TX;
}

static bool mg__tx_led(void)
{
	if (mg.tx_kind == 0)
		return false;
	return (int32_t)(mg.clk - mg.tx_on) >= 0 &&
	       (int32_t)(mg.clk - (mg.tx_on + mg.tx_w)) < 0;
}

static void mg__on_tx_done(uint32_t t);

static void mg__tx_advance(void)
{
	while (mg.tx_kind &&
	       (int32_t)(mg.clk - (mg.tx_on + mg.tx_w)) >= 0) {
		if ((uint16_t)(mg.tx_idx + 1) >= mg.tx_pulses) {
			uint32_t end = mg.tx_on + mg.tx_w;
			mg.tx_kind = 0;
			mg__on_tx_done(end);
			return;
		}

		uint32_t next;
		if (mg.tx_kind == 2) {
			next = mg.tx_on + MG_HELLO_SP;
		} else if (mg.tx_idx == 0) {
			next = mg.tx_on + MG_W_WIDE + MG_GAP_PRE +
			       (mg.tx_len ? 0 : MG_GAP_EMPTY);
		} else {
			uint16_t k = mg.tx_idx - 1;	/* bit index */
			uint8_t bit = (mg.tx_buf[k >> 3] >> (7 - (k & 7))) & 1;
			if (k == 0)
				next = mg.tx_on + (bit ? MG_SP_FIRST1 : MG_SP_FIRST0);
			else
				next = mg.tx_on + (bit ? MG_SP_BIT1 : MG_SP_BIT0);
		}
		mg.tx_idx++;
		mg.tx_on = next;
		mg.tx_w = mg__tx_width(mg.tx_idx);
	}
}

/* ---- script helpers ----------------------------------------------- */

static void mg__step_begin(uint32_t t);

static void mg__rx_arm(uint8_t len)
{
	mg.rx_state = 1;
	mg.rx_len = len;
	mg.rx_nbits = 0;
	mg.rx_byte = 0;
	mg.wait = MGW_MSG;
}

static void mg__hello_arm(void)
{
	mg.h_have_p1 = 0;
	mg.h_p2_pending = 0;
	mg.wait = MGW_HELLO;
}

static void mg__step_complete(uint32_t t)
{
	if (mg.step == 18 && mg.round == 1) {
		MG_LOG("MG: exchange complete! Gift (Rare Candy) + Pete's team delivered.\n");
		mg__reset("done");
		return;
	}
	if (mg.step == 19) {
		mg.round = 1;
		mg.step = 0;
	} else {
		mg.step++;
	}
	mg__step_begin(t);
}

static void mg__step_begin(uint32_t t)
{
	uint8_t op = mg_script[mg.step];
	mg.sub = 0;

	switch (op) {
	case MGOP_RECV_PFX:
	case MGOP_RECV_EMPTY:
	case MGOP_RECV_ANY:
	case MGOP_RECV_90:
		mg__rx_arm(2);				/* block header first */
		break;

	case MGOP_SEND_90:
		mg.blk_data[0] = MG_REGION_CODE;
		mg.blk_dlen = 1;
		goto send_hdr;
	case MGOP_SEND_96:
		mg.blk_data[0] = MG_REGION_PFX;
		mg.blk_dlen = 1;
		goto send_hdr;
	case MGOP_SEND_EMPTY:
		mg.blk_dlen = 0;
		goto send_hdr;
	case MGOP_SEND_PAYLOAD:
		if (mg.round == 0) {
			memcpy(mg.blk_data, mg_partner_blk, sizeof(mg_partner_blk));
			mg.blk_dlen = sizeof(mg_partner_blk);
		} else {
			memcpy(mg.blk_data, mg_party_blk, sizeof(mg_party_blk));
			mg.blk_dlen = sizeof(mg_party_blk);
		}
	send_hdr:
		{
			uint8_t hdr[2] = { MG_PREFIX, mg.blk_dlen };
			mg__tx_start_msg(t, MG_LEAD_LONG, hdr, 2, MGTX_BLKMSG);
		}
		break;

	case MGOP_SEND_HELLO:
		mg__tx_start_hello(t, MGTX_HELLO_INIT);
		break;

	case MGOP_WAIT_HELLO:
		mg__hello_arm();
		break;
	}
}

static uint16_t mg__blk_sum(void)
{
	uint16_t sum = MG_PREFIX + mg.blk_dlen;
	for (uint8_t i = 0; i < mg.blk_dlen; i++)
		sum += mg.blk_data[i];
	return sum;
}

static void mg__log_payload(void)
{
	if (mg.round == 0) {
		/* partner data: log the player's name (Gen 2 charmap -> ascii) */
		char name[12];
		uint8_t n = 0;
		for (uint8_t i = 3; i < 14 && i < mg.blk_dlen; i++) {
			uint8_t c = mg.blk_data[i];
			if (c == 0x50)
				break;
			if (c >= 0x80 && c <= 0x99)
				name[n++] = 'A' + (c - 0x80);
			else if (c >= 0xA0 && c <= 0xB9)
				name[n++] = 'a' + (c - 0xA0);
			else if (c >= 0xF6 && c <= 0xFF)
				name[n++] = '0' + (c - 0xF6);
			else
				name[n++] = '?';
		}
		name[n] = 0;
		MG_LOG("MG: got player data: ver=%u id=%02X%02X name=\"%s\" dex=%u\n",
		       mg.blk_data[0], mg.blk_data[1], mg.blk_data[2], name,
		       mg.blk_dlen > 14 ? mg.blk_data[14] : 0);
	} else {
		MG_LOG("MG: got player party:");
		for (uint8_t i = 0; i + 6 <= mg.blk_dlen && mg.blk_data[i] != 0xFF; i += 6)
			MG_LOG(" [L%u #%u]", mg.blk_data[i], mg.blk_data[i + 1]);
		MG_LOG("\n");
	}
}

/* A full message arrived (rx_buf, rx_len bytes) at time t. */
static void mg__on_msg_done(uint32_t t)
{
	uint8_t op = mg_script[mg.step];
	mg.rx_state = 0;

	/* SEND steps: the only message we receive is the game's ack */
	if (op == MGOP_SEND_90 || op == MGOP_SEND_96 ||
	    op == MGOP_SEND_EMPTY || op == MGOP_SEND_PAYLOAD) {
		if (mg.rx_buf[0] != MG_ACK_OK) {
			MG_LOG("MG: game ack=%02X\n", mg.rx_buf[0]);
			mg__reset("game nak");
			return;
		}
		mg__step_complete(t);
		return;
	}

	/* RECV steps */
	switch (mg.sub) {
	case 0:	/* header {0x5A, len} */
		if (mg.rx_buf[0] != MG_PREFIX || mg.rx_buf[1] > 80) {
			mg__reset("bad header");
			return;
		}
		mg.blk_dlen = mg.rx_buf[1];
		mg.sub = 1;
		mg__rx_arm(mg.blk_dlen);
		break;

	case 1:	/* data */
		if (mg.blk_dlen)
			memcpy(mg.blk_data, mg.rx_buf, mg.blk_dlen);
		mg.sub = 2;
		mg__rx_arm(2);
		break;

	case 2: {	/* checksum, then send our ack */
		uint16_t sum = mg__blk_sum();
		uint16_t got = mg.rx_buf[0] | ((uint16_t)mg.rx_buf[1] << 8);
		uint8_t ack = MG_ACK_OK;

		if (sum != got) {
			MG_LOG("MG: csum mine=%04X theirs=%04X\n", sum, got);
			ack = MG_ACK_BADSUM;
			mg.tx_abort = 1;
		} else {
			if (op == MGOP_RECV_PFX && !(mg.blk_dlen == 1 && mg.blk_data[0] == MG_REGION_PFX))
				MG_LOG("MG: unexpected region prefix (len=%u)\n", mg.blk_dlen);
			if (op == MGOP_RECV_90 && !(mg.blk_dlen == 1 && mg.blk_data[0] == MG_REGION_CODE))
				MG_LOG("MG: unexpected region code (len=%u)\n", mg.blk_dlen);
			if (op == MGOP_RECV_ANY)
				mg__log_payload();
		}
		mg.sub = 3;
		{
			uint8_t a[1] = { ack };
			mg__tx_start_msg(t, MG_LEAD_LONG, a, 1, MGTX_ACK);
		}
		break;
	}
	}
}

static void mg__on_hello(uint32_t t)
{
	mg.h_have_p1 = 0;
	mg.h_p2_pending = 0;

	if (!mg.session) {
		/* Session start: game (sender) said hello; randomize Pete's ID. */
		uint16_t id = (uint16_t)((mg.clk ^ (mg.clk >> 16)) * 31337u);
		if ((id >> 8) == 0)
			id |= 0x4100;
		if ((id & 0xFF) == 0)
			id |= 0x41;
		mg_partner_blk[1] = id >> 8;
		mg_partner_blk[2] = id & 0xFF;
		MG_LOG("MG: hello from game -> session start (Pete id=%04X)\n", id);
		mg__tx_start_hello(t, MGTX_HELLO_REPLY_IDLE);
		return;
	}

	if (mg_script[mg.step] == MGOP_SEND_HELLO) {
		/* that was the game's reply to our hello */
		mg__step_complete(t);
		return;
	}
	/* MGOP_WAIT_HELLO: reply, step completes when reply is sent */
	mg__tx_start_hello(t, MGTX_HELLO_REPLY_STEP);
}

static void mg__on_tx_done(uint32_t t)
{
	if (mg.tx_abort) {
		mg__reset("checksum nak sent");
		return;
	}

	switch (mg.tx_ctx) {
	case MGTX_HELLO_REPLY_IDLE:
		mg.session = 1;
		mg.round = 0;
		mg.step = 0;
		mg__step_begin(t);
		break;

	case MGTX_HELLO_REPLY_STEP:
		mg__step_complete(t);
		break;

	case MGTX_HELLO_INIT:
		mg__hello_arm();		/* now expect the game's reply pulses */
		break;

	case MGTX_BLKMSG:
		if (mg.sub == 0) {
			mg.sub = 1;
			mg__tx_start_msg(t, MG_LEAD_MSG, mg.blk_data, mg.blk_dlen, MGTX_BLKMSG);
		} else if (mg.sub == 1) {
			uint16_t sum = mg__blk_sum();
			uint8_t cs[2] = { (uint8_t)sum, (uint8_t)(sum >> 8) };
			mg.sub = 2;
			mg__tx_start_msg(t, MG_LEAD_MSG, cs, 2, MGTX_BLKMSG);
		} else {
			mg.sub = 3;
			mg__rx_arm(1);		/* game's ack */
		}
		break;

	case MGTX_ACK:
		mg__step_complete(t);
		break;
	}
}

/* Game-side LED edge at time t. */
static void mg__on_edge(bool on, uint32_t t)
{
	switch (mg.wait) {
	case MGW_HELLO:
		if (on) {
			if (mg.h_have_p1) {
				uint32_t gap = t - mg.h_p1_on;
				if (gap >= MG_HELLO_GAP_MIN && gap <= MG_HELLO_GAP_MAX) {
					mg.h_p2_pending = 1;
					return;
				}
			}
			/* (re)start: in idle require preceding quiet */
			if (mg.session || !mg.have_off ||
			    (int32_t)(t - mg.t_off) >= MG_IDLE_QUIET) {
				mg.h_have_p1 = 1;
				mg.h_p1_on = t;
			} else {
				mg.h_have_p1 = 0;
			}
			mg.h_p2_pending = 0;
		} else if (mg.h_p2_pending) {
			mg__on_hello(t);
		}
		break;

	case MGW_MSG:
		switch (mg.rx_state) {
		case 1:
			if (on)
				mg.rx_state = 2;
			break;
		case 2:
			if (!on) {
				mg.rx_pre_off = t;
				mg.rx_state = 3;
			}
			break;
		case 3:
			if (!on) {
				uint32_t d = t - mg.rx_pre_off;
				if (d < MG_RX_PRE_MIN || d > MG_RX_PRE_MAX) {
					mg__reset("preamble gap");
					return;
				}
				if (mg.rx_len == 0) {
					mg__on_msg_done(t);	/* that was the terminator */
					return;
				}
				mg.rx_prev_off = t;
				mg.rx_g = 0;
				mg.rx_base = t;
				mg.rx_state = 4;
			}
			break;
		case 4:
			if (on) {
				/* All bits but the last are classified on falling edges
				 * below; the last bit's edge is the terminator, classified
				 * on its RISING edge against the reconstructed pulse grid
				 * (see MG_RX_TERM_THRESH). */
				if (mg.rx_nbits == (uint16_t)(8u * mg.rx_len - 1)) {
					/* rx_base is falling-edge based (grid + ~256 pulse
					 * width); t is a rising edge — add the 256 back so
					 * bit-0 lands near 0 and bit-1 near 768. */
					int32_t m = (int32_t)(t + 256u - (mg.rx_base +
						768u * (uint32_t)(mg.rx_g + 1)));
					if (m < MG_RX_TERM_MIN || m > MG_RX_TERM_MAX) {
						mg__reset("terminator timing");
						return;
					}
					mg.rx_byte = (uint8_t)((mg.rx_byte << 1) |
							(m >= MG_RX_TERM_THRESH));
					mg.rx_nbits++;
					mg.rx_buf[(mg.rx_nbits >> 3) - 1] = mg.rx_byte;
					mg.rx_byte = 0;
					mg__on_msg_done(t);
				}
			} else {
				uint32_t d = t - mg.rx_prev_off;
				mg.rx_prev_off = t;
				if (d < MG_RX_BIT_MIN || d > MG_RX_BIT_MAX) {
					mg__reset("bit timing");
					return;
				}
				uint8_t bit = d >= MG_RX_THRESH;
				mg.rx_byte = (uint8_t)((mg.rx_byte << 1) | bit);
				mg.rx_nbits++;
				mg.rx_g += bit ? 2 : 1;
				{
					uint32_t cand = t - 768u * (uint32_t)mg.rx_g;
					if ((int32_t)(cand - mg.rx_base) < 0)
						mg.rx_base = cand;
				}
				if ((mg.rx_nbits & 7) == 0) {
					mg.rx_buf[(mg.rx_nbits >> 3) - 1] = mg.rx_byte;
					mg.rx_byte = 0;
				}
			}
			break;
		}
		break;

	case MGW_TX:
		if (on)
			mg__reset("edge during tx");
		break;
	}
}

/* ------------------------------------------------------------------ */
/* Hooks called from walnut_cgb.h (FF56 handlers).                     */
/* phase = (DIV << 8) | (div_count & 0xFF): 16-bit cycle phase.        */
/* ------------------------------------------------------------------ */

static void mg_rp_write(uint16_t phase, uint8_t val)
{
	mg__clk_update(phase);
	mg__tx_advance();

	if ((val & 0xC0) != 0xC0) {
		/* IR read-enable dropped: EndIRCommunication -> session over */
		if (mg.session || mg.tx_kind || mg.rx_state)
			mg__reset("RP disabled");
		mg.led = 0;
		return;
	}

	uint8_t led = val & 1;
	if (led != mg.led) {
		mg.led = led;
		if (!led) {
			mg.t_off = mg.clk;
			mg.have_off = 1;
		}
		mg__on_edge(led != 0, mg.clk);
	}
}

static uint8_t mg_rp_read(uint16_t phase, uint8_t stored)
{
	mg__clk_update(phase);
	mg__tx_advance();

	/* bit 1 low = IR light seen; needs both read-enable bits set */
	uint8_t v = (uint8_t)((stored & 0xC1) | 0x3C | 0x02);
	if ((stored & 0xC0) == 0xC0 && mg__tx_led())
		v &= (uint8_t)~0x02;
	return v;
}
