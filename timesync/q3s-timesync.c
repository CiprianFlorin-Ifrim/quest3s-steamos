// q3s-timesync: network time for SteamOS on the Quest 3S, the way Android keeps it: the wall clock is stepped when
// it is off, and the clock's rate is never changed.
//
// Why: Meta's SyncBoss time sync (syncboss_nsync.ko) measures the microcontroller's clock against CLOCK_MONOTONIC
// (ktime_get) and allows the offset to grow by at most 600 ppm of the elapsed time; after 26 updates over that in a
// row it reports an error, and Meta's sensors HAL aborts. systemd-timesyncd corrects offsets under 0.4 s by slewing
// through the kernel's NTP loop, which runs CLOCK_MONOTONIC far faster than that for seconds after a sync. Android has
// no daemon that slews: its network time service steps the wall clock, and a step of CLOCK_REALTIME leaves
// CLOCK_MONOTONIC alone. This program never calls adjtimex; it only sets CLOCK_REALTIME.
//
// It replaces systemd-timesyncd (systemd/q3s-timesync.service, listed in ntp-units.d for timedated, so Steam's
// "set time automatically" turns it on and off) and keeps timesyncd's interface:
//   - servers from timesyncd.conf and its drop-ins (NTP=, else FallbackNTP=, else systemd's built-in fallback);
//   - /run/systemd/timesync/synchronized made after the first good answer (systemd-time-wait-sync, our
//     q3s-rtc-offset.path), and the mtime of /var/lib/systemd/timesync/clock kept current (systemd's clock epoch).
// Each round asks one server several times (SNTP, RFC 4330), keeps the answer with the shortest round trip, and
// steps the clock when the offset is over the threshold. Rounds run every 15 minutes (the headset's crystal can be
// off by about 100 ppm, 0.36 s an hour), and after a failure again after 4, 8, ... up to 300 s.
//
// Usage: q3s-timesync [threshold in ms, default 50]
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NTP_EPOCH_OFFSET 2208988800ULL   // seconds from 1900 to 1970
#define SAMPLES 4
#define POLL_SECONDS 900
#define RETRY_MIN 4
#define RETRY_MAX 300
#define MAX_SERVERS 16
#define SYNC_FLAG "/run/systemd/timesync/synchronized"
#define CLOCK_FILE "/var/lib/systemd/timesync/clock"
// systemd's built-in fallback as Arch Linux builds it (strings of /usr/lib/systemd/systemd-timesyncd).
static const char *builtin_fallback[] = { "0.arch.pool.ntp.org", "1.arch.pool.ntp.org", "2.arch.pool.ntp.org", "3.arch.pool.ntp.org" };

static char ntp[MAX_SERVERS][256], fallback[MAX_SERVERS][256];
static int nntp = -1, nfallback = -1;   // -1: not set by any file

static int64_t now_ns(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

// A space-separated list for NTP= or FallbackNTP=; an empty value resets it, as in systemd.
static void set_list(char list[][256], int *n, const char *value)
{
	char buf[1024];
	snprintf(buf, sizeof(buf), "%s", value);
	*n = 0;
	for (char *s = strtok(buf, " \t"); s && *n < MAX_SERVERS; s = strtok(NULL, " \t")) snprintf(list[(*n)++], 256, "%s", s);
}

static void read_conf(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f) return;
	char line[1024];
	int in_time = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		char *l = line + strspn(line, " \t");
		if (*l == '[') { in_time = !strncmp(l, "[Time]", 6); continue; }
		if (!in_time || *l == '#' || *l == ';') continue;
		if (!strncmp(l, "NTP=", 4)) set_list(ntp, &nntp, l + 4);
		else if (!strncmp(l, "FallbackNTP=", 12)) set_list(fallback, &nfallback, l + 12);
	}
	fclose(f);
}

static int cmp_names(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

// timesyncd.conf, then the drop-ins of every folder in name order (a later file wins, as systemd reads them).
static void load_config(void)
{
	read_conf("/etc/systemd/timesyncd.conf");
	static const char *dirs[] = { "/usr/lib/systemd/timesyncd.conf.d", "/run/systemd/timesyncd.conf.d", "/etc/systemd/timesyncd.conf.d" };
	for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
		struct dirent **e;
		int n = scandir(dirs[d], &e, NULL, cmp_names);
		for (int i = 0; i < n; i++) {
			size_t l = strlen(e[i]->d_name);
			if (l > 5 && !strcmp(e[i]->d_name + l - 5, ".conf")) {
				char p[512];
				snprintf(p, sizeof(p), "%s/%s", dirs[d], e[i]->d_name);
				read_conf(p);
			}
			free(e[i]);
		}
		if (n >= 0) free(e);
	}
}

static uint64_t to_ntp(int64_t unix_ns)
{
	uint64_t s = (uint64_t)(unix_ns / 1000000000) + NTP_EPOCH_OFFSET;
	uint64_t frac = ((uint64_t)(unix_ns % 1000000000) << 32) / 1000000000;
	return s << 32 | frac;
}

static int64_t from_ntp(uint64_t t)
{
	int64_t s = (int64_t)(t >> 32) - (int64_t)NTP_EPOCH_OFFSET;
	return s * 1000000000 + (int64_t)(((t & 0xffffffffULL) * 1000000000) >> 32);
}

static uint64_t get64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 0; i < 8; i++) v = v << 8 | p[i];
	return v;
}

static void put64(uint8_t *p, uint64_t v)
{
	for (int i = 7; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; }
}

// One SNTP exchange. On success fills the offset (server minus local, ns) and the round trip (ns).
static int exchange(int fd, int64_t *offset, int64_t *delay)
{
	uint8_t q[48] = { 0 }, r[68];
	q[0] = 0 << 6 | 4 << 3 | 3;   // no leap warning, version 4, client
	int64_t t1 = now_ns(CLOCK_REALTIME), m1 = now_ns(CLOCK_MONOTONIC);
	uint64_t t1n = to_ntp(t1);
	put64(q + 40, t1n);   // transmit timestamp; the server returns it as the originate timestamp
	if (send(fd, q, sizeof(q), 0) != (ssize_t)sizeof(q)) return -1;
	struct pollfd pf = { fd, POLLIN, 0 };
	for (;;) {
		int left = 2000 - (int)((now_ns(CLOCK_MONOTONIC) - m1) / 1000000);
		if (left <= 0 || poll(&pf, 1, left) != 1) return -1;
		ssize_t n = recv(fd, r, sizeof(r), 0);
		int64_t m4 = now_ns(CLOCK_MONOTONIC);
		if (n < 48 || get64(r + 24) != t1n) continue;   // not the answer to this request
		int leap = r[0] >> 6, mode = r[0] & 7, stratum = r[1];
		if (mode != 4 || leap == 3 || stratum < 1 || stratum > 15) return -1;   // not a usable server answer (or a kiss-o'-death)
		int64_t t2 = from_ntp(get64(r + 32)), t3 = from_ntp(get64(r + 40));
		int64_t t4 = t1 + (m4 - m1);   // the local receive time, on the monotonic clock so that nothing can step it
		*offset = ((t2 - t1) + (t3 - t4)) / 2;
		*delay = (t4 - t1) - (t3 - t2);
		return *delay >= 0 ? 0 : -1;
	}
}

// One server: the best of SAMPLES exchanges with each of its first addresses. Returns 0 with the offset.
static int query(const char *name, int64_t *best_offset, int64_t *best_delay, char *addr, size_t addrlen)
{
	struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM }, *res, *a;
	if (getaddrinfo(name, "123", &hints, &res) != 0) return -1;
	int found = 0, tried = 0;
	*best_delay = INT64_MAX;
	for (a = res; a && tried < 2; a = a->ai_next, tried++) {
		int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
		if (fd < 0) continue;
		if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
			for (int i = 0; i < SAMPLES; i++) {
				int64_t off, del;
				if (exchange(fd, &off, &del) == 0 && del < *best_delay) {
					*best_offset = off;
					*best_delay = del;
					found = 1;
					getnameinfo(a->ai_addr, a->ai_addrlen, addr, (socklen_t)addrlen, NULL, 0, NI_NUMERICHOST);
				}
				usleep(250 * 1000);
			}
		}
		close(fd);
		if (found) break;
	}
	freeaddrinfo(res);
	return found && *best_delay < 1000000000 ? 0 : -1;
}

static void mark_synchronized(void)
{
	int fd = open(SYNC_FLAG, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (fd >= 0) close(fd);
	fd = open(CLOCK_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
	if (fd >= 0) { futimens(fd, NULL); close(fd); }
}

// One round over the servers in order. Returns 0 when a server answered.
static int round_once(int64_t threshold_ns)
{
	char (*list)[256] = nntp > 0 ? ntp : fallback;
	int n = nntp > 0 ? nntp : nfallback;
	const char **builtin = NULL;
	if (n <= 0) { builtin = builtin_fallback; n = (int)(sizeof(builtin_fallback) / sizeof(builtin_fallback[0])); }
	for (int i = 0; i < n; i++) {
		const char *name = builtin ? builtin[i] : list[i];
		int64_t off, del;
		char addr[64] = "?";
		if (query(name, &off, &del, addr, sizeof(addr)) != 0) continue;
		if (off > threshold_ns || off < -threshold_ns) {
			int64_t target = now_ns(CLOCK_REALTIME) + off;
			struct timespec ts = { (time_t)(target / 1000000000), (long)(target % 1000000000) };
			if (target < 0) ts = (struct timespec){ 0, 0 };
			if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
				fprintf(stderr, "q3s-timesync: setting the clock failed: %s\n", strerror(errno));
				return -1;
			}
			printf("q3s-timesync: %s (%s): clock stepped by %+.3f ms (round trip %.1f ms)\n", name, addr, off / 1e6, del / 1e6);
		} else {
			printf("q3s-timesync: %s (%s): offset %+.3f ms, within %.0f ms (round trip %.1f ms)\n", name, addr, off / 1e6,
			       threshold_ns / 1e6, del / 1e6);
		}
		fflush(stdout);
		mark_synchronized();
		return 0;
	}
	return -1;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	int64_t threshold_ns = (argc > 1 ? atoll(argv[1]) : 50) * 1000000LL;
	if (threshold_ns <= 0) { fprintf(stderr, "usage: q3s-timesync [threshold in ms]\n"); return 2; }
	load_config();
	int retry = RETRY_MIN;
	for (;;) {
		if (round_once(threshold_ns) == 0) {
			retry = RETRY_MIN;
			sleep(POLL_SECONDS);
		} else {
			fprintf(stderr, "q3s-timesync: no server answered; trying again in %d s\n", retry);
			sleep((unsigned)retry);
			retry = retry * 2 > RETRY_MAX ? RETRY_MAX : retry * 2;
		}
	}
}
