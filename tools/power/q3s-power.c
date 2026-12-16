// q3s-power: Horizon OS's VR clock levels on SteamOS for the Quest 3S (docs/design/prd-46-power-levels.md).
//
// Horizon pins the GPU and the CPU clusters at a fixed level per state instead of letting the governors move, measured
// on this headset in Android (prd-46): idle (not worn), the GPU free over its range, the little cluster pinned at
// 1382.4 MHz, the big cluster free; worn in Horizon's home and Store, the GPU pinned at 545 MHz (powerhint.cfg's
// VR_MODE_4), the little cluster pinned at 1920 MHz and the big cluster's floor at 1920 MHz. Left to the msm-adreno-tz
// governor, the GPU stayed at its lowest clock (285 MHz) under SteamVR even at about 68 % load, so the compositor used
// most of its frame time and the first frames after a standby took over 100 ms.
//
// This service is the only writer of those limits. It starts in the idle state. The SteamVR driver (driver_q3s)
// connects to /run/q3s-power.sock (group steamos) while SteamVR runs and sends one byte for the headset's state: '1'
// worn, '0' not worn. The worn levels apply while any connected client says worn; when the last such client says not
// worn or disconnects (SteamVR stops or crashes), the idle levels apply again. Thermal protection keeps priority: the
// kernel clamps the GPU level to KGSL's thermal level and the CPU minimum to the thermal maximum. Unlike Meta's
// sections, the thermal cooling devices' limits are not changed.
//
// Steam's performance settings (steamos-manager, docs/design/prd-40-steamos-manager.md) write the same limits. Their
// writes come here instead: the device file's GPU sysfs_path is /run/q3s-power/gpu, and steamos-manager's unit binds
// /run/q3s-power/cpu/policy<N>/scaling_{min,max}_freq over the cpufreq files in its own mount namespace. These request
// files are watched (inotify) and merged with the state levels: with Steam's defaults (the full range) the state levels
// apply unchanged; a pinned request (min = max, a manual GPU clock) is applied as asked; otherwise the request's maximum
// caps the state's range and its minimum raises the state's floor up to that cap. The files are made once and never
// replaced (a bind mount holds the inode), so a restart of either service keeps the other's view.
//
// Steam writes a slider change as two separate writes (the minimum, then the maximum); between them the request is a
// range for a moment, so a request change applies REQUEST_SETTLE_MS after the last write instead of at once, and one
// slider change applies once (task 73, prd-46).
//
// The headset's state goes to /run/q3s-power/worn ("1" worn, "0" not worn or no client), replaced atomically on each
// change, for the status LED service (q3s-led), which shows charging states only while the headset is not worn.
#define _GNU_SOURCE   // accept4
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH "/run/q3s-power.sock"
#define REQ_DIR "/run/q3s-power"
#define GPU_DEVFREQ "/sys/class/kgsl/kgsl-3d0/devfreq"
#define MAX_CLIENTS 8
#define REQUEST_SETTLE_MS 50   // a request change applies this long after its last write

struct domain {
	const char *name, *min_path, *max_path;
	const char *req_dir, *req_min, *req_max;   // steamos-manager's request files
	unsigned long hw_min, hw_max;               // read at start
};

static struct domain gpu = { "GPU", GPU_DEVFREQ "/min_freq", GPU_DEVFREQ "/max_freq",
			     REQ_DIR "/gpu", REQ_DIR "/gpu/min_freq", REQ_DIR "/gpu/max_freq", 0, 0 };
static struct domain little = { "little cluster", "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
				"/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", REQ_DIR "/cpu/policy0",
				REQ_DIR "/cpu/policy0/scaling_min_freq", REQ_DIR "/cpu/policy0/scaling_max_freq", 0, 0 };
static struct domain big = { "big cluster", "/sys/devices/system/cpu/cpufreq/policy2/scaling_min_freq",
			     "/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", REQ_DIR "/cpu/policy2",
			     REQ_DIR "/cpu/policy2/scaling_min_freq", REQ_DIR "/cpu/policy2/scaling_max_freq", 0, 0 };

// One level: min and max per domain; 0 means the hardware limit.
struct level {
	const char *name;
	unsigned long gpu_min, gpu_max, little_min, little_max, big_min, big_max;
};
static const struct level kIdle = { "idle (not worn)", 0, 0, 1382400, 1382400, 0, 0 };
static const struct level kWorn = { "worn", 545000000, 545000000, 1920000, 1920000, 1920000, 0 };

static int read_ulong(const char *path, unsigned long *v)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	const int ok = fscanf(f, "%lu", v) == 1;
	fclose(f);
	return ok ? 0 : -1;
}

static int write_ulong(const char *path, unsigned long v)
{
	const int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	char b[32];
	const int n = snprintf(b, sizeof(b), "%lu\n", v);
	const int ok = write(fd, b, (size_t)n) == n;
	close(fd);
	return ok ? 0 : -1;
}

// The smallest and largest number of a space-separated list file.
static int read_range(const char *path, unsigned long *lo, unsigned long *hi)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	unsigned long v;
	*lo = ~0UL;
	*hi = 0;
	while (fscanf(f, "%lu", &v) == 1) {
		if (v < *lo)
			*lo = v;
		if (v > *hi)
			*hi = v;
	}
	fclose(f);
	return *hi ? 0 : -1;
}

// Open the range, then set the maximum, then the minimum, so that every write keeps min <= max.
static void write_domain(struct domain *d, unsigned long min, unsigned long max)
{
	if (write_ulong(d->min_path, d->hw_min) < 0 || write_ulong(d->max_path, max) < 0 || write_ulong(d->min_path, min) < 0)
		fprintf(stderr, "q3s-power: %s %lu-%lu: %s\n", d->name, min, max, strerror(errno));
}

static unsigned long clamp(unsigned long v, const struct domain *d)
{
	return v < d->hw_min ? d->hw_min : v > d->hw_max ? d->hw_max : v;
}

// The request from steamos-manager's files; the full range when a file is missing or unreadable. A request written in
// two steps can be seen half-way with min above max, so the two are ordered.
static void read_request(const struct domain *d, unsigned long *min, unsigned long *max)
{
	unsigned long a, b;
	if (read_ulong(d->req_min, &a) < 0)
		a = d->hw_min;
	if (read_ulong(d->req_max, &b) < 0)
		b = d->hw_max;
	a = clamp(a, d);
	b = clamp(b, d);
	*min = a < b ? a : b;
	*max = a < b ? b : a;
}

// The merge rule of prd-40, for one domain: s_min and s_max from the state (0 = the hardware limit).
static void merge(const struct domain *d, unsigned long s_min, unsigned long s_max, unsigned long *min, unsigned long *max)
{
	unsigned long r_min, r_max;
	read_request(d, &r_min, &r_max);
	if (!s_min)
		s_min = d->hw_min;
	if (!s_max)
		s_max = d->hw_max;
	if (r_min == r_max && !(r_min == d->hw_min && r_max == d->hw_max)) {
		*min = *max = r_min;   // pinned by Steam (a manual GPU clock)
		return;
	}
	*max = s_max < r_max ? s_max : r_max;
	*min = s_min > r_min ? s_min : r_min;
	if (*min > *max)
		*min = *max;
}

// The requested limits are logged: the CPU limits take effect asynchronously (cpufreq's QoS update runs from a work
// item), so reading them back at once can show the previous level.
static void apply(const struct level *l)
{
	unsigned long g0, g1, l0, l1, b0, b1;
	merge(&gpu, l->gpu_min, l->gpu_max, &g0, &g1);
	merge(&little, l->little_min, l->little_max, &l0, &l1);
	merge(&big, l->big_min, l->big_max, &b0, &b1);
	write_domain(&gpu, g0, g1);
	write_domain(&little, l0, l1);
	write_domain(&big, b0, b1);
	printf("q3s-power: %s: GPU %lu-%lu MHz, little cluster %lu-%lu MHz, big cluster %lu-%lu MHz\n", l->name,
	       g0 / 1000000, g1 / 1000000, l0 / 1000, l1 / 1000, b0 / 1000, b1 / 1000);
	fflush(stdout);
}

static int mkdirs(const char *path)
{
	char b[128];
	snprintf(b, sizeof(b), "%s", path);
	for (char *p = b + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		if (mkdir(b, 0755) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	return mkdir(b, 0755) < 0 && errno != EEXIST ? -1 : 0;
}

// A request file, made with the full range only if it does not exist yet: an existing file is kept with its content
// and inode (steamos-manager's bind mounts point at it).
static int make_request(const char *path, unsigned long v)
{
	const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0)
		return errno == EEXIST ? 0 : -1;
	char b[32];
	const int n = snprintf(b, sizeof(b), "%lu\n", v);
	const int ok = write(fd, b, (size_t)n) == n;
	close(fd);
	return ok ? 0 : -1;
}

// /run/q3s-power: the request files, and for the GPU the read-only files steamos-manager's devfreq driver reads
// (links to KGSL's devfreq node). Returns the inotify descriptor, or -1 (then Steam's writes are not merged).
static int requests_start(void)
{
	struct domain *all[] = { &gpu, &little, &big };
	const int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	for (int i = 0; i < 3; i++) {
		struct domain *d = all[i];
		if (mkdirs(d->req_dir) < 0 || make_request(d->req_min, d->hw_min) < 0 || make_request(d->req_max, d->hw_max) < 0 ||
		    in < 0 || inotify_add_watch(in, d->req_dir, IN_CLOSE_WRITE) < 0) {
			fprintf(stderr, "q3s-power: request files in %s: %s; Steam's settings are not merged\n", d->req_dir, strerror(errno));
			if (in >= 0)
				close(in);
			return -1;
		}
	}
	const char *links[] = { "available_frequencies", "cur_freq" };
	for (int i = 0; i < 2; i++) {
		char from[96], to[96];
		snprintf(from, sizeof(from), "%s/%s", GPU_DEVFREQ, links[i]);
		snprintf(to, sizeof(to), "%s/%s", gpu.req_dir, links[i]);
		if (symlink(from, to) < 0 && errno != EEXIST)
			fprintf(stderr, "q3s-power: %s: %s\n", to, strerror(errno));
	}
	return in;
}

// Tell systemd that the request files exist (Type=notify), so that steamos-manager, ordered after this service, finds
// them for its bind mounts and its GPU path.
static void notify_ready(void)
{
	const char *ns = getenv("NOTIFY_SOCKET");
	if (!ns || !*ns)
		return;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	const size_t len = strlen(ns);
	if (len >= sizeof(a.sun_path))
		return;
	memcpy(a.sun_path, ns, len);
	if (a.sun_path[0] == '@')
		a.sun_path[0] = 0;
	const int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return;
	static const char msg[] = "READY=1";
	if (sendto(s, msg, sizeof(msg) - 1, 0, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len)) < 0)
		fprintf(stderr, "q3s-power: readiness notice: %s\n", strerror(errno));
	close(s);
}

static int init_domains(void)
{
	if (read_range("/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies", &gpu.hw_min, &gpu.hw_max) < 0 ||
	    read_ulong("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq", &little.hw_min) < 0 ||
	    read_ulong("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", &little.hw_max) < 0 ||
	    read_ulong("/sys/devices/system/cpu/cpufreq/policy2/cpuinfo_min_freq", &big.hw_min) < 0 ||
	    read_ulong("/sys/devices/system/cpu/cpufreq/policy2/cpuinfo_max_freq", &big.hw_max) < 0) {
		fprintf(stderr, "q3s-power: cannot read the GPU's or the CPU clusters' limits: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

// The worn state for q3s-led: one byte, written to a temporary file and renamed over /run/q3s-power/worn.
static void publish_worn(int worn)
{
	const int fd = open(REQ_DIR "/.worn", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || write(fd, worn ? "1" : "0", 1) != 1 || close(fd) < 0 || rename(REQ_DIR "/.worn", REQ_DIR "/worn") < 0)
		fprintf(stderr, "q3s-power: %s/worn: %s\n", REQ_DIR, strerror(errno));
}

static int listen_socket(void)
{
	const int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", SOCK_PATH);
	unlink(SOCK_PATH);
	const struct group *g = getgrnam("steamos");
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || !g || chown(SOCK_PATH, 0, g->gr_gid) < 0 ||
	    chmod(SOCK_PATH, 0660) < 0 || listen(s, MAX_CLIENTS) < 0) {
		fprintf(stderr, "q3s-power: socket %s: %s\n", SOCK_PATH, strerror(errno));
		return -1;
	}
	return s;
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	if (init_domains() < 0)
		return 1;
	const int in = requests_start();
	apply(&kIdle);
	publish_worn(0);
	const int ls = listen_socket();
	if (ls < 0)
		return 1;
	notify_ready();

	// pf[0]: new clients; pf[1]: the request files (ignored when -1); pf[2...]: the clients.
	enum { kFirst = 2 };
	struct pollfd pf[kFirst + MAX_CLIENTS];
	int worn[MAX_CLIENTS];
	int n = 0, state = 0, request_pending = 0;
	for (;;) {
		pf[0] = (struct pollfd){ ls, POLLIN, 0 };
		pf[1] = (struct pollfd){ in, POLLIN, 0 };
		const int ready = poll(pf, (nfds_t)(kFirst + n), request_pending ? REQUEST_SETTLE_MS : -1);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		for (int i = kFirst + n - 1; i >= kFirst; i--) {
			if (!pf[i].revents)
				continue;
			char c;
			if ((pf[i].revents & POLLIN) && recv(pf[i].fd, &c, 1, MSG_DONTWAIT) == 1) {
				if (c == '0' || c == '1')
					worn[i - kFirst] = c == '1';
				continue;
			}
			close(pf[i].fd);   // a hang-up or an error: the client is gone
			pf[i] = pf[kFirst + n - 1];
			worn[i - kFirst] = worn[n - 1];
			n--;
		}
		if (pf[0].revents & POLLIN) {
			const int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
			if (c >= 0 && n < MAX_CLIENTS) {
				pf[kFirst + n] = (struct pollfd){ c, POLLIN, 0 };
				worn[n] = 0;
				n++;
			} else if (c >= 0) {
				close(c);
			}
		}
		int changed = 0;
		if (ready > 0 && (pf[1].revents & POLLIN)) {
			char buf[4096];
			while (read(in, buf, sizeof(buf)) > 0)
				request_pending = 1;   // which file does not matter: all requests are read again once they settle
		} else if (ready == 0 && request_pending) {   // REQUEST_SETTLE_MS without a new write
			request_pending = 0;
			changed = 1;
		}
		int any = 0;
		for (int i = 0; i < n; i++)
			any |= worn[i];
		if (any != state || changed) {
			if (any != state)
				publish_worn(any);
			state = any;
			apply(state ? &kWorn : &kIdle);
		}
	}
}
