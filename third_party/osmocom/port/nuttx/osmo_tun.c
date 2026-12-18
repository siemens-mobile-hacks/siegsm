/* SPDX-License-Identifier: MIT */
/*
 * The modem app's TUN device and its network interface on NuttX: what libosmocore's tun.c and
 * netdev.c do on Linux with netlink, over /dev/net/tun and the socket ioctls (SIOCSIFADDR,
 * SIOCSIFFLAGS, SIOCADDRT: the POSIX calls NuttX has, as Linux has them). Replaces the stubs that
 * osmo_port.c had while the NuttX configuration had no network stack.
 *
 * The device is created when the APN starts (osmo_tundev_open: open, TUNSETIFF, non-blocking,
 * registered in the select loop as an osmo_fd with a write queue, as tun.c does it). The network
 * accepts the PDP context: osmo_netdev_add_addr() sets the interface's address and netmask,
 * then the APN FSM brings it "up" (osmo_netdev_ifupdown): IFF_UP, which starts the TUN driver,
 * and the default route through the interface. Down again drops the route and the flag.
 *
 * Threads: the ioctls run on layer23's thread (the FSM); the packets are read and written in
 * its select loop. A write from the loop would deadlock on a packet the loop itself has not
 * read yet (the driver keeps one packet per direction), so writes go through the write queue,
 * which waits for the driver's POLLOUT.
 */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <nuttx/net/ioctl.h>
#include <net/route.h>
#include <nuttx/net/tun.h>

#include <siegsm/l23/osmo_l23_pdp.h>
#include <siegsm/l23/osmo_mem.h>

#include <osmocom/core/linuxlist.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/netdev.h>
#include <osmocom/core/select.h>
#include <osmocom/core/socket.h>
#include <osmocom/core/tun.h>
#include <osmocom/core/utils.h>
#include <osmocom/core/write_queue.h>

#include <talloc.h>

#define TUN_DEV_PATH "/dev/net/tun"
#define TUN_PACKET_MAX 1500

#define LOGTUN(tun, lvl, fmt, args ...) \
	LOGP(DLGLOBAL, lvl, "TUN(%s,if=%s): " fmt, (tun)->name, (tun)->dev_name ? : "", ## args)

struct osmo_netdev {
	char *name;
	void *priv_data;
	unsigned int ifindex;
	char *dev_name;
	char *netns_name;
	bool registered;
	osmo_netdev_ifupdown_ind_cb_t ifupdown_ind_cb;
	osmo_netdev_dev_name_chg_cb_t dev_name_chg_cb;
	osmo_netdev_mtu_chg_cb_t mtu_chg_cb;
};

struct osmo_tundev {
	char *name;
	struct osmo_netdev *netdev;
	unsigned int ifindex;
	char *dev_name;
	bool dev_name_dynamic;
	struct osmo_wqueue wqueue;
	char *netns_name;
	void *priv_data;
	osmo_tundev_data_ind_cb_t data_ind_cb;
	bool opened;
};

/* --- ioctls --------------------------------------------------------------------------------- */

/* One datagram socket for every interface ioctl, as Linux's ip(8) does. */
static int ioctl_fd = -1;

static int ioctl_socket(void) {
	if (ioctl_fd < 0)
		ioctl_fd = socket(AF_INET, SOCK_DGRAM, 0);
	return ioctl_fd;
}

static int if_ioctl(int cmd, struct ifreq *ifr) {
	int fd = ioctl_socket();

	if (fd < 0)
		return -ENODEV;
	return ioctl(fd, cmd, (unsigned long)(uintptr_t)ifr) < 0 ? -errno : 0;
}

static int if_ioctl_named(int cmd, const char *name, struct ifreq *ifr) {
	memset(ifr, 0, sizeof(*ifr));
	osmo_strlcpy(ifr->ifr_name, name, IFNAMSIZ);
	return if_ioctl(cmd, ifr);
}

static in_addr_t prefix_to_mask(uint8_t prefixlen) {
	return prefixlen == 0 ? 0 : htonl(~0u << (32 - prefixlen));
}

static bool same_addr(const struct osmo_sockaddr *a, const struct osmo_sockaddr *b) {
	return a->u.sa.sa_family == b->u.sa.sa_family &&
	       (a->u.sa.sa_family != AF_INET ||
	        a->u.sin.sin_addr.s_addr == b->u.sin.sin_addr.s_addr);
}

/* The interface's address, or 0 when it has none. */
static in_addr_t dev_address(const char *name) {
	struct ifreq ifr;

	if (if_ioctl_named(SIOCGIFADDR, name, &ifr) < 0 || ifr.ifr_addr.sa_family != AF_INET)
		return 0;
	return ((const struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
}

/* Adds (or removes, with add false) a route through the interface: the gateway is the
 * interface's own address, since a TUN has no link layer and the stack looks the gateway up
 * among its interfaces. */
static int default_route(const char *name, in_addr_t gateway, bool add) {
	struct rtentry rt;

	memset(&rt, 0, sizeof(rt));
	((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
	((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
	((struct sockaddr_in *)&rt.rt_gateway)->sin_addr.s_addr = gateway;
	((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
	rt.rt_dev = (char *)name;
	return ioctl(ioctl_socket(), add ? SIOCADDRT : SIOCDELRT, (unsigned long)(uintptr_t)&rt) < 0 ?
		       -errno : 0;
}

/* --- packets -------------------------------------------------------------------------------- */

/* A new pkt arrived from the tun device, dispatch it to the API user. While the stack's memory is
 * short (osmo_mem.c) the packet is read and dropped, as a full link drops it: the stack's
 * reserve is for what it has under way, not for new load, and TCP sends again. */
static int tundev_decaps(struct osmo_tundev *tundev)
{
	static uint8_t sink[TUN_PACKET_MAX];
	static unsigned long dropped;
	struct msgb *msg;
	int rc;

	msg = osmo_mem_short() ? NULL : msgb_alloc(TUN_PACKET_MAX, "tundev_rx");
	if (!msg) {
		rc = read(tundev->wqueue.bfd.fd, sink, sizeof(sink));
		if (rc > 0 && dropped++ % 100 == 0)
			LOGTUN(tundev, LOGL_NOTICE, "memory short: uplink packet dropped (%lu)\n", dropped);
		return rc > 0 ? 0 : -1;
	}

	if ((rc = read(tundev->wqueue.bfd.fd, msgb_data(msg), TUN_PACKET_MAX)) <= 0) {
		LOGTUN(tundev, LOGL_ERROR, "read() failed: %s (%d)\n", strerror(errno), errno);
		msgb_free(msg);
		return -1;
	}
	msgb_put(msg, rc);

	if (tundev->data_ind_cb)
		return tundev->data_ind_cb(tundev, msg);

	msgb_free(msg);
	return 0;
}

/* callback for tun device osmocom select loop integration */
static int tundev_read_cb(struct osmo_fd *fd)
{
	struct osmo_tundev *tundev = fd->data;
	return tundev_decaps(tundev);
}

/* callback for tun device osmocom select loop integration */
static int tundev_write_cb(struct osmo_fd *fd, struct msgb *msg)
{
	struct osmo_tundev *tundev = fd->data;
	size_t pkt_len = msgb_length(msg);

	int rc;
	rc = write(tundev->wqueue.bfd.fd, msgb_data(msg), pkt_len);
	if (rc < 0)
		LOGTUN(tundev, LOGL_ERROR, "write() failed: %s (%d)\n", strerror(errno), errno);
	else if (rc < pkt_len)
		LOGTUN(tundev, LOGL_ERROR, "short write() %d < %zu\n", rc, pkt_len);
	return rc;
}

/* --- osmo_netdev ---------------------------------------------------------------------------- */

struct osmo_netdev *osmo_netdev_alloc(void *ctx, const char *name)
{
	struct osmo_netdev *netdev;

	netdev = talloc_zero(ctx, struct osmo_netdev);
	if (!netdev)
		return NULL;
	netdev->name = talloc_strdup(netdev, name);
	if (!netdev->name) {
		talloc_free(netdev);
		return NULL;
	}
	return netdev;
}

void osmo_netdev_free(struct osmo_netdev *netdev)
{
	if (!netdev)
		return;
	if (osmo_netdev_is_registered(netdev))
		osmo_netdev_unregister(netdev);
	talloc_free(netdev);
}

int osmo_netdev_register(struct osmo_netdev *netdev)
{
	if (netdev->registered)
		return -EALREADY;
	/* The interface is the tundev's: its name is known there, not by an index. */
	if (!netdev->dev_name)
		return -ENODEV;
	netdev->registered = true;
	return 0;
}

int osmo_netdev_unregister(struct osmo_netdev *netdev)
{
	if (!netdev->registered)
		return -EALREADY;
	netdev->registered = false;
	return 0;
}

bool osmo_netdev_is_registered(struct osmo_netdev *netdev)
{
	return netdev->registered;
}

const char *osmo_netdev_get_name(const struct osmo_netdev *netdev)
{
	return netdev->name;
}

void osmo_netdev_set_priv_data(struct osmo_netdev *netdev, void *priv_data)
{
	netdev->priv_data = priv_data;
}

void *osmo_netdev_get_priv_data(struct osmo_netdev *netdev)
{
	return netdev->priv_data;
}

int osmo_netdev_set_ifindex(struct osmo_netdev *netdev, unsigned int ifindex)
{
	if (netdev->registered)
		return -EALREADY;
	netdev->ifindex = ifindex;
	return 0;
}

unsigned int osmo_netdev_get_ifindex(const struct osmo_netdev *netdev)
{
	return netdev->ifindex;
}

const char *osmo_netdev_get_dev_name(const struct osmo_netdev *netdev)
{
	return netdev->dev_name;
}

int osmo_netdev_set_netns_name(struct osmo_netdev *netdev, const char *netns_name)
{
	if (netdev->registered)
		return -EALREADY;
	osmo_talloc_replace_string(netdev, &netdev->netns_name, netns_name);
	return 0;
}

const char *osmo_netdev_get_netns_name(const struct osmo_netdev *netdev)
{
	return netdev->netns_name;
}

int osmo_netdev_set_mtu(struct osmo_netdev *netdev, uint32_t mtu)
{
	struct ifreq ifr;

	if (!netdev->registered || !netdev->dev_name)
		return -ENODEV;
	if_ioctl_named(SIOCSIFMTU, netdev->dev_name, &ifr);
	ifr.ifr_mtu = (int)mtu;
	return if_ioctl(SIOCSIFMTU, &ifr);
}

void osmo_netdev_set_ifupdown_ind_cb(struct osmo_netdev *netdev, osmo_netdev_ifupdown_ind_cb_t cb)
{
	netdev->ifupdown_ind_cb = cb;
}

void osmo_netdev_set_dev_name_chg_cb(struct osmo_netdev *netdev, osmo_netdev_dev_name_chg_cb_t cb)
{
	netdev->dev_name_chg_cb = cb;
}

void osmo_netdev_set_mtu_chg_cb(struct osmo_netdev *netdev, osmo_netdev_mtu_chg_cb_t cb)
{
	netdev->mtu_chg_cb = cb;
}

int osmo_netdev_add_addr(struct osmo_netdev *netdev, const struct osmo_sockaddr *addr, uint8_t prefixlen)
{
	struct ifreq ifr;
	int rc;

	if (!netdev->registered || !netdev->dev_name)
		return -ENODEV;
	if (addr->u.sa.sa_family != AF_INET) {
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): only IPv4 addresses are supported\n", netdev->name);
		return -EAFNOSUPPORT;
	}
	if_ioctl_named(SIOCGIFADDR, netdev->dev_name, &ifr);
	if (!same_addr((const struct osmo_sockaddr *)&ifr.ifr_addr, addr)) {
		memcpy(&ifr.ifr_addr, &addr->u.sa, sizeof(ifr.ifr_addr));
		rc = if_ioctl(SIOCSIFADDR, &ifr);
		if (rc < 0) {
			LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): SIOCSIFADDR failed: %d\n", netdev->name, -rc);
			return rc;
		}
	}
	if_ioctl_named(SIOCGIFNETMASK, netdev->dev_name, &ifr);
	if (((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr != prefix_to_mask(prefixlen)) {
		((struct sockaddr_in *)&ifr.ifr_addr)->sin_family = AF_INET;
		((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr = prefix_to_mask(prefixlen);
		rc = if_ioctl(SIOCSIFNETMASK, &ifr);
		if (rc < 0) {
			LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): SIOCSIFNETMASK failed: %d\n", netdev->name, -rc);
			return rc;
		}
	}
	LOGP(DLGLOBAL, LOGL_NOTICE, "TUN(%s,if=%s): address set, /%u\n", netdev->name, netdev->dev_name,
	     prefixlen);
	return 0;
}

int osmo_netdev_del_addr(struct osmo_netdev *netdev, const struct osmo_sockaddr *addr, uint8_t prefixlen)
{
	struct ifreq ifr;

	(void)addr;
	(void)prefixlen;
	if (!netdev->registered || !netdev->dev_name)
		return -ENODEV;
	/* SIOCDIFADDR drops the interface's one IPv4 address. */
	return if_ioctl_named(SIOCDIFADDR, netdev->dev_name, &ifr);
}

int osmo_netdev_add_route(struct osmo_netdev *netdev, const struct osmo_sockaddr *dst_addr,
			  uint8_t dst_prefixlen, const struct osmo_sockaddr *gw_addr)
{
	struct rtentry rt;
	in_addr_t gw;

	if (!netdev->registered || !netdev->dev_name)
		return -ENODEV;
	if (dst_addr->u.sa.sa_family != AF_INET)
		return -EAFNOSUPPORT;
	gw = gw_addr ? gw_addr->u.sin.sin_addr.s_addr : dev_address(netdev->dev_name);
	memset(&rt, 0, sizeof(rt));
	((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
	((struct sockaddr_in *)&rt.rt_dst)->sin_addr.s_addr = dst_addr->u.sin.sin_addr.s_addr;
	((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
	((struct sockaddr_in *)&rt.rt_gateway)->sin_addr.s_addr = gw;
	((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
	((struct sockaddr_in *)&rt.rt_genmask)->sin_addr.s_addr = prefix_to_mask(dst_prefixlen);
	rt.rt_dev = netdev->dev_name;
	return ioctl(ioctl_socket(), SIOCADDRT, (unsigned long)(uintptr_t)&rt) < 0 ? -errno : 0;
}

int osmo_netdev_ifupdown(struct osmo_netdev *netdev, bool ifupdown)
{
	struct ifreq ifr;
	in_addr_t addr;
	int rc;

	if (!netdev->registered || !netdev->dev_name) {
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN: the netdev is not registered (no name)\n");
		return -ENODEV;
	}
	rc = if_ioctl_named(SIOCGIFFLAGS, netdev->dev_name, &ifr);
	if (rc < 0) {
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): SIOCGIFFLAGS failed: %d\n", netdev->dev_name, -rc);
		return rc;
	}
	/* Already in the state asked for: the default route is still made sure of when up (the
	 * interface may have come up with its address, before the APN FSM asked). */
	if (!!(ifr.ifr_flags & IFF_UP) == ifupdown && !ifupdown)
		return 0;
	if (!!(ifr.ifr_flags & IFF_UP) == ifupdown)
		goto route;
	/* Down: the route first, while the interface still has its address. */
	if (!ifupdown)
		default_route(netdev->dev_name, dev_address(netdev->dev_name), false);
	if (ifupdown)
		ifr.ifr_flags |= IFF_UP;
	else
		ifr.ifr_flags &= ~IFF_UP;
	rc = if_ioctl(SIOCSIFFLAGS, &ifr);
	if (rc < 0) {
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): SIOCSIFFLAGS failed: %d\n", netdev->dev_name, -rc);
		return rc;
	}
route:
	LOGP(DLGLOBAL, LOGL_NOTICE, "TUN(%s,if=%s): link %s\n", netdev->name, netdev->dev_name,
	     ifupdown ? "UP" : "DOWN");
	if (netdev->ifupdown_ind_cb)
		netdev->ifupdown_ind_cb(netdev, ifupdown);
	if (!ifupdown)
		return 0;
	/* Up: the default route, so that every address the interfaces don't own goes to the
	 * network behind the PDP context. An older one goes first (the table has no update). */
	addr = dev_address(netdev->dev_name);
	if (!addr) {
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): no address to route through\n", netdev->dev_name);
		return -EADDRNOTAVAIL;
	}
	default_route(netdev->dev_name, addr, false);
	rc = default_route(netdev->dev_name, addr, true);
	if (rc < 0)
		LOGP(DLGLOBAL, LOGL_ERROR, "TUN(%s): SIOCADDRT failed: %d\n", netdev->dev_name, -rc);
	/* The network's DNS servers for the context (the resolver has none before), and the
	 * SNDCP's segment size for the cell (l23_pdp.c). */
	osmo_l23_pdp_dns();
	osmo_l23_pdp_sndcp();
	return rc;
}

/* --- osmo_tundev ---------------------------------------------------------------------------- */

struct osmo_tundev *osmo_tundev_alloc(void *ctx, const char *name)
{
	struct osmo_tundev *tundev;

	tundev = talloc_zero(ctx, struct osmo_tundev);
	if (!tundev)
		return NULL;

	tundev->netdev = osmo_netdev_alloc(tundev, name);
	if (!tundev->netdev) {
		talloc_free(tundev);
		return NULL;
	}
	osmo_netdev_set_priv_data(tundev->netdev, tundev);

	tundev->name = talloc_strdup(tundev, name);
	if (!tundev->name) {
		osmo_netdev_free(tundev->netdev);
		talloc_free(tundev);
		return NULL;
	}
	osmo_wqueue_init(&tundev->wqueue, 1000);
	osmo_fd_setup(&tundev->wqueue.bfd, -1, OSMO_FD_READ, osmo_wqueue_bfd_cb, tundev, 0);
	tundev->wqueue.read_cb = tundev_read_cb;
	tundev->wqueue.write_cb = tundev_write_cb;

	return tundev;
}

void osmo_tundev_free(struct osmo_tundev *tundev)
{
	if (!tundev)
		return;
	osmo_tundev_close(tundev);
	osmo_netdev_free(tundev->netdev);
	talloc_free(tundev);
}

/* Open and configure fd of the tunnel device: returns the fd, or a negative errno. */
static int tundev_open_fd(struct osmo_tundev *tundev)
{
	struct ifreq ifr;
	int fd, rc, flags;

	fd = open(TUN_DEV_PATH, O_RDWR);
	if (fd < 0) {
		LOGTUN(tundev, LOGL_ERROR, "Cannot open " TUN_DEV_PATH ": %s\n", strerror(errno));
		return -ENODEV;
	}

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	if (tundev->dev_name)
		osmo_strlcpy(ifr.ifr_name, tundev->dev_name, IFNAMSIZ);

	rc = ioctl(fd, TUNSETIFF, (void *)&ifr) < 0 ? -errno : 0;
	if (rc < 0) {
		LOGTUN(tundev, LOGL_ERROR, "TUNSETIFF failed: %s (%d)\n", strerror(-rc), -rc);
		goto close_ret;
	}

	/* Read name back from device */
	ifr.ifr_name[IFNAMSIZ - 1] = '\0';
	if (!tundev->dev_name) {
		tundev->dev_name = talloc_strdup(tundev, ifr.ifr_name);
		tundev->dev_name_dynamic = true;
	}
	/* NuttX has no interface indices; the name tells the device apart. */
	tundev->ifindex = 0;

	flags = fcntl(fd, F_GETFL);
	if (flags < 0) {
		rc = -errno;
		goto close_ret;
	}
	rc = fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	if (rc < 0) {
		rc = -errno;
		goto close_ret;
	}
	LOGTUN(tundev, LOGL_INFO, "TUN device created\n");
	return fd;

close_ret:
	close(fd);
	return rc;
}

int osmo_tundev_open(struct osmo_tundev *tundev)
{
	int rc;

	if (tundev->opened)
		return -EALREADY;

	tundev->wqueue.bfd.fd = tundev_open_fd(tundev);
	if (tundev->wqueue.bfd.fd < 0) {
		LOGTUN(tundev, LOGL_ERROR, "Cannot open TUN device: %s\n", strerror(-tundev->wqueue.bfd.fd));
		return -ENODEV;
	}

	rc = osmo_netdev_set_netns_name(tundev->netdev, tundev->netns_name);
	if (rc < 0)
		goto err_close_tun;
	rc = osmo_netdev_set_ifindex(tundev->netdev, tundev->ifindex);
	if (rc < 0)
		goto err_close_tun;
	osmo_talloc_replace_string(tundev->netdev, &tundev->netdev->dev_name, tundev->dev_name);

	rc = osmo_netdev_register(tundev->netdev);
	if (rc < 0)
		goto err_close_tun;

	rc = osmo_fd_register(&tundev->wqueue.bfd);
	if (rc < 0)
		goto err_unregister_netdev;

	tundev->opened = true;
	return 0;

err_unregister_netdev:
	osmo_netdev_unregister(tundev->netdev);
err_close_tun:
	close(tundev->wqueue.bfd.fd);
	tundev->wqueue.bfd.fd = -1;
	return rc;
}

int osmo_tundev_close(struct osmo_tundev *tundev)
{
	if (!tundev->opened)
		return -EALREADY;

	osmo_wqueue_clear(&tundev->wqueue);
	if (tundev->wqueue.bfd.fd != -1) {
		osmo_fd_unregister(&tundev->wqueue.bfd);
		close(tundev->wqueue.bfd.fd);
		tundev->wqueue.bfd.fd = -1;
	}

	osmo_netdev_unregister(tundev->netdev);
	if (tundev->dev_name_dynamic) {
		TALLOC_FREE(tundev->dev_name);
		tundev->dev_name_dynamic = false;
	}
	tundev->opened = false;
	return 0;
}

bool osmo_tundev_is_open(struct osmo_tundev *tundev)
{
	return tundev->opened;
}

void osmo_tundev_set_priv_data(struct osmo_tundev *tundev, void *priv_data)
{
	tundev->priv_data = priv_data;
}

void *osmo_tundev_get_priv_data(struct osmo_tundev *tundev)
{
	return tundev->priv_data;
}

void osmo_tundev_set_data_ind_cb(struct osmo_tundev *tundev, osmo_tundev_data_ind_cb_t data_ind_cb)
{
	tundev->data_ind_cb = data_ind_cb;
}

const char *osmo_tundev_get_name(const struct osmo_tundev *tundev)
{
	return tundev->name;
}

int osmo_tundev_get_fd(const struct osmo_tundev *tundev)
{
	return tundev->wqueue.bfd.fd;
}

int osmo_tundev_set_dev_name(struct osmo_tundev *tundev, const char *dev_name)
{
	if (tundev->opened)
		return -EALREADY;
	osmo_talloc_replace_string(tundev, &tundev->dev_name, dev_name);
	tundev->dev_name_dynamic = false;
	return 0;
}

const char *osmo_tundev_get_dev_name(const struct osmo_tundev *tundev)
{
	return tundev->dev_name;
}

int osmo_tundev_set_netns_name(struct osmo_tundev *tundev, const char *netns_name)
{
	if (tundev->opened)
		return -EALREADY;
	osmo_talloc_replace_string(tundev, &tundev->netns_name, netns_name);
	return 0;
}

const char *osmo_tundev_get_netns_name(const struct osmo_tundev *tundev)
{
	return tundev->netns_name;
}

struct osmo_netdev *osmo_tundev_get_netdev(struct osmo_tundev *tundev)
{
	return tundev->netdev;
}

/* While the stack's memory is short, at most this many packets wait for the TUN (the queue takes
 * 1000 otherwise, more than the reserve holds). */
#define TUN_QUEUE_SHORT 8

int osmo_tundev_send(struct osmo_tundev *tundev, struct msgb *msg)
{
	int rc;

	OSMO_ASSERT(tundev);
	if (osmo_mem_short() && tundev->wqueue.current_length >= TUN_QUEUE_SHORT) {
		msgb_free(msg);
		return -ENOMEM;
	}
	rc = osmo_wqueue_enqueue(&tundev->wqueue, msg);
	if (rc < 0) {
		LOGTUN(tundev, LOGL_ERROR, "Failed to enqueue the packet\n");
		msgb_free(msg);
		return rc;
	}
	return rc;
}
