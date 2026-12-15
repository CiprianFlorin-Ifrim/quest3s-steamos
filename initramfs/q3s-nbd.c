// Minimal NBD client for the Quest 3S init: connect to an NBD server, negotiate one export with the
// fixed newstyle handshake (NBD_OPT_EXPORT_NAME), then hand the socket to the kernel NBD driver.
//
// Usage: q3s-nbd <host> <port> <export> <device>      e.g. q3s-nbd 10.42.0.2 10809 rootfs /dev/nbd0
//        q3s-nbd --watch <host> <port> <export> <device>
//
// The socket goes to the kernel through the NBD driver's generic netlink interface (NBD_CMD_CONNECT), as nbd-client
// does it, and the program exits: the kernel holds the connection, and no process has to stay. The old ioctl way kept
// a process in NBD_DO_IT, and any signal to it ended the connection: systemd's shutdown stops every process with
// kill(-1, SIGSTOP) before it spares the storage daemons, so the home lost its connection with writes pending and its
// journal aborted. The export is attached read only when the server says so (the kernel reads the server flags).
//
// Reconnection (task 38.6): the USB link can drop for a while (NetworkManager's sleep removed its address on
// 2026-12-15), and the Mac's server then drops the client. The socket now notices a dead peer within seconds (TCP
// keepalive and a user timeout), and the device is attached with a dead-connection timeout, so the kernel keeps the
// requests instead of failing them. --watch stays running (the init starts one per device before switch_root; it
// needs no files, so a stalled root does not stop it): on the driver's NBD_CMD_LINK_DEAD notice for its device it
// makes a new connection and hands it over with NBD_CMD_RECONFIGURE, retrying every second until the server answers.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/nbd-netlink.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define NBD_FLAG_FIXED_NEWSTYLE (1 << 0)
#define NBD_FLAG_NO_ZEROES (1 << 1)
#define NBD_FLAG_C_FIXED_NEWSTYLE (1 << 0)
#define NBD_FLAG_C_NO_ZEROES (1 << 1)
#define NBD_OPT_EXPORT_NAME 1
#define NBD_FLAG_READ_ONLY_TX (1 << 1)
// How long the kernel keeps requests of a dead connection waiting for --watch to hand over a new one. A root or home
// that fails its requests is lost anyway, so this is long; a shutdown with the Mac gone waits this long at most.
#define DEAD_CONN_TIMEOUT_S 3600

static int read_all(int fd, void *buf, size_t n) {
  uint8_t *p = buf;
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r <= 0) return -1;
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = buf;
  while (n > 0) {
    ssize_t r = write(fd, p, n);
    if (r <= 0) return -1;
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static uint64_t be64(const uint8_t *b) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v = (v << 8) | b[i];
  return v;
}

// Generic netlink: one request and its answer on a NETLINK_GENERIC socket. Attributes are built in place.
struct nlreq {
  struct nlmsghdr n;
  struct genlmsghdr g;
  uint8_t buf[256];
};

static struct nlattr *nla_put(struct nlreq *r, uint16_t type, const void *data, uint16_t len) {
  struct nlattr *a = (struct nlattr *)((uint8_t *)r + NLMSG_ALIGN(r->n.nlmsg_len));
  a->nla_type = type;
  a->nla_len = (uint16_t)(NLA_HDRLEN + len);
  if (len) memcpy((uint8_t *)a + NLA_HDRLEN, data, len);
  r->n.nlmsg_len = NLMSG_ALIGN(r->n.nlmsg_len) + NLA_ALIGN(a->nla_len);
  return a;
}

static void nla_end(struct nlreq *r, struct nlattr *nest) {
  nest->nla_len = (uint16_t)((uint8_t *)r + r->n.nlmsg_len - (uint8_t *)nest);
}

// Send the request; on success copy the answer into ans (when given) and return its length, else -1.
static int nl_talk(int fd, struct nlreq *r, uint8_t *ans, size_t anslen) {
  static uint32_t seq;
  r->n.nlmsg_seq = ++seq;
  if (send(fd, r, r->n.nlmsg_len, 0) < 0) { perror("q3s-nbd: netlink send"); return -1; }
  uint8_t buf[4096];
  ssize_t n = recv(fd, buf, sizeof(buf), 0);
  if (n < (ssize_t)sizeof(struct nlmsghdr)) { perror("q3s-nbd: netlink recv"); return -1; }
  struct nlmsghdr *h = (struct nlmsghdr *)buf;
  if (h->nlmsg_type == NLMSG_ERROR) {
    struct nlmsgerr *e = NLMSG_DATA(h);
    if (e->error == 0) return 0;
    fprintf(stderr, "q3s-nbd: netlink: %s\n", strerror(-e->error));
    return -1;
  }
  if (ans) memcpy(ans, buf, (size_t)n < anslen ? (size_t)n : anslen);
  return (int)n;
}

// The NBD driver's generic netlink family id, or -1; with mcast, also its multicast group's id (or -1).
static int nbd_family(int fd, int *mcast) {
  struct nlreq r = {0};
  r.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
  r.n.nlmsg_type = GENL_ID_CTRL;
  r.n.nlmsg_flags = NLM_F_REQUEST;
  r.g.cmd = CTRL_CMD_GETFAMILY;
  r.g.version = 1;
  nla_put(&r, CTRL_ATTR_FAMILY_NAME, NBD_GENL_FAMILY_NAME, sizeof(NBD_GENL_FAMILY_NAME));
  uint8_t ans[4096];
  int n = nl_talk(fd, &r, ans, sizeof(ans));
  if (n <= 0) return -1;
  struct nlmsghdr *h = (struct nlmsghdr *)ans;
  int family = -1, end = (int)h->nlmsg_len < n ? (int)h->nlmsg_len : n;
  if (mcast) *mcast = -1;
  for (int off = NLMSG_LENGTH(GENL_HDRLEN); off + NLA_HDRLEN <= end;) {
    struct nlattr *a = (struct nlattr *)(ans + off);
    if (a->nla_len < NLA_HDRLEN || off + a->nla_len > end) break;
    if ((a->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_FAMILY_ID) family = *(uint16_t *)((uint8_t *)a + NLA_HDRLEN);
    if ((a->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_MCAST_GROUPS && mcast) {
      // Nested: one nest per group, each with CTRL_ATTR_MCAST_GRP_NAME and CTRL_ATTR_MCAST_GRP_ID.
      for (int g = off + NLA_HDRLEN; g + NLA_HDRLEN <= off + a->nla_len;) {
        struct nlattr *grp = (struct nlattr *)(ans + g);
        if (grp->nla_len < NLA_HDRLEN) break;
        int id = -1, named = 0;
        for (int f = g + NLA_HDRLEN; f + NLA_HDRLEN <= g + grp->nla_len;) {
          struct nlattr *fa = (struct nlattr *)(ans + f);
          if (fa->nla_len < NLA_HDRLEN) break;
          if ((fa->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_MCAST_GRP_ID) id = (int)*(uint32_t *)((uint8_t *)fa + NLA_HDRLEN);
          if ((fa->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_MCAST_GRP_NAME &&
              !strcmp((char *)fa + NLA_HDRLEN, NBD_GENL_MCAST_GROUP_NAME))
            named = 1;
          f += NLA_ALIGN(fa->nla_len);
        }
        if (named) *mcast = id;
        g += NLA_ALIGN(grp->nla_len);
      }
    }
    off += NLA_ALIGN(a->nla_len);
  }
  return family;
}

// Hand the socket to the kernel as /dev/nbd<index>. NBD_CMD_CONNECT carries the size, the block size, the server's
// transmission flags, the dead-connection timeout and the socket; NBD_CMD_RECONFIGURE (reconnect) only the index
// and the new socket. Returns 0 on success.
static int nbd_attach(int cmd, uint32_t index, int sock, uint64_t size, uint64_t server_flags) {
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
  if (fd < 0) { perror("q3s-nbd: netlink socket"); return -1; }
  int family = nbd_family(fd, NULL);
  if (family < 0) { fprintf(stderr, "q3s-nbd: no nbd netlink family (is the nbd driver loaded?)\n"); close(fd); return -1; }
  struct nlreq r = {0};
  r.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
  r.n.nlmsg_type = (uint16_t)family;
  r.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
  r.g.cmd = (uint8_t)cmd;
  r.g.version = NBD_GENL_VERSION;
  uint64_t bs = 4096, sz = size - size % 4096, dead = DEAD_CONN_TIMEOUT_S;
  uint32_t sfd = (uint32_t)sock;
  nla_put(&r, NBD_ATTR_INDEX, &index, sizeof(index));
  if (cmd == NBD_CMD_CONNECT) {
    nla_put(&r, NBD_ATTR_SIZE_BYTES, &sz, sizeof(sz));
    nla_put(&r, NBD_ATTR_BLOCK_SIZE_BYTES, &bs, sizeof(bs));
    nla_put(&r, NBD_ATTR_SERVER_FLAGS, &server_flags, sizeof(server_flags));
    nla_put(&r, NBD_ATTR_DEAD_CONN_TIMEOUT, &dead, sizeof(dead));
  }
  struct nlattr *socks = nla_put(&r, NBD_ATTR_SOCKETS | NLA_F_NESTED, NULL, 0);
  struct nlattr *item = nla_put(&r, NBD_SOCK_ITEM | NLA_F_NESTED, NULL, 0);
  nla_put(&r, NBD_SOCK_FD, &sfd, sizeof(sfd));
  nla_end(&r, item);
  nla_end(&r, socks);
  int ret = nl_talk(fd, &r, NULL, 0);
  close(fd);
  return ret < 0 ? -1 : 0;
}

// Connect and negotiate the export. Returns the socket, ready for the kernel, or -1; size and flags from the server.
static int handshake(const struct sockaddr_in *addr, const char *export_name, uint64_t *size, uint16_t *flags, int quiet) {
  int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (sock < 0 || connect(sock, (const struct sockaddr *)addr, sizeof(*addr)) != 0) {
    if (!quiet) perror("q3s-nbd: connect");
    if (sock >= 0) close(sock);
    return -1;
  }
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  // A dead peer is noticed in seconds, not after TCP's retries (minutes): keepalive probes after 5 s of silence, every
  // 2 s, 3 of them; and data not acknowledged for 15 s fails the socket. The driver then marks the connection dead
  // and --watch reconnects.
  int idle = 5, intvl = 2, cnt = 3;
  unsigned int user_timeout_ms = 15000;
  setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
  setsockopt(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof(user_timeout_ms));
  // A server that accepts but never answers (one that still holds a client from before a reset) must not hang the
  // boot: the handshake gives up after 10 s. The timeouts are cleared before the kernel takes the socket.
  struct timeval handshake_timeout = {.tv_sec = 10};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &handshake_timeout, sizeof(handshake_timeout));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &handshake_timeout, sizeof(handshake_timeout));

  // Server greeting: "NBDMAGIC" "IHAVEOPT" and 16-bit handshake flags.
  uint8_t greet[18];
  if (read_all(sock, greet, sizeof(greet)) != 0) { fprintf(stderr, "q3s-nbd: no greeting\n"); close(sock); return -1; }
  if (memcmp(greet, "NBDMAGIC", 8) != 0 || memcmp(greet + 8, "IHAVEOPT", 8) != 0) {
    fprintf(stderr, "q3s-nbd: not a newstyle NBD server\n");
    close(sock);
    return -1;
  }
  uint16_t hflags = (uint16_t)((greet[16] << 8) | greet[17]);
  uint32_t cflags = 0;
  if (hflags & NBD_FLAG_FIXED_NEWSTYLE) cflags |= NBD_FLAG_C_FIXED_NEWSTYLE;
  if (hflags & NBD_FLAG_NO_ZEROES) cflags |= NBD_FLAG_C_NO_ZEROES;
  uint32_t cflags_be = htonl(cflags);
  if (write_all(sock, &cflags_be, 4) != 0) { close(sock); return -1; }

  // Option NBD_OPT_EXPORT_NAME with the export name. The reply is the size, the transmission flags
  // and 124 zero bytes, unless both sides agreed on NO_ZEROES.
  uint32_t nlen = (uint32_t)strlen(export_name);
  uint8_t opt[16];
  memcpy(opt, "IHAVEOPT", 8);
  uint32_t optcode = htonl(NBD_OPT_EXPORT_NAME), optlen = htonl(nlen);
  memcpy(opt + 8, &optcode, 4);
  memcpy(opt + 12, &optlen, 4);
  if (write_all(sock, opt, sizeof(opt)) != 0 || write_all(sock, export_name, nlen) != 0) { close(sock); return -1; }
  uint8_t reply[10];
  if (read_all(sock, reply, sizeof(reply)) != 0) { fprintf(stderr, "q3s-nbd: export refused\n"); close(sock); return -1; }
  *size = be64(reply);
  *flags = (uint16_t)((reply[8] << 8) | reply[9]);
  if (!(cflags & NBD_FLAG_C_NO_ZEROES)) {
    uint8_t zeroes[124];
    if (read_all(sock, zeroes, sizeof(zeroes)) != 0) { close(sock); return -1; }
  }
  struct timeval no_timeout = {0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &no_timeout, sizeof(no_timeout));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &no_timeout, sizeof(no_timeout));
  return sock;
}

// Messages from --watch go to the kernel log as well, so that they are in the journal and in dmesg even when the
// root stalls. /dev/kmsg is opened once at start: after switch_root the watcher's own root is the emptied initramfs.
static int kmsg_fd = -1;
static void klog(const char *fmt, const char *dev) {
  char b[160];
  int n = snprintf(b, sizeof(b), fmt, dev);
  fputs(b, stderr);
  if (kmsg_fd >= 0 && write(kmsg_fd, b, (size_t)n) < 0) {}
}

// --watch: wait for the driver's link-dead notice for our device, then reconnect until the server takes us back.
static int watch(const struct sockaddr_in *addr, const char *export_name, const char *device, uint32_t index) {
  signal(SIGHUP, SIG_IGN);
  signal(SIGPIPE, SIG_IGN);
  kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
  int mcast = -1;
  if (fd < 0 || nbd_family(fd, &mcast) < 0 || mcast < 0 ||
      setsockopt(fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &mcast, sizeof(mcast)) < 0) {
    perror("q3s-nbd: --watch: nbd multicast group");
    return 1;
  }
  klog("q3s-nbd: watching %s for a dead connection\n", device);
  for (;;) {
    uint8_t buf[4096];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n < 0) { if (errno == EINTR || errno == ENOBUFS) continue; perror("q3s-nbd: --watch recv"); return 1; }
    for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
      struct genlmsghdr *g = NLMSG_DATA(h);
      if (h->nlmsg_type < NLMSG_MIN_TYPE || g->cmd != NBD_CMD_LINK_DEAD) continue;
      int mine = 0;
      int len = (int)h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
      for (struct nlattr *a = (struct nlattr *)((uint8_t *)g + GENL_HDRLEN); len >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN;) {
        if ((a->nla_type & NLA_TYPE_MASK) == NBD_ATTR_INDEX && *(uint32_t *)((uint8_t *)a + NLA_HDRLEN) == index) mine = 1;
        len -= NLA_ALIGN(a->nla_len);
        a = (struct nlattr *)((uint8_t *)a + NLA_ALIGN(a->nla_len));
      }
      if (!mine) continue;
      klog("q3s-nbd: %s: connection dead, reconnecting\n", device);
      for (int tries = 0;; tries++) {
        uint64_t size;
        uint16_t flags;
        int sock = handshake(addr, export_name, &size, &flags, 1);
        if (sock >= 0 && nbd_attach(NBD_CMD_RECONFIGURE, index, sock, size, flags) == 0) {
          close(sock);   // the kernel holds its own reference
          klog("q3s-nbd: %s: reconnected\n", device);
          break;
        }
        if (sock >= 0) close(sock);
        if (tries % 30 == 0) klog("q3s-nbd: %s: server not answering yet, retrying every second\n", device);
        sleep(1);
      }
    }
  }
}

int main(int argc, char **argv) {
  int watching = argc == 6 && !strcmp(argv[1], "--watch");
  if (argc != 5 && !watching) {
    fprintf(stderr, "usage: %s [--watch] <host> <port> <export> <device>\n", argv[0]);
    return 2;
  }
  char **a = argv + watching;
  const char *host = a[1], *port = a[2], *export_name = a[3], *device = a[4];

  // Numeric IPv4 only: a static binary cannot use the resolver of the C library.
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port))};
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) { fprintf(stderr, "q3s-nbd: host must be an IPv4 address\n"); return 1; }
  // /dev/nbd<index>
  const char *digits = device + strcspn(device, "0123456789");
  if (*digits == 0) { fprintf(stderr, "q3s-nbd: device must be /dev/nbd<N>\n"); return 1; }
  uint32_t index = (uint32_t)strtoul(digits, NULL, 10);
  if (watching) return watch(&addr, export_name, device, index);

  uint64_t size;
  uint16_t tflags;
  int sock = handshake(&addr, export_name, &size, &tflags, 0);
  if (sock < 0) return 1;
  fprintf(stderr, "q3s-nbd: export '%s' size %llu flags 0x%x%s\n", export_name, (unsigned long long)size,
          tflags, (tflags & NBD_FLAG_READ_ONLY_TX) ? " read-only" : "");
  if (nbd_attach(NBD_CMD_CONNECT, index, sock, size, tflags) != 0) return 1;
  fprintf(stderr, "q3s-nbd: %s attached (the kernel holds the connection)\n", device);
  return 0;
}
