// Minimal NBD client for the Quest 3S init: connect to an NBD server, negotiate one export with the
// fixed newstyle handshake (NBD_OPT_EXPORT_NAME), then hand the socket to the kernel NBD driver.
//
// Usage: q3s-nbd <host> <port> <export> <device>      e.g. q3s-nbd 10.42.0.2 10809 rootfs /dev/nbd0
//
// The socket goes to the kernel through the NBD driver's generic netlink interface (NBD_CMD_CONNECT), as nbd-client
// does it, and the program exits: the kernel holds the connection, and no process has to stay. The old ioctl way kept
// a process in NBD_DO_IT, and any signal to it ended the connection: systemd's shutdown stops every process with
// kill(-1, SIGSTOP) before it spares the storage daemons, so the home lost its connection with writes pending and its
// journal aborted. The export is attached read only when the server says so (the kernel reads the server flags).
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/nbd-netlink.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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

// The NBD driver's generic netlink family id, or -1.
static int nbd_family(int fd) {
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
  int off = NLMSG_LENGTH(GENL_HDRLEN);
  while (off + NLA_HDRLEN <= (int)h->nlmsg_len && off + NLA_HDRLEN <= n) {
    struct nlattr *a = (struct nlattr *)(ans + off);
    if (a->nla_len < NLA_HDRLEN) break;
    if ((a->nla_type & NLA_TYPE_MASK) == CTRL_ATTR_FAMILY_ID) return *(uint16_t *)((uint8_t *)a + NLA_HDRLEN);
    off += NLA_ALIGN(a->nla_len);
  }
  return -1;
}

// Hand the socket to the kernel as /dev/nbd<index>: NBD_CMD_CONNECT with the size, the block size, the server's
// transmission flags and the socket. Returns 0 on success.
static int nbd_connect(uint32_t index, int sock, uint64_t size, uint64_t server_flags) {
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
  if (fd < 0) { perror("q3s-nbd: netlink socket"); return -1; }
  int family = nbd_family(fd);
  if (family < 0) { fprintf(stderr, "q3s-nbd: no nbd netlink family (is the nbd driver loaded?)\n"); close(fd); return -1; }
  struct nlreq r = {0};
  r.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
  r.n.nlmsg_type = (uint16_t)family;
  r.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
  r.g.cmd = NBD_CMD_CONNECT;
  r.g.version = NBD_GENL_VERSION;
  uint64_t bs = 4096, sz = size - size % 4096;
  uint32_t sfd = (uint32_t)sock;
  nla_put(&r, NBD_ATTR_INDEX, &index, sizeof(index));
  nla_put(&r, NBD_ATTR_SIZE_BYTES, &sz, sizeof(sz));
  nla_put(&r, NBD_ATTR_BLOCK_SIZE_BYTES, &bs, sizeof(bs));
  nla_put(&r, NBD_ATTR_SERVER_FLAGS, &server_flags, sizeof(server_flags));
  struct nlattr *socks = nla_put(&r, NBD_ATTR_SOCKETS | NLA_F_NESTED, NULL, 0);
  struct nlattr *item = nla_put(&r, NBD_SOCK_ITEM | NLA_F_NESTED, NULL, 0);
  nla_put(&r, NBD_SOCK_FD, &sfd, sizeof(sfd));
  nla_end(&r, item);
  nla_end(&r, socks);
  int ret = nl_talk(fd, &r, NULL, 0);
  close(fd);
  return ret < 0 ? -1 : 0;
}

int main(int argc, char **argv) {
  if (argc != 5) {
    fprintf(stderr, "usage: %s <host> <port> <export> <device>\n", argv[0]);
    return 2;
  }
  const char *host = argv[1], *port = argv[2], *export_name = argv[3], *device = argv[4];

  // Numeric IPv4 only: a static binary cannot use the resolver of the C library.
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port))};
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) { fprintf(stderr, "q3s-nbd: host must be an IPv4 address\n"); return 1; }
  int sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0 || connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("q3s-nbd: connect"); return 1; }
  int one = 1;
  setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  // A server that accepts but never answers (one that still holds a client from before a reset) must not hang the
  // boot: the handshake gives up after 10 s. The timeouts are cleared before the kernel takes the socket.
  struct timeval handshake_timeout = {.tv_sec = 10};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &handshake_timeout, sizeof(handshake_timeout));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &handshake_timeout, sizeof(handshake_timeout));

  // Server greeting: "NBDMAGIC" "IHAVEOPT" and 16-bit handshake flags.
  uint8_t greet[18];
  if (read_all(sock, greet, sizeof(greet)) != 0) { fprintf(stderr, "q3s-nbd: no greeting\n"); return 1; }
  if (memcmp(greet, "NBDMAGIC", 8) != 0 || memcmp(greet + 8, "IHAVEOPT", 8) != 0) {
    fprintf(stderr, "q3s-nbd: not a newstyle NBD server\n");
    return 1;
  }
  uint16_t hflags = (uint16_t)((greet[16] << 8) | greet[17]);
  uint32_t cflags = 0;
  if (hflags & NBD_FLAG_FIXED_NEWSTYLE) cflags |= NBD_FLAG_C_FIXED_NEWSTYLE;
  if (hflags & NBD_FLAG_NO_ZEROES) cflags |= NBD_FLAG_C_NO_ZEROES;
  uint32_t cflags_be = htonl(cflags);
  if (write_all(sock, &cflags_be, 4) != 0) return 1;

  // Option NBD_OPT_EXPORT_NAME with the export name. The reply is the size, the transmission flags
  // and 124 zero bytes, unless both sides agreed on NO_ZEROES.
  uint32_t nlen = (uint32_t)strlen(export_name);
  uint8_t opt[16];
  memcpy(opt, "IHAVEOPT", 8);
  uint32_t optcode = htonl(NBD_OPT_EXPORT_NAME), optlen = htonl(nlen);
  memcpy(opt + 8, &optcode, 4);
  memcpy(opt + 12, &optlen, 4);
  if (write_all(sock, opt, sizeof(opt)) != 0 || write_all(sock, export_name, nlen) != 0) return 1;
  uint8_t reply[10];
  if (read_all(sock, reply, sizeof(reply)) != 0) { fprintf(stderr, "q3s-nbd: export refused\n"); return 1; }
  uint64_t size = be64(reply);
  uint16_t tflags = (uint16_t)((reply[8] << 8) | reply[9]);
  if (!(cflags & NBD_FLAG_C_NO_ZEROES)) {
    uint8_t zeroes[124];
    if (read_all(sock, zeroes, sizeof(zeroes)) != 0) return 1;
  }
  fprintf(stderr, "q3s-nbd: export '%s' size %llu flags 0x%x%s\n", export_name, (unsigned long long)size,
          tflags, (tflags & NBD_FLAG_READ_ONLY_TX) ? " read-only" : "");

  struct timeval no_timeout = {0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &no_timeout, sizeof(no_timeout));
  setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &no_timeout, sizeof(no_timeout));
  // /dev/nbd<index>
  const char *digits = device + strcspn(device, "0123456789");
  if (*digits == 0) { fprintf(stderr, "q3s-nbd: device must be /dev/nbd<N>\n"); return 1; }
  uint32_t index = (uint32_t)strtoul(digits, NULL, 10);
  if (nbd_connect(index, sock, size, tflags) != 0) return 1;
  fprintf(stderr, "q3s-nbd: %s attached (the kernel holds the connection)\n", device);
  return 0;
}
