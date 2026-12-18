/* SPDX-License-Identifier: MIT */
/*
 * The Osmocom code calls exit() on errors it cannot recover from: a configuration file it cannot
 * read, running out of memory, a failed start. On NuttX exit() ends the whole firmware, the
 * screen included. The port wraps exit() and _exit() (--wrap, set by services/telephony's link
 * options): with a hook set it runs instead and must not return; without one the process ends
 * as the code meant it to.
 */
#pragma once

typedef void osmo_exit_hook_t(int status);

void osmo_port_set_exit_hook(osmo_exit_hook_t *hook);
