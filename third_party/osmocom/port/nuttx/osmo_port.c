/* SPDX-License-Identifier: MIT */
/*
 * FW89's stand-ins for the parts of libosmocore that the NuttX build leaves out (S8.3, listed in
 * doc/spikes/S8.3-osmocom.md, "Linux dependencies"):
 *
 *   socket.c            osmo_sock_*: fail with -ENOTSUP (the address helpers the modem uses
 *                       are kept). The users are optional: GSMTAP, the MNCC and TCH data
 *                       sockets, SAP (remote SIM), statsd. POSIX sockets themselves are
 *                       NuttX's (net.defconfig), as the modem's TUN is (osmo_tun.c).
 *   telnet_interface.c  no telnet VTY. The configuration file is still read through the VTY,
 *                       whose command tables are freed once it is read.
 *   stats_tcp.c         no TCP statistics.
 *   backtrace.c         no backtraces.
 *   cpu_sched_vty.c     no CPU affinity on one core.
 *   talloc_ctx_vty.c    no talloc report commands (they need <regex.h>).
 *
 * The app's logging set-up (osmo_init_logging2) goes through osmo_port_init_logging(), which
 * makes the stderr target's lines plain for the serial console: no colours, no source file and
 * line, the category's name instead of its number.
 *
 * It also keeps the plain getopt variables of osmo_nuttx.h in step with NuttX's, and gives
 * osmo_daemonize() a getppid() (NuttX has it only with CONFIG_SCHED_HAVE_PARENT).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <malloc.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <osmocom/core/application.h>
#include <osmocom/core/backtrace.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/socket.h>
#include <osmocom/core/stats_tcp.h>
#include <osmocom/core/talloc.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/cpu_sched_vty.h>
#include <osmocom/vty/misc.h>
#include <osmocom/vty/telnet_interface.h>
#include <osmocom/vty/vty.h>

#include <siegsm/l23/osmo_exit.h>

/* --- exit (api/osmo_exit.h) ---------------------------------------------------------------- */
static osmo_exit_hook_t *exit_hook;

void osmo_port_set_exit_hook(osmo_exit_hook_t *hook) {
	exit_hook = hook;
}

__attribute__((noreturn)) void __real_exit(int status);
__attribute__((noreturn)) void __real__exit(int status);

__attribute__((noreturn)) void __wrap_exit(int status) {
	if (exit_hook)
		exit_hook(status);
	__real_exit(status);
}

__attribute__((noreturn)) void __wrap__exit(int status) {
	if (exit_hook)
		exit_hook(status);
	__real__exit(status);
}

/* --- getopt --------------------------------------------------------------------------------- */
char *optarg;
int optind = 1, opterr = 1, optopt;

#undef getopt_long
int osmo_port_getopt_long(int argc, char *const argv[], const char *optstring,
	const struct option *longopts, int *longindex)
{
	int c;

	*getoptindp() = optind;
	*getopterrp() = opterr;
	c = getopt_long(argc, argv, optstring, longopts, longindex);
	optarg = *getoptargp();
	optind = *getoptindp();
	optopt = *getoptoptp();
	return c;
}

pid_t getppid(void)
{
	return 0;
}

/* --- socket.c ------------------------------------------------------------------------------- */
int osmo_sock_init(uint16_t family, uint16_t type, uint8_t proto, const char *host,
	uint16_t port, unsigned int flags)
{
	return -ENOTSUP;
}

int osmo_sock_init2(uint16_t family, uint16_t type, uint8_t proto, const char *local_host,
	uint16_t local_port, const char *remote_host, uint16_t remote_port, unsigned int flags)
{
	return -ENOTSUP;
}

int osmo_sock_init_sa(struct sockaddr *ss, uint16_t type, uint8_t proto, unsigned int flags)
{
	return -ENOTSUP;
}

int osmo_sock_unix_init_ofd(struct osmo_fd *ofd, uint16_t type, uint8_t proto,
	const char *socket_path, unsigned int flags)
{
	return -ENOTSUP;
}

int osmo_sockaddr_is_local(struct sockaddr *addr, unsigned int addrlen)
{
	return 0;
}

const char *osmo_sockaddr_ntop(const struct sockaddr *sa, char *dst)
{
	const struct osmo_sockaddr *a = (const struct osmo_sockaddr *)sa;
	const void *bin = a->u.sa.sa_family == AF_INET6 ? (const void *)&a->u.sin6.sin6_addr :
							   (const void *)&a->u.sin.sin_addr;

	return inet_ntop(a->u.sa.sa_family, bin, dst, INET6_ADDRSTRLEN);
}

int osmo_sockaddr_is_any(const struct osmo_sockaddr *addr)
{
	static const uint8_t zero[16];

	switch (addr->u.sa.sa_family) {
	case AF_UNSPEC:
		/* Layer 23 requests dynamic PDP allocation with a zeroed sockaddr. */
		return 1;
	case AF_INET:
		return addr->u.sin.sin_addr.s_addr == 0;
	case AF_INET6:
		return memcmp(&addr->u.sin6.sin6_addr, zero, sizeof(zero)) == 0;
	default:
		return 0;
	}
}

int osmo_sock_get_nonblock(int fd)
{
	return -ENOTSUP;
}

int osmo_sock_set_nonblock(int fd, int on)
{
	return -ENOTSUP;
}

/* --- telnet_interface.c ---------------------------------------------------------------------- */
LLIST_HEAD(active_connections);

/* libosmocore's globals that point into the "vty" context, not in its headers. */
extern vector cmdvec;
extern struct host host;
extern char *vty_cwd;

/* The app's main() calls this right after reading its configuration file. Without telnet nothing
 * reads the command tables again (FW89 edits the file as text, services/telephony), so the whole
 * "vty" context goes: about 700 KB in 10,000 talloc blocks (doc/video.md, "The VTY's tables"). */
static void vty_tables_free(void)
{
	if (!tall_vty_ctx)
		return;
	size_t blocks = talloc_total_blocks(tall_vty_ctx);
	size_t used = (size_t)mallinfo().uordblks;

	talloc_free(tall_vty_ctx);
	tall_vty_ctx = tall_vty_cmd_ctx = tall_vty_vec_ctx = NULL;
	cmdvec = NULL;
	vty_cwd = NULL;
	host.name = host.password = host.password_encrypt = NULL;
	host.enable = host.enable_encrypt = host.logfile = host.config = host.motdfile = NULL;
	printf("osmo: vty tables freed, %zu bytes of heap in %zu blocks\n",
	       used - (size_t)mallinfo().uordblks, blocks);
}

int telnet_init_default(void *tall_ctx, void *priv, int default_port)
{
	vty_tables_free();
	return 0;
}

void telnet_exit(void)
{
}

void vty_event(enum event event, int sock, struct vty *vty)
{
}

/* --- stats_tcp.c ---------------------------------------------------------------------------- */
static struct osmo_tcp_stats_config tcp_stats_config = {
	.interval = TCP_STATS_DEFAULT_INTERVAL,
	.batch_size = TCP_STATS_DEFAULT_BATCH_SIZE,
};
struct osmo_tcp_stats_config *osmo_tcp_stats_config = &tcp_stats_config;

int osmo_stats_tcp_osmo_fd_unregister(const struct osmo_fd *fd)
{
	return 0;
}

int osmo_stats_tcp_set_interval(int interval)
{
	tcp_stats_config.interval = interval;
	return 0;
}

/* --- backtrace.c ----------------------------------------------------------------------------- */
void osmo_generate_backtrace(void)
{
}

void osmo_log_backtrace(int subsys, int level)
{
}

/* --- cpu_sched_vty.c ------------------------------------------------------------------------- */
int osmo_cpu_sched_vty_init(void *tall_ctx)
{
	return 0;
}

/* --- talloc_ctx_vty.c ----------------------------------------------------------------------- */
void osmo_talloc_vty_add_cmds(void)
{
}

/* --- logging (the app's osmo_init_logging2) ------------------------------------------------- */
int osmo_port_init_logging(void *ctx, const struct log_info *info);

int osmo_port_init_logging(void *ctx, const struct log_info *info)
{
	int rc = osmo_init_logging2(ctx, info);

	if (rc == 0 && osmo_stderr_target) {
		log_set_use_color(osmo_stderr_target, 0);
		log_set_print_filename2(osmo_stderr_target, LOG_FILENAME_NONE);
		log_set_print_category_hex(osmo_stderr_target, 0);
		log_set_print_category(osmo_stderr_target, 1);
		log_set_print_level(osmo_stderr_target, 1);
	}
	return rc;
}
