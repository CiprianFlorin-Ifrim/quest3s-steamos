// Minimal NBD client for the Quest 3S init: connect to an NBD server, negotiate one export with the
// fixed newstyle handshake (NBD_OPT_EXPORT_NAME), then hand the socket to the kernel NBD driver.
//
// Usage: q3s-nbd <host> <port> <export> <device>      e.g. q3s-nbd 10.42.0.2 10809 rootfs /dev/nbd0
//
// The process forks. The child stays in NBD_DO_IT for as long as the device is in use; the parent
// exits 0 once the device is set up. The export is attached read only when the server says so.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/nbd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
  int nbd = open(device, O_RDWR);
  if (nbd < 0) { perror("q3s-nbd: open device"); return 1; }
  ioctl(nbd, NBD_CLEAR_SOCK);
  if (ioctl(nbd, NBD_SET_BLKSIZE, 4096UL) < 0 || ioctl(nbd, NBD_SET_SIZE_BLOCKS, (unsigned long)(size / 4096)) < 0 ||
      ioctl(nbd, NBD_SET_FLAGS, (unsigned long)tflags) < 0 || ioctl(nbd, NBD_SET_SOCK, (unsigned long)sock) < 0) {
    perror("q3s-nbd: ioctl");
    return 1;
  }
  if (tflags & NBD_FLAG_READ_ONLY_TX) {
    int ro = 1;
    ioctl(nbd, BLKROSET, &ro);
  }

  pid_t pid = fork();
  if (pid < 0) { perror("q3s-nbd: fork"); return 1; }
  if (pid == 0) {
    // A storage daemon started from the initramfs: systemd's shutdown spares processes whose argv[0] starts with
    // '@' (systemd.io/ROOT_STORAGE_DAEMONS), so the root and a writable home keep their server until the end.
    argv[0][0] = '@';
    // The kernel serves the device from this call until the connection or the device goes away.
    if (ioctl(nbd, NBD_DO_IT) < 0) fprintf(stderr, "q3s-nbd: NBD_DO_IT ended: %s\n", strerror(errno));
    ioctl(nbd, NBD_CLEAR_QUE);
    ioctl(nbd, NBD_CLEAR_SOCK);
    _exit(0);
  }
  sleep(1);
  fprintf(stderr, "q3s-nbd: %s attached, served by pid %d\n", device, pid);
  return 0;
}
