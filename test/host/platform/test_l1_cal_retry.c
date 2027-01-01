/* SPDX-License-Identifier: MIT */
/* The crystal's and the receive gains' calibration (l1_afc.c of both chips, l1_agc.c): a block the
 * flash was too busy to look for (-EAGAIN) is looked for again, at the next search or start; a
 * block that is there or that the phone doesn't have is looked for once. */
#include <assert.h>
#include <errno.h>
#include <string.h>

#include "l1_afc.c"
#undef AGC_ON
#define cal agc_cal /* each file's own */
#include "l1_agc.c"
#undef cal

static int answer;   /* l1hw_cal_*()'s */
static unsigned looks;

static const uint8_t block[256];

int l1hw_cal_eelite(uint32_t id, struct l1hw_cal_block *b) {
	(void)id;
	looks++;
	*b = (struct l1hw_cal_block){.data = block, .size = sizeof(block)};
	return answer;
}

int l1hw_cal_eefull(uint32_t id, uint8_t *buf, uint32_t max, uint32_t *len, uint8_t *version) {
	(void)id;
	looks++;
	memset(buf, 0, max);
	*len = max;
	*version = 0;
	return answer;
}

int l1hw_cal_eefull_write(uint32_t id, uint32_t offset, const uint8_t *data, uint32_t len) {
	(void)id;
	(void)offset;
	(void)data;
	(void)len;
	assert(0);
	return -EIO;
}

int l1hw_temperature_dk(int *dk) {
	*dk = 2980;
	return 0;
}

bool l1hw_agc_enabled(void) {
	return true;
}

siegsm_irqstate_t siegsm_irq_save(void) {
	return 0;
}

void siegsm_irq_restore(siegsm_irqstate_t state) {
	(void)state;
}

uint16_t l1hw_rf_gain_initial(void) {
	return 0;
}

const uint16_t l1_agc_block_id[L1_AGC_BLOCKS];

int l1_agc_parse(const struct l1_agc_src src[L1_AGC_BLOCKS], struct l1_agc_cal *c) {
	c->bad_block = 0;
	return src[0].found ? 0 : -ENOENT;
}

/* What the calibration is worth is test_l1_sgold_cal.c's: a block that is found is a good one. */
#ifdef L1_AFC_STATE_ID
enum { LOOKS = 3 };

enum l1_afc_status l1_afc_parse(const struct l1_afc_src *model, const struct l1_afc_src *state,
                                const struct l1_afc_src *c, struct l1_afc_cal *out) {
	(void)out;
	return model->found && state->found && c->found ? L1_AFC_OK : L1_AFC_NO_MODEL;
}

enum l1_subrange_status l1_subrange_parse(const struct l1_afc_src *step, const struct l1_afc_src *range,
                                          const struct l1_afc_src *c, struct l1_subrange_cal *out) {
	*out = (struct l1_subrange_cal){0};
	return step->found && range->found && c->found ? L1_SUBRANGE_OK : L1_SUBRANGE_NO_RANGE;
}

enum l1hw_rf_chip l1hw_rf_chip(void) {
	return L1HW_RF_BRIGHT6PLA;
}

void l1hw_rf_subrange_set(uint8_t subrange) {
	(void)subrange;
}

int32_t l1_afc_model(const struct l1_afc_cal *c, int16_t dc) {
	(void)c;
	return dc;
}

int32_t l1_afc_slope(const struct l1_afc_cal *c, int16_t dc) {
	(void)c;
	return dc;
}

uint16_t l1_afc_curve(const struct l1_afc_cal *c, int32_t f) {
	(void)c;
	return (uint16_t)f;
}

int32_t l1_subrange_offset(const struct l1_subrange_cal *c, uint16_t subrange) {
	(void)c;
	return subrange;
}

void l1_afc_start_init(struct l1_afc_start *s, int32_t model) {
	s->f = model;
}

void l1_afc_learn_init(struct l1_afc_learn *l, int16_t ref_dc, const uint8_t *data, uint32_t size) {
	(void)l;
	(void)ref_dc;
	(void)data;
	(void)size;
}

void l1_afc_learn_model(struct l1_afc_learn *l, int16_t dc, int32_t f) {
	(void)l;
	(void)dc;
	(void)f;
}

void l1_subrange_reset(struct l1_subrange_track *t) {
	memset(t, 0, sizeof(*t));
}

static void subrange(void) {
	loaded = sub_loaded = false;
	answer = -EAGAIN;
	l1_subrange_start();
	assert(sub_status != L1_SUBRANGE_OK && !sub_loaded);
	answer = 0;
	l1_subrange_start();
	assert(sub_status == L1_SUBRANGE_OK && sub_loaded);
	looks = 0;
	l1_subrange_start();
	assert(looks == 0);
}
#else
enum { LOOKS = 1 };

enum l1_afc_status l1_afc_parse(const uint8_t *data, uint32_t size, uint8_t version, struct l1_afc_cal *out) {
	(void)data;
	(void)size;
	(void)version;
	(void)out;
	return L1_AFC_OK;
}

int32_t l1_afc_model(const struct l1_afc_cal *c, int dk) {
	(void)c;
	return dk;
}

static void subrange(void) {}
#endif

uint16_t l1_afc_value(const struct l1_afc_cal *c, int32_t f) {
	(void)c;
	return (uint16_t)f;
}

static void crystal(void) {
	answer = -EAGAIN;
	for (unsigned i = 1; i <= 3; i++) {
		l1_afc_update();
		assert(looks == i * LOOKS && status == L1_AFC_NO_MODEL);
	}
	answer = 0;
	l1_afc_update();
	assert(looks == 4 * LOOKS && status == L1_AFC_OK);
	l1_afc_update();
	assert(looks == 4 * LOOKS && status == L1_AFC_OK);

	loaded = false;
	looks = 0;
	answer = -ENOENT;
	l1_afc_update();
	l1_afc_update();
	assert(looks == LOOKS && status == L1_AFC_NO_MODEL);
}

static void gains(void) {
	answer = -EAGAIN;
	l1_agc_load();
	assert(l1_agc_status(NULL) == 1);
	answer = 0;
	l1_agc_load();
	assert(l1_agc_status(NULL) == 0);
	looks = 0;
	l1_agc_load();
	assert(looks == 0);

	load_result = 1;
	answer = -ENOENT;
	l1_agc_load();
	assert(l1_agc_status(NULL) == -ENOENT);
	looks = 0;
	l1_agc_load();
	assert(looks == 0);
}

int main(void) {
	crystal();
	subrange();
	gains();
	return 0;
}
