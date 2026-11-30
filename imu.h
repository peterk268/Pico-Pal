#ifndef IMU_H
#define IMU_H

/*
 *
 * - Device address: 0x6B (your define)
 * - Port: IMU_I2C_PORT (your define, default i2c1)
 */

#include <math.h>
#include "board_rev.h"   /* BOARD_IMU_16G */

#ifndef IMU_I2C_ADDRESS
#define IMU_I2C_ADDRESS 0x6B
#endif

#ifndef IMU_I2C_PORT
#define IMU_I2C_PORT i2c1
#endif

/* ---------- Register map (subset) ---------- */
#define IMU_REG_FUNC_CFG_ACCESS   0x01
#define IMU_REG_PIN_CTRL          0x02
#define IMU_REG_FIFO_CTRL1        0x07
#define IMU_REG_FIFO_CTRL2        0x08
#define IMU_REG_FIFO_CTRL3        0x09
#define IMU_REG_FIFO_CTRL4        0x0A
#define IMU_REG_COUNTER_BDR_REG1  0x0B
#define IMU_REG_COUNTER_BDR_REG2  0x0C
#define IMU_REG_INT1_CTRL         0x0D
#define IMU_REG_INT2_CTRL         0x0E
#define IMU_REG_WHO_AM_I          0x0F
#define IMU_REG_CTRL1_XL          0x10
#define IMU_REG_CTRL2_G           0x11
#define IMU_REG_CTRL3_C           0x12
#define IMU_REG_CTRL4_C           0x13
#define IMU_REG_CTRL5_C           0x14
#define IMU_REG_CTRL6_C           0x15
#define IMU_REG_CTRL7_G           0x16
#define IMU_REG_CTRL8_XL          0x17
#define IMU_REG_CTRL9_XL          0x18
#define IMU_REG_CTRL10_C          0x19

/* ---------- Embedded-function bank (pedometer / step counter) ----------
 * These registers only exist while the IMU is switched into its EMBEDDED-
 * FUNCTION bank via the top bit of FUNC_CFG_ACCESS. The step counter runs
 * entirely inside the sensor, so the MCU only pays a short bank-switched
 * 2-byte read whenever it wants the total. Addresses/bits per the ST LSM6DSO/
 * DSO32 driver (lsm6dso32_reg.h/.c). Always switch back to the user bank when
 * done, or normal reads (accel/gyro/D6D) will hit the wrong register map. */
#define IMU_FUNC_CFG_EMB_BANK       0x80   /* FUNC_CFG_ACCESS reg_access=embedded */
#define IMU_FUNC_CFG_USER_BANK      0x00   /* FUNC_CFG_ACCESS reg_access=user */

/* --- valid ONLY while in the embedded-function bank --- */
#define IMU_EMB_REG_EMB_FUNC_EN_A   0x04
#define IMU_EMB_REG_EMB_FUNC_EN_B   0x05
#define IMU_EMB_REG_STEP_COUNTER_L  0x62
#define IMU_EMB_REG_STEP_COUNTER_H  0x63
#define IMU_EMB_REG_EMB_FUNC_SRC    0x64
#define IMU_EMB_REG_EMB_FUNC_INIT_A 0x66

#define IMU_EMB_PEDO_EN             (1u << 3)  /* EMB_FUNC_EN_A: basic step counter */
#define IMU_EMB_PEDO_ADV_EN         (1u << 4)  /* EMB_FUNC_EN_B: advanced pedometer */
#define IMU_EMB_STEP_DET_INIT       (1u << 3)  /* EMB_FUNC_INIT_A: (re)init step algo */
#define IMU_EMB_PEDO_RST_STEP       (1u << 7)  /* EMB_FUNC_SRC: write 1 to zero count */

/* --- embedded-bank paging registers (reach the ADVANCED-features page where the
 *     pedometer tuning lives). Valid only while in the embedded-function bank. --- */
#define IMU_EMB_REG_PAGE_SEL        0x02   /* [7:4]=page_sel, bit0 must be 1 */
#define IMU_EMB_REG_PAGE_ADDRESS    0x08   /* low byte of the advanced-page address */
#define IMU_EMB_REG_PAGE_VALUE      0x09   /* data written to the paged register */
#define IMU_EMB_REG_PAGE_RW         0x17   /* [2:1] page_rw: bit2=write-en, bit1=read-en */

/* Advanced-features page addresses (16-bit; msb selects page 1). */
#define IMU_PEDO_CMD_REG            0x0183 /* ad_det_en / fp_rejection_en / carry_count_en */
#define IMU_PEDO_DEB_STEPS_CONF     0x0184 /* debounce: consecutive steps before counting */

#define IMU_REG_ALL_INT_SRC       0x1A
#define IMU_REG_WAKE_UP_SRC       0x1B
#define IMU_REG_TAP_SRC           0x1C
#define IMU_REG_D6D_SRC           0x1D
#define IMU_REG_STATUS_REG        0x1E

#define IMU_REG_OUT_TEMP_L        0x20
#define IMU_REG_OUT_TEMP_H        0x21
#define IMU_REG_OUTX_L_G          0x22
#define IMU_REG_OUTX_H_G          0x23
#define IMU_REG_OUTY_L_G          0x24
#define IMU_REG_OUTY_H_G          0x25
#define IMU_REG_OUTZ_L_G          0x26
#define IMU_REG_OUTZ_H_G          0x27
#define IMU_REG_OUTX_L_A          0x28
#define IMU_REG_OUTX_H_A          0x29
#define IMU_REG_OUTY_L_A          0x2A
#define IMU_REG_OUTY_H_A          0x2B
#define IMU_REG_OUTZ_L_A          0x2C
#define IMU_REG_OUTZ_H_A          0x2D

#define IMU_REG_TAP_CFG0          0x56
#define IMU_REG_TAP_CFG1          0x57
#define IMU_REG_TAP_CFG2          0x58
#define IMU_REG_TAP_THS_6D        0x59
#define IMU_REG_INT_DUR2          0x5A
#define IMU_REG_WAKE_UP_THS       0x5B
#define IMU_REG_WAKE_UP_DUR       0x5C
#define IMU_REG_FREE_FALL         0x5D
#define IMU_REG_MD1_CFG           0x5E
#define IMU_REG_MD2_CFG           0x5F

#define IMU_REG_X_OFS_USR         0x73
#define IMU_REG_Y_OFS_USR         0x74
#define IMU_REG_Z_OFS_USR         0x75

/* ---------- WHO_AM_I ---------- */
#define IMU_WHO_AM_I_EXPECTED     0x6C

/* ---------- WAKE_UP_SRC bits (Table in AN / datasheet) ---------- */
/* b5 SLEEP_STATE, b4 FF_IA, b3 WU_IA, b2 Z_WU, b1 Y_WU, b0 X_WU */
#define IMU_WAKE_X_WU             (1u << 0)
#define IMU_WAKE_Y_WU             (1u << 1)
#define IMU_WAKE_Z_WU             (1u << 2)
#define IMU_WAKE_WU_IA            (1u << 3)
#define IMU_WAKE_FF_IA            (1u << 4)
#define IMU_WAKE_SLEEP_STATE      (1u << 5)

/* ---------- TAP_SRC bits (Table 33 in AN) ---------- */
/* b6 TAP_IA, b5 SINGLE_TAP, b4 DOUBLE_TAP, b3 TAP_SIGN, b2 X_TAP, b1 Y_TAP, b0 Z_TAP */
#define IMU_TAP_Z_TAP             (1u << 0)
#define IMU_TAP_Y_TAP             (1u << 1)
#define IMU_TAP_X_TAP             (1u << 2)
#define IMU_TAP_SIGN              (1u << 3)
#define IMU_TAP_DOUBLE_TAP        (1u << 4)
#define IMU_TAP_SINGLE_TAP        (1u << 5)
#define IMU_TAP_TAP_IA            (1u << 6)

/* ---------- D6D_SRC bits (0x1D): 6D/4D orientation flags ---------- */
/* b6 D6D_IA (orientation changed), then per-axis "this face is pointing down" */
#define IMU_D6D_XL                (1u << 0)  // -X points down
#define IMU_D6D_XH                (1u << 1)  // +X points down
#define IMU_D6D_YL                (1u << 2)  // -Y points down
#define IMU_D6D_YH                (1u << 3)  // +Y points down
#define IMU_D6D_ZL                (1u << 4)  // -Z points down
#define IMU_D6D_ZH                (1u << 5)  // +Z points down
#define IMU_D6D_IA                (1u << 6)  // orientation change detected

/* ---------- Simple scale enums ---------- */
/* Accel ranges are LOGICAL, not FS_XL register codes: the same code means a
 * different range on the LSM6DSO32 and the LSM6DSO (see "Which accelerometer
 * is fitted" below). imu_accel_fs_bits() turns one into the code for the part
 * on this board. A range the part lacks is clamped to its nearest one. */
typedef enum {
    IMU_ACCEL_SCALE_2G = 0,      // ±2 g  (LSM6DSO only; ±4 g on a DSO32)
    IMU_ACCEL_SCALE_4G,          // ±4 g  -- what every feature here uses
    IMU_ACCEL_SCALE_8G,          // ±8 g
    IMU_ACCEL_SCALE_16G,         // ±16 g
    IMU_ACCEL_SCALE_32G,         // ±32 g (LSM6DSO32 only; ±16 g on a DSO)
    IMU_ACCEL_SCALE_COUNT
} imu_accel_scale_t;

typedef enum {
    IMU_GYRO_SCALE_250DPS  = 0b00,
    IMU_GYRO_SCALE_500DPS  = 0b01,
    IMU_GYRO_SCALE_1000DPS = 0b10,
    IMU_GYRO_SCALE_2000DPS = 0b11
} imu_gyro_scale_t;

typedef enum {
    IMU_ODR_POWER_DOWN = 0b0000,
    IMU_ODR_12_5_HZ    = 0b0001,
    IMU_ODR_26_HZ      = 0b0010,
    IMU_ODR_52_HZ      = 0b0011,
    IMU_ODR_104_HZ     = 0b0100,
    IMU_ODR_208_HZ     = 0b0101,
    IMU_ODR_416_HZ     = 0b0110,
    IMU_ODR_833_HZ     = 0b0111,
    IMU_ODR_1667_HZ    = 0b1000,
    IMU_ODR_3333_HZ    = 0b1001,
    IMU_ODR_6667_HZ    = 0b1010,
    IMU_ODR_1_6_HZ     = 0b1011  // accel only
} imu_odr_t;

/* ---------- Motion event summary ---------- */
typedef struct {
    bool wake_event;
    bool wake_x;
    bool wake_y;
    bool wake_z;
    bool free_fall;
    bool single_tap;
    bool double_tap;
    bool tap_x;
    bool tap_y;
    bool tap_z;
} imu_motion_event_t;

/* ============================================================
 * Low-level I2C helpers
 * ============================================================ */

static inline int imu_write_reg(uint8_t reg, uint8_t value) {
    uint8_t buf[2] = { reg, value };
    return i2c_write_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, buf, 2, false);
}

static inline int imu_write_regs(uint8_t reg, const uint8_t *data, size_t len) {
    uint8_t tmp[16];
    if (len + 1 > sizeof(tmp)) return PICO_ERROR_GENERIC;
    tmp[0] = reg;
    for (size_t i = 0; i < len; ++i) tmp[i + 1] = data[i];
    return i2c_write_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, tmp, len + 1, false);
}

static inline int imu_read_reg(uint8_t reg, uint8_t *value) {
    int r = i2c_write_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, &reg, 1, true);
    if (r < 0) return r;
    return i2c_read_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, value, 1, false);
}

static inline int imu_read_regs(uint8_t reg, uint8_t *buf, size_t len) {
    int r = i2c_write_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, &reg, 1, true);
    if (r < 0) return r;
    return i2c_read_blocking(IMU_I2C_PORT, IMU_I2C_ADDRESS, buf, len, false);
}

/* ============================================================
 * Which accelerometer is fitted: LSM6DSO32 (±32 g) or LSM6DSO (±16 g)
 *
 * Both answer WHO_AM_I 0x6C and share the register map (so does the LSM6DSOX,
 * which behaves as the DSO here), so the ID can't tell them apart. FS_XL can:
 * every code is exactly TWICE the range on the DSO32.
 *
 *     FS_XL    00     01     10     11
 *     DSO32   ±4 g  ±32 g  ±8 g  ±16 g
 *     DSO     ±2 g  ±16 g  ±4 g  ±8 g
 *
 * So gravity gives it away. With FS_XL = 00, a device at rest reads 1 g as
 * ~8197 counts on a DSO32 and ~16393 on a DSO.
 *
 * WHEN: never at boot. Only MBC7 tilt and the G-meter use readings in real g.
 * Pocket, tilt D-pad and camera compare axes against each other, twist is the
 * gyro, and the pedometer runs inside the chip, so they all work on either
 * part. Those two are also the only imu_init() callers, so imu_init() runs the
 * probe the first time one of them opens. The ~40 ms hides inside the ROM load
 * or app open, and the verdict then holds until power-off. Until then
 * BOARD_IMU_16G picks the code (on a mis-flagged DSO board the boot pedometer
 * runs at ±2 g, which is ST's own reference setting for that chip).
 *
 * HOW: 416 Hz, FS_XL = 00, 2 settling samples thrown away, then 16 samples
 * (~40 ms). It only decides when the device is still: every sample's |a|
 * inside 0.80-1.25 g for exactly ONE of the two parts, and the spread between
 * samples under 8%. The bands can't overlap (1.25 g on one part is 0.625 g on
 * the other). A moving device gets no verdict, so a jolt can't pick the wrong
 * part. BOARD_IMU_16G stands in and the next imu_init() tries again.
 *
 * Every caller asks for a LOGICAL range (IMU_ACCEL_SCALE_4G) and gets the code
 * for the part that is fitted, so ±4 g = ~8192 counts/g on either chip and
 * nothing downstream changes: MBC7 tilt, G-meter, tilt D-pad, camera, pocket
 * and the pedometer all keep their tuning.
 * ============================================================ */
#define IMU_PART_LSM6DSO32        0   /* ±4/8/16/32 g */
#define IMU_PART_LSM6DSO          1   /* ±2/4/8/16 g (and LSM6DSOX) */

/* 1 = measure gravity to pick the part (~40 ms, once per power-on, at the first
 * MBC7 launch / G-meter open; nothing at boot); 0 = trust BOARD_IMU_16G. */
#ifndef IMU_PART_AUTODETECT
#define IMU_PART_AUTODETECT       1
#endif
/* Serial debug: one line per probe with the mean |a|, spread and the verdict. */
#ifndef IMU_PART_DEBUG
#define IMU_PART_DEBUG            0
#endif

#define IMU_PART_PROBE_DISCARD    2         /* settling samples after the ODR/FS write */
#define IMU_PART_PROBE_SAMPLES    16        /* ~38 ms at 416 Hz */
#define IMU_PART_PROBE_TIMEOUT_US 100000ULL
#define IMU_PART_1G_FS00_DSO32    8197.0f   /* 1 g at FS_XL=00 = 1 / 0.122 mg */
#define IMU_PART_G_MIN            0.80f     /* still-device band, in g */
#define IMU_PART_G_MAX            1.25f
#define IMU_PART_STILL_SPREAD     0.08f     /* (max-min)/mean over the window */

/* FS_XL code for each logical range, per part. A range the part lacks maps to
 * its nearest one (±2 g on a DSO32 -> ±4 g, ±32 g on a DSO -> ±16 g). */
static const uint8_t s_imu_fs_code[2][IMU_ACCEL_SCALE_COUNT] = {
    /*                          2g    4g    8g    16g   32g */
    [IMU_PART_LSM6DSO32] = { 0b00, 0b00, 0b10, 0b11, 0b01 },
    [IMU_PART_LSM6DSO]   = { 0b00, 0b10, 0b11, 0b01, 0b01 },
};
/* ...and back: FS_XL code -> logical range. */
static const uint8_t s_imu_fs_range[2][4] = {
    [IMU_PART_LSM6DSO32] = { IMU_ACCEL_SCALE_4G, IMU_ACCEL_SCALE_32G,
                             IMU_ACCEL_SCALE_8G, IMU_ACCEL_SCALE_16G },
    [IMU_PART_LSM6DSO]   = { IMU_ACCEL_SCALE_2G, IMU_ACCEL_SCALE_16G,
                             IMU_ACCEL_SCALE_4G, IMU_ACCEL_SCALE_8G },
};

static int8_t s_imu_part = -1;   /* -1 = no verdict yet */

/* The part this board was built with, used until (or instead of) a verdict. */
static inline int imu_accel_part_fallback(void) {
    return BOARD_IMU_16G ? IMU_PART_LSM6DSO : IMU_PART_LSM6DSO32;
}

/* The part in use right now. Never touches the IMU: safe on hot paths. */
static inline int imu_accel_part_current(void) {
    return s_imu_part >= 0 ? s_imu_part : imu_accel_part_fallback();
}

static inline const char *imu_accel_part_name(void) {
    return imu_accel_part_current() == IMU_PART_LSM6DSO ? "LSM6DSO +/-16g" : "LSM6DSO32 +/-32g";
}

/* True once gravity has decided the part (false = still on BOARD_IMU_16G). */
static inline bool imu_accel_part_measured(void) {
    return IMU_PART_AUTODETECT && s_imu_part >= 0;
}

/* One probe. Returns the part, or -1 when the device was moving / no data.
 * Leaves CTRL1_XL as it found it, except that a running accel's FS code is
 * re-encoded for the part just found, so its logical range is unchanged. */
static inline int imu_accel_part_probe(void) {
    uint8_t old_xl = 0, c3 = 0;
    if (imu_read_reg(IMU_REG_CTRL1_XL, &old_xl) < 0) return -1;
    if (imu_read_reg(IMU_REG_CTRL3_C, &c3) < 0) return -1;
    imu_write_reg(IMU_REG_CTRL3_C, (uint8_t)(c3 | 0b01000100));    // BDU + auto-inc
    imu_write_reg(IMU_REG_CTRL1_XL, (uint8_t)(IMU_ODR_416_HZ << 4)); // FS_XL=00, LPF2 off

    float mn = 1e9f, mx = 0.0f, sum = 0.0f;
    int seen = 0, got = 0;
    uint64_t deadline = time_us_64() + IMU_PART_PROBE_TIMEOUT_US;
    while (got < IMU_PART_PROBE_SAMPLES && time_us_64() < deadline) {
        uint8_t st = 0;
        if (imu_read_reg(IMU_REG_STATUS_REG, &st) < 0) break;
        if (!(st & 0x01)) { busy_wait_us(300); continue; }        // XLDA: no new sample
        uint8_t b[6];
        if (imu_read_regs(IMU_REG_OUTX_L_A, b, 6) < 0) break;
        if (++seen <= IMU_PART_PROBE_DISCARD) continue;
        float x = (float)(int16_t)((b[1] << 8) | b[0]);
        float y = (float)(int16_t)((b[3] << 8) | b[2]);
        float z = (float)(int16_t)((b[5] << 8) | b[4]);
        float m = sqrtf(x * x + y * y + z * z) / IMU_PART_1G_FS00_DSO32;  // in DSO32 g
        if (m < mn) mn = m;
        if (m > mx) mx = m;
        sum += m;
        got++;
    }

    int part = -1;
    float mean = got ? sum / (float)got : 0.0f;
    bool still = got == IMU_PART_PROBE_SAMPLES && (mx - mn) <= IMU_PART_STILL_SPREAD * mean;
    if (still) {
        // A DSO reads every g twice as big at the same code, so halve for it.
        if (mn >= IMU_PART_G_MIN && mx <= IMU_PART_G_MAX)
            part = IMU_PART_LSM6DSO32;
        else if (mn >= 2.0f * IMU_PART_G_MIN && mx <= 2.0f * IMU_PART_G_MAX)
            part = IMU_PART_LSM6DSO;
    }

    uint8_t restore = old_xl;
    if (part >= 0 && (old_xl >> 4) != 0) {
        // The accel was running with a code chosen for the fallback part.
        uint8_t range = s_imu_fs_range[imu_accel_part_fallback()][(old_xl >> 2) & 3];
        restore = (uint8_t)((old_xl & ~0x0C) | (s_imu_fs_code[part][range] << 2));
    }
    imu_write_reg(IMU_REG_CTRL1_XL, restore);

#if IMU_PART_DEBUG
    printf("[IMU] part probe: %d samples, |a| %.3f..%.3f (mean %.3f) DSO32-g, %s -> %s\n",
           got, (double)(got ? mn : 0.0f), (double)mx, (double)mean,
           still ? "still" : "moving",
           part == IMU_PART_LSM6DSO ? "LSM6DSO +/-16g" :
           part == IMU_PART_LSM6DSO32 ? "LSM6DSO32 +/-32g" : "no verdict");
#endif
    return part;
}

/* Measure the part if there's no verdict yet (~40 ms of I2C). Only imu_init()
 * calls this, i.e. MBC7 launch / G-meter open. */
static inline void imu_accel_part_detect(void) {
#if IMU_PART_AUTODETECT
    if (s_imu_part >= 0) return;
    int p = imu_accel_part_probe();
    if (p >= 0) s_imu_part = (int8_t)p;
#endif
}

/* FS_XL code (2 bits, before the << 2) for a logical range on this board.
 * Never touches the IMU. */
static inline uint8_t imu_accel_fs_bits(imu_accel_scale_t scale) {
    if ((unsigned)scale >= IMU_ACCEL_SCALE_COUNT) scale = IMU_ACCEL_SCALE_4G;
    return s_imu_fs_code[imu_accel_part_current()][scale];
}

/* ============================================================
 * Core setup / basic config
 * ============================================================ */

/* Read WHO_AM_I, return true if it matches 0x6C */
static inline bool imu_check_whoami(void) {
    uint8_t v = 0;
    if (imu_read_reg(IMU_REG_WHO_AM_I, &v) < 0) return false;
    return v == IMU_WHO_AM_I_EXPECTED;
}

/*
 * Basic “run” configuration:
 * - accel: 104 Hz, ±4 g
 * - gyro : 104 Hz, ±2000 dps
 * - auto-increment, BDU set, I2C enabled
 */
static inline void imu_basic_config(void) {
    // CTRL3_C: BDU=1, IF_INC=1, I2C enabled, little-endian, 4-wire SPI
    // bit7 BOOT=0, bit6 BDU=1, bit5 H_LACTIVE=0, bit4 PP_OD=0,
    // bit3 SIM=0, bit2 IF_INC=1, bit1 I2C_DISABLE=0, bit0 SW_RESET=0
    imu_write_reg(IMU_REG_CTRL3_C, 0b01000100);

    // accel: ODR=104 Hz, FS=±4g (code depends on the part), LPF2 disabled
    uint8_t ctrl1_xl = (IMU_ODR_104_HZ << 4) | (imu_accel_fs_bits(IMU_ACCEL_SCALE_4G) << 2);
    imu_write_reg(IMU_REG_CTRL1_XL, ctrl1_xl);

    // gyro: ODR=104 Hz, FS=±2000 dps
    uint8_t ctrl2_g = (IMU_ODR_104_HZ << 4) | (IMU_GYRO_SCALE_2000DPS << 2);
    imu_write_reg(IMU_REG_CTRL2_G, ctrl2_g);

    // Some sane defaults for filters (you can tweak later)
    imu_write_reg(IMU_REG_CTRL4_C, 0x00);
    imu_write_reg(IMU_REG_CTRL5_C, 0x00);
    imu_write_reg(IMU_REG_CTRL6_C, 0x00);
    imu_write_reg(IMU_REG_CTRL7_G, 0x00);
    imu_write_reg(IMU_REG_CTRL8_XL, 0x00);
    imu_write_reg(IMU_REG_CTRL9_XL, 0x00);
    imu_write_reg(IMU_REG_CTRL10_C, 0x00);
}

/*
 * Top-level init:
 * - assumes I2C pins + IMU_I2C_PORT already initialized.
 * - returns true on success.
 */
static inline bool imu_init(void) {
    if (!imu_check_whoami()) {
        return false;
    }
    imu_accel_part_detect();   // before the range is written: MBC7/G-meter need real g
    imu_basic_config();
    return true;
}

/* ============================================================
 * Scale configuration + conversion helpers
 * ============================================================ */

/* Set accelerometer ODR and scale (FS_XL). */
static inline void imu_set_accel(imu_odr_t odr, imu_accel_scale_t scale) {
    uint8_t fs = imu_accel_fs_bits(scale);
    uint8_t v = 0;
    imu_read_reg(IMU_REG_CTRL1_XL, &v);
    v &= 0b00000010;                 // keep LPF2 only; ODR + FS are replaced
    v |= ((uint8_t)odr << 4) | (uint8_t)(fs << 2);
    imu_write_reg(IMU_REG_CTRL1_XL, v);
}

/* Set gyro ODR and scale (FS_G). */
static inline void imu_set_gyro(imu_odr_t odr, imu_gyro_scale_t scale) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_CTRL2_G, &v);
    v &= 0b00001100;                 // keep reserved + 125dps bit
    v |= ((uint8_t)odr << 4) | ((uint8_t)scale << 2);
    imu_write_reg(IMU_REG_CTRL2_G, v);
}

/* Get accel LSB → m/s² scale for given FS. A range's sensitivity is the same
 * on both parts (±4 g = 0.122 mg/LSB on DSO and DSO32); only the clamp for a
 * range the part lacks differs. Never touches the IMU. */
static inline float imu_accel_lsb_to_ms2(imu_accel_scale_t scale) {
    int part = imu_accel_part_current();
    if (part == IMU_PART_LSM6DSO32 && scale == IMU_ACCEL_SCALE_2G)  scale = IMU_ACCEL_SCALE_4G;
    if (part == IMU_PART_LSM6DSO   && scale == IMU_ACCEL_SCALE_32G) scale = IMU_ACCEL_SCALE_16G;
    // Datasheet sensitivity in mg/LSB, then * 9.80665 / 1000
    switch (scale) {
        case IMU_ACCEL_SCALE_2G:  return 0.00980665f * 0.061f;  // 0.061 mg/LSB
        case IMU_ACCEL_SCALE_4G:  return 0.00980665f * 0.122f;
        case IMU_ACCEL_SCALE_8G:  return 0.00980665f * 0.244f;
        case IMU_ACCEL_SCALE_16G: return 0.00980665f * 0.488f;
        case IMU_ACCEL_SCALE_32G: return 0.00980665f * 0.976f;
        default:                  return 1.0f;
    }
}

/* Get gyro LSB → dps scale */
static inline float imu_gyro_lsb_to_dps(imu_gyro_scale_t scale) {
    // Sensitivity in mdps/LSB → dps/LSB
    switch (scale) {
        case IMU_GYRO_SCALE_250DPS:  return 8.75f  / 1000.0f;
        case IMU_GYRO_SCALE_500DPS:  return 17.5f  / 1000.0f;
        case IMU_GYRO_SCALE_1000DPS: return 35.0f  / 1000.0f;
        case IMU_GYRO_SCALE_2000DPS: return 70.0f  / 1000.0f;
        default:                     return 1.0f;
    }
}

/* ============================================================
 * Raw data reads
 * ============================================================ */

inline void imu_read_accel_raw(int16_t *ax, int16_t *ay, int16_t *az) {
    uint8_t buf[6];
    imu_read_regs(IMU_REG_OUTX_L_A, buf, 6);
    *ax = (int16_t)((buf[1] << 8) | buf[0]);
    *ay = (int16_t)((buf[3] << 8) | buf[2]);
    *az = (int16_t)((buf[5] << 8) | buf[4]);
}

static inline void imu_read_gyro_raw(int16_t *gx, int16_t *gy, int16_t *gz) {
    uint8_t buf[6];
    imu_read_regs(IMU_REG_OUTX_L_G, buf, 6);
    *gx = (int16_t)((buf[1] << 8) | buf[0]);
    *gy = (int16_t)((buf[3] << 8) | buf[2]);
    *gz = (int16_t)((buf[5] << 8) | buf[4]);
}

static inline int16_t imu_read_temp_raw(void) {
    uint8_t buf[2];
    imu_read_regs(IMU_REG_OUT_TEMP_L, buf, 2);
    return (int16_t)((buf[1] << 8) | buf[0]);
}

/* Simple conversions using current hard-coded scales (if you keep defaults) */
static inline void imu_read_accel_ms2(float *ax, float *ay, float *az,
                                      imu_accel_scale_t scale) {
    int16_t rax, ray, raz;
    imu_read_accel_raw(&rax, &ray, &raz);
    float s = imu_accel_lsb_to_ms2(scale);
    *ax = rax * s;
    *ay = ray * s;
    *az = raz * s;
}

static inline void imu_read_gyro_dps(float *gx, float *gy, float *gz,
                                     imu_gyro_scale_t scale) {
    int16_t rgx, rgy, rgz;
    imu_read_gyro_raw(&rgx, &rgy, &rgz);
    float s = imu_gyro_lsb_to_dps(scale);
    *gx = rgx * s;
    *gy = rgy * s;
    *gz = rgz * s;
}

/* ============================================================
 * Interrupt + motion-detection helpers
 * Uses ST app-note canned settings.
 * All of these **reconfigure the accelerometer** (ODR/FS/filter).
 * ============================================================ */

/* Read & clear ALL_INT_SRC (good generic clear) */
static inline uint8_t imu_read_all_int_src(void) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_ALL_INT_SRC, &v);
    return v;
}

/* Read & clear WAKE_UP_SRC */
static inline uint8_t imu_read_wake_src(void) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_WAKE_UP_SRC, &v);
    return v;
}

/* Read & clear TAP_SRC */
static inline uint8_t imu_read_tap_src(void) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_TAP_SRC, &v);
    return v;
}

/*
 * Decode motion events from WAKE_UP_SRC + TAP_SRC.
 * NOTE: this **clears** latched events because it reads those registers.
 */
static inline void imu_get_motion_events(imu_motion_event_t *ev) {
    uint8_t wake = imu_read_wake_src();
    uint8_t tap  = imu_read_tap_src();

    ev->wake_event = (wake & IMU_WAKE_WU_IA) != 0;
    ev->wake_x     = (wake & IMU_WAKE_X_WU)  != 0;
    ev->wake_y     = (wake & IMU_WAKE_Y_WU)  != 0;
    ev->wake_z     = (wake & IMU_WAKE_Z_WU)  != 0;
    ev->free_fall  = (wake & IMU_WAKE_FF_IA) != 0;

    ev->single_tap = (tap & IMU_TAP_SINGLE_TAP) != 0;
    ev->double_tap = (tap & IMU_TAP_DOUBLE_TAP) != 0;
    ev->tap_x      = (tap & IMU_TAP_X_TAP) != 0;
    ev->tap_y      = (tap & IMU_TAP_Y_TAP) != 0;
    ev->tap_z      = (tap & IMU_TAP_Z_TAP) != 0;
}

/* ---------- INT1/INT2 routing helpers (MD1_CFG / MD2_CFG) ---------- */
/* Bits in MD1/MD2_CFG (from AN):
 * b7 INTx_SLEEP_CHANGE
 * b6 INTx_SINGLE_TAP
 * b5 INTx_WU
 * b4 INTx_FF
 * b3 INTx_DOUBLE_TAP
 * b2 INTx_6D
 * b1 INTx_EMB_FUNC
 * b0 INTx_TIMESTAMP
 */

#define IMU_MD_INT_SLEEP_CHANGE  (1u << 7)
#define IMU_MD_INT_SINGLE_TAP    (1u << 6)
#define IMU_MD_INT_WU            (1u << 5)
#define IMU_MD_INT_FF            (1u << 4)
#define IMU_MD_INT_DOUBLE_TAP    (1u << 3)
#define IMU_MD_INT_6D            (1u << 2)
#define IMU_MD_INT_EMB_FUNC      (1u << 1)
#define IMU_MD_INT_TIMESTAMP     (1u << 0)

/* Set exactly which sources go to INT1 (MD1_CFG) */
static inline void imu_set_md1_cfg(uint8_t bits) {
    imu_write_reg(IMU_REG_MD1_CFG, bits);
}

/* Set exactly which sources go to INT2 (MD2_CFG) */
static inline void imu_set_md2_cfg(uint8_t bits) {
    imu_write_reg(IMU_REG_MD2_CFG, bits);
}

/* ============================================================
 * Preset: Wake-up on motion (INT1)
 *
 * From AN example:
 * 1. CTRL1_XL = 0x60  -> ODR_XL = 417 Hz, FS_XL = ±2 g
 * 2. TAP_CFG0 = 0x51  -> latch, reset-on-read, slope HPF
 * 3. TAP_CFG2 = 0x80  -> INTERRUPTS_ENABLE = 1
 * 4. WAKE_UP_DUR = 0x00
 * 5. WAKE_UP_THS = 0x02 (approx 62.5 mg threshold)
 * 6. MD1_CFG = 0x20   -> wake-up interrupt on INT1
 *
 * NOTE: this overwrites your accel config.
 * ============================================================ */
static inline void imu_preset_wake_on_motion_int1(void) {
    // 104 Hz, ±4g — MUCH lower noise than 417 Hz ±2g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // TAP_CFG0:
    // 0x40 = HP filter, latched interrupts, no tap axis enabled
    imu_write_reg(IMU_REG_TAP_CFG0, 0x40);

    // TAP_CFG2:
    // bit7 = INTERRUPTS_ENABLE, everything else off
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);

    // Disable tap entirely
    imu_write_reg(IMU_REG_TAP_CFG1, 0x00);
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x00);
    imu_write_reg(IMU_REG_INT_DUR2, 0x00);

    // Wake-up threshold (~500 mg)
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x08);

    // Debounce duration (~80 ms)
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x04);

    // Disable FREE-FALL
    imu_write_reg(IMU_REG_FREE_FALL, 0x00);

    // Route ONLY wake-up to INT1
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_WU);
}

/* ============================================================
 * Preset: Free-fall (INT1)
 *
 * From AN example:
 * 1. CTRL1_XL = 0x60  -> 417 Hz, ±2 g
 * 2. TAP_CFG0 = 0x41  -> latch mode + reset on read
 * 3. TAP_CFG2 = 0x80  -> INTERRUPTS_ENABLE
 * 4. WAKE_UP_DUR = 0x00
 * 5. FREE_FALL = 0x33 -> threshold/time (typical)
 * 6. MD1_CFG = 0x10   -> FF interrupt on INT1
 *
 * NOTE: overwrites accel config.
 * ============================================================ */
static inline void imu_preset_free_fall_int1(void) {
    imu_write_reg(IMU_REG_CTRL1_XL, 0x60);  // 417 Hz, ±2 g

    imu_write_reg(IMU_REG_TAP_CFG0, 0x41);  // latch + reset on read
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);  // enable interrupt function

    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL,   0x33);  // typical FF config (thresh / duration)

    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_FF);
}

/* ============================================================
 * Preset: Single-tap detection (INT1)
 *
 * From AN example:
 * 1. CTRL1_XL = 0x60  -> 417 Hz, ±2 g
 * 2. TAP_CFG0 = 0x0E  -> enable tap on X,Y,Z
 * 3. TAP_CFG1 = 0x09  -> X threshold + priority
 * 4. TAP_CFG2 = 0x89  -> Y threshold + INTERRUPTS_ENABLE
 * 5. TAP_THS_6D = 0x09 -> Z threshold
 * 6. INT_DUR2 = 0x06  -> Quiet & Shock windows
 * 7. WAKE_UP_THS = 0x00 -> SINGLE_DOUBLE_TAP = 0 => only single-tap
 * 8. MD1_CFG = 0x40   -> single-tap on INT1
 *
 * NOTE: overwrites accel config.
 * ============================================================ */
static inline void imu_preset_single_tap_int1(void) {
    // Accel: 104 Hz, ±4g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // Tap detection on X/Y/Z + HP filter
    imu_write_reg(IMU_REG_TAP_CFG0, 0x0E);

    // Thresholds
    imu_write_reg(IMU_REG_TAP_CFG1, 0x03);   // X threshold
    imu_write_reg(IMU_REG_TAP_CFG2, 0x83);   // INTERRUPTS_ENABLE + Y threshold
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x03); // Z threshold

    // Quiet + Shock → prevents false taps
    imu_write_reg(IMU_REG_INT_DUR2, 0x23);

    // Disable wake-up engine
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x00);
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL,   0x00);

    // Route single tap only
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_SINGLE_TAP);
}

static inline void imu_preset_double_tap_int1(void) {
    // Accel: 104 Hz, ±4g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // Tap detection enabled on X/Y/Z
    imu_write_reg(IMU_REG_TAP_CFG0, 0x0E);

    // Thresholds
    imu_write_reg(IMU_REG_TAP_CFG1, 0x04);   // X
    imu_write_reg(IMU_REG_TAP_CFG2, 0x84);   // INTERRUPTS_ENABLE + Y
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x04); // Z

    // Quiet + Shock + DUR tuned for double tap window
    imu_write_reg(IMU_REG_INT_DUR2, 0x46);   // Quiet=4, Shock=6 → very stable

    // Enable DOUBLE TAP (WU_THS bit = 1)
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x80);

    // Disable wake/freefall
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL,   0x00);

    // Route double tap to INT1
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_DOUBLE_TAP);
}

static inline void imu_preset_shake_to_wake_int1(void) {
    // Accel: 104 Hz, ±4g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // HP filtered slope detection
    imu_write_reg(IMU_REG_TAP_CFG0, 0x40);

    // Enable interrupt engine
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);

    // Threshold: ~500 mg
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x08);

    // Debounce: ~80ms
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x04);

    // Disable tap + freefall
    imu_write_reg(IMU_REG_TAP_CFG1, 0x00);
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x00);
    imu_write_reg(IMU_REG_INT_DUR2, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL, 0x00);

    // Route WU only
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_WU);
}

static inline void imu_preset_pick_up_device_int1(void) {
    // 104 Hz, ±4g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // Enable slope-based wake
    imu_write_reg(IMU_REG_TAP_CFG0, 0x40);

    // Engine on
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);

    // Very low threshold: ~250 mg
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x04);

    // Longer debounce to ignore table vibrations
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x08);  // ~160ms

    // Disable tap/freefall
    imu_write_reg(IMU_REG_TAP_CFG1, 0x00);
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x00);
    imu_write_reg(IMU_REG_INT_DUR2, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL,   0x00);

    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_WU);
}

static inline void imu_preset_pocket_detect_int1(void) {
    // Low-noise mode
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // Enable HP slope detection
    imu_write_reg(IMU_REG_TAP_CFG0, 0x40);

    // Enable interrupt engine
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);

    // Threshold small, but debounce long
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x03);   // ~187 mg
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x10);   // ~320 ms

    // Disable tap/freefall
    imu_write_reg(IMU_REG_TAP_CFG1, 0x00);
    imu_write_reg(IMU_REG_TAP_THS_6D, 0x00);
    imu_write_reg(IMU_REG_INT_DUR2, 0x00);
    imu_write_reg(IMU_REG_FREE_FALL, 0x00);

    // Send to INT1
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_WU);
}

static inline void imu_preset_device_dropped_int1(void) {
    // 104 Hz ±4g
    imu_write_reg(IMU_REG_CTRL1_XL, 0x44);

    // HP slope + latched
    imu_write_reg(IMU_REG_TAP_CFG0, 0x41);

    // Engine enable
    imu_write_reg(IMU_REG_TAP_CFG2, 0x80);

    // FREE-FALL settings:
    // DUR=3 (≈ 60 ms), THS=3 → stable, low false-positives
    imu_write_reg(IMU_REG_FREE_FALL, 0x33);

    // Disable wake/tap
    imu_write_reg(IMU_REG_WAKE_UP_THS, 0x00);
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x00);
    imu_write_reg(IMU_REG_TAP_CFG1,    0x00);
    imu_write_reg(IMU_REG_TAP_THS_6D,  0x00);
    imu_write_reg(IMU_REG_INT_DUR2,    0x00);

    // Route FF to INT1
    imu_write_reg(IMU_REG_MD1_CFG, IMU_MD_INT_FF);
}

/* ============================================================
 * Small helpers for app-level use
 * ============================================================ */

/* Poll if any motion event happened (tap / wake / ff).
 * This ALSO clears latched interrupt flags in the IMU. */
static inline bool imu_poll_motion(imu_motion_event_t *ev) {
    imu_get_motion_events(ev);
    return ev->wake_event || ev->free_fall || ev->single_tap || ev->double_tap;
}

/* ============================================================
 * Pocket detection (6D orientation), POLLED (no INT pin).
 *
 * Uses the IMU's embedded 6D orientation engine: D6D_SRC reports which face
 * is pointing down. "In pocket" == the device is pointing down (a specific
 * face) per the tuned IMU_POCKET_FACE_MASK. All debounce (the 6D angle) is
 * done in hardware, so callers just poll imu_in_pocket() on their own cadence.
 *
 * NOTE: orientation-only by design — a phone in a pocket while walking is
 * MOVING, so we must NOT require "stationary" (SLEEP_STATE) to call it pocket.
 * REQUIRE_STATIONARY is left as an opt-in for a face-down-on-table use case.
 * ============================================================ */

/* Which face == "in pocket / pointing down". VERIFY ON HARDWARE (empirical,
 * like the MBC7_TILT_* signs): the device points down in a pocket, so gravity
 * lands on the in-screen vertical axis (IMU X). Tune by logging imu_read_d6d_src(). */
#ifndef IMU_POCKET_FACE_MASK
#define IMU_POCKET_FACE_MASK  IMU_D6D_XH
#endif
/* SIXD_THS (TAP_THS_6D bits [6:5]): 00=80°, 01=70°, 10=60°, 11=50° */
#ifndef IMU_SIXD_THS
#define IMU_SIXD_THS          0b10
#endif
/* Opt-in: also require the accel's inactivity flag (SLEEP_STATE). Off by
 * default so pocket detection still works while the user is walking. */
#ifndef IMU_POCKET_REQUIRE_STATIONARY
#define IMU_POCKET_REQUIRE_STATIONARY 0
#endif

static bool s_imu_pocket_ready = false;

/* Lazy one-time config for pocket detection. Safe to call every loop; it only
 * touches the IMU on the first successful call. Keeps accel at 104 Hz / ±4g so
 * it coexists with MBC7 raw reads (which may have already run imu_init()). */
static inline bool imu_pocket_ensure_ready(void) {
    if (s_imu_pocket_ready) return true;
    if (!imu_check_whoami()) return false;

    // BDU + auto-increment; accel 104 Hz, ±4g (matches imu_basic_config / MBC7).
    // Only power the accel up if it's off — never DOWNGRADE a higher ODR another
    // feature may have chosen. 6D orientation is happy to run at any ODR.
    imu_write_reg(IMU_REG_CTRL3_C, 0b01000100);
    { uint8_t xl = 0; imu_read_reg(IMU_REG_CTRL1_XL, &xl);
      if ((xl >> 4) == 0)
          imu_write_reg(IMU_REG_CTRL1_XL, (IMU_ODR_104_HZ << 4) | (imu_accel_fs_bits(IMU_ACCEL_SCALE_4G) << 2)); }

    // 6D orientation angle threshold; D4D_EN=0 -> full 6D (all six faces).
    // TAP_THS_6D bits[6:5] are the 6D angle; bits[4:0] are the Z-axis hardware
    // tap threshold (unused here) — read-modify-write only our [7:5] bits so we
    // don't disturb the low bits.
    { uint8_t v6 = 0; imu_read_reg(IMU_REG_TAP_THS_6D, &v6);
      v6 = (uint8_t)((v6 & 0x1F) | (IMU_SIXD_THS << 5));
      imu_write_reg(IMU_REG_TAP_THS_6D, v6); }

#if IMU_POCKET_REQUIRE_STATIONARY
    // Enable the inactivity engine so WAKE_UP_SRC.SLEEP_STATE is meaningful.
    // TAP_CFG2: bit7 INTERRUPTS_ENABLE, bits[6:5] INACT_EN=01 (accel->12.5Hz LP).
    // Read-modify-write WAKE_UP_THS so we only set our wake bits and leave the
    // upper bit (SINGLE_DOUBLE_TAP) untouched.
    { uint8_t vw = 0; imu_read_reg(IMU_REG_WAKE_UP_THS, &vw);
      imu_write_reg(IMU_REG_WAKE_UP_THS, (uint8_t)((vw & 0x80) | 0x02)); } // ~125 mg wake threshold
    imu_write_reg(IMU_REG_WAKE_UP_DUR, 0x00);   // shortest sleep-detect duration
    { uint8_t v2 = 0; imu_read_reg(IMU_REG_TAP_CFG2, &v2);
      imu_write_reg(IMU_REG_TAP_CFG2, (uint8_t)((v2 & 0x1F) | 0xA0)); }
#else
    // Enable the interrupt/embedded engine (needed for the 6D block to run),
    // but do NOT change ODR on inactivity (keeps MBC7 tilt behavior intact).
    // Preserve TAP_CFG2 low bits (Y tap threshold, owned by the tap gesture).
    { uint8_t v2 = 0; imu_read_reg(IMU_REG_TAP_CFG2, &v2);
      imu_write_reg(IMU_REG_TAP_CFG2, (uint8_t)((v2 & 0x1F) | 0x80)); }
#endif

    s_imu_pocket_ready = true;
    return true;
}

/* Read D6D_SRC (0x1D): current 6D orientation face flags. */
static inline uint8_t imu_read_d6d_src(void) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_D6D_SRC, &v);
    return v;
}

/* True when the device is in the tuned pocket orientation (pointing down). */
static inline bool imu_in_pocket(void) {
    bool down = (imu_read_d6d_src() & IMU_POCKET_FACE_MASK) != 0;
#if IMU_POCKET_REQUIRE_STATIONARY
    if (down) down = (imu_read_wake_src() & IMU_WAKE_SLEEP_STATE) != 0;
#endif
    return down;
}

/* ============================================================
 * Face-down-on-table detection, POLLED (raw accel only).
 *
 * The other half of "Pocket Detect": the device turned over onto its screen on
 * a table. Two things together, and neither is enough alone:
 *   1. FACE DOWN: gravity almost entirely on the screen normal (IMU Z), with the
 *      face-down sign (IMU_FACEDOWN_Z_SIGN).
 *   2. STILL: every axis stays within ~2% of g of a reference sample for
 *      IMU_FACEDOWN_STILL_US. A table is dead still; a hand never is. That is
 *      what keeps someone lying on their back, holding the device above their
 *      face (also screen-down), from being put to sleep.
 * The threshold is relative to the measured gravity, so the accel range (4g vs
 * 16g part) doesn't matter.
 * ============================================================ */

#ifndef IMU_FACEDOWN_ENABLE
#define IMU_FACEDOWN_ENABLE       1
#endif
/* Sign of IMU Z when the screen faces the table. (+1) was a guess and the
 * user's HW test (2026-11-30) said it was backwards, so face down = z < 0.
 * IMU_FACEDOWN_DEBUG prints the raw z to check against. */
#ifndef IMU_FACEDOWN_Z_SIGN
#define IMU_FACEDOWN_Z_SIGN       (-1)
#endif
/* tan^2 of the flat cone: 0.18 = within ~23° of flat. */
#ifndef IMU_FACEDOWN_TAN2
#define IMU_FACEDOWN_TAN2         0.18f
#endif
/* Allowed wander per axis, as a fraction of g: 1/50 = ~20 mg (~1.1° of tilt). */
#ifndef IMU_FACEDOWN_STILL_DIV
#define IMU_FACEDOWN_STILL_DIV    50
#endif
/* How long it must sit still (face down) before it counts. */
#ifndef IMU_FACEDOWN_STILL_US
#define IMU_FACEDOWN_STILL_US     1000000ULL
#endif
/* Sample cadence while face down (callers poll slowly otherwise). */
#ifndef IMU_FACEDOWN_POLL_US
#define IMU_FACEDOWN_POLL_US      100000ULL
#endif
#ifndef IMU_FACEDOWN_DEBUG
#define IMU_FACEDOWN_DEBUG        0
#endif

typedef enum { IMU_FACEDOWN_NO = 0, IMU_FACEDOWN_SETTLING, IMU_FACEDOWN_STILL } imu_facedown_t;

static inline bool imu_facedown_classify(int16_t ax, int16_t ay, int16_t az) {
    if ((IMU_FACEDOWN_Z_SIGN > 0) != (az > 0)) return false;
    float x2 = (float)ax * ax, y2 = (float)ay * ay, z2 = (float)az * az;
    return (x2 + y2) <= IMU_FACEDOWN_TAN2 * z2;
}

/* Orientation only (no stillness): for the sleep loop's wake check, where
 * turning it back over is the wake. Needs the accel running
 * (imu_pocket_ensure_ready() does that). */
static inline bool imu_is_face_down(void) {
#if IMU_FACEDOWN_ENABLE
    int16_t ax, ay, az;
    imu_read_accel_raw(&ax, &ay, &az);
    return imu_facedown_classify(ax, ay, az);
#else
    return false;
#endif
}

static int16_t  s_imu_fd_ref[3];
static uint64_t s_imu_fd_still_since = 0;   // 0 = not face down

/* One sample: face down + how long it has been still. Poll every
 * IMU_FACEDOWN_POLL_US while it returns SETTLING; slower is fine otherwise. */
static inline imu_facedown_t imu_facedown_poll(void) {
#if IMU_FACEDOWN_ENABLE
    int16_t a[3];
    imu_read_accel_raw(&a[0], &a[1], &a[2]);
    uint64_t now = time_us_64();
#if IMU_FACEDOWN_DEBUG
    printf("[FD] x=%d y=%d z=%d\n", a[0], a[1], a[2]);
#endif
    if (!imu_facedown_classify(a[0], a[1], a[2])) {
        s_imu_fd_still_since = 0;
        return IMU_FACEDOWN_NO;
    }
    int thr = (a[2] < 0 ? -a[2] : a[2]) / IMU_FACEDOWN_STILL_DIV;
    bool moved = !s_imu_fd_still_since;
    for (int i = 0; i < 3 && !moved; i++) {
        int d = a[i] - s_imu_fd_ref[i];
        if (d > thr || d < -thr) moved = true;
    }
    if (moved) {                                     // (re)start the still clock here
        s_imu_fd_ref[0] = a[0]; s_imu_fd_ref[1] = a[1]; s_imu_fd_ref[2] = a[2];
        s_imu_fd_still_since = now;
    }
    return (now - s_imu_fd_still_since >= IMU_FACEDOWN_STILL_US) ? IMU_FACEDOWN_STILL
                                                                 : IMU_FACEDOWN_SETTLING;
#else
    return IMU_FACEDOWN_NO;
#endif
}

/* ============================================================
 * Gyro "twist-flick" menu gesture, POLLED.
 *
 * A deliberate wrist twist spins the device fast (hundreds of deg/s) about one
 * axis — the gyro reads that angular velocity directly. Unlike a tap (a damped,
 * ambiguous impulse when the device is hand-held), a twist is a huge, clean
 * signal that normal gameplay handling never produces. We watch the |angular
 * rate| about one axis (IMU_TWIST_AXIS — a sideways roll) and fire once it
 * crosses a threshold, with a refractory lockout so the flick out AND its return
 * swing open the menu exactly once.
 *
 * Needs the GYRO powered (accel-only features like pocket/MBC7 don't enable it),
 * so ensure() turns on CTRL2_G. Accel is left untouched, so pocket 6D + MBC7
 * tilt are unaffected. Cost: the gyro draws ~0.6 mA while this is enabled.
 * ============================================================ */

/* Peak angular rate (deg/s) that counts as a twist. Normal handling stays well
 * under ~150 dps; a deliberate flick is 300-800+. Raise to demand a sharper
 * twist (fewer false opens); lower if it's hard to trigger. */
#ifndef IMU_TWIST_THS_DPS
#define IMU_TWIST_THS_DPS        500.0f
#endif
/* Which gyro axis the trigger twist drives. The wanted gesture — tilt the left/
 * right side down and back while the screen keeps facing you — is a ROLL about
 * the screen-normal axis = gyro Z. Front/back pitch is a different axis (Y), so
 * Z-only rejects it. If the debug X=/Y=/Z= values show your twist on another
 * axis, change this: 0=X, 1=Y, 2=Z. */
#ifndef IMU_TWIST_AXIS
#define IMU_TWIST_AXIS           2
#endif
/* After a twist fires, ignore further twists this long so the return half of the
 * flick (and any wobble) doesn't re-open the menu. */
#ifndef IMU_TWIST_REFRACTORY_US
#define IMU_TWIST_REFRACTORY_US  600000ULL
#endif
/* Serial debug: prints fires + near-misses (to help set the threshold) + a
 * heartbeat. Set 0 once it's dialed in. */
#ifndef IMU_TWIST_DEBUG
#define IMU_TWIST_DEBUG          0
#endif

static bool s_imu_twist_ready = false;

/* Lazy one-time config. Safe to call every poll; touches the IMU only the first
 * successful time. Independent of pocket/MBC7 (accel untouched). */
static inline bool imu_twist_ensure_ready(void) {
    if (s_imu_twist_ready) return true;
    if (!imu_check_whoami()) {
#if IMU_TWIST_DEBUG
        printf("[TWIST] ensure: WHOAMI FAIL (IMU not on I2C)\n");
#endif
        return false;
    }

    uint8_t v = 0;
    // BDU + auto-increment (idempotent with pocket / MBC7 setup).
    imu_read_reg(IMU_REG_CTRL3_C, &v);
    imu_write_reg(IMU_REG_CTRL3_C, (uint8_t)(v | 0b01000100));

    // Gyro ON: 208 Hz (snappy enough for a fast twist), ±2000 dps (huge headroom
    // so even a violent flick never clips).
    imu_write_reg(IMU_REG_CTRL2_G, (IMU_ODR_208_HZ << 4) | (IMU_GYRO_SCALE_2000DPS << 2));

    s_imu_twist_ready = true;
#if IMU_TWIST_DEBUG
    uint8_t c2=0, c3=0, who=0;
    imu_read_reg(IMU_REG_WHO_AM_I, &who);
    imu_read_reg(IMU_REG_CTRL2_G, &c2);
    imu_read_reg(IMU_REG_CTRL3_C, &c3);
    printf("[TWIST] cfg applied whoami=0x%02X CTRL2_G=0x%02X CTRL3_C=0x%02X ths=%.0f dps\n",
           who, c2, c3, (double)IMU_TWIST_THS_DPS);
#endif
    return true;
}

/* Poll the gyro; returns true on a deliberate twist-flick. Poll often (~40 ms)
 * so the short twist peak isn't sampled between reads. */
static inline bool imu_poll_menu_gesture(void) {
    float gx, gy, gz;
    imu_read_gyro_dps(&gx, &gy, &gz, IMU_GYRO_SCALE_2000DPS);
    // Rate about the selected axis only (IMU_TWIST_AXIS) — a sideways roll is one
    // axis; watching only it rejects front/back pitch on the others.
    float g3[3] = { gx, gy, gz };
    float sel = g3[IMU_TWIST_AXIS];
    float peak = sel < 0 ? -sel : sel;

    static uint64_t refractory_until = 0;
    uint64_t now = time_us_64();
    bool fire = false;
    if (peak >= IMU_TWIST_THS_DPS && now >= refractory_until) {
        fire = true;
        refractory_until = now + IMU_TWIST_REFRACTORY_US;
    }

#if IMU_TWIST_DEBUG
    // For visibility, gate near-miss logging on ANY axis moving (not just the
    // selected one) so you can see which axis your gesture actually drives.
    float amax = g3[0] < 0 ? -g3[0] : g3[0];
    for (int k = 1; k < 3; k++) { float a = g3[k] < 0 ? -g3[k] : g3[k]; if (a > amax) amax = a; }
    static unsigned beat = 0;
    if (fire) {
        printf("[TWIST] FIRE axis%d=%.0f dps (X=%.0f Y=%.0f Z=%.0f) -> OPEN\n",
               IMU_TWIST_AXIS, (double)peak, (double)gx, (double)gy, (double)gz);
    } else if (amax >= (IMU_TWIST_THS_DPS * 0.5f)) {
        printf("[TWIST] near: sel(axis%d)=%.0f  X=%.0f Y=%.0f Z=%.0f\n",
               IMU_TWIST_AXIS, (double)peak, (double)gx, (double)gy, (double)gz);
    } else if (++beat >= 25) {   // ~1s at 40 ms poll
        beat = 0;
        printf("[TWIST] poll alive  X=%.0f Y=%.0f Z=%.0f\n",
               (double)gx, (double)gy, (double)gz);
    }
#endif
    return fire;
}

/* ============================================================
 * "Camera" screenshot gesture, POLLED (accel only).
 *
 * Like raising a phone for a photo: hold the device portrait as you play, turn
 * it sideways to landscape, press A = shutter. Orientation comes from which way
 * gravity lies in the SCREEN PLANE (IMU X = in-screen vertical, IMU Y = in-screen
 * horizontal, Z = screen normal — same axes the twist/pocket code uses).
 *
 * What counts is the TRANSITION, never the pose:
 *   1. ARM:   portrait held steady for IMU_CAM_ARM_US.
 *   2. TURN:  reach landscape within IMU_CAM_TURN_MAX_US of the last portrait
 *             sample. Arming is spent here, hit or miss.
 *   3. SHOOT: the shutter is open for IMU_CAM_WINDOW_US; one bare A press takes
 *             ONE screenshot and closes it. Turning back to portrait also
 *             closes it.
 * So someone playing on their side in bed (landscape the whole time) never
 * arms, and a shot needs a fresh portrait -> landscape turn every time. A device
 * held flat has no in-plane gravity and is neither pose, so it never arms either.
 *
 * Signs are never needed: portrait/landscape are compared by squared magnitude,
 * so upside-down portrait also arms and the turn works to either side unless
 * IMU_CAM_SIDE picks one. Accel range doesn't matter either (ratios only).
 * ============================================================ */

/* Portrait must be held this long before a turn counts — a settled play grip,
 * not a pass through portrait while fidgeting. */
#ifndef IMU_CAM_ARM_US
#define IMU_CAM_ARM_US            300000ULL
#endif
/* Max time from the last portrait sample to the first landscape one. A deliberate
 * turn crosses the dead band in ~100-300ms; a slow slump onto your side doesn't. */
#ifndef IMU_CAM_TURN_MAX_US
#define IMU_CAM_TURN_MAX_US       700000ULL
#endif
/* How long after reaching landscape the A "shutter" stays live. */
#ifndef IMU_CAM_WINDOW_US
#define IMU_CAM_WINDOW_US         1000000ULL
#endif
/* tan^2 of the pose cone: 0.49 = 35°. Portrait = within 35° of upright, landscape =
 * within 35° of sideways; the 35-55° band between them is the dead band. */
#ifndef IMU_CAM_TAN2
#define IMU_CAM_TAN2              0.49f
#endif
/* Minimum in-plane share of gravity (squared): 0.16 = 0.4 g, i.e. the screen is
 * at most ~66° from vertical. Flatter than that, roll is meaningless. */
#ifndef IMU_CAM_INPLANE2
#define IMU_CAM_INPLANE2          0.16f
#endif
/* Which way to turn: 0 = either side; +1 / -1 = only when landscape has IMU Y
 * positive / negative. Set from the IMU_CAM_DEBUG "LANDSCAPE y=" sign if only the
 * left-hand turn should count. */
#ifndef IMU_CAM_SIDE
#define IMU_CAM_SIDE              (+1)   /* tilt LEFT: HW-verified, landscape y>0 */
#endif
/* A-mash guard: the shutter only counts if A was untouched (no press, not held)
 * for this long before it opened. Mashing A through text while shifting on the
 * couch keeps A busy across the turn, so the shutter is spoiled and that A goes
 * to the game. A deliberate shot only needs a ~1s pause on A before turning. */
#ifndef IMU_CAM_A_QUIET_US
#define IMU_CAM_A_QUIET_US        1000000ULL
#endif
/* Serial debug: prints pose changes, arm, shutter open/expire with raw accel. */
#ifndef IMU_CAM_DEBUG
#define IMU_CAM_DEBUG             0
#endif

typedef enum { IMU_CAM_POSE_OTHER = 0, IMU_CAM_POSE_PORTRAIT, IMU_CAM_POSE_LANDSCAPE } imu_cam_pose_t;

static bool     s_imu_cam_ready          = false;
static bool     s_imu_cam_armed          = false;
static uint64_t s_imu_cam_portrait_since = 0;   // 0 = not currently portrait
static uint64_t s_imu_cam_last_portrait  = 0;   // last portrait sample while armed
static uint64_t s_imu_cam_open_until     = 0;   // 0 = shutter closed

/* Lazy one-time config: just needs the accel running. Like pocket, only power it
 * up if it's off — never change an ODR/range another feature chose. */
static inline bool imu_cam_ensure_ready(void) {
    if (s_imu_cam_ready) return true;
    if (!imu_check_whoami()) return false;
    uint8_t v = 0;
    imu_read_reg(IMU_REG_CTRL3_C, &v);
    imu_write_reg(IMU_REG_CTRL3_C, (uint8_t)(v | 0b01000100));   // BDU + auto-inc
    { uint8_t xl = 0; imu_read_reg(IMU_REG_CTRL1_XL, &xl);
      if ((xl >> 4) == 0)
          imu_write_reg(IMU_REG_CTRL1_XL, (IMU_ODR_104_HZ << 4) | (imu_accel_fs_bits(IMU_ACCEL_SCALE_4G) << 2)); }
    s_imu_cam_ready = true;
    return true;
}

static inline imu_cam_pose_t imu_cam_classify(int16_t ax, int16_t ay, int16_t az) {
    float x2 = (float)ax * ax, y2 = (float)ay * ay, z2 = (float)az * az;
    float inplane2 = x2 + y2;
    if (inplane2 < IMU_CAM_INPLANE2 * (inplane2 + z2)) return IMU_CAM_POSE_OTHER;
    if (y2 <= IMU_CAM_TAN2 * x2) return IMU_CAM_POSE_PORTRAIT;
    if (x2 <= IMU_CAM_TAN2 * y2) {
#if IMU_CAM_SIDE
        if ((IMU_CAM_SIDE > 0) != (ay > 0)) return IMU_CAM_POSE_OTHER;
#endif
        return IMU_CAM_POSE_LANDSCAPE;
    }
    return IMU_CAM_POSE_OTHER;
}

/* Sample the accel and advance the arm/turn state. Poll ~40ms. */
static inline void imu_cam_poll(void) {
    int16_t ax, ay, az;
    imu_read_accel_raw(&ax, &ay, &az);
    imu_cam_pose_t pose = imu_cam_classify(ax, ay, az);
    uint64_t now = time_us_64();

#if IMU_CAM_DEBUG
    static imu_cam_pose_t last_pose = IMU_CAM_POSE_OTHER;
    if (pose != last_pose) {
        static const char *names[] = { "OTHER", "PORTRAIT", "LANDSCAPE" };
        printf("[CAM] %s x=%d y=%d z=%d armed=%d\n", names[pose], ax, ay, az, s_imu_cam_armed);
        last_pose = pose;
    }
    if (s_imu_cam_open_until && now >= s_imu_cam_open_until)
        printf("[CAM] shutter expired\n");
#endif
    if (s_imu_cam_open_until && now >= s_imu_cam_open_until) s_imu_cam_open_until = 0;

    if (pose == IMU_CAM_POSE_PORTRAIT) {
        s_imu_cam_open_until = 0;                       // back to portrait = put the camera away
        if (!s_imu_cam_portrait_since) s_imu_cam_portrait_since = now;
        if (now - s_imu_cam_portrait_since >= IMU_CAM_ARM_US) {
#if IMU_CAM_DEBUG
            if (!s_imu_cam_armed) printf("[CAM] armed\n");
#endif
            s_imu_cam_armed = true;
            s_imu_cam_last_portrait = now;
        }
        return;
    }
    s_imu_cam_portrait_since = 0;
    if (!s_imu_cam_armed) return;

    uint64_t turn_us = now - s_imu_cam_last_portrait;
    if (pose == IMU_CAM_POSE_LANDSCAPE) {
        s_imu_cam_armed = false;                        // one turn per arm, hit or miss
        if (turn_us <= IMU_CAM_TURN_MAX_US) s_imu_cam_open_until = now + IMU_CAM_WINDOW_US;
#if IMU_CAM_DEBUG
        printf("[CAM] turn %llums -> %s\n", (unsigned long long)(turn_us / 1000),
               s_imu_cam_open_until ? "SHUTTER OPEN" : "too slow");
#endif
    } else if (turn_us > IMU_CAM_TURN_MAX_US) {
        s_imu_cam_armed = false;                        // lingered in the dead band / flat
    }
}

/* True while a bare A press should take the screenshot. */
static inline bool imu_cam_shutter_open(void) {
    return s_imu_cam_open_until && time_us_64() < s_imu_cam_open_until;
}

/* Shutter fired: close it. Arming was already spent on the turn, so the next
 * shot needs portrait again. */
static inline void imu_cam_shutter_used(void) {
    s_imu_cam_open_until = 0;
}

/* When the current shutter opened (only meaningful while it's open). */
static inline uint64_t imu_cam_shutter_opened_at(void) {
    return s_imu_cam_open_until - IMU_CAM_WINDOW_US;
}

/* ============================================================
 * Tilt D-pad, POLLED (accel only).
 *
 * Steering by rolling the device left/right, for games that never had a tilt
 * sensor (F1 Race, ...). The roll is read from the in-screen horizontal axis
 * (IMU Y), as a share of gravity:
 *   - held up (screen tilted toward you): share of the IN-PLANE gravity, so
 *     it is the steering-wheel angle no matter how far back the screen leans;
 *   - held flat (no usable in-plane gravity): share of TOTAL gravity, i.e. a
 *     bank about the device's long axis.
 * Hysteresis between the ON and OFF angles keeps the edge from chattering in a
 * steady curve. Steering is PROPORTIONAL: past ON the direction is pressed for
 * a share of frames (duty) that grows to a full hold at IMU_TILT_FULL_DEG, so a
 * light tilt is a gentle curve. The caller turns duty into frame presses.
 *
 * Optional UP/DOWN: tipping the top edge back away from you (the screen faces
 * up more) presses UP, tipping it toward you (more upright) presses DOWN.
 * There is no fixed "neutral" for that — everyone holds it at their own lean —
 * so it is measured against a BASELINE that slowly follows the grip and
 * freezes while either is pressed. If the grip drifts mid-hold and UP/DOWN
 * sticks, a real UP/DOWN button press re-centres it on the current grip.
 * (Re-centring by itself on every release was tried and felt wrong: the next
 * tip started from wherever the last swing back happened to stop.)
 * The lean is the screen's angle to the
 * horizontal, |Z| against the in-plane gravity, which a steering roll about Z
 * doesn't change, so steering never presses UP or DOWN.
 *
 * Power-up is imu_cam_ensure_ready() (it only makes sure the accel runs).
 * ============================================================ */

/* Roll that starts steering. (15° was too far: reaching it pulled the screen
 * out of view; 7° was stepped back up to this.) */
#ifndef IMU_TILT_ON_DEG
#define IMU_TILT_ON_DEG           10.0f
#endif
/* Roll that stops steering again. */
#ifndef IMU_TILT_OFF_DEG
#define IMU_TILT_OFF_DEG          6.0f
#endif
/* Roll that holds the direction every frame. Duty ramps from OFF up to here. */
#ifndef IMU_TILT_FULL_DEG
#define IMU_TILT_FULL_DEG         18.0f
#endif
/* Lowest duty while steering at all, so a light tilt still turns. */
#ifndef IMU_TILT_MIN_DUTY
#define IMU_TILT_MIN_DUTY         0.25f
#endif
/* Which IMU Y sign means LEFT. +1 matches the camera gesture's HW-verified
 * "landscape-left is y>0"; flip to -1 if steering comes out mirrored. */
#ifndef IMU_TILT_LEFT_SIGN
#define IMU_TILT_LEFT_SIGN        (+1)
#endif
/* Tip past the baseline that presses UP/DOWN / that releases it. */
#ifndef IMU_PITCH_ON_DEG
#define IMU_PITCH_ON_DEG          12.0f
#endif
#ifndef IMU_PITCH_OFF_DEG
#define IMU_PITCH_OFF_DEG         6.0f
#endif
/* -1: top edge tipped back AWAY from you presses UP (toward you = DOWN).
 * +1 swaps them. (+1 was tried first; UP felt backwards.) */
#ifndef IMU_PITCH_UP_SIGN
#define IMU_PITCH_UP_SIGN         (-1)
#endif
/* How fast the baseline follows a change of grip (time constant). */
#ifndef IMU_PITCH_BASE_TAU_US
#define IMU_PITCH_BASE_TAU_US     1500000ULL
#endif
/* UP/DOWN held longer than this is taken as a new grip: release it and use
 * this lean as the new baseline. 0 = never: a held tip is held for as long as
 * you keep it (boost down a whole straight). Was 1.5s, which cut boost off. */
#ifndef IMU_PITCH_MAX_HOLD_US
#define IMU_PITCH_MAX_HOLD_US     0ULL
#endif
/* Accel runs at 104Hz; sampling every 20ms is a frame or so of steering lag. */
#ifndef IMU_TILT_POLL_US
#define IMU_TILT_POLL_US          (20ULL * 1000ULL)
#endif
/* Serial debug: prints steering/UP changes with the angles and raw accel. */
#ifndef IMU_TILT_DEBUG
#define IMU_TILT_DEBUG            0
#endif

#define IMU_RAD_TO_DEG            57.29578f

typedef struct {
    int8_t steer;   // -1 = LEFT, +1 = RIGHT, 0 = centred
    float  duty;    // 0..1 share of frames to press `steer` for
    int8_t pitch;   // +1 = UP, -1 = DOWN, 0 = neither (only when asked for)
} imu_tilt_t;

/* Sample the accel and update *t. want_pitch = false keeps UP/DOWN off and lets
 * the baseline re-seed the next time it is wanted; recenter = take the current
 * lean as neutral now (and drop any UP/DOWN). */
static inline void imu_tilt_poll(imu_tilt_t *t, bool want_pitch, bool recenter) {
    static int      s_dir     = 0;
    static float    s_base    = -1.0f;   // < 0 = re-seed from the next sample
    static int      s_pitch   = 0;
    static uint64_t s_pitch_since = 0;
    static uint64_t s_last_us = 0;

    int16_t ax, ay, az;
    imu_read_accel_raw(&ax, &ay, &az);
    uint64_t now = time_us_64();
    uint64_t dt  = now - s_last_us;
    s_last_us = now;

    float x2 = (float)ax * ax, y2 = (float)ay * ay, z2 = (float)az * az;
    float inplane2 = x2 + y2, total2 = inplane2 + z2;
    float ref2 = (inplane2 >= IMU_CAM_INPLANE2 * total2) ? inplane2 : total2;

    // --- Steering ---
    float roll = (ref2 > 0.0f) ? asinf(sqrtf(y2 / ref2)) * IMU_RAD_TO_DEG : 0.0f;
    int side = ((ay > 0) == (IMU_TILT_LEFT_SIGN > 0)) ? -1 : +1;
    int dir;
    if (roll >= IMU_TILT_ON_DEG)
        dir = side;
    else if (s_dir == side && roll >= IMU_TILT_OFF_DEG)
        dir = s_dir;                        // still inside the hysteresis band
    else
        dir = 0;
    float duty = 0.0f;
    if (dir) {
        duty = (roll - IMU_TILT_OFF_DEG) / (IMU_TILT_FULL_DEG - IMU_TILT_OFF_DEG);
        if (duty < IMU_TILT_MIN_DUTY) duty = IMU_TILT_MIN_DUTY;
        if (duty > 1.0f) duty = 1.0f;
    }

    // --- UP / DOWN ---
    float lean = atan2f(sqrtf(z2), sqrtf(inplane2)) * IMU_RAD_TO_DEG;   // 0 = upright, 90 = flat
    int was_pitch = s_pitch;
    if (!want_pitch) {
        s_base  = -1.0f;
        s_pitch = 0;
    } else if (recenter || s_base < 0.0f || dt > 500000ULL) {
        s_base  = lean;                     // asked to, first sample, or polling was paused
        s_pitch = 0;
    } else {
        float tip = IMU_PITCH_UP_SIGN * (s_base - lean);   // + toward UP, - toward DOWN
        if (s_pitch) {
            if (IMU_PITCH_MAX_HOLD_US && now - s_pitch_since >= IMU_PITCH_MAX_HOLD_US) {
                s_pitch = 0;
                s_base  = lean;
            } else if (s_pitch * tip < IMU_PITCH_OFF_DEG) {
                s_pitch = 0;
            }
        } else if (tip >= IMU_PITCH_ON_DEG || -tip >= IMU_PITCH_ON_DEG) {
            s_pitch       = tip > 0 ? +1 : -1;
            s_pitch_since = now;
        } else {
            float k = (float)dt / (float)IMU_PITCH_BASE_TAU_US;
            if (k > 1.0f) k = 1.0f;
            s_base += (lean - s_base) * k;
        }
    }

#if IMU_TILT_DEBUG
    if (dir != s_dir || s_pitch != was_pitch)
        printf("[TILT] %s %s duty=%.2f roll=%.1f lean=%.1f base=%.1f x=%d y=%d z=%d\n",
               dir < 0 ? "LEFT" : dir > 0 ? "RIGHT" : "centre",
               s_pitch > 0 ? "UP" : s_pitch < 0 ? "DOWN" : "level", (double)duty,
               (double)roll, (double)lean, (double)s_base, ax, ay, az);
#else
    (void)was_pitch;
#endif
    s_dir    = dir;
    t->steer = (int8_t)dir;
    t->duty  = duty;
    t->pitch = (int8_t)s_pitch;
}

/* ============================================================
 * Step counter (hardware pedometer), POLLED.
 *
 * The LSM6DSO counts steps itself in its embedded-function block; the MCU just
 * reads the running 16-bit total over I2C on its own cadence (e.g. every few
 * seconds when the top bar flips to "steps"), so we never slam the bus. Enable
 * touches only the embedded bank and leaves accel/gyro config alone, so it
 * coexists with pocket-detect, twist-to-menu and MBC7 tilt (all USER-bank
 * reads). We use the ADVANCED pedometer (PEDO_ADV_EN) for better false-step
 * rejection.
 *
 * The hardware count is VOLATILE: it zeroes on power-off (the IMU loses its 3V3
 * rail) and on this enable. Callers keep the daily total in software, summing
 * uint16 deltas and persisting to SD, so it survives a reboot within the day.
 *
 * Threading: every call bank-switches to embedded and back to user, so a
 * concurrent USER-bank IMU read on the other core could land mid-switch. Poll
 * from the same context as the other IMU polls (main loop), not a second core.
 * ============================================================ */

static bool s_imu_pedo_ready = false;

/* Serial debug: prints the enable readbacks + per-sample raw count. Set to 1 to
 * re-diagnose; off now that pocket-walking counting is confirmed on hardware. */
#ifndef IMU_PEDO_DEBUG
#define IMU_PEDO_DEBUG           0
#endif

/* ---- Pedometer sensitivity knobs (experiment freely) --------------------- *
 * 1) DEBOUNCE — consecutive detected steps before the counter starts moving.
 *    MAIN lever. Reset default (~10) rejects gentle gaits; lower = counts sooner
 *    but more false counts from jolts. Try 2, 1, 0. Range 0..255. */
#ifndef IMU_PEDO_DEBOUNCE
#define IMU_PEDO_DEBOUNCE        2
#endif
/* 2) ACCEL ODR fed to the pedometer when WE power the accel up (must be >=26Hz).
 *    Higher can catch quicker/lighter steps at slightly more power. ST reference
 *    is 26Hz. Options: IMU_ODR_26_HZ / IMU_ODR_52_HZ / IMU_ODR_104_HZ. (Ignored
 *    if another feature already has the accel on — we won't downgrade it.) */
#ifndef IMU_PEDO_ACCEL_ODR
#define IMU_PEDO_ACCEL_ODR       IMU_ODR_26_HZ
#endif
/* 3) PEDO_CMD_REG (advanced-features page 0x183) — the detection-algorithm mode.
 *    Left at hardware default unless IMU_PEDO_WRITE_CMD_REG is 1. Bits of
 *    IMU_PEDO_CMD_REG_VAL:  b0 ad_det_en (advanced detection),
 *    b2 fp_rejection_en (false-positive rejection: 1=stricter/fewer counts,
 *    0=count more liberally),  b3 carry_count_en (also count the debounce steps).
 *    e.g. 0x08 = carry on + no rejection (most permissive); 0x0C adds detection. */
#ifndef IMU_PEDO_WRITE_CMD_REG
#define IMU_PEDO_WRITE_CMD_REG   0
#endif
#ifndef IMU_PEDO_CMD_REG_VAL
#define IMU_PEDO_CMD_REG_VAL     0x08
#endif

/* Enter (true) or leave (false) the embedded-function register bank. RMW so we
 * only touch reg_access (top 2 bits) and leave the reserved low bits intact. */
static inline void imu_emb_bank(bool enter) {
    uint8_t v = 0;
    imu_read_reg(IMU_REG_FUNC_CFG_ACCESS, &v);
    v = (uint8_t)((v & 0x3F) | (enter ? IMU_FUNC_CFG_EMB_BANK : IMU_FUNC_CFG_USER_BANK));
    imu_write_reg(IMU_REG_FUNC_CFG_ACCESS, v);
}

/* Write one byte to an embedded ADVANCED-features page register (e.g. the
 * pedometer tuning regs). Mirrors ST's lsm6dso_ln_pg_write: manages the bank
 * itself (embedded -> paged write -> user). PAGE_RW bit2 = page-write enable. */
static inline void imu_emb_pg_write_byte(uint16_t addr, uint8_t val) {
    uint8_t msb = (uint8_t)((addr >> 8) & 0x0F);
    uint8_t lsb = (uint8_t)(addr & 0xFF);
    imu_emb_bank(true);
    { uint8_t rw = 0; imu_read_reg(IMU_EMB_REG_PAGE_RW, &rw);          // page-write enable
      imu_write_reg(IMU_EMB_REG_PAGE_RW, (uint8_t)((rw & ~0x06) | 0x04)); }
    imu_write_reg(IMU_EMB_REG_PAGE_SEL, (uint8_t)((msb << 4) | 0x01)); // select page (bit0 must be 1)
    imu_write_reg(IMU_EMB_REG_PAGE_ADDRESS, lsb);                      // paged register offset
    imu_write_reg(IMU_EMB_REG_PAGE_VALUE, val);                        // the byte
    imu_write_reg(IMU_EMB_REG_PAGE_SEL, 0x01);                         // page_sel back to 0
    { uint8_t rw = 0; imu_read_reg(IMU_EMB_REG_PAGE_RW, &rw);          // page-write disable
      imu_write_reg(IMU_EMB_REG_PAGE_RW, (uint8_t)(rw & ~0x06)); }
    imu_emb_bank(false);
}

/* Lazy one-time enable of the ADVANCED pedometer. Safe to call every loop; only
 * touches the IMU the first successful time. On LSM6DSO the base pedometer
 * (PEDO_EN alone) does NOT count — the ST reference enables the advanced algo:
 * BOTH pedo_en (EMB_FUNC_EN_A) and pedo_adv_en (EMB_FUNC_EN_B). Both are main
 * embedded-bank bits (no advanced-page write); the advanced-pedometer tuning
 * registers keep their functional reset defaults. Returns true once enabled. */
static inline bool imu_pedo_ensure_ready(void) {
    if (s_imu_pedo_ready) return true;
    if (!imu_check_whoami()) {
#if IMU_PEDO_DEBUG
        printf("[PEDO] ensure: WHOAMI FAIL (IMU not on I2C)\n");
#endif
        return false;
    }

    // BDU + auto-increment so the 2-byte STEP_COUNTER read is coherent
    // (idempotent with imu_basic_config / pocket setup).
    { uint8_t c3 = 0; imu_read_reg(IMU_REG_CTRL3_C, &c3);
      imu_write_reg(IMU_REG_CTRL3_C, (uint8_t)(c3 | 0b01000100)); }

    // Accel: match the ST pedometer reference (26 Hz) if it's currently off.
    // Never DOWNGRADE a running game's accel (MBC7 owns it at 104 Hz). FS is ±4g
    // on either part: the DSO32 minimum (no ±2g there), and kept on a plain DSO
    // too so the debounce tuned on the DSO32 carries over unchanged. At boot the
    // part comes from BOARD_IMU_16G: the gravity probe waits for imu_init().
    { uint8_t xl = 0; imu_read_reg(IMU_REG_CTRL1_XL, &xl);
      if ((xl >> 4) == 0)
          imu_write_reg(IMU_REG_CTRL1_XL, (IMU_PEDO_ACCEL_ODR << 4) | (imu_accel_fs_bits(IMU_ACCEL_SCALE_4G) << 2)); }

    imu_emb_bank(true);
    // Advanced pedometer = pedo_en + pedo_adv_en both set.
    { uint8_t a = 0; imu_read_reg(IMU_EMB_REG_EMB_FUNC_EN_A, &a);
      imu_write_reg(IMU_EMB_REG_EMB_FUNC_EN_A, (uint8_t)(a | IMU_EMB_PEDO_EN)); }
    { uint8_t b = 0; imu_read_reg(IMU_EMB_REG_EMB_FUNC_EN_B, &b);
      imu_write_reg(IMU_EMB_REG_EMB_FUNC_EN_B, (uint8_t)(b | IMU_EMB_PEDO_ADV_EN)); }
#if IMU_PEDO_DEBUG
    uint8_t ra = 0xEE, rb = 0xEE;
    imu_read_reg(IMU_EMB_REG_EMB_FUNC_EN_A, &ra);   // still in embedded bank
    imu_read_reg(IMU_EMB_REG_EMB_FUNC_EN_B, &rb);
#endif
    imu_emb_bank(false);

    // Lower the debounce so a gentle/short walking gait counts (advanced-features
    // page write, self-contained bank management).
    imu_emb_pg_write_byte(IMU_PEDO_DEB_STEPS_CONF, IMU_PEDO_DEBOUNCE);
#if IMU_PEDO_WRITE_CMD_REG
    // Optional: override the detection-algorithm mode (fp-rejection / carry).
    imu_emb_pg_write_byte(IMU_PEDO_CMD_REG, IMU_PEDO_CMD_REG_VAL);
#endif

    // Re-init the step detector so the new debounce takes effect.
    imu_emb_bank(true);
    { uint8_t i = 0; imu_read_reg(IMU_EMB_REG_EMB_FUNC_INIT_A, &i);
      imu_write_reg(IMU_EMB_REG_EMB_FUNC_INIT_A, (uint8_t)(i | IMU_EMB_STEP_DET_INIT)); }
    imu_emb_bank(false);

#if IMU_PEDO_DEBUG
    uint8_t xl = 0, c3 = 0, fca = 0;
    imu_read_reg(IMU_REG_CTRL1_XL, &xl);
    imu_read_reg(IMU_REG_CTRL3_C, &c3);
    imu_read_reg(IMU_REG_FUNC_CFG_ACCESS, &fca);   // should read back 0x00 (user bank)
    // Accel is at ±4g on either part, so held still |a| should be ~8192 (mag2
    // ~6.7e7). ~16384 or ~4096 means the part verdict is wrong.
    int16_t ax = 0, ay = 0, az = 0;
    imu_read_accel_raw(&ax, &ay, &az);
    long mag = (long)(( (long)ax*ax + (long)ay*ay + (long)az*az ));
    printf("[PEDO] enabled: EMB_FUNC_EN_A=0x%02X (want PEDO_EN bit3=0x08) EMB_FUNC_EN_B=0x%02X (want ADV bit4=0x10) "
           "CTRL1_XL=0x%02X CTRL3_C=0x%02X FUNC_CFG=0x%02X debounce=%d | accel raw x=%d y=%d z=%d mag2=%ld | %s (%s)\n",
           ra, rb, xl, c3, fca, (int)IMU_PEDO_DEBOUNCE, ax, ay, az, mag,
           imu_accel_part_name(), imu_accel_part_measured() ? "measured" : "board flag");
#endif

    s_imu_pedo_ready = true;
    return true;
}

/* Read the IMU's running 16-bit hardware step count. Returns false if the
 * pedometer isn't up yet (treat as "no new data"). Value is free-running and
 * wraps at 65535 — callers accumulate with uint16 delta math, so a wrap between
 * two reads still yields the correct positive delta. */
static inline bool imu_pedo_read_raw(uint16_t *steps_out) {
    if (!imu_pedo_ensure_ready()) return false;
    uint8_t buf[2] = { 0, 0 };
    imu_emb_bank(true);
    imu_read_regs(IMU_EMB_REG_STEP_COUNTER_L, buf, 2);
    imu_emb_bank(false);
    if (steps_out) *steps_out = (uint16_t)((buf[1] << 8) | buf[0]);
    return true;
}

/* Zero the IMU's hardware step counter (used only if a caller wants the raw HW
 * count reset; the software daily total handles the midnight rollover itself). */
static inline void imu_pedo_reset_hw(void) {
    if (!imu_pedo_ensure_ready()) return;
    imu_emb_bank(true);
    { uint8_t s = 0; imu_read_reg(IMU_EMB_REG_EMB_FUNC_SRC, &s);
      imu_write_reg(IMU_EMB_REG_EMB_FUNC_SRC, (uint8_t)(s | IMU_EMB_PEDO_RST_STEP)); }
    imu_emb_bank(false);
}

#endif /* IMU_H */


void imu_example(void) {
    imu_init();
    if (!imu_check_whoami()) {
        printf("IMU not found!\n");
        return;
    }

    // ---------------------------------------
    // Choose *ONE* motion preset:
    // ---------------------------------------
    // imu_preset_wake_on_motion_int1();
    // imu_preset_free_fall_int1();
    // imu_preset_single_tap_int1();     // <- example: single tap detection
    // ---------------------------------------

    float ax, ay, az, gx, gy, gz;

    // Current scale settings (from your init)
    imu_accel_scale_t a_scale = IMU_ACCEL_SCALE_4G;
    imu_gyro_scale_t  g_scale = IMU_GYRO_SCALE_2000DPS;

    while (1) {
        watchdog_update();

        // ---------------------------------------
        // 1. Poll IMU motion (tap, wake, free-fall)
        // ---------------------------------------
        imu_motion_event_t ev;
        if (imu_poll_motion(&ev)) {
            if (ev.single_tap) {
                printf("[IMU] Single Tap!\n");
            }
            if (ev.double_tap) {
                printf("[IMU] Double Tap!\n");
            }
            if (ev.wake_event) {
                printf("[IMU] Wake-up motion  X:%d Y:%d Z:%d\n",
                       ev.wake_x, ev.wake_y, ev.wake_z);
            }
            if (ev.free_fall) {
                printf("[IMU] Free-Fall detected!\n");
            }
        }

        // ---------------------------------------
        // 2. Regular accel/gyro readout
        // ---------------------------------------
        imu_read_accel_ms2(&ax, &ay, &az, a_scale);
        imu_read_gyro_dps(&gx, &gy, &gz, g_scale);

        printf("ACCEL: %.2f %.2f %.2f m/s²\n", ax, ay, az);
        // printf("GYRO : %.2f %.2f %.2f dps\n", gx, gy, gz);

        sleep_ms(200);
    }
}

/* ============================================================
 * Sleep / Wake helpers (power down sensors, keep I2C alive)
 * ============================================================ */

typedef struct {
    uint8_t ctrl1_xl;
    uint8_t ctrl2_g;
    uint8_t fifo_ctrl4;   // in your map this is 0x0A (you named FIFO_CTRL4 but it's FIFO_CTRL5 on some docs)
    uint8_t md1_cfg;
    uint8_t md2_cfg;
} imu_saved_state_t;

static imu_saved_state_t g_imu_saved;
static bool g_imu_saved_valid = false;

/* Save current run state (ODR/FS, FIFO ODR, MD routing) */
static inline void imu_save_state(void) {
    imu_read_reg(IMU_REG_CTRL1_XL, &g_imu_saved.ctrl1_xl);
    imu_read_reg(IMU_REG_CTRL2_G,  &g_imu_saved.ctrl2_g);
    imu_read_reg(IMU_REG_FIFO_CTRL4, &g_imu_saved.fifo_ctrl4); // your define = 0x0A
    imu_read_reg(IMU_REG_MD1_CFG,  &g_imu_saved.md1_cfg);
    imu_read_reg(IMU_REG_MD2_CFG,  &g_imu_saved.md2_cfg);
    g_imu_saved_valid = true;
}

/* Power down accel+gyro and stop FIFO clock. Keep I2C enabled. */
static inline void imu_sleep(void) {
    // If we can read the device, capture config so wake restores correctly
    if (imu_check_whoami()) {
        imu_save_state();
    }

    // Optionally stop routing motion interrupts while asleep (prevents noisy INT line)
    imu_write_reg(IMU_REG_MD1_CFG, 0x00);
    imu_write_reg(IMU_REG_MD2_CFG, 0x00);

    // Stop FIFO ODR (ODR_FIFO = 0000). We don't assume other bits, we just write 0.
    // If you rely on FIFO watermark mode etc, save_state() + wake() will restore it.
    imu_write_reg(IMU_REG_FIFO_CTRL4, 0x00);

    // Power-down accel + gyro by setting ODR fields to 0, preserving FS bits.
    uint8_t v;

    // CTRL1_XL: [7:4] ODR_XL, [3:2] FS_XL  -> keep FS, clear ODR
    imu_read_reg(IMU_REG_CTRL1_XL, &v);
    v &= 0x0F;                 // keep low nibble (FS + LPF bits), clear ODR
    imu_write_reg(IMU_REG_CTRL1_XL, v);

    // CTRL2_G: [7:4] ODR_G, [3:2] FS_G -> keep FS, clear ODR
    imu_read_reg(IMU_REG_CTRL2_G, &v);
    v &= 0x0F;
    imu_write_reg(IMU_REG_CTRL2_G, v);

    // NOTE: do NOT set I2C disable bits here (keeps it wakeable over I2C)
}

/* Restore previous configuration (if we saved it), otherwise fall back to your defaults. */
static inline void imu_wake(void) {
    if (g_imu_saved_valid) {
        // Restore FIFO/MD routing first (optional ordering)
        imu_write_reg(IMU_REG_FIFO_CTRL4, g_imu_saved.fifo_ctrl4);
        imu_write_reg(IMU_REG_MD1_CFG,    g_imu_saved.md1_cfg);
        imu_write_reg(IMU_REG_MD2_CFG,    g_imu_saved.md2_cfg);

        // Restore sensors
        imu_write_reg(IMU_REG_CTRL1_XL,   g_imu_saved.ctrl1_xl);
        imu_write_reg(IMU_REG_CTRL2_G,    g_imu_saved.ctrl2_g);
    } else {
        // If we didn't have a saved state, just re-apply your baseline
        imu_basic_config();
    }

    // Optional: clear any latched interrupts after wake
    (void)imu_read_all_int_src();
    (void)imu_read_wake_src();
    (void)imu_read_tap_src();
}