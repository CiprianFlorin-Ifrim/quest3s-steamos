// q3s-charger: the Steam Frame's charger state files for the Quest 3S (task 50, docs/design/prd-50-battery-led.md).
//
// On the Frame, Valve's deckard_charge_daemon writes the charger state into /run/deckardcharger and its unit links
// /run/vpower to that folder. Steam's client reads /run/vpower before any other battery source (its battery query
// mode 3; then sysfs BAT<n>, then SDL), and Valve's LED controller reads the same files. Without them Steam falls back
// to SDL, which sees the fuel gauge's "Discharging" at 100 % on a USB supply and counts the headset as on battery, so
// Steam's battery idle sleep applies while it is plugged in.
//
// This program writes the same files with the same rules and formats as the Frame's daemon, from the Quest's nodes:
//   ac_status        "Disconnected" when USB is offline; "Connected slow" when the USB PD contract gives less than
//                    40 W; "Connected" otherwise (the Mac's USB-C port: 5 V x 3 A = 15 W, so "Connected slow")
//   battery_status   the charger's status (Unknown, Charging, Discharging, Not charging, Full); "Full" while USB is
//                    online above 93 %; "Not charging" while USB is online, the charger says Discharging and the
//                    battery current is between 0 and -10 mA
//   battery_percent  the fuel gauge's capacity, "%0.01f" (the number Android's battery service and UPower show)
//   secs_until_battery_full, secs_until_shutdown_request   the charger's time_to_full_avg and time_to_empty_avg, "%d"
//   typec_contract   "Valid=%i, Voltage=%imV, Current=%imA" of the PD contract
// and one file of ours next to them (decided with the user, prd-50), for our own users (the LED service and the
// charging notification); Steam's files above keep Valve's states:
//   charge_speed     "none" when USB is offline; "slow" under 18 W (Meta's minimum for the Quest 3S, its in-box adapter
//                    is 18 W); "normal" from 18 W to under 40 W; "fast" from 40 W (Valve's limit; Meta's dock adapter
//                    gives 45 W). A new tier is written once it has held for two reads (4 s), so a renegotiation of
//                    the contract does not flicker through tiers.
// As on the Frame, each file is written to .tmpfile and renamed, with no newline, and only when its value changes (a rename every 2 s woke q3s-led's watch 7 times for nothing). The nodes are read again at each power_supply uevent of the kernel (the charger driver sends one on every battery or USB status change from the ADSP, the fuel gauge when capacity, flags or status change, UCSI when the PD contract changes), every 30 s for the time estimates, which change without one, and every 2 s while a new tier is held. Before: 11 reads and 7 renames every 2 s.
//
// Sources: the PMIC charger's node (battery: status, time estimates), the fuel gauge (bq27z561-0: capacity, current,
// positive when charging), the USB input (usb: online) and the USB PD contract (the ucsi source node: voltage_now and
// current_now, in uV and uA; usb's voltage_max and current_max when there is no ucsi node).
#include <dirent.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PSY "/sys/class/power_supply/"
#define CHARGER PSY "battery/"
#define GAUGE PSY "bq27z561-0/"
#define USB PSY "usb/"

static const char *const kStatus[] = { "Unknown", "Charging", "Discharging", "Not charging", "Full" };
enum { ST_UNKNOWN, ST_CHARGING, ST_DISCHARGING, ST_NOT_CHARGING, ST_FULL };

#define SLOW_BELOW_W 18.0   // slow under this
#define FAST_FROM_W 40.0    // fast from this (also Valve's "Connected slow" limit)
#define TIER_HOLD_READS 2   // reads a new tier must hold before it is written
#define REFRESH_MS 30000    // the time estimates change without a uevent
#define HOLD_MS 2000        // the read interval while a new tier is held
static const char *const kSpeed[] = { "none", "slow", "normal", "fast" };

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

// The first line of a sysfs file, without its newline; 0 on success.
static int read_line(const char *path, char *buf, size_t size)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char *r = fgets(buf, (int)size, f);
	fclose(f);
	if (!r) return -1;
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static long read_long(const char *path, long fallback)
{
	char buf[64], *end;
	if (read_line(path, buf, sizeof(buf))) return fallback;
	errno = 0;
	long v = strtol(buf, &end, 10);
	return (errno || end == buf) ? fallback : v;
}

static int status_index(const char *s)
{
	for (int i = 0; i < 5; i++)
		if (!strcmp(s, kStatus[i])) return i;
	return ST_UNKNOWN;
}

// The ucsi source node's folder (its name has the PMIC's device path in it), or "" when there is none.
static void find_ucsi(char *out, size_t size)
{
	out[0] = 0;
	DIR *d = opendir(PSY);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)))
		if (!strncmp(e->d_name, "ucsi-source-psy", 15)) { snprintf(out, size, PSY "%s/", e->d_name); break; }
	closedir(d);
}

// Write one state file as the Frame's daemon does: into .tmpfile, then renamed over the file; only when the value changed.
static void put(const char *name, const char *value)
{
	static struct { const char *name; char value[96]; int set; } last[8];
	int i = 0;
	while (i < 8 && last[i].name && strcmp(last[i].name, name)) i++;
	if (i < 8) {
		if (last[i].name && last[i].set && !strcmp(last[i].value, value)) return;
		last[i].name = name;
		snprintf(last[i].value, sizeof(last[i].value), "%s", value);
		last[i].set = 1;
	}
	FILE *f = fopen(".tmpfile", "w");
	if (!f) { fprintf(stderr, "q3s-charger: .tmpfile: %s\n", strerror(errno)); return; }
	fputs(value, f);
	if (fclose(f) || rename(".tmpfile", name)) fprintf(stderr, "q3s-charger: %s: %s\n", name, strerror(errno));
}

// 1 while a new tier waits to be confirmed by the next read.
static int update(void)
{
	char ucsi[300], path[400], buf[64];
	find_ucsi(ucsi, sizeof(ucsi));

	int online = read_long(USB "online", 0) == 1;
	long uv, ua;
	if (ucsi[0]) {
		snprintf(path, sizeof(path), "%svoltage_now", ucsi);
		uv = read_long(path, 0);
		snprintf(path, sizeof(path), "%scurrent_now", ucsi);
		ua = read_long(path, 0);
	} else {
		uv = read_long(USB "voltage_max", 0);
		ua = read_long(USB "current_max", 0);
	}
	double watts = (double)uv * (double)ua * 1e-12;
	put("ac_status", !online ? "Disconnected" : watts < FAST_FROM_W ? "Connected slow" : "Connected");

	static int speed = -1, pending = -1, pending_reads;
	const int now = !online ? 0 : watts < SLOW_BELOW_W ? 1 : watts < FAST_FROM_W ? 2 : 3;
	if (now != pending) { pending = now; pending_reads = 0; }
	if (now != speed && (speed < 0 || ++pending_reads >= TIER_HOLD_READS)) speed = now;
	put("charge_speed", kSpeed[speed]);

	int st = read_line(CHARGER "status", buf, sizeof(buf)) ? ST_UNKNOWN : status_index(buf);
	long capacity = read_long(GAUGE "capacity", read_long(CHARGER "capacity", 0));
	double ma = (double)read_long(GAUGE "current_now", 0) * 0.001;
	int small_discharge = ma < 0.0 && ma > -10.0;
	if (online) {
		if (capacity > 93) st = ST_FULL;
		else if (small_discharge && st == ST_DISCHARGING) st = ST_NOT_CHARGING;
	}
	put("battery_status", kStatus[st]);

	snprintf(buf, sizeof(buf), "%0.01f", (double)capacity);
	put("battery_percent", buf);
	snprintf(buf, sizeof(buf), "%d", (int)read_long(CHARGER "time_to_empty_avg", -1));
	put("secs_until_shutdown_request", buf);
	snprintf(buf, sizeof(buf), "%d", (int)read_long(CHARGER "time_to_full_avg", -1));
	put("secs_until_battery_full", buf);
	snprintf(buf, sizeof(buf), "Valid=%i, Voltage=%imV, Current=%imA", online, (int)(uv / 1000), (int)(ua / 1000));
	put("typec_contract", buf);
	return pending != speed;
}

// A socket for the kernel's uevents, or -1 (then the program reads every 2 s as before).
static int uevent_socket(void)
{
	const int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
	if (fd < 0) return -1;
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	if (bind(fd, (struct sockaddr *)&a, sizeof(a))) { close(fd); return -1; }
	return fd;
}

// Reads all waiting uevents; 1 when one of them is about a power supply.
static int power_event(int fd)
{
	char buf[8192];
	int hit = 0;
	ssize_t n;
	while ((n = recv(fd, buf, sizeof(buf) - 1, 0)) > 0) {
		buf[n] = 0;
		for (char *p = buf; p < buf + n; p += strlen(p) + 1)
			if (!strcmp(p, "SUBSYSTEM=power_supply")) hit = 1;
	}
	return hit;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/run/deckardcharger";
	if (chdir(dir)) { fprintf(stderr, "q3s-charger: %s: %s\n", dir, strerror(errno)); return 1; }
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	const int ev = uevent_socket();
	if (ev < 0) fprintf(stderr, "q3s-charger: no uevent socket (%s): reading every 2 s\n", strerror(errno));
	while (!stop) {
		const int holding = update();
		struct pollfd pf = { ev, POLLIN, 0 };
		const int timeout = ev < 0 || holding ? HOLD_MS : REFRESH_MS;
		struct timespec t0, t;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {   // wait for a power supply uevent or the timeout; other uevents are read and dropped
			clock_gettime(CLOCK_MONOTONIC, &t);
			const long left = timeout - ((t.tv_sec - t0.tv_sec) * 1000L + (t.tv_nsec - t0.tv_nsec) / 1000000L);
			if (left <= 0 || stop) break;
			const int r = poll(&pf, ev < 0 ? 0 : 1, (int)left);
			if (r <= 0 || power_event(ev)) break;
		}
	}
	return 0;
}
