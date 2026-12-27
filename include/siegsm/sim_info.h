/* SPDX-License-Identifier: MIT */
/*
 * What is known of the SIM card and how its line has worked since the start, for a diagnostics
 * screen. platform/sim keeps it from the exchanges that go to the card anyway: nothing here sends a
 * command, and nothing is counted in an interrupt. It stays when the card is gone or the radio is
 * off; another card's ICCID clears what the last one's files told.
 *
 * Never kept: PINs and PUKs, Ki, Kc, the TMSI and the P-TMSI with its signature. The ICCID and the
 * IMSI are the owner's personal data: don't log them.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/sim.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The card's files as they were last read or written (GSM 11.11 section 10). */
enum sim_item {
	SIM_ITEM_ICCID,
	SIM_ITEM_IMSI,
	SIM_ITEM_PHASE,
	SIM_ITEM_SERVICES,      /* EF-SST */
	SIM_ITEM_OPERATOR,      /* EF-SPN */
	SIM_ITEM_LANGUAGES,     /* EF-LP */
	SIM_ITEM_ADMIN,         /* EF-AD: byte 3 tells the MNC's digits */
	SIM_ITEM_LOCATION,      /* EF-LOCI from byte 5: the area (5), TMSI TIME, the status */
	SIM_ITEM_ROUTING,       /* EF-LOCIGPRS from byte 8: the routing area (6), the status */
	SIM_ITEM_PREFERRED,     /* EF-PLMNsel: 3 bytes each */
	SIM_ITEM_PREFERRED_ACT, /* EF-PLMNwAcT: 5 bytes each */
	SIM_ITEM_FORBIDDEN,     /* EF-FPLMN: 3 bytes each */
	SIM_ITEM_SEARCH,        /* EF-HPLMN: how often the home network is looked for, in 6 minutes */
	SIM_ITEMS
};

/* The files that are lists: how many places are taken. */
enum sim_list {
	SIM_LIST_CONTACTS, /* EF-ADN */
	SIM_LIST_SMS,
	SIM_LIST_FIXED,    /* EF-FDN */
	SIM_LIST_OWN,      /* EF-MSISDN */
	SIM_LIST_SERVICE,  /* EF-SDN */
	SIM_LIST_DIALLED,  /* EF-LND */
	SIM_LISTS
};

struct sim_list_use {
	uint8_t places; /* 0: not known */
	uint8_t read;   /* of them, since the card's start of being read */
	uint8_t used;   /* of those read: a number or a name in it, a message */
	uint8_t unread; /* of SIM_LIST_SMS: received and not read yet */
	bool absent;    /* the card has no such file */
};

enum sim_fault {
	SIM_FAULT_TIMEOUT = 1, /* no answer, or it stopped part-way */
	SIM_FAULT_LINE,        /* an overrun, or out of step */
	SIM_FAULT_STATUS,      /* the card's own word for a fault: 92 40, 6F xx */
	SIM_FAULT_CODE,        /* a PIN or PUK refused: 98 04, 98 40 */
	SIM_FAULT_START,       /* the card did not start: state */
};

#define SIM_FAILURES 16u
struct sim_failure {
	uint32_t at_s;    /* seconds since the phone's start */
	uint16_t file;    /* selected then, or asked for by a SELECT; 0: none */
	uint16_t sw;      /* SIM_FAULT_STATUS, SIM_FAULT_CODE */
	uint8_t fault;    /* enum sim_fault */
	uint8_t ins;
	uint8_t state;    /* SIM_FAULT_START: enum sim_state */
	uint8_t repaired; /* 1: the command went through after a reset of the card; 2: still being repeated,
	                     and not in sim_info.failed yet */
};

/* A status word that is no success, after a command to a file. */
#define SIM_ANSWERS 20u
struct sim_answer {
	uint16_t sw, file;
	uint16_t count;
	uint8_t ins;
};

struct sim_info {
	struct sim_status status; /* the last start, whole */
	uint32_t now_s;           /* seconds since the phone's start, as the times below */

	/* The card */
	bool up;              /* started and answering */
	bool seen;            /* a card has answered since the phone's start */
	bool pin_open;        /* the PIN is off or was accepted: every file can be read */
	bool clock_stopped;   /* now */
	uint8_t have[SIM_ITEMS];    /* the bytes known of each file; 0: none yet */
	uint8_t missing[(SIM_ITEMS + 7) / 8]; /* a bit for each file the card doesn't have */
	uint8_t iccid[10], imsi[9], phase, services[16], operator[17], languages[8], admin[4];
	uint8_t location[7], routing[7], preferred[96], preferred_act[60], forbidden[12], search;
	int8_t contacts_valid; /* EF-ADN isn't invalidated: 0 with fixed dialling on; -1 unknown */
	int8_t barred_valid;   /* the same of EF-BDN: 1 with barred dialling on */
	int8_t usim;           /* 1: EF-DIR names a USIM application first; 0: the card has no EF-DIR; -1 unknown */
	bool directory;        /* the two below are known */
	uint8_t characteristics; /* GSM 11.11 9.2.1: bits 1, 3, 4 the clock stop, bit 8 the PIN off */
	uint8_t codes[4];      /* the status of PIN, PUK, PIN2, PUK2: bit 8 set up, bits 1-4 tries left */
	struct sim_list_use lists[SIM_LISTS];
	uint32_t read_s;       /* when the card last told any of this */

	/* The line, since the phone's start */
	uint32_t commands;     /* every exchange, those of a recovery included */
	uint32_t sent, received; /* bytes */
	uint32_t answered;     /* commands with an answer */
	uint64_t answer_us;    /* all their times together, first byte sent to last received */
	uint32_t slowest_us;
	uint8_t slowest_ins;
	uint16_t slowest_file;
	uint32_t nulls;        /* null bytes: the card asked for more time */
	uint32_t timeouts, line_errors; /* exchanges that ended so */
	uint32_t failed;       /* commands that needed a repeat or had none */
	uint32_t repaired;     /* of them, those that went through after a reset */
	uint32_t troubles;     /* answers 92 40 and 6F xx */
	uint32_t memory_retries; /* 92 0x: the card had to write its memory x times more */
	uint32_t resets_timeout, resets_line; /* resets to repair, by reason */
	uint32_t failed_starts; /* activations without an ATR or a PPS */
	uint32_t parity;       /* bytes with a parity error, which the sender repeats */
	uint32_t overruns;     /* bytes lost in the phone */
	uint32_t clock_stops;
	uint32_t lost;         /* times the card stopped answering for good */
	uint32_t lost_s, back_s; /* the last time it did, and when it answered again; 0: never */
	/* SIM Toolkit */
	uint32_t toolkit_commands, toolkit_messages, refreshes;

	uint32_t other_answers; /* status words that found no place below */
	struct sim_answer answers[SIM_ANSWERS]; /* count 0: free */
	uint32_t failures;     /* all of them; the last SIM_FAILURES are below, the newest first */
	struct sim_failure last[SIM_FAILURES];
};

/* Any thread; never waits for the card. */
void sim_info(struct sim_info *out);

#ifdef __cplusplus
}
#endif
