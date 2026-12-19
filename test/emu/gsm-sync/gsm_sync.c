/* SPDX-License-Identifier: MIT */
/*
 * S8.2 GSM sync test (doc/hw/gsm-l1.md, doc/spikes/S8.2-gsm-l1.md). FW89's own layer-1 code
 * written from the facts in doc/hw/gsm-l1*.md, through the HAL drivers hal/tpu, hal/rf and
 * hal/afc: it boots the DSP with the stock stream the image carries (fw89_dsp_stream.h, FW89's
 * D124), programs the TPU and the transceiver (the HD155153NP, or the Bright 6PLA where the
 * phone's calibration says so: platform/gsm/rf_detect.c, D128), scans all four bands with the
 * DSP's power monitor, searches the FCCH on the strongest channel, aligns the TPU frame to it
 * and decodes the SCH. Prints the BSIC and the frame number. Runs on os/bare as a HAL-test
 * suite, on both phones (test/emu/gsm-sync/run.py).
 *
 * The sequence follows the stock EL71v45 trace (doc/hw/gsm-l1.md, "Sequence") and the bsp's
 * unit/dsp/hle/gsm-l1/gsm-l1.c (MIT), which reproduces the same trace. Channel telegrams are
 * computed (doc/hw/gsm-l1-rf.md fact 6); no stock table, calibration or EEPROM value is used:
 * the receiver runs at the stock start-up gain and the AFC at its start-up value.
 */
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <board.h>
#include <fw89_dsp_stream.h>
#include <hal/afc.h>
#include <hal/dsp.h>
#include <hal/os.h>
#include <hal/rf.h>
#include <hal/tpu.h>
#include <hal/wdt.h>

#include "rf_detect.h"
#include "stream.h"
#include "tap.h"

/* ---- TPU windows (doc/hw/gsm-l1.md facts 11-16), through hal/tpu ---- */

#define BITS_PER_FRAME 1250u
#define TICKS_PER_BIT  8u
#define BIT(n)         (1u << (n))

#define REPL HAL_TPU_REPLACE
#define SET  HAL_TPU_SET
#define CLR  HAL_TPU_CLEAR
#define TA   HAL_TPU_ADVANCE

#define DEC(d)  HAL_TPU_DEC(d)
#define D_EQON      HAL_TPU_EQON
#define D_MONON     HAL_TPU_MONON
#define D_SCON      HAL_TPU_SCON
#define D_FCON      HAL_TPU_FCON
#define D_RX_CLEAR  HAL_TPU_RX_CLEAR
#define D_RXON      HAL_TPU_RXON
#define D_RXOFF     HAL_TPU_RXOFF
#define D_GP0       HAL_TPU_GP0
#define D_FRAME     HAL_TPU_FRAME
#define RF(s)   HAL_TPU_RF(s) /* bank 0 slot; hal_tpu_publish moves bank 1's to 28 + slot */
#define ADC     HAL_TPU_ADC
#define TOUT(n) HAL_TPU_TOUT(n)

struct ev {
	uint16_t op;
	uint8_t group;
	uint16_t tick;
	uint32_t trig;
};

_Static_assert(sizeof(struct ev) == sizeof(struct hal_tpu_event), "the test's windows are hal_tpu_events");

/* RF work-table slots (gsm-l1-rf.md fact 9). */
enum hal_rf_slot {
	SLOT_MON_CHANNEL = 0, /* 0-3: the four monitors' R1 */
	SLOT_FC_GAIN = 2,     /* FCCH/SCH R2 */
	SLOT_FC_CHANNEL = 3,  /* FCCH/SCH R1 */
	SLOT_MON_GAIN = 4,    /* 4-7: the four monitors' R2 */
	SLOT_RX_END = 13,     /* R4 = 0 at the end of every receive window (not while 19 init telegrams sit there) */
};

/* Windows from the stock EL71v45 trace (gsm-l1.md facts 11-16), TGER values with them. */
static const struct ev W_POWER_UP[] = {{TA, 31, 0, 0}};

/* The RF init window: one strobe per init telegram from 0x07D0, 0x64 ticks apart, the Bright's
 * pause included (gsm-l1-rf-bright6pla.md fact 8); filled by rf_init_window(). */
static struct ev W_RF_INIT[4 + HAL_RF_INIT_TELEGRAMS];
static unsigned int w_rf_init_n;

#define MONITOR(n, base)                                                                   \
	{SET, 1, (base), RF(SLOT_MON_CHANNEL + (n))},                                          \
	        {SET, 1, (base) + 0xAE, RF(SLOT_MON_GAIN + (n))},                              \
	        {SET, 1, (base) + 0x182, DEC(D_RXON)}, {SET, 1, (base) + 0x21A, DEC(D_MONON)}, \
	        {CLR, 1, (base) + 0x42A, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)}, {                 \
		CLR, 1, (base) + 0x42C, DEC(D_RXOFF)                                               \
	}

static const struct ev W_SEARCH[] = {
        {SET, 0, 0x0001, DEC(D_FRAME)},
        MONITOR(0, 0x0A10),
        MONITOR(1, 0x1000),
        MONITOR(2, 0x15F0),
        {SET, 15, 0x1A40, TOUT(12)},
        {SET, 15, 0x1AFE, ADC},
        {CLR, 15, 0x1B08, TOUT(12)},
        {SET, 15, 0x1BC6, DEC(D_GP0)},
        MONITOR(3, 0x1BE0),
        {SET, 31, 0x7FF8, TOUT(0)},
};

static const struct ev W_FCCH[] = {
        {SET, 0, 0x0001, DEC(D_FRAME)},
        {CLR, 6, 0x0008, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 6, 0x000A, DEC(D_RXOFF)},
        {SET, 1, 0x003C, RF(SLOT_FC_CHANNEL)},
        {SET, 1, 0x00EA, RF(SLOT_FC_GAIN)},
        {SET, 1, 0x01BE, DEC(D_RXON)},
        {SET, 1, 0x0256, DEC(D_FCON)},
        {CLR, 4, 0x1120, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 4, 0x1122, DEC(D_RXOFF)},
        {CLR, 8, 0x2E6C, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 8, 0x2E6E, DEC(D_RXOFF)},
        {SET, 31, 0x7FF8, TOUT(0)},
};

static const struct ev W_SCH[] = {
        {SET, 0, 0x0001, DEC(D_FRAME)},
        {TA, 10, 0, 0},
        {CLR, 6, 0x000A, DEC(D_RX_CLEAR)},
        {CLR, 1, 0x000C, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 1, 0x000E, DEC(D_RXOFF)},
        {SET, 6, 0x0014, DEC(D_SCON)},
        {SET, 1, 0x003C, RF(SLOT_FC_CHANNEL)},
        {SET, 1, 0x00EA, RF(SLOT_FC_GAIN)},
        {SET, 1, 0x01BE, DEC(D_RXON)},
        {SET, 1, 0x0256, DEC(D_SCON)},
        {CLR, 6, 0x051A, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 1, 0x075C, DEC(D_RX_CLEAR) | RF(SLOT_RX_END)},
        {CLR, 1, 0x075E, DEC(D_RXOFF)},
        {TA, 10, 0, 0},
        {SET, 31, 0x7FF8, TOUT(0)},
};

static const struct ev W_IDLE[] = {
        {SET, 0, 0x0001, DEC(D_FRAME)},
        {SET, 31, 0x7FF8, TOUT(0)},
};

#define TGER_POWER_UP   0x8000C000u
#define TGER_RF_INIT    0x8000C00Au
#define TGER_RF_INIT_2  0x8000400Au
#define TGER_QUIET      0x80004000u
#define TGER_SEARCH     0x8000C003u
#define TGER_FCCH_PREP  0x8000C041u
#define TGER_FCCH_START 0x8000C003u
#define TGER_FCCH_HOLD  0x8000C001u
#define TGER_SCH        0x8000C003u
#define SCH_BOUNDARY    0x0E8Bu /* the stock's CORRECTION 0x0E8A after the SCH window */
#define FCCH_ADVANCE    72u     /* ticks before the burst start (bsp gsm-l1.c) */

/* ---- DSP (doc/hw/gsm-l1-dsp.md) ---- */

#define PIPE0          0x05u
#define PIPE_TIMEOUT   20000u
#define STAGING        0x300u
#define CMD_FC_INIT    1u
#define CMD_MODU_INIT  2u
#define CMD_IQ_SWAP_1  3u
#define CMD_IQ_SWAP_2  4u
#define CMD_BB_OFF     13u
#define CMD_IDLE       14u
#define CMD_READ_DSP   33u
#define CMD_RF_ADAPT   67u
#define W_FCCH_RESULT  89u  /* status, start, quality, rms, frequency */
#define W_SCH_POSITION 103u /* equalizer position */
#define W_SCH_RESULT   112u /* metric, status, data low, data high */
#define W_MON_INDEX    191u
#define W_MON_VALUES   192u
#define MON_FIRST      4u
#define W_AFC_STATE    0x57Au
#define FLAGS_FCCH     (BIT(3) | BIT(4))
#define FLAG_SCH       BIT(3)
#define FCCH_SENTINEL  0xA500u
#define SCH_SENTINEL   0x5A00u

/* ---- sequencer state, shared with the frame interrupt ---- */

enum phase {
	P_POWER_UP,
	P_RF_INIT,
	P_QUIET,
	P_RF_INIT_2,
	P_IDLE,
	P_SCAN,
	P_FC_QUIET,
	P_FC_INIT,
	P_FC_PREP,
	P_FC_WAIT_CMD,
	P_FC_WAIT,
	P_SCH_RX,
	P_SCH_READ,
	P_DONE,
	P_FAIL,
};

#define SCAN_CHANNELS 971u
#define MONITORS      4u
#define FCCH_TRIES    12u
#define FCCH_FRAMES   60u /* frames one FC_INIT may take before it counts as lost */

static struct {
	volatile enum phase phase;
	volatile uint32_t frames;
	unsigned int bank;
	unsigned int count;
	/* scan */
	unsigned int scan_at;
	unsigned int scan_repeat;
	uint16_t req[MONITORS];
	int16_t level[SCAN_CHANNELS];
	uint8_t measured[SCAN_CHANNELS];
	/* FCCH and SCH */
	struct hal_rf_channel target;
	volatile bool fc_request;
	unsigned int fc_frames;
	unsigned int fc_tries;
	uint16_t fcch[5];
	uint16_t fc_tick;
	uint16_t sch[4];
	int16_t sch_position;
	unsigned int sch_tries;
	/* latency: TPU counter at the handler's start and after the last TGER write */
	uint16_t lat_entry_max;
	uint16_t lat_tger_max;
	uint32_t lat_sum;
	uint32_t lat_n;
} l1;

static struct hal_rf_channel channel_at(unsigned int i) {
	return hal_rf_channel(i);
}

static const char *const BAND_NAME[HAL_RF_BANDS] = {"GSM900", "DCS1800", "PCS1900", "GSM850"};

/* R1 and R2 of a receive window: the stock's start-up gain (gsm-l1-rf.md fact 11). */
#define INITIAL_GAIN HAL_RF_GAIN_INITIAL

static void rf_init_window(void) {
	struct hal_rf_init_telegram init[HAL_RF_INIT_TELEGRAMS];
	unsigned int n = hal_rf_init_telegrams(init), k = 0;

	W_RF_INIT[k++] = (struct ev){SET, 0, 0x0001, DEC(D_FRAME)};
	W_RF_INIT[k++] = (struct ev){CLR, 3, 0x0004, DEC(D_RX_CLEAR)};
	W_RF_INIT[k++] = (struct ev){CLR, 3, 0x0190, TOUT(2) | TOUT(3)};
	for (unsigned int i = 0, at = 0; i < n; i++, at++) {
		at += init[i].gap;
		W_RF_INIT[k++] = (struct ev){SET, 3, (uint16_t)(0x07D0 + 0x64 * at), RF(i)};
	}
	W_RF_INIT[k++] = (struct ev){SET, 31, 0x7FF8, TOUT(0)};
	w_rf_init_n = k;
}

/* RF init telegrams (gsm-l1-rf.md fact 8; the Bright's, gsm-l1-rf-bright6pla.md fact 8): after
 * the first window each telegram's .again, as the stock sends them. */
static void slots_init(unsigned int bank) {
	static bool sent;
	struct hal_rf_init_telegram init[HAL_RF_INIT_TELEGRAMS];
	unsigned int n = hal_rf_init_telegrams(init);

	for (unsigned int i = 0; i < n; i++)
		hal_tpu_slot(bank, i, sent ? init[i].again : init[i].telegram, init[i].bytes);
	if (n <= SLOT_RX_END)
		hal_tpu_slot_disable(bank, SLOT_RX_END);
	sent = true;
}

static void slots_monitor(unsigned int bank, const uint16_t *req) {
	for (unsigned int m = 0; m < MONITORS; m++) {
		if (req[m] == UINT16_MAX)
			hal_tpu_slot_disable(bank, SLOT_MON_CHANNEL + m);
		else
			hal_tpu_slot(bank, SLOT_MON_CHANNEL + m,
			        hal_rf_receive(channel_at(req[m]).band, channel_at(req[m]).arfcn,
			                HAL_RF_MODE_RX),
			        3);
		hal_tpu_slot(bank, SLOT_MON_GAIN + m, hal_rf_gain(INITIAL_GAIN), 2);
	}
	hal_tpu_slot_disable(bank, SLOT_RX_END);
}

static void slots_receive(unsigned int bank, struct hal_rf_channel c) {
	hal_tpu_slot(bank, SLOT_FC_CHANNEL, hal_rf_receive(c.band, c.arfcn, HAL_RF_MODE_RX), 3);
	hal_tpu_slot(bank, SLOT_FC_GAIN, hal_rf_gain(INITIAL_GAIN), 2);
	hal_tpu_slot_disable(bank, SLOT_RX_END);
}

static void publish(unsigned int bank, const struct ev *ev, unsigned int n, uint32_t tger) {
	hal_tpu_publish(bank, (const struct hal_tpu_event *)ev, n, tger);
}

#define PUBLISH(bank, w, tger) publish((bank), (w), sizeof(w) / sizeof((w)[0]), (tger))

static int16_t monitor_decode(uint16_t raw) {
	if (raw == 0xFF80u)
		return 0;
	return (int16_t)raw >= 0 ? (int16_t)(raw >> 2) : (int16_t)raw;
}

/* One scan request: four channels, published in two frames; results read in the third. */
static bool scan_frame(unsigned int bank) {
	if (l1.scan_repeat == 1) {
		l1.scan_repeat = 2;
	} else {
		if (l1.scan_repeat == 2) {
			for (unsigned int m = 0; m < MONITORS; m++) {
				uint16_t raw = hal_dsp_shared_get(W_MON_VALUES + MON_FIRST + m);

				if (raw == UINT16_MAX || l1.req[m] == UINT16_MAX)
					continue;
				l1.level[l1.req[m]] = monitor_decode(raw);
				l1.measured[l1.req[m]]++;
				hal_dsp_shared_set(W_MON_VALUES + MON_FIRST + m, UINT16_MAX);
			}
		}
		if (l1.scan_at >= SCAN_CHANNELS)
			return false;
		for (unsigned int m = 0; m < MONITORS; m++) {
			unsigned int i = l1.scan_at + m;

			l1.req[m] = i < SCAN_CHANNELS ? (uint16_t)i : UINT16_MAX;
		}
		l1.scan_at += MONITORS;
		l1.scan_repeat = 1;
	}
	slots_monitor(bank, l1.req);
	PUBLISH(bank, W_SEARCH, TGER_SEARCH);
	hal_dsp_shared_set(W_MON_INDEX, MON_FIRST);
	return true;
}

static void fcch_reset(void) {
	for (unsigned int i = 0; i < 5; i++)
		hal_dsp_shared_set(W_FCCH_RESULT + i, (uint16_t)(FCCH_SENTINEL + i));
}

/* Next frame's tick at which the frame after the FCCH burst should start (bsp gsm-l1.c). */
static uint16_t fcch_tick(uint16_t start) {
	int32_t t = (int32_t)(start % BITS_PER_FRAME) * TICKS_PER_BIT - FCCH_ADVANCE;

	return (uint16_t)(t < 0 ? t + (int32_t)HAL_TPU_FRAME_TICKS : t);
}

static void fcch_frame(unsigned int bank) {
	switch (l1.phase) {
		case P_FC_QUIET:
			slots_init(bank);
			publish(bank, W_RF_INIT, w_rf_init_n, TGER_QUIET);
			if (++l1.count >= 2)
				l1.phase = P_FC_INIT;
			return;
		case P_FC_INIT:
			slots_init(bank);
			publish(bank, W_RF_INIT, w_rf_init_n, TGER_RF_INIT);
			l1.phase = P_FC_PREP;
			l1.count = 0;
			return;
		case P_FC_PREP:
			slots_receive(bank, l1.target);
			PUBLISH(bank, W_FCCH, TGER_FCCH_PREP);
			if (++l1.count >= 2) {
				fcch_reset();
				l1.fc_request = true;
				l1.phase = P_FC_WAIT_CMD;
			}
			return;
		case P_FC_WAIT_CMD:
			slots_receive(bank, l1.target);
			if (l1.fc_request) {
				PUBLISH(bank, W_FCCH, TGER_FCCH_HOLD);
				return;
			}
			PUBLISH(bank, W_FCCH, TGER_FCCH_START);
			l1.phase = P_FC_WAIT;
			l1.fc_frames = 0;
			return;
		case P_FC_WAIT:
			slots_receive(bank, l1.target);
			l1.fc_frames++;
			if ((hal_dsp_flags() & FLAGS_FCCH) == 0 &&
			        hal_dsp_shared_get(W_FCCH_RESULT) != FCCH_SENTINEL) {
				hal_dsp_shared_read(W_FCCH_RESULT, l1.fcch, 5);
				if (l1.fcch[0] == 2) {
					l1.fc_tick = fcch_tick(l1.fcch[1]);
					hal_tpu_frame_ticks(l1.fc_tick);
					for (unsigned int i = 0; i < 4; i++)
						hal_dsp_shared_set(W_SCH_RESULT + i, (uint16_t)(SCH_SENTINEL + i));
					PUBLISH(bank, W_SCH, TGER_SCH);
					l1.phase = P_SCH_RX;
					return;
				}
			} else if (l1.fc_frames < FCCH_FRAMES) {
				PUBLISH(bank, W_FCCH, TGER_FCCH_HOLD);
				return;
			}
			l1.phase = ++l1.fc_tries < FCCH_TRIES ? P_FC_PREP : P_FAIL;
			l1.count = 1;
			PUBLISH(bank, W_FCCH, TGER_FCCH_PREP);
			return;
		default:
			return;
	}
}

static void sch_frame(unsigned int bank) {
	if (l1.phase == P_SCH_RX) {
		if ((hal_dsp_flags() & FLAG_SCH) == 0) {
			hal_tpu_frame_ticks(SCH_BOUNDARY);
			l1.phase = P_SCH_READ;
		}
		PUBLISH(bank, W_IDLE, TGER_SEARCH);
		return;
	}
	hal_dsp_shared_read(W_SCH_RESULT, l1.sch, 4);
	l1.sch_position = (int16_t)hal_dsp_shared_get(W_SCH_POSITION);
	l1.sch_tries++;
	if (l1.sch[1] == 0) {
		l1.phase = P_DONE;
		PUBLISH(bank, W_IDLE, TGER_SEARCH);
		return;
	}
	/* Not decoded: search the FCCH again, as the bsp's refinement does. */
	l1.phase = l1.sch_tries < FCCH_TRIES ? P_FC_PREP : P_FAIL;
	l1.count = 1;
	slots_receive(bank, l1.target);
	PUBLISH(bank, W_FCCH, TGER_FCCH_PREP);
}

static void on_frame(int irq, void *arg) {
	uint16_t entry = hal_tpu_counter();
	unsigned int bank;

	(void)irq;
	(void)arg;
	l1.frames++;
	bank = l1.bank ^= 1u;
	switch (l1.phase) {
		case P_POWER_UP:
			l1.phase = P_RF_INIT;
			/* fall through */
		case P_RF_INIT:
			slots_init(bank);
			publish(bank, W_RF_INIT, w_rf_init_n, TGER_RF_INIT);
			l1.phase = P_QUIET;
			l1.count = 0;
			break;
		case P_QUIET:
			PUBLISH(bank, W_IDLE, TGER_POWER_UP);
			if (++l1.count >= 2)
				l1.phase = P_RF_INIT_2;
			break;
		case P_RF_INIT_2:
			slots_init(bank);
			publish(bank, W_RF_INIT, w_rf_init_n, TGER_RF_INIT_2);
			l1.phase = P_IDLE;
			break;
		case P_SCAN:
			if (!scan_frame(bank)) {
				PUBLISH(bank, W_IDLE, TGER_SEARCH);
				l1.phase = P_IDLE;
			}
			break;
		case P_FC_QUIET:
		case P_FC_INIT:
		case P_FC_PREP:
		case P_FC_WAIT_CMD:
		case P_FC_WAIT:
			fcch_frame(bank);
			break;
		case P_SCH_RX:
		case P_SCH_READ:
			sch_frame(bank);
			break;
		default:
			PUBLISH(bank, W_IDLE, TGER_SEARCH);
			break;
	}

	uint16_t done = hal_tpu_counter();

	if (entry < 5000u) {
		if (entry > l1.lat_entry_max)
			l1.lat_entry_max = entry;
		if (done > l1.lat_tger_max)
			l1.lat_tger_max = done;
		l1.lat_sum += done;
		l1.lat_n++;
	}
}

/* ---- DSP commands on pipe 0 ---- */

static int command(uint16_t id, const uint16_t *params, size_t n) {
	uint64_t start;

	hal_dsp_shared_set(PIPE0, id);
	if (n)
		hal_dsp_shared_write(PIPE0 + 1, params, n);
	start = hal_time_us();
	hal_dsp_flags_set(1u);
	hal_dsp_signal(1u);
	while (hal_dsp_flags() & 1u) {
		if (hal_time_us() - start > PIPE_TIMEOUT) {
			hal_dsp_flags_clear(1u);
			return -ETIMEDOUT;
		}
	}
	return hal_dsp_shared_get(PIPE0) == (uint16_t)-id ? 0 : -EIO;
}

static int send_record(const struct dsp_record *r, void *arg) {
	(void)arg;
	return hal_dsp_boot_write((enum hal_dsp_boot)r->type, r->address,
	        (const uint16_t *)(const void *)r->data, r->count);
}

static bool dsp_boot(void) {
	struct dsp_stream s;
	uint16_t mask = 0;
	const uint16_t ready[] = {HAL_DSP_SHARED_DSP, STAGING, 1};

	size_t size = 0;
	uint16_t stream_mask = 0;
	uint32_t from = 0;
	const uint8_t *data = dsp_bundled_stream(&size, &stream_mask, &from);

	if (!tap_ok(data && dsp_stream_at(data, size, stream_mask, &s) == 0 &&
	                    dsp_stream_check(&s, HAL_DSP_BOOT_MAX_WORDS) == 0,
	            "the image's DSP stream"))
		return false;
	tap_diag("stream: mask %04x, %lu bytes, branch %04x", s.mask, (unsigned long)s.size, s.branch);
	if (!tap_eq_u32("mask ROM answers", 0, (uint32_t)hal_dsp_start(&mask)) ||
	        !tap_eq_u32("mask ROM is the stream's", s.mask, mask))
		return false;
	if (!tap_ok(dsp_stream_walk(&s, send_record, NULL) == 0 && hal_dsp_boot_branch(s.branch) == 0,
	            "stream loaded, BRANCH taken"))
		return false;
	uint64_t start = hal_time_us();
	int ret;
	do
		ret = command(CMD_READ_DSP, ready, 3);
	while (ret != 0 && hal_time_us() - start < 50000u);
	return tap_eq_u32("stream answers READ_DSP", 0, (uint32_t)ret);
}

/* The stock's GSM set-up after BRANCH (gsm-l1-dsp.md fact 3), without the speech decoder
 * profiles (DEC_INIT) and with the per-phone values (I/Q offsets, UNK8) at zero. */
static bool dsp_gsm_init(void) {
	static const uint16_t RF_ADAPT[] = {0, 0x0599, 1, 0x0010, 0};
	uint16_t modu[] = {0, 0, 220, 220, 0, 21, 0, 0, 0};
	const uint16_t on = 1;
	int ret = 0;

	ret |= command(CMD_MODU_INIT, modu, 9);
	ret |= command(CMD_RF_ADAPT, RF_ADAPT, 5);
	hal_dsp_shared_set(W_AFC_STATE, 0xC000);
	ret |= command(CMD_IDLE, NULL, 0);
	ret |= command(CMD_IQ_SWAP_1, &on, 1);
	ret |= command(CMD_IQ_SWAP_2, &on, 1);
	modu[6] = 1;
	ret |= command(CMD_MODU_INIT, modu, 9);
	ret |= command(CMD_IDLE, NULL, 0);
	hal_dsp_shared_set(W_MON_INDEX, 0);
	hal_dsp_shared_fill(W_MON_VALUES, UINT16_MAX, 8);
	return tap_eq_u32("MODU_INIT, RF_ADAPT, IDLE, IQ_SWAP_1/2, MODU_INIT, IDLE acknowledged", 0,
	        (uint32_t)ret);
}

/* ---- board: RF pins, rails, AFC, TPU (gsm-l1-rf.md facts 1-4, gsm-l1.md fact 1) ---- */

static const struct fw89_board_region *region(const char *name) {
	for (size_t i = 0; i < fw89_board()->region_count; i++)
		if (strcmp(fw89_board()->regions[i].name, name) == 0)
			return &fw89_board()->regions[i];
	return NULL;
}

static bool rf_board_init(void) {
	/* The transceiver from the calibration (D128), RF pins and rails (hal/rf), the AFC at its
	 * start-up value with the output on, then the TPU (gsm-l1.md facts 1-3, 9) with the power-up
	 * window published and the frame interrupt at the stock's priority 8 (fact 19). */
	const struct fw89_board_region *lite = region("EELITE"), *full = region("EEFULL");
	struct rf_detect d;

	rf_detect(lite ? (const uint8_t *)(uintptr_t)lite->start : NULL, lite ? lite->size : 0,
	        full ? (const uint8_t *)(uintptr_t)full->start : NULL, full ? full->size : 0, &d);
	hal_rf_select(d.chip, d.start);
	tap_diag("transceiver: %s", d.chip == HAL_RF_BRIGHT6PLA ? "Bright 6PLA" : "HD155153NP");
	rf_init_window();
	int ret = hal_rf_board_init();

	tap_eq_u32("PMIC VRF1/VRF2 at 2.85 V", 0, (uint32_t)ret);
	hal_afc_init();
	hal_afc_set(HAL_AFC_START, true);
	hal_tpu_init(HAL_TPU_FRAME_TICKS);
	l1.phase = P_POWER_UP;
	l1.bank = 0;
	PUBLISH(0, W_POWER_UP, TGER_POWER_UP);
	hal_tpu_irq_attach(on_frame, NULL, 8);
	hal_tpu_irq_enable(true);
	hal_tpu_start();
	return true;
}

static void rf_board_stop(void) {
	hal_tpu_stop();
	(void)command(CMD_BB_OFF, NULL, 0);
	(void)command(CMD_IDLE, NULL, 0);
}

static bool wait_phase(enum phase until, uint32_t timeout_ms) {
	uint64_t start = hal_time_us();

	while (l1.phase != until && l1.phase != P_FAIL) {
		if (l1.fc_request) {
			static const uint16_t FC[] = {0, 0x73, 0x23};

			(void)command(CMD_FC_INIT, FC, 3);
			l1.fc_request = false;
		}
		hal_pmic_wdt_poll();
		if (hal_time_us() - start > timeout_ms * 1000ull)
			return false;
	}
	return l1.phase == until;
}

/* ---- SCH data (gsm-l1-dsp.md fact 13; 3GPP TS 45.002 3.3.2.2.1) ---- */

struct sch_info {
	uint8_t bsic;
	uint16_t t1;
	uint8_t t2, t3;
	uint32_t fn;
};

static struct sch_info sch_decode(uint32_t d) {
	struct sch_info s;
	uint32_t t3p = ((d >> 24) & 1u) | ((d >> 15) & 6u);

	s.bsic = (uint8_t)((d >> 2) & 0x3Fu);
	s.t1 = (uint16_t)(((d >> 23) & 1u) | ((d >> 7) & 0x1FEu) | ((d << 9) & 0x600u));
	s.t2 = (uint8_t)((d >> 18) & 0x1Fu);
	s.t3 = (uint8_t)(t3p * 10u + 1u);
	s.fn = 51u * 26u * s.t1 + 51u * ((s.t3 + 26u - s.t2) % 26u) + s.t3;
	return s;
}

/* ---- the test ---- */

static unsigned int strongest(unsigned int skip_a, unsigned int skip_b) {
	unsigned int best = UINT32_MAX;

	for (unsigned int i = 0; i < SCAN_CHANNELS; i++) {
		if (i == skip_a || i == skip_b || !l1.measured[i])
			continue;
		if (best == UINT32_MAX || l1.level[i] > l1.level[best])
			best = i;
	}
	return best;
}

HALTEST_SUITE(gsm_sync) {
	memset(&l1, 0, sizeof(l1));
	if (!dsp_boot() || !dsp_gsm_init())
		return;
	rf_board_init();

	uint64_t t0 = hal_time_us();
	uint32_t f0 = l1.frames;
	tap_ok(wait_phase(P_IDLE, 1000), "TPU frame interrupt runs, RF init telegrams sent");
	while (l1.frames - f0 < 100 && hal_time_us() - t0 < 2000000u)
		hal_pmic_wdt_poll();
	uint32_t us = (uint32_t)(hal_time_us() - t0);
	tap_in_range("frame period (us, over 100 frames)", us / 100u, 4500, 4730);

	/* Power scan: every channel of the four bands, four monitors per request. */
	t0 = hal_time_us();
	l1.phase = P_SCAN;
	bool scanned = wait_phase(P_IDLE, 10000);
	unsigned int measured = 0;
	for (unsigned int i = 0; i < SCAN_CHANNELS; i++)
		measured += l1.measured[i] != 0;
	tap_ok(scanned && measured == SCAN_CHANNELS, "power scan: %u of %u channels measured in %lu ms",
	        measured, SCAN_CHANNELS, (unsigned long)((hal_time_us() - t0) / 1000u));
	unsigned int b0 = strongest(UINT32_MAX, UINT32_MAX);
	unsigned int b1 = strongest(b0, UINT32_MAX);
	unsigned int b2 = strongest(b0, b1);
	if (b0 == UINT32_MAX)
		return;
	unsigned int best[3] = {b0, b1, b2};
	for (unsigned int k = 0; k < 3 && best[k] != UINT32_MAX; k++)
		tap_diag("strongest %u: %s ARFCN %u, monitor %d (dB x4 at gain %02x)", k + 1,
		        BAND_NAME[channel_at(best[k]).band], channel_at(best[k]).arfcn, l1.level[best[k]],
		        INITIAL_GAIN);
	l1.target = channel_at(b0);
	tap_ok(l1.target.band == HAL_RF_DCS1800 && l1.target.arfcn == 512,
	        "strongest channel is the emulator's cell, DCS1800 ARFCN 512");

	/* FCCH, frame alignment, SCH. */
	t0 = hal_time_us();
	(void)command(CMD_BB_OFF, NULL, 0);
	l1.count = 0;
	l1.phase = P_FC_QUIET;
	bool synced = wait_phase(P_DONE, 20000);
	tap_diag("FCCH: status %u start %u quality %u rms %d frequency %d -> CORRECTION %u, tries %u",
	        l1.fcch[0], l1.fcch[1], l1.fcch[2], (int16_t)l1.fcch[3], (int16_t)l1.fcch[4],
	        l1.fc_tick - 1u, l1.fc_tries + 1u);
	tap_ok(l1.fcch[0] == 2, "FCCH found on %s ARFCN %u", BAND_NAME[l1.target.band],
	        l1.target.arfcn);
	uint32_t data = l1.sch[2] | (uint32_t)l1.sch[3] << 16;
	struct sch_info s = sch_decode(data);
	tap_diag("SCH: metric %u status %u data %08lx position %d, %u attempt(s), %lu ms", l1.sch[0],
	        l1.sch[1], (unsigned long)data, l1.sch_position, l1.sch_tries,
	        (unsigned long)((hal_time_us() - t0) / 1000u));
	if (tap_ok(synced, "SCH decoded")) {
		tap_diag("BSIC %u (NCC %u, BCC %u), frame number %lu (T1 %u, T2 %u, T3 %u)", s.bsic,
		        s.bsic >> 3, s.bsic & 7u, (unsigned long)s.fn, s.t1, s.t2, s.t3);
		tap_ok(s.t3 % 10u == 1u && s.t3 <= 41u && s.t2 < 26u && s.fn < 2715648u,
		        "frame number fields valid: T3 an SCH frame, T2 < 26, FN < 2715648");
		tap_eq_u32("BSIC is the emulator cell's", 0, s.bsic);
	}
	tap_diag("frame interrupt latency: entry max %u ticks, last TGER write max %u, mean %lu "
	         "(1 tick = 0.4615 us)",
	        l1.lat_entry_max, l1.lat_tger_max,
	        (unsigned long)(l1.lat_n ? l1.lat_sum / l1.lat_n : 0));
	rf_board_stop();
}
