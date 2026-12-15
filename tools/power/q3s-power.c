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
#define _GNU_SOURCE   // accept4
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH "/run/q3s-power.sock"
#define MAX_CLIENTS 8

struct domain {
	const char *name, *min_path, *max_path;
	unsigned long hw_min, hw_max;   // read at start
};

static struct domain gpu = { "GPU", "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq", "/sys/class/kgsl/kgsl-3d0/devfreq/max_freq", 0, 0 };
static struct domain little = { "little cluster", "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
				"/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", 0, 0 };
static struct domain big = { "big cluster", "/sys/devices/system/cpu/cpufreq/policy2/scaling_min_freq",
			     "/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", 0, 0 };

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
static void apply_domain(struct domain *d, unsigned long min, unsigned long max)
{
	if (!min)
		min = d->hw_min;
	if (!max)
		max = d->hw_max;
	if (write_ulong(d->min_path, d->hw_min) < 0 || write_ulong(d->max_path, max) < 0 || write_ulong(d->min_path, min) < 0)
		fprintf(stderr, "q3s-power: %s %lu-%lu: %s\n", d->name, min, max, strerror(errno));
}

// The requested limits are logged: the CPU limits take effect asynchronously (cpufreq's QoS update runs from a work
// item), so reading them back at once can show the previous level.
static void apply(const struct level *l)
{
	apply_domain(&gpu, l->gpu_min, l->gpu_max);
	apply_domain(&little, l->little_min, l->little_max);
	apply_domain(&big, l->big_min, l->big_max);
#define OR(v, hw) ((v) ? (v) : (hw))
	printf("q3s-power: %s: GPU %lu-%lu MHz, little cluster %lu-%lu MHz, big cluster %lu-%lu MHz\n", l->name,
	       OR(l->gpu_min, gpu.hw_min) / 1000000, OR(l->gpu_max, gpu.hw_max) / 1000000, OR(l->little_min, little.hw_min) / 1000,
	       OR(l->little_max, little.hw_max) / 1000, OR(l->big_min, big.hw_min) / 1000, OR(l->big_max, big.hw_max) / 1000);
#undef OR
	fflush(stdout);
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
	apply(&kIdle);
	const int ls = listen_socket();
	if (ls < 0)
		return 1;

	struct pollfd pf[1 + MAX_CLIENTS];
	int worn[MAX_CLIENTS];
	int n = 0, state = 0;
	for (;;) {
		pf[0] = (struct pollfd){ ls, POLLIN, 0 };
		if (poll(pf, (nfds_t)(1 + n), -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		for (int i = n; i >= 1; i--) {
			if (!pf[i].revents)
				continue;
			char c;
			if ((pf[i].revents & POLLIN) && recv(pf[i].fd, &c, 1, MSG_DONTWAIT) == 1) {
				if (c == '0' || c == '1')
					worn[i - 1] = c == '1';
				continue;
			}
			close(pf[i].fd);   // a hang-up or an error: the client is gone
			pf[i] = pf[n];
			worn[i - 1] = worn[n - 1];
			n--;
		}
		if (pf[0].revents & POLLIN) {
			const int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
			if (c >= 0 && n < MAX_CLIENTS) {
				n++;
				pf[n] = (struct pollfd){ c, POLLIN, 0 };
				worn[n - 1] = 0;
			} else if (c >= 0) {
				close(c);
			}
		}
		int any = 0;
		for (int i = 0; i < n; i++)
			any |= worn[i];
		if (any != state) {
			state = any;
			apply(state ? &kWorn : &kIdle);
		}
	}
}
