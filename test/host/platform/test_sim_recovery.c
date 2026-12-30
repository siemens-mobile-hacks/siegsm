// SPDX-License-Identifier: MIT
/* A card that accepts fast PPS but overruns partway through READ BINARY. */
#include <assert.h>
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>
#include <siegsm/port/os.h>
#include <siegsm/port/simhw.h>
#include <siegsm/sim.h>

static const uint8_t atr[] = {0x3b, 0x10, 0x94};
static const uint8_t read_cmd[] = {0xa0, 0xb0, 0, 0, 2};
static const uint8_t reply[] = {0xb0, 1, 2, 0x90, 0};
static uint8_t tx[5];
static unsigned int sent, received, starts, overruns;
static unsigned int initializations, reset_checks;
static int reset_check_result;
static enum simhw_rate rate;
/* A card that never gets past its procedure byte: that byte, or a script with a time a byte. */
static uint8_t stuck;
static bool locked;
static uint64_t now, byte_time;
static const uint8_t *script;
static void (*on_sleep)(void);
static bool clock_on = true, clock_high;
static unsigned clock_stops;
static uint64_t last_byte;
static bool keep_script; /* one script for a command and its GET RESPONSE */

int simhw_activate(void) {
	starts++;
	sent = received = 0;
	rate = SIMHW_RATE_372;
	return 0;
}

int simhw_send(uint8_t byte, uint32_t timeout_us, bool answered) {
	(void)timeout_us;
	assert(clock_on);
	last_byte = now;
	if (keep_script) {
		sent = 1;
		tx[0] = 0xa0;
		return 0;
	}
	if (sent == sizeof(tx))
		sent = 0; /* the next command */
	tx[sent++] = byte;
	if (answered) {
		received = 0;
		if (tx[0] != 0xff && !on_sleep && !script)
			assert(sent == sizeof(read_cmd) && !memcmp(tx, read_cmd, sent));
	}
	return 0;
}

int simhw_receive(uint8_t *byte, uint32_t timeout_us) {
	(void)timeout_us;
	assert(clock_on);
	last_byte = now;
	if (!sent) {
		assert(received < sizeof(atr));
		*byte = atr[received++];
	} else if (tx[0] == 0xff) {
		assert(received < sent);
		*byte = tx[received++];
		if (received == sent)
			sent = 0;
	} else {
		now += byte_time;
		if (stuck) {
			*byte = stuck;
			return 0;
		}
		if (script) {
			*byte = script[received++];
			return 0;
		}
		if (rate == SIMHW_RATE_64 && received == 2) {
			overruns++;
			return -EIO;
		}
		assert(received < sizeof(reply));
		*byte = reply[received++];
	}
	return 0;
}

void simhw_rate(enum simhw_rate r) {
	assert(script || stuck || r == (starts == 2 ? SIMHW_RATE_372 : SIMHW_RATE_64));
	rate = r;
}

unsigned int simhw_rate_clocks(enum simhw_rate r) { return r == SIMHW_RATE_64 ? 64 : 372; }
unsigned int simhw_etu_us(void) { return rate == SIMHW_RATE_64 ? 20 : 115; }
void simhw_diag(struct simhw_diag *d) { *d = (struct simhw_diag){0}; }
void simhw_counters(struct simhw_counters *c) { *c = (struct simhw_counters){.line_overruns = overruns}; }
unsigned int simhw_parity_errors(void) { return 0; }
uint32_t simhw_stat(void) { return 0; }
uint32_t simhw_ris(void) { return 0; }
void simhw_init(void) { initializations++; }
void simhw_off(void) { clock_on = true; }
int simhw_prepare_reset(void) {
	assert(locked);
	reset_checks++;
	return reset_check_result;
}
void simhw_clock_stop(bool high) {
	assert(clock_on && locked && now - last_byte >= 500000);
	clock_on = false;
	clock_high = high;
	clock_stops++;
}
void simhw_clock_start(void) {
	assert(!clock_on && locked);
	clock_on = true;
}
void simhw_inverse(bool inverse) { assert(!inverse); }
void simhw_error_signal(bool on) { (void)on; }
void siegsm_mutex_init(siegsm_mutex_t *m) { (void)m; }
void siegsm_mutex_lock(siegsm_mutex_t *m) { (void)m; assert(!locked); locked = true; }
bool siegsm_mutex_timedlock(siegsm_mutex_t *m, uint32_t ms) {
	(void)m;
	(void)ms;
	return !locked && (locked = true);
}
void siegsm_mutex_unlock(siegsm_mutex_t *m) { (void)m; assert(locked); locked = false; }
siegsm_irqstate_t siegsm_irq_save(void) { return 0; }
void siegsm_irq_restore(siegsm_irqstate_t s) { (void)s; }
uint64_t siegsm_time_us(void) { return now; }
void siegsm_msleep(uint32_t ms) {
	now += ms * 1000u;
	if (on_sleep)
		on_sleep();
}
void siegsm_log(enum siegsm_log_level l, const char *fmt, ...) { (void)l; (void)fmt; }
void l1hw_cpu_request(enum l1hw_cpu_client c, enum l1hw_cpu_level l) { (void)c; (void)l; }

static unsigned sleeps, stack_step;

/* A command with one byte of data, or none; returns SW1. */
static int command(uint8_t ins, const uint8_t *answer) {
	uint8_t cmd[] = {0xa0, ins, 0, 0, 0}, out[4];
	script = answer;
	int n = sim_apdu(cmd, sizeof(cmd), out, sizeof(out));
	return n < 0 ? n : out[0];
}

static const uint8_t ok[] = {0x90, 0}, response[] = {0x9f, 0x16};

/* The stack's thread, while the menu's sleeps. */
static void stack(void) {
	assert(!locked);
	sleeps++;
	const uint8_t *menu_answer = script;
	if (stack_step == 1 && sleeps == 3)
		assert(command(0xc0, ok) == 0x90);
	else if (stack_step == 2)
		assert(command(0xa4, response) == 0x9f);
	script = menu_answer;
}

/* The SIM menu's commands do not come between a 9F xx and its GET RESPONSE. */
static void response_kept(void) {
	on_sleep = stack;
	byte_time = 0;
	assert(command(0xa4, response) == 0x9f);
	stack_step = 1;
	assert(command(0x12, ok) == 0x90 && sleeps == 3);
	assert(command(0x14, ok) == 0x90 && sleeps == 3);
	/* The stack never waits. */
	assert(command(0xa4, response) == 0x9f && command(0xa4, response) == 0x9f && sleeps == 3);
	/* A response nobody fetches holds the menu for half a second, a busy stack for two. */
	stack_step = 0;
	uint64_t from = now;
	assert(command(0xc2, ok) == 0x90 && now - from >= 495000 && now - from <= 505000);
	stack_step = 2;
	from = now;
	assert(command(0xa4, response) == 0x9f && command(0x10, ok) == -EBUSY);
	assert(now - from >= 1990000 && now - from <= 2010000);
	on_sleep = NULL;
	script = NULL;
}

/* 91 xx after any command, and an ENVELOPE's answer with its status word. */
static void toolkit(void) {
	static const uint8_t fetch[] = {0x91, 0x2a}, busy[] = {0x93, 0}, down[] = {0x9f, 2, 0xc0, 7, 8, 0x91, 5},
	        error[] = {0x9e, 1, 0xc0, 7, 0x90, 0}, lost[] = {0x9f, 1, 0x6f, 0}, bare[] = {0x9e, 0};
	uint8_t cmd[] = {0xa0, 0xc2, 0, 0, 1, 0xd1}, out[8];
	unsigned before = sim_activations();
	struct sim_atr a;

	byte_time = 0;
	assert(command(0xa4, fetch) == 0x91 && sim_proactive() == 0x2a);
	assert(command(0xa4, response) == 0x9f && command(0xc0, busy) == 0x93 && sim_proactive() == 0x2a);
	assert(command(0xa4, ok) == 0x90 && !sim_proactive());
	assert(command(0xa4, fetch) == 0x91 && sim_take_proactive() == 0x2a && !sim_proactive());

	/* The envelope's own procedure byte comes first. */
	static uint8_t line[12];
	const struct { const uint8_t *answer; size_t n; int ret; uint8_t want[4]; uint8_t next; } cases[] = {
	        {down, sizeof(down), 4, {7, 8, 0x9f, 2}, 5}, {error, sizeof(error), 3, {7, 0x9e, 1}, 0},
	        {lost, sizeof(lost), 2, {0x6f, 0}, 0}, {bare, sizeof(bare), 2, {0x9e, 0}, 0}};
	for (unsigned i = 0; i < 4; i++) {
		line[0] = 0xc2;
		memcpy(line + 1, cases[i].answer, cases[i].n);
		script = line;
		received = 0;
		keep_script = true;
		int n = sim_apdu(cmd, sizeof(cmd), out, sizeof(out));
		keep_script = false;
		assert(n == cases[i].ret && !memcmp(out, cases[i].want, (size_t)n));
		assert(sim_proactive() == cases[i].next);
	}
	/* A start of the card ends what it asked for. */
	assert(command(0xa4, fetch) == 0x91 && sim_proactive());
	sim_stop();
	assert(!sim_start(&a) && !sim_proactive() && sim_activations() == before + 1);
	script = NULL;
}

/* STATUS with these characteristics and this CHV1 status. */
static void directory(uint8_t characteristics, uint8_t chv1) {
	static const uint8_t cmd[] = {0xa0, 0xf2, 0, 0, 22};
	static uint8_t line[25];
	uint8_t out[24];

	memset(line, 0, sizeof(line));
	line[0] = 0xf2;
	line[1 + 6] = 1;
	line[1 + 13] = characteristics;
	line[1 + 18] = chv1;
	line[23] = 0x90;
	script = line;
	assert(sim_apdu(cmd, sizeof(cmd), out, sizeof(out)) == 24);
}

/* EL71 A0CCB02C and A8E00A28. */
static void clock_stop(void) {
	static const struct { uint8_t characteristics, chv1; int stops; } cards[] = {
	        {0x80, 0x83, -1}, {0x90, 0x83, -1}, {0x81, 0x83, 0}, {0x88, 0x83, 0}, {0x89, 0x83, 0},
	        {0x84, 0x83, 1}, {0x85, 0x83, 1}, {0x8d, 0x83, 1},
	        {0x01, 0x83, -1}, /* waits for its PIN */
	        {0x01, 0x80, 0}}; /* blocked */
	struct sim_atr a;

	sim_stop();
	assert(sim_clock_poll() == -1);
	byte_time = 0;
	script = ok;
	assert(!sim_start(&a) && sim_clock_poll() == -1); /* nothing known yet */
	for (unsigned i = 0; i < sizeof(cards) / sizeof(*cards); i++) {
		unsigned before = clock_stops;
		directory(cards[i].characteristics, cards[i].chv1);
		assert(clock_on && sim_clock_poll() == (cards[i].stops < 0 ? -1 : 500));
		now += 499000;
		assert(sim_clock_poll() == (cards[i].stops < 0 ? -1 : 1) && clock_on);
		now += 1000;
		assert(sim_clock_poll() == -1);
		assert(clock_stops == before + (cards[i].stops >= 0));
		assert(cards[i].stops < 0 || (!clock_on && clock_high == cards[i].stops));
		assert(sim_clock_poll() == -1);
	}
	/* Any command starts it, and the half second again. */
	directory(0x81, 0x83);
	now += 400000;
	assert(command(0xa4, ok) == 0x90 && sim_clock_poll() == 500);
	now += 500000;
	locked = true; /* an exchange goes on */
	assert(sim_clock_poll() == 500 && clock_on);
	locked = false;
	assert(sim_clock_poll() == -1 && !clock_on);
	assert(command(0xa4, ok) == 0x90 && clock_on);
	/* Switched off with the clock stopped, and another card in. */
	now += 500000;
	assert(sim_clock_poll() == -1 && !clock_on);
	sim_stop();
	assert(!sim_start(&a) && clock_on);
	now += 1000000;
	assert(sim_clock_poll() == -1 && clock_on);
	script = NULL;
}

static void request_restart(void) {
	/* The recovery holds the lock until it sees the restart request. */
	assert(sim_prepare_reset(100) == -ETIMEDOUT);
	on_sleep = NULL;
}

static void restart_during_recovery(void) {
	unsigned int initializations_before = initializations;
	uint8_t data[4];

	stuck = 0xb0;
	byte_time = 200;
	on_sleep = request_restart;
	assert(sim_up());
	assert(sim_apdu(read_cmd, sizeof(read_cmd), data, sizeof(data)) == -EIO);
	assert(!on_sleep && !sim_up() && initializations == initializations_before);

	reset_check_result = -EIO;
	assert(sim_prepare_reset(100) == -EIO && reset_checks == 1);
	reset_check_result = 0;
	assert(sim_prepare_reset(100) == 0 && reset_checks == 2);
}

int main(void) {
	struct sim_atr card;
	struct sim_status status;
	uint8_t data[4];

	assert(sim_start(&card) == 0 && starts == 1);
	assert(sim_apdu(read_cmd, sizeof(read_cmd), data, sizeof(data)) == 4);
	assert(!memcmp(data, reply + 1, sizeof(data)));
	sim_status(&status);
	assert(overruns == 1 && starts == 2 && status.etu == 372 && status.recoveries == 1);
	sim_stop();
	assert(sim_start(&card) == 0 && starts == 3 && rate == SIMHW_RATE_64);

	/* Slow but valid: 9 s of null bytes, one data byte at a time, INS once more at the end. */
	static const uint8_t slow[] = {0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x60,
	                               0x4f, 1, 0x4f, 2, 0xb0, 0x90, 0};
	script = slow;
	byte_time = 1000000;
	assert(sim_apdu(read_cmd, sizeof(read_cmd), data, sizeof(data)) == 4);
	assert(!memcmp(data, reply + 1, sizeof(data)));
	/* INS or its complement for ever: an error, not a held lock. */
	script = NULL;
	byte_time = 200;
	for (unsigned i = 0; i < 2; i++) {
		uint64_t from = now;
		stuck = i ? 0x4f : 0xb0;
		assert(sim_apdu(read_cmd, sizeof(read_cmd), data, sizeof(data)) == -EIO);
		assert(now - from < 1000000);
		stuck = 0;
		sim_stop();
		assert(sim_start(&card) == 0);
	}
	response_kept();
	toolkit();
	clock_stop();
	restart_during_recovery();
	return 0;
}
