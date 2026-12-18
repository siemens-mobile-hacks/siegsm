/* SPDX-License-Identifier: MIT */
/*
 * The Osmocom code calls exit() on errors it cannot recover from: a configuration file it cannot
 * read, running out of memory, a failed start. In a firmware exit() ends everything, not only the
 * stack. The siegsm target wraps exit() and _exit() (-Wl,--wrap in its link options): with a hook
 * set it runs instead and must not return; without one the process ends as the code meant it to.
 */
#pragma once

typedef void osmo_exit_hook_t(int status);

void osmo_port_set_exit_hook(osmo_exit_hook_t *hook);
