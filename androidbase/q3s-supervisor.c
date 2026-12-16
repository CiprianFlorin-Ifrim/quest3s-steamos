// q3s-supervisor: the part of Android's init that Meta's tracking services need, and nothing more.
// It runs inside the root that q3s-androidbase builds (bionic, Android's own libc and linker).
//
//   - Log socket /dev/socket/logdw: liblog's lines from every service go to standard output (the journal).
//   - Properties: the context index /dev/__properties__/property_info (one context), then bionic's own property
//     writer (__system_property_area_init, __system_property_add), filled from the partitions' build.prop files
//     (ro.* keeps its first value, as in init) and from the configuration file.
//   - Property service /dev/socket/property_service: sets properties; ro.* cannot change; ctl.start, ctl.stop
//     and ctl.interface_start work only for the services on the allow list; every other control is refused.
//   - Environment from /init.environ.rc, then linkerconfig, as init does before it starts services.
//   - Services: the allow-listed names are looked up in the init scripts, in init's order: init.rc and its imports
//     (with them the device's /vendor/etc/init/hw/init.<ro.hardware>.rc), then etc/init/*.rc. Each one
//     starts with the user, groups, capabilities, I/O priority and "oneshot" of its own entry, and the
//     resource limits Android's init gives every process: nice 40 (init.rc: a process may lower its own threads'
//     nice value down to -20, never a real-time priority), open files 32768 (init.rc), locked memory 64 MiB
//     (Meta's init.anorak.rc). A service that stops is started again after 5 s, unless it is oneshot. No init
//     script command ("on" sections) is ever run.
//
// Usage: q3s-supervisor <config file>
// Config lines:  service <name> [after <prop>[=<value>]]   allow and start <name> at once, or once the property
//                                    has that value (any value when none is given)
//                allow <name>        allow <name>, start it only on request (ctl.start)
//                prop <name> <value> set a property before the services start
//                native <name> <user> <group> [caps=<CAP>[,<CAP>]] [after <prop>[=<value>]] <path> [args]   allow and start a program of
//                                    ours that has no init script entry (the stand-ins), with that user, group
//                                    and capabilities (names as in init scripts, such as SYS_NICE)
//                mkdir <path> <mode> <user> <group>   make a folder before the services start (what the
//                                    "on post-fs-data" sections of their init scripts would make)
//                restore <path>      save the value of a file (a sysfs attribute that a service changes, such as
//                                    an LED) before the services start, and write it back when the supervisor
//                                    stops
//                module <path> after <prop>=<value> [node <name> <mode> <user> <group>]   load a kernel module once
//                                    the property has that value (Meta's sensorlock.ko after qseecomd's listeners),
//                                    make the misc device's node in /dev, then set q3s.module.<name> to "loaded" or
//                                    "failed"; after 20 s of waiting it is set to "timeout" and nothing is loaded
//                sound <mode> <user> <group> after <prop>[=<value>]   once the property has that value, wait for the
//                                    sound card (/sys/class/sound/controlC0), make all its nodes in /dev/snd, then
//                                    set q3s.sound to "ready", or to "timeout" after 20 s without a card
//                cpuset <name> <cpus|all> [wake_affine]   make the cpuset /dev/cpuset/<name> (cgroup v1, mounted
//                                    by q3s-androidbase) as Meta's init.anorak.cgroup.rc makes it, with its cpus
//                                    and tasks files owned by system; removed again when the supervisor stops
//
// Task profiles: of the "task_profiles" of a service's init script entry, the cpuset part (JoinCgroup on the
// cpuset controller, from /vendor/etc/task_profiles.json, else /system/etc/task_profiles.json) is applied as
// the service starts. Profile actions on other controllers are not: systemd owns them on SteamOS.
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <grp.h>
#include <linux/capability.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/system_properties.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_SVC 32
#define MAX_ARGS 16
#define MAX_GROUPS 16
#define MAX_IFACES 8
#define AID_SYSTEM 1000

static void slog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void slog(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("q3s-supervisor: ", stdout);
	vprintf(fmt, ap);
	fputc('\n', stdout);
	fflush(stdout);
	va_end(ap);
}

static void fatal(const char *what) { slog("%s: %s", what, strerror(errno)); exit(1); }

// ---- bionic's property writer (platform symbols of libc.so, not in the NDK) ----

static int (*prop_area_init)(void);
static int (*prop_add)(const char *, unsigned int, const char *, unsigned int);
static int (*prop_update)(void *, const char *, unsigned int);
static const void *(*prop_find)(const char *);

static void prop_bind(void)
{
	prop_area_init = (int (*)(void))dlsym(RTLD_DEFAULT, "__system_property_area_init");
	prop_add = (int (*)(const char *, unsigned int, const char *, unsigned int))dlsym(RTLD_DEFAULT, "__system_property_add");
	prop_update = (int (*)(void *, const char *, unsigned int))dlsym(RTLD_DEFAULT, "__system_property_update");
	prop_find = (const void *(*)(const char *))dlsym(RTLD_DEFAULT, "__system_property_find");
	if (!prop_area_init || !prop_add || !prop_update || !prop_find) { slog("libc has no property writer"); exit(1); }
}

// Property values longer than 91 bytes are allowed for ro.* only, as in init.
static int prop_set(const char *name, const char *value)
{
	size_t nl = strlen(name), vl = strlen(value);
	if (nl == 0 || nl > 255) return -1;
	if (vl > 91 && strncmp(name, "ro.", 3)) return -1;
	const void *pi = prop_find(name);
	if (pi) {
		if (!strncmp(name, "ro.", 3)) return -2;
		return prop_update((void *)pi, value, (unsigned)vl);
	}
	return prop_add(name, (unsigned)nl, value, (unsigned)vl);
}

// /dev/__properties__/property_info, as libpropertyinfoserializer writes it, with one context and one type
// for every property: a root trie node with no children, prefixes or exact matches.
static void write_property_info(void)
{
	static const char context[] = "u:object_r:default_prop:s0";
	static const char type[] = "string";
	static const char rootname[] = "root";
	uint8_t buf[512];
	memset(buf, 0, sizeof(buf));
	uint32_t *w = (uint32_t *)buf;
	uint32_t off = 24;                                     // header: 6 words
	uint32_t contexts = off; off += 8;                     // count, offset[0]
	uint32_t types = off; off += 8;
	uint32_t entry = off; off += 16;                       // PropertyEntry
	uint32_t node = off; off += 28;                        // TrieNodeInternal
	uint32_t ctx_str = off; memcpy(buf + off, context, sizeof(context)); off += sizeof(context);
	uint32_t type_str = off; memcpy(buf + off, type, sizeof(type)); off += sizeof(type);
	uint32_t name_str = off; memcpy(buf + off, rootname, sizeof(rootname)); off += sizeof(rootname);
	off = (off + 3) & ~3u;
	w[0] = 1; w[1] = 1; w[2] = off; w[3] = contexts; w[4] = types; w[5] = node;
	w[contexts / 4] = 1; w[contexts / 4 + 1] = ctx_str;
	w[types / 4] = 1; w[types / 4 + 1] = type_str;
	w[entry / 4] = name_str; w[entry / 4 + 1] = sizeof(rootname) - 1; w[entry / 4 + 2] = 0; w[entry / 4 + 3] = 0;
	w[node / 4] = entry;                                   // no children, prefixes or exact matches
	int fd = open("/dev/__properties__/property_info", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0444);
	if (fd < 0 || write(fd, buf, off) != (ssize_t)off) fatal("property_info");
	close(fd);
}

// build.prop files: "name=value" lines; "import" and comments are skipped. ro.* keeps its first value.
static int load_prop_file(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f) return 0;
	char line[1024];
	int n = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (!*p || *p == '#' || !strncmp(p, "import ", 7)) continue;
		char *eq = strchr(p, '=');
		if (!eq) continue;
		*eq = 0;
		char *name = p, *value = eq + 1;
		char *e = eq;
		while (e > name && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
		while (*value == ' ' || *value == '\t') value++;
		if (prop_set(name, value) == 0) n++;
	}
	fclose(f);
	return n;
}

// ---- services ----

struct svc {
	char name[64], path[256];
	char *argv[MAX_ARGS + 1];
	char args[MAX_ARGS][128];
	uid_t uid;
	gid_t gid, groups[MAX_GROUPS];
	int ngroups;
	uint64_t caps;
	int has_caps, oneshot, held, ioprio_class, ioprio_level, found;
	char ifaces[MAX_IFACES][128];
	int nifaces;
	char profiles[4][48];
	int nprofiles;
	char cpuset[64];   // from the task profiles: the cpuset the service joins, or empty
	int start_now;
	char after_name[96], after_value[92];   // start only once this property has this value (any if empty)
	pid_t pid;
	time_t restart_at;
	int restarts;
};

static struct svc svcs[MAX_SVC];
static int nsvc;
static char *service_env[64];
static int nenv;

static const struct { const char *name; unsigned id; } aids[] = {
	{ "root", 0 }, { "system", 1000 }, { "radio", 1001 }, { "bluetooth", 1002 }, { "graphics", 1003 }, { "input", 1004 },
	{ "audio", 1005 }, { "camera", 1006 }, { "log", 1007 }, { "compass", 1008 }, { "mount", 1009 }, { "wifi", 1010 },
	{ "adb", 1011 }, { "install", 1012 }, { "media", 1013 }, { "dhcp", 1014 }, { "sdcard_rw", 1015 }, { "vpn", 1016 },
	{ "keystore", 1017 }, { "usb", 1018 }, { "drm", 1019 }, { "mdnsr", 1020 }, { "gps", 1021 }, { "media_rw", 1023 },
	{ "mtp", 1024 }, { "drmrpc", 1026 }, { "nfc", 1027 }, { "sdcard_r", 1028 }, { "clat", 1029 }, { "loop_radio", 1030 },
	{ "mediadrm", 1031 }, { "package_info", 1032 }, { "logd", 1036 }, { "shared_relro", 1037 }, { "audioserver", 1041 },
	{ "debuggerd", 1045 }, { "mediacodec", 1046 }, { "cameraserver", 1047 }, { "tombstoned", 1058 }, { "statsd", 1066 },
	{ "incidentd", 1067 }, { "lmkd", 1069 }, { "gpu_service", 1072 }, { "network_stack", 1073 }, { "context_hub", 1080 },
	{ "shell", 2000 }, { "cache", 2001 }, { "diag", 2002 }, { "net_bt_admin", 3001 }, { "net_bt", 3002 }, { "inet", 3003 },
	{ "net_raw", 3004 }, { "net_admin", 3005 }, { "net_bw_stats", 3006 }, { "net_bw_acct", 3007 }, { "readproc", 3009 },
	{ "wakelock", 3010 }, { "uhid", 3011 }, { "readtracefs", 3012 }, { "everybody", 9997 }, { "misc", 9998 }, { "nobody", 9999 },
};

// Android IDs, then the vendor and odm group files (vendor-defined IDs, "name:x:id:").
static int aid(const char *name, unsigned *out)
{
	for (size_t i = 0; i < sizeof(aids) / sizeof(aids[0]); i++)
		if (!strcmp(aids[i].name, name)) { *out = aids[i].id; return 0; }
	static const char *files[] = { "/vendor/etc/group", "/odm/etc/group", "/vendor/etc/passwd", "/odm/etc/passwd" };
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		FILE *f = fopen(files[i], "re");
		if (!f) continue;
		char line[256];
		while (fgets(line, sizeof(line), f)) {
			char *c1 = strchr(line, ':');
			if (!c1) continue;
			*c1 = 0;
			char *c2 = strchr(c1 + 1, ':');
			if (strcmp(line, name) || !c2) continue;
			*out = (unsigned)strtoul(c2 + 1, NULL, 10);
			fclose(f);
			return 0;
		}
		fclose(f);
	}
	return -1;
}

static const char *cap_names[] = {
	"CHOWN", "DAC_OVERRIDE", "DAC_READ_SEARCH", "FOWNER", "FSETID", "KILL", "SETGID", "SETUID", "SETPCAP",
	"LINUX_IMMUTABLE", "NET_BIND_SERVICE", "NET_BROADCAST", "NET_ADMIN", "NET_RAW", "IPC_LOCK", "IPC_OWNER",
	"SYS_MODULE", "SYS_RAWIO", "SYS_CHROOT", "SYS_PTRACE", "SYS_PACCT", "SYS_ADMIN", "SYS_BOOT", "SYS_NICE",
	"SYS_RESOURCE", "SYS_TIME", "SYS_TTY_CONFIG", "MKNOD", "LEASE", "AUDIT_WRITE", "AUDIT_CONTROL", "SETFCAP",
	"MAC_OVERRIDE", "MAC_ADMIN", "SYSLOG", "WAKE_ALARM", "BLOCK_SUSPEND", "AUDIT_READ",
};

static struct svc *svc_by_name(const char *name)
{
	for (int i = 0; i < nsvc; i++)
		if (!strcmp(svcs[i].name, name)) return &svcs[i];
	return NULL;
}

static int parse_rc(const char *path, int depth);

// Split an init script line in place, as Android's init parser does: words separated by blanks, double quotes keep
// blanks inside one word and are removed, a backslash takes the next character as it is, and "#" at the start of a
// word starts a comment. Returns the number of words.
static int rc_tokens(char *line, char **tok, int max)
{
	int n = 0;
	char *r = line, *w = line;
	for (;;) {
		while (*r == ' ' || *r == '\t') r++;
		if (!*r || *r == '#' || n == max) break;
		tok[n++] = w;
		int quoted = 0;
		for (; *r && (quoted || (*r != ' ' && *r != '\t')); r++) {
			if (*r == '"') { quoted = !quoted; continue; }
			if (*r == '\\' && r[1]) r++;
			*w++ = *r;
		}
		if (*r) r++;
		*w++ = 0;
	}
	return n;
}

// An import line's path with ${name} replaced by the property's value, as init expands it.
static int expand_props(const char *in, char *out, size_t n)
{
	size_t o = 0;
	while (*in) {
		if (in[0] == '$' && in[1] == '{') {
			const char *e = strchr(in, '}');
			if (!e || e - in - 2 >= PROP_NAME_MAX) return -1;
			char name[PROP_NAME_MAX], value[PROP_VALUE_MAX];
			snprintf(name, sizeof(name), "%.*s", (int)(e - in - 2), in + 2);
			if (__system_property_get(name, value) <= 0) return -1;
			for (const char *v = value; *v && o + 1 < n; v++) out[o++] = *v;
			in = e + 1;
		} else if (o + 1 < n) {
			out[o++] = *in++;
		} else {
			return -1;
		}
	}
	out[o] = 0;
	return 0;
}

// One init script: fill in the allow-listed services it defines, and follow its imports (after the script, as
// init does). Returns the number found. The first definition of a service wins.
static int parse_rc(const char *path, int depth)
{
	FILE *f = fopen(path, "re");
	if (!f) return 0;
	char line[1024];
	char imports[8][256];
	int nimports = 0;
	struct svc *cur = NULL;
	int found = 0;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		char *tok[MAX_ARGS + 2];
		int nt = rc_tokens(line, tok, MAX_ARGS + 2);
		if (!nt) continue;
		if (!strcmp(tok[0], "service") || !strcmp(tok[0], "on") || !strcmp(tok[0], "import")) {
			cur = NULL;
			if (!strcmp(tok[0], "import") && nt > 1 && nimports < 8) {
				if (expand_props(tok[1], imports[nimports], sizeof(imports[0])) == 0) nimports++;
				else slog("%s: cannot expand import %s", path, tok[1]);
			}
			if (strcmp(tok[0], "service") || nt < 3) continue;
			struct svc *s = svc_by_name(tok[1]);
			if (!s || s->found) continue;
			cur = s;
			s->found = 1;
			found++;
			snprintf(s->path, sizeof(s->path), "%s", tok[2]);
			int na = 0;
			for (int i = 2; i < nt && na < MAX_ARGS; i++, na++) {
				snprintf(s->args[na], sizeof(s->args[na]), "%s", tok[i]);
				s->argv[na] = s->args[na];
			}
			s->argv[na] = NULL;
			s->uid = 0;
			s->gid = 0;
			continue;
		}
		if (!cur) continue;
		unsigned id;
		if (!strcmp(tok[0], "user") && nt > 1) {
			if (aid(tok[1], &id)) { slog("%s: unknown user %s", cur->name, tok[1]); cur->found = -1; } else cur->uid = id;
		} else if (!strcmp(tok[0], "group") && nt > 1) {
			for (int i = 1; i < nt; i++) {
				if (aid(tok[i], &id)) { slog("%s: unknown group %s, skipped", cur->name, tok[i]); continue; }
				if (i == 1) cur->gid = id;
				else if (cur->ngroups < MAX_GROUPS) cur->groups[cur->ngroups++] = id;
			}
		} else if (!strcmp(tok[0], "capabilities")) {
			cur->has_caps = 1;
			for (int i = 1; i < nt; i++) {
				size_t c;
				for (c = 0; c < sizeof(cap_names) / sizeof(cap_names[0]); c++)
					if (!strcmp(cap_names[c], tok[i])) break;
				if (c < sizeof(cap_names) / sizeof(cap_names[0])) cur->caps |= 1ull << c;
				else slog("%s: unknown capability %s, skipped", cur->name, tok[i]);
			}
		} else if (!strcmp(tok[0], "task_profiles")) {
			for (int i = 1; i < nt && cur->nprofiles < 4; i++) snprintf(cur->profiles[cur->nprofiles++], sizeof(cur->profiles[0]), "%s", tok[i]);
		} else if (!strcmp(tok[0], "oneshot")) {
			cur->oneshot = 1;
		} else if (!strcmp(tok[0], "ioprio") && nt > 2) {
			cur->ioprio_class = !strcmp(tok[1], "rt") ? 1 : !strcmp(tok[1], "be") ? 2 : !strcmp(tok[1], "idle") ? 3 : 0;
			cur->ioprio_level = atoi(tok[2]);
		} else if (!strcmp(tok[0], "interface") && nt > 2 && cur->nifaces < MAX_IFACES) {
			snprintf(cur->ifaces[cur->nifaces++], sizeof(cur->ifaces[0]), "%s/%s", tok[1], tok[2]);
		}
	}
	fclose(f);
	for (int i = 0; i < nimports; i++) {
		if (depth < 4) found += parse_rc(imports[i], depth + 1);
		else slog("%s: imports nested too deep, %s skipped", path, imports[i]);
	}
	return found;
}

// As init: first /system/etc/init/hw/init.rc with its imports (they bring in the device's
// /vendor/etc/init/hw/init.${ro.hardware}.rc, where Meta defines cnss-daemon), then the partitions' folders.
static void parse_all_rc(void)
{
	parse_rc("/system/etc/init/hw/init.rc", 0);
	static const char *dirs[] = { "/system/etc/init", "/system_ext/etc/init", "/vendor/etc/init", "/odm/etc/init", "/product/etc/init" };
	for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
		DIR *dir = opendir(dirs[d]);
		if (!dir) continue;
		struct dirent *e;
		while ((e = readdir(dir))) {
			size_t l = strlen(e->d_name);
			if (l < 4 || strcmp(e->d_name + l - 3, ".rc")) continue;
			char p[512];
			snprintf(p, sizeof(p), "%s/%s", dirs[d], e->d_name);
			parse_rc(p, 0);
		}
		closedir(dir);
	}
}

static void svc_state(struct svc *s, const char *state)
{
	char n[128];
	snprintf(n, sizeof(n), "init.svc.%s", s->name);
	prop_set(n, state);
}

static void svc_start(struct svc *s)
{
	if (s->pid > 0 || s->found < 1) return;
	pid_t pid = fork();
	if (pid < 0) { slog("fork for %s: %s", s->name, strerror(errno)); return; }
	if (pid == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		setsid();
		struct rlimit nofile = { 32768, 32768 }, nice = { 40, 40 }, memlock = { 64 << 20, 64 << 20 };
		if (setrlimit(RLIMIT_NOFILE, &nofile) < 0 || setrlimit(RLIMIT_NICE, &nice) < 0 || setrlimit(RLIMIT_MEMLOCK, &memlock) < 0) _exit(124);
		if (s->ioprio_class) syscall(SYS_ioprio_set, 1, 0, (s->ioprio_class << 13) | s->ioprio_level);
		if (s->cpuset[0]) {
			char p[128], v[16];
			snprintf(p, sizeof(p), "/dev/cpuset/%s/cgroup.procs", s->cpuset);
			int fd = open(p, O_WRONLY | O_CLOEXEC);
			int n = snprintf(v, sizeof(v), "%d", getpid());
			if (fd < 0 || write(fd, v, (size_t)n) != n) _exit(123);
			close(fd);
		}
		if (s->uid != 0 && s->has_caps && prctl(PR_SET_KEEPCAPS, 1) < 0) _exit(120);
		if (setgroups(s->ngroups, s->groups) < 0 || setresgid(s->gid, s->gid, s->gid) < 0 || setresuid(s->uid, s->uid, s->uid) < 0) _exit(121);
		if (s->has_caps) {
			struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
			struct __user_cap_data_struct d[2];
			memset(d, 0, sizeof(d));
			d[0].effective = d[0].permitted = d[0].inheritable = (uint32_t)s->caps;
			d[1].effective = d[1].permitted = d[1].inheritable = (uint32_t)(s->caps >> 32);
			if (syscall(SYS_capset, &h, d) < 0) _exit(122);
			for (int c = 0; c < 64; c++)
				if (s->caps >> c & 1) prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, c, 0, 0);
		}
		execve(s->path, s->argv, service_env);
		_exit(127);
	}
	s->pid = pid;
	svc_state(s, "running");
	slog("started %s (pid %d, uid %u, gid %u)", s->name, pid, s->uid, s->gid);
}

static void svc_stop(struct svc *s)
{
	if (s->pid > 0) kill(-s->pid, SIGTERM);
	s->restart_at = 0;
	s->held = 1;
}

// ---- cpusets and task profiles ----

static char cpusets[32][64];
static int ncpusets;

static int write_file(const char *path, const char *v)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = write(fd, v, strlen(v));
	close(fd);
	return n == (ssize_t)strlen(v) ? 0 : -1;
}

static int read_file(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0) return -1;
	buf[r] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static void make_cpuset(const char *name, const char *cpus, int wake_affine)
{
	char dir[128], p[160], all[64], mems[64];
	snprintf(dir, sizeof(dir), "/dev/cpuset/%s", name);
	if (mkdir(dir, 0755) < 0 && errno != EEXIST) { slog("cpuset %s: %s", name, strerror(errno)); return; }
	if (ncpusets < 32) snprintf(cpusets[ncpusets++], sizeof(cpusets[0]), "%s", name);
	if (read_file("/dev/cpuset/cpus", all, sizeof(all)) || read_file("/dev/cpuset/mems", mems, sizeof(mems))) { slog("cpuset %s: no root cpus or mems", name); return; }
	snprintf(p, sizeof(p), "%s/cpus", dir);
	if (write_file(p, strcmp(cpus, "all") ? cpus : all)) slog("cpuset %s: cpus %s: %s", name, cpus, strerror(errno));
	snprintf(p, sizeof(p), "%s/mems", dir);
	if (write_file(p, mems)) slog("cpuset %s: mems: %s", name, strerror(errno));
	snprintf(p, sizeof(p), "%s/sched_wake_affine", dir);
	if (wake_affine && write_file(p, "1")) slog("cpuset %s: sched_wake_affine: %s", name, strerror(errno));
	static const char *owned[] = { "cpus", "tasks", "cgroup.procs" };
	for (size_t i = 0; i < 3; i++) {
		snprintf(p, sizeof(p), "%s/%s", dir, owned[i]);
		if (chown(p, AID_SYSTEM, AID_SYSTEM) < 0 || chmod(p, 0664) < 0) slog("cpuset %s: %s: %s", name, owned[i], strerror(errno));
	}
	if (chown(dir, AID_SYSTEM, AID_SYSTEM) < 0) slog("cpuset %s: %s", name, strerror(errno));
	slog("cpuset %s: cpus %s%s", name, strcmp(cpus, "all") ? cpus : all, wake_affine ? ", wake affine" : "");
}

static struct { char path[128], value[64]; } restores[16];
static int nrestores;

static void restore_files(void)
{
	for (int i = 0; i < nrestores; i++)
		if (write_file(restores[i].path, restores[i].value)) slog("restore %s: %s", restores[i].path, strerror(errno));
		else slog("restored %s to %s", restores[i].path, restores[i].value);
}

static void remove_cpusets(void)
{
	for (int i = ncpusets - 1; i >= 0; i--) {
		char dir[128];
		snprintf(dir, sizeof(dir), "/dev/cpuset/%s", cpusets[i]);
		if (rmdir(dir) < 0 && errno != ENOENT) slog("cpuset %s not removed: %s", cpusets[i], strerror(errno));
	}
}

// The string value of "key" inside [b, end), or NULL.
static const char *json_str(const char *b, const char *end, const char *key, char *out, size_t n)
{
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	for (const char *p = b; (p = strstr(p, pat)) && p < end; p += strlen(pat)) {
		const char *v = p + strlen(pat);
		while (v < end && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')) v++;
		if (v >= end || *v++ != ':') continue;
		while (v < end && (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')) v++;
		if (v >= end || *v != '"') continue;
		const char *q = memchr(v + 1, '"', (size_t)(end - v - 1));
		if (!q || (size_t)(q - v - 1) >= n) return NULL;
		memcpy(out, v + 1, (size_t)(q - v - 1));
		out[q - v - 1] = 0;
		return q + 1;
	}
	return NULL;
}

// The end of the JSON value that opens at *p ('{' or '['), skipping strings.
static const char *json_close(const char *p, const char *end)
{
	int depth = 0;
	for (; p < end; p++) {
		if (*p == '"') { for (p++; p < end && *p != '"'; p++) if (*p == '\\') p++; continue; }
		if (*p == '{' || *p == '[') depth++;
		else if ((*p == '}' || *p == ']') && --depth == 0) return p;
	}
	return NULL;
}

// The object in array section "section" whose "Name" is name: [*ob, *oe), or 0 when there is none.
static int json_find_named(const char *buf, const char *section, const char *name, const char **ob, const char **oe)
{
	char pat[80];
	snprintf(pat, sizeof(pat), "\"%s\"", section);
	const char *sec = strstr(buf, pat), *end = buf + strlen(buf);
	if (!sec || !(sec = strchr(sec, '['))) return 0;
	const char *secend = json_close(sec, end);
	if (!secend) return 0;
	for (const char *p = sec + 1; p < secend; p++) {
		if (*p != '{') continue;
		const char *q = json_close(p, secend + 1);
		if (!q) return 0;
		char n[64];
		// the object's own Name comes before its nested arrays in Android's files
		const char *nested = strpbrk(p + 1, "[{");
		if (json_str(p, nested && nested < q ? nested : q, "Name", n, sizeof(n)) && !strcmp(n, name)) { *ob = p; *oe = q; return 1; }
		p = q;
	}
	return 0;
}

// The cpuset that task profile "profile" joins, from one task_profiles.json buffer (aggregates followed once).
static int profile_cpuset(const char *buf, const char *profile, char *out, size_t n, int depth)
{
	const char *ob, *oe;
	if (json_find_named(buf, "Profiles", profile, &ob, &oe)) {
		for (const char *p = ob; (p = strstr(p, "\"JoinCgroup\"")) && p < oe; p++) {
			const char *pe = strchr(p, '}');
			char ctl[32], path[64];
			if (!pe || pe > oe) break;
			if (json_str(p, pe, "Controller", ctl, sizeof(ctl)) && !strcmp(ctl, "cpuset") && json_str(p, pe, "Path", path, sizeof(path))) {
				snprintf(out, n, "%s", path);
				return 1;
			}
		}
		return 0;
	}
	if (depth == 0 && json_find_named(buf, "AggregateProfiles", profile, &ob, &oe)) {
		const char *a = strstr(ob, "\"Profiles\"");
		if (!a || a > oe || !(a = strchr(a, '['))) return 0;
		char sub[64];
		for (const char *p = a; (p = strchr(p + 1, '"')) && p < oe; ) {
			const char *q = strchr(p + 1, '"');
			if (!q || q > oe || (size_t)(q - p - 1) >= sizeof(sub)) break;
			memcpy(sub, p + 1, (size_t)(q - p - 1));
			sub[q - p - 1] = 0;
			if (profile_cpuset(buf, sub, out, n, 1)) return 1;
			p = q;
		}
	}
	return 0;
}

static char *slurp(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = n > 0 ? malloc((size_t)n + 1) : NULL;
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
	if (b) b[n] = 0;
	fclose(f);
	return b;
}

static void resolve_task_profiles(void)
{
	char *vendor = slurp("/vendor/etc/task_profiles.json"), *system = slurp("/system/etc/task_profiles.json");
	for (int i = 0; i < nsvc; i++) {
		struct svc *s = &svcs[i];
		for (int j = 0; j < s->nprofiles && !s->cpuset[0]; j++) {
			if (!(vendor && profile_cpuset(vendor, s->profiles[j], s->cpuset, sizeof(s->cpuset), 0)))
				if (system) profile_cpuset(system, s->profiles[j], s->cpuset, sizeof(s->cpuset), 0);
		}
		if (s->cpuset[0]) {
			char d[128];
			snprintf(d, sizeof(d), "/dev/cpuset/%s", s->cpuset);
			if (access(d, F_OK)) { slog("%s: task profile cpuset %s does not exist, not joined", s->name, s->cpuset); s->cpuset[0] = 0; }
			else slog("%s: joins cpuset %s (task profiles)", s->name, s->cpuset);
		}
	}
	free(vendor);
	free(system);
}

// ---- control messages ----

static struct svc *svc_by_iface(const char *iface)
{
	for (int i = 0; i < nsvc; i++)
		for (int j = 0; j < svcs[i].nifaces; j++)
			if (!strcmp(svcs[i].ifaces[j], iface)) return &svcs[i];
	return NULL;
}

// Returns 0 when handled, else an error code for the client.
static int control(const char *name, const char *value)
{
	struct svc *s = NULL;
	const char *what = name + 4;
	if (!strcmp(what, "start") || !strcmp(what, "stop") || !strcmp(what, "restart")) s = svc_by_name(value);
	else if (!strcmp(what, "interface_start") || !strcmp(what, "interface_stop") || !strcmp(what, "interface_restart")) s = svc_by_iface(value);
	if (!s || s->found < 1) { slog("refused: %s %s (not on the allow list)", name, value); return 0x14; }
	if (strstr(what, "stop")) svc_stop(s);
	else { s->held = 0; s->restarts = 0; if (strstr(what, "restart") && s->pid > 0) kill(-s->pid, SIGTERM); else svc_start(s); }   // an explicit start counts afresh
	slog("%s %s -> %s", name, value, s->name);
	return 0;
}

// ---- property service socket ----

static int read_full(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;
	while (len) {
		struct pollfd pf = { fd, POLLIN, 0 };
		if (poll(&pf, 1, 2000) <= 0) return -1;
		ssize_t n = read(fd, p, len);
		if (n <= 0) return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static void property_request(int fd)
{
	uint32_t cmd, result = 0;
	char name[256], value[1024];
	if (read_full(fd, &cmd, 4)) return;
	if (cmd == 0x00020001) {                 // PROP_MSG_SETPROP2: length-prefixed name and value, then a reply
		uint32_t nl, vl;
		if (read_full(fd, &nl, 4) || nl >= sizeof(name) || read_full(fd, name, nl)) return;
		name[nl] = 0;
		if (read_full(fd, &vl, 4) || vl >= sizeof(value) || read_full(fd, value, vl)) return;
		value[vl] = 0;
	} else if (cmd == 1) {                   // PROP_MSG_SETPROP: name[32], value[92], no reply
		char legacy[124];
		if (read_full(fd, legacy, sizeof(legacy))) return;
		memcpy(name, legacy, 32); name[31] = 0;
		memcpy(value, legacy + 32, 92); value[91] = 0;
	} else
		return;
	if (!strncmp(name, "ctl.", 4)) result = (uint32_t)control(name, value);
	else {
		int r = prop_set(name, value);
		result = r == 0 ? 0 : r == -2 ? 0x0B : 0x18;
		if (r) slog("setprop %s refused (%d)", name, r);
	}
	if (cmd == 0x00020001) (void)!write(fd, &result, 4);
}

static int unix_socket(const char *path, int type, mode_t mode)
{
	int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
	if (fd < 0) fatal("socket");
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	unlink(path);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) fatal(path);
	chmod(path, mode);
	if (type == SOCK_STREAM && listen(fd, 16) < 0) fatal("listen");
	return fd;
}

// ---- log socket: liblog's logd protocol ----

static void log_packet(int fd)
{
	uint8_t buf[5 * 1024];
	ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
	if (n < 12) return;
	buf[n] = 0;
	uint8_t id = buf[0];
	uint16_t tid = (uint16_t)(buf[1] | buf[2] << 8);
	if (id == 2 || id == 5 || id == 6) return;   // binary event, stats and security logs
	uint8_t prio = buf[11];
	const char *tag = (const char *)buf + 12;
	size_t tl = strnlen(tag, (size_t)n - 12);
	const char *msg = tag + tl + 1;
	if ((const uint8_t *)msg > buf + n) msg = "";
	static const char pc[] = "??VDIWEFS";
	printf("[%u] %c/%s: %s\n", tid, prio < sizeof(pc) - 1 ? pc[prio] : '?', tag, msg);
	fflush(stdout);
}

// ---- startup ----

static void load_environment(void)
{
	FILE *f = fopen("/init.environ.rc", "re");
	char line[1024];
	while (f && fgets(line, sizeof(line), f) && nenv < 60) {
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (strncmp(p, "export ", 7)) continue;
		p += 7;
		char *sp = strpbrk(p, " \t");
		if (!sp) continue;
		*sp = 0;
		char *v = sp + 1;
		while (*v == ' ' || *v == '\t') v++;
		v[strcspn(v, "\r\n")] = 0;
		if (asprintf(&service_env[nenv], "%s=%s", p, v) > 0) nenv++;
	}
	if (f) fclose(f);
	service_env[nenv] = NULL;
	slog("environment: %d variables from /init.environ.rc", nenv);
}

static void run_and_wait(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) { execve(argv[0], argv, service_env); _exit(127); }
	int st = 0;
	if (pid > 0) waitpid(pid, &st, 0);
	slog("%s exited with %d", argv[0], WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

// ---- kernel modules that wait for a property (module lines) ----

#define MAX_MODS 4
#define MODULE_WAIT_S 20
#define MODULE_SETTLE_S 1   // after the property: qseecomd sets it before its listeners all run
struct mod {
	char path[256], name[64], node[64];
	char after_name[96], after_value[92];
	mode_t mode;
	uid_t uid;
	gid_t gid;
	int done;
	time_t met_at;   // when the property first had its value
};
static struct mod mods[MAX_MODS];
static int nmods;

// "name=value" or "name" (any value) into its two parts.
static void parse_condition(const char *cond, char *name, size_t nn, char *value, size_t vn)
{
	const char *eq = strchr(cond, '=');
	size_t l = eq ? (size_t)(eq - cond) : strcspn(cond, " \t");
	snprintf(name, nn, "%.*s", (int)l, cond);
	snprintf(value, vn, "%s", eq ? eq + 1 : "");
	value[strcspn(value, " \t")] = 0;
}

static int condition_met(const char *name, const char *value)
{
	if (!name[0]) return 1;
	char v[PROP_VALUE_MAX] = "";
	__system_property_get(name, v);
	return value[0] ? !strcmp(v, value) : v[0] != 0;
}

// The misc device's node in the root's /dev (its numbers from sysfs), with the owner and mode of Meta's ueventd.rc.
static void make_misc_node(const struct mod *m)
{
	char sys[160], nums[32] = "", dev[96];
	snprintf(sys, sizeof(sys), "/sys/class/misc/%s/dev", m->node);
	snprintf(dev, sizeof(dev), "/dev/%s", m->node);
	unsigned ma = 0, mi = 0;
	if (read_file(sys, nums, sizeof(nums)) || sscanf(nums, "%u:%u", &ma, &mi) != 2) { slog("%s: no %s", m->name, sys); return; }
	unlink(dev);
	if (mknod(dev, S_IFCHR | m->mode, makedev(ma, mi)) < 0 || chown(dev, m->uid, m->gid) < 0 || chmod(dev, m->mode) < 0)
		slog("%s: %s: %s", m->name, dev, strerror(errno));
}

static void load_module(struct mod *m)
{
	char prop[128];
	snprintf(prop, sizeof(prop), "q3s.module.%s", m->name);
	int fd = open(m->path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || syscall(SYS_finit_module, fd, "", 0) < 0) {
		slog("%s: %s: %s", m->name, m->path, strerror(errno));
		prop_set(prop, "failed");
	} else {
		slog("%s: loaded (%s)", m->name, m->path);
		if (m->node[0]) make_misc_node(m);
		prop_set(prop, "loaded");
	}
	if (fd >= 0) close(fd);
	m->done = 1;
}

// ---- the sound card's nodes (sound line) ----
// q3s-androidbase copies /dev/snd when the base starts, but the card only registers once Meta's sensorlock.ko (a
// module line) provides the microphones' regulator, about 20 s later. Once the property has its value, this waits for
// the card's control node in sysfs (ALSA registers it after the card's PCMs), makes every node of /sys/class/sound in
// the root's /dev/snd, then sets q3s.sound to ready (or timeout after SOUND_WAIT_S without a card).
#define SOUND_WAIT_S 20
static struct {
	int wanted, done;
	char after_name[96], after_value[92];
	mode_t mode;
	uid_t uid;
	gid_t gid;
	time_t met_at;
} snd;

static void make_sound_nodes(void)
{
	DIR *d = opendir("/sys/class/sound");
	if (!d) return;
	mkdir("/dev/snd", 0755);
	struct dirent *e;
	int n = 0;
	while ((e = readdir(d))) {
		char sys[300], nums[32] = "", dev[300];
		unsigned ma = 0, mi = 0;
		snprintf(sys, sizeof(sys), "/sys/class/sound/%s/dev", e->d_name);
		if (e->d_name[0] == '.' || read_file(sys, nums, sizeof(nums)) || sscanf(nums, "%u:%u", &ma, &mi) != 2) continue;
		snprintf(dev, sizeof(dev), "/dev/snd/%s", e->d_name);
		unlink(dev);
		if (mknod(dev, S_IFCHR | snd.mode, makedev(ma, mi)) < 0 || chown(dev, snd.uid, snd.gid) < 0 || chmod(dev, snd.mode) < 0)
			slog("sound: %s: %s", dev, strerror(errno));
		else
			n++;
	}
	closedir(d);
	slog("sound: %d nodes in /dev/snd", n);
}

static void run_sound(void)
{
	if (!snd.wanted || snd.done || !condition_met(snd.after_name, snd.after_value)) return;
	if (!snd.met_at) snd.met_at = time(NULL);
	if (access("/sys/class/sound/controlC0/dev", F_OK) == 0) {
		make_sound_nodes();
		prop_set("q3s.sound", "ready");
		snd.done = 1;
	} else if (time(NULL) - snd.met_at >= SOUND_WAIT_S) {
		slog("sound: no card %d s after %s", SOUND_WAIT_S, snd.after_name);
		prop_set("q3s.sound", "timeout");
		snd.done = 1;
	}
}

// Modules whose property has its value, and services that waited for one; called once a second and after every
// property change.
static void run_conditions(time_t started)
{
	run_sound();
	for (int i = 0; i < nmods; i++) {
		struct mod *m = &mods[i];
		if (m->done) continue;
		if (condition_met(m->after_name, m->after_value)) {
			if (!m->met_at) m->met_at = time(NULL);
			if (time(NULL) - m->met_at > MODULE_SETTLE_S) load_module(m);   // whole seconds: at least one full second
		} else if (time(NULL) - started >= MODULE_WAIT_S) {
			char prop[128];
			snprintf(prop, sizeof(prop), "q3s.module.%s", m->name);
			slog("%s: %s never became %s, not loaded", m->name, m->after_name, m->after_value);
			prop_set(prop, "timeout");
			m->done = 1;
		}
	}
	for (int i = 0; i < nsvc; i++) {
		struct svc *s = &svcs[i];
		if (!s->start_now || !s->after_name[0] || s->found < 1 || s->pid > 0 || s->restart_at) continue;
		if (condition_met(s->after_name, s->after_value)) {
			slog("%s: %s is %s, starting", s->name, s->after_name, s->after_value[0] ? s->after_value : "set");
			s->after_name[0] = 0;   // started once; restarts follow the usual rule
			svc_start(s);
		}
	}
}

static void load_config(const char *path)
{
	FILE *f = fopen(path, "re");
	if (!f) fatal(path);
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		char *a = strtok(line, " \t"), *b = strtok(NULL, " \t"), *c = strtok(NULL, "");
		if (!a || *a == '#' || !b) continue;
		if ((!strcmp(a, "service") || !strcmp(a, "allow")) && nsvc < MAX_SVC) {
			struct svc *s = &svcs[nsvc++];
			memset(s, 0, sizeof(*s));
			snprintf(s->name, sizeof(s->name), "%s", b);
			s->start_now = !strcmp(a, "service");
			if (c && !strncmp(c, "after ", 6)) parse_condition(c + 6, s->after_name, sizeof(s->after_name), s->after_value, sizeof(s->after_value));
		} else if (!strcmp(a, "sound")) {
			char user[64] = "", group[64] = "", cond[200] = "";
			unsigned uid, gid;
			if (!c || sscanf(c, "%63s %63s after %199s", user, group, cond) != 3 || aid(user, &uid) || aid(group, &gid)) { slog("bad sound line"); continue; }
			snd.mode = (mode_t)strtoul(b, NULL, 8);
			snd.uid = uid;
			snd.gid = gid;
			parse_condition(cond, snd.after_name, sizeof(snd.after_name), snd.after_value, sizeof(snd.after_value));
			snd.wanted = 1;
		} else if (!strcmp(a, "module") && c && nmods < MAX_MODS) {
			struct mod *m = &mods[nmods];
			memset(m, 0, sizeof(*m));
			snprintf(m->path, sizeof(m->path), "%s", b);
			char cond[200] = "", node[64] = "", mode[16] = "", user[64] = "", group[64] = "";
			int n = sscanf(c, "after %199s node %63s %15s %63s %63s", cond, node, mode, user, group);
			if (n < 1) { slog("bad module line for %s", b); continue; }
			parse_condition(cond, m->after_name, sizeof(m->after_name), m->after_value, sizeof(m->after_value));
			const char *base = strrchr(b, '/') ? strrchr(b, '/') + 1 : b;
			snprintf(m->name, sizeof(m->name), "%.*s", (int)strcspn(base, "."), base);
			if (n == 5) {
				unsigned uid, gid;
				if (aid(user, &uid) || aid(group, &gid)) { slog("bad node owner for %s", b); continue; }
				snprintf(m->node, sizeof(m->node), "%s", node);
				m->mode = (mode_t)strtoul(mode, NULL, 8);
				m->uid = uid;
				m->gid = gid;
			}
			nmods++;
		} else if (!strcmp(a, "prop") && c) {
			if (prop_set(b, c)) slog("config property %s not set", b);
		} else if (!strcmp(a, "native") && c && nsvc < MAX_SVC) {
			struct svc *s = &svcs[nsvc++];
			memset(s, 0, sizeof(*s));
			snprintf(s->name, sizeof(s->name), "%s", b);
			char user[64], group[64];
			int used = 0;
			unsigned uid, gid;
			if (sscanf(c, "%63s %63s %n", user, group, &used) < 2 || aid(user, &uid) || aid(group, &gid)) { slog("bad native line for %s", b); nsvc--; continue; }
			s->uid = uid;
			s->gid = gid;
			int na = 0;
			char *t = strtok(c + used, " \t");
			if (t && !strncmp(t, "caps=", 5)) {
				s->has_caps = 1;
				for (char *n = t + 5, *e; *n; n = e + (*e != 0)) {
					e = n + strcspn(n, ",");
					size_t k;
					for (k = 0; k < sizeof(cap_names) / sizeof(cap_names[0]); k++)
						if (strlen(cap_names[k]) == (size_t)(e - n) && !strncmp(cap_names[k], n, (size_t)(e - n))) break;
					if (k < sizeof(cap_names) / sizeof(cap_names[0])) s->caps |= 1ull << k;
					else slog("%s: unknown capability %.*s, skipped", b, (int)(e - n), n);
				}
				t = strtok(NULL, " \t");
			}
			if (t && !strcmp(t, "after")) {   // after <prop>[=<value>]: start once the property has that value
				t = strtok(NULL, " \t");
				if (t) parse_condition(t, s->after_name, sizeof(s->after_name), s->after_value, sizeof(s->after_value));
				t = strtok(NULL, " \t");
			}
			for (; t && na < MAX_ARGS; t = strtok(NULL, " \t"), na++) {
				snprintf(s->args[na], sizeof(s->args[na]), "%s", t);
				s->argv[na] = s->args[na];
			}
			s->argv[na] = NULL;
			if (na == 0) { slog("native %s has no program", b); nsvc--; continue; }
			snprintf(s->path, sizeof(s->path), "%s", s->args[0]);
			s->found = 2;   // defined here, not from an init script
			s->start_now = 1;
		} else if (!strcmp(a, "restore") && nrestores < 16) {
			snprintf(restores[nrestores].path, sizeof(restores[0].path), "%s", b);
			if (read_file(b, restores[nrestores].value, sizeof(restores[0].value))) slog("restore %s: %s", b, strerror(errno));
			else nrestores++;
		} else if (!strcmp(a, "cpuset") && c) {
			char cpus[64], opt[32] = "";
			if (sscanf(c, "%63s %31s", cpus, opt) < 1) { slog("bad cpuset line for %s", b); continue; }
			make_cpuset(b, cpus, !strcmp(opt, "wake_affine"));
		} else if (!strcmp(a, "mkdir") && c) {
			char mode[16], user[64], group[64];
			unsigned uid, gid;
			if (sscanf(c, "%15s %63s %63s", mode, user, group) != 3 || aid(user, &uid) || aid(group, &gid)) { slog("bad mkdir line for %s", b); continue; }
			mkdir(b, (mode_t)strtoul(mode, NULL, 8));
			if (chown(b, uid, gid) < 0 || chmod(b, (mode_t)strtoul(mode, NULL, 8)) < 0) slog("mkdir %s: %s", b, strerror(errno));
		}
	}
	fclose(f);
}

int main(int argc, char **argv)
{
	if (argc != 2) { fprintf(stderr, "usage: q3s-supervisor <config file>\n"); return 2; }
	setvbuf(stdout, NULL, _IOLBF, 0);
	prctl(PR_SET_CHILD_SUBREAPER, 1);   // as init: orphans of the services come back here, not to systemd
	umask(0);

	int logfd = unix_socket("/dev/socket/logdw", SOCK_DGRAM, 0222);
	prop_bind();
	write_property_info();
	if (prop_area_init() != 0) { slog("property area init failed"); return 1; }
	static const char *propfiles[] = { "/system/build.prop", "/system_ext/etc/build.prop", "/vendor/build.prop", "/vendor/default.prop",
		"/odm/etc/build.prop", "/product/etc/build.prop", "/vendor_dlkm/etc/build.prop", "/odm_dlkm/etc/build.prop" };
	int nprops = 0;
	for (size_t i = 0; i < sizeof(propfiles) / sizeof(propfiles[0]); i++) nprops += load_prop_file(propfiles[i]);
	const char *slot = getenv("Q3S_SLOT_SUFFIX");   // from q3s-androidbase, as Android's init has it from bootconfig
	if (slot && prop_set("ro.boot.slot_suffix", slot)) slog("ro.boot.slot_suffix not set");
	// The user's mains frequency setting (q3s-androidbase, from /etc/q3s/mains-frequency), for q3s-standins.
	const char *user_hz = getenv("Q3S_MAINS_USER_HZ");
	if (user_hz && prop_set("ro.q3s.mains_frequency_user", user_hz)) slog("ro.q3s.mains_frequency_user not set");
	load_config(argv[1]);
	prop_set("ro.property_service.version", "2");
	slog("properties: %d from build.prop files", nprops);
	umask(022);

	int propfd = unix_socket("/dev/socket/property_service", SOCK_STREAM, 0666);
	load_environment();
	char *lc[] = { "/system/bin/linkerconfig", "--target", "/linkerconfig", NULL };
	run_and_wait(lc);

	parse_all_rc();
	resolve_task_profiles();
	for (int i = 0; i < nsvc; i++) {
		struct svc *s = &svcs[i];
		if (s->found < 1) { slog("%s: no usable init script entry, not started", s->name); continue; }
		slog("%s: %s, uid %u, gid %u, %d groups, caps 0x%llx%s%s%s%s", s->name, s->path, s->uid, s->gid, s->ngroups,
		     (unsigned long long)s->caps, s->oneshot ? ", oneshot" : "", s->start_now ? "" : ", on request",
		     s->after_name[0] ? ", after " : "", s->after_name);
		if (s->start_now && !s->after_name[0]) svc_start(s);
	}
	const time_t started = time(NULL);
	run_conditions(started);

	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigprocmask(SIG_BLOCK, &set, NULL);
	int sfd = signalfd(-1, &set, SFD_CLOEXEC);
	if (sfd < 0) fatal("signalfd");

	for (;;) {
		struct pollfd pf[3] = { { logfd, POLLIN, 0 }, { propfd, POLLIN, 0 }, { sfd, POLLIN, 0 } };
		poll(pf, 3, 1000);
		if (pf[0].revents & POLLIN) log_packet(logfd);
		if (pf[1].revents & POLLIN) {
			int c = accept4(propfd, NULL, NULL, SOCK_CLOEXEC);
			if (c >= 0) { property_request(c); close(c); }
			run_conditions(started);
		}
		if (pf[2].revents & POLLIN) {
			struct signalfd_siginfo si;
			if (read(sfd, &si, sizeof(si)) == sizeof(si) && (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)) {
				slog("stopping all services");
				for (int i = 0; i < nsvc; i++) if (svcs[i].pid > 0) kill(-svcs[i].pid, SIGTERM);
				sleep(2);
				for (int i = 0; i < nsvc; i++) if (svcs[i].pid > 0) kill(-svcs[i].pid, SIGKILL);
				while (waitpid(-1, NULL, 0) > 0) {}
				remove_cpusets();
				restore_files();
				return 0;
			}
		}
		int st;
		pid_t pid;
		while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
			for (int i = 0; i < nsvc; i++) {
				struct svc *s = &svcs[i];
				if (s->pid != pid) continue;
				s->pid = 0;
				slog("%s (pid %d) exited with %d", s->name, pid, WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
				if (s->oneshot || s->held) { svc_state(s, "stopped"); break; }
				svc_state(s, "restarting");
				s->restart_at = time(NULL) + 5;
				s->restarts++;
			}
		}
		run_conditions(started);
		time_t now = time(NULL);
		for (int i = 0; i < nsvc; i++) {
			struct svc *s = &svcs[i];
			if (s->restart_at && now >= s->restart_at && s->pid == 0) {
				s->restart_at = 0;
				if (s->restarts > 20) { slog("%s restarted too often, left stopped", s->name); svc_state(s, "stopped"); continue; }
				svc_start(s);
			}
		}
	}
}
