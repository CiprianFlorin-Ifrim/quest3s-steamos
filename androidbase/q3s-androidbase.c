// q3s-androidbase: build the Android root for Meta's tracking services from the headset's own partitions, read
// only, in a private mount namespace, then run a program in it (the supervisor).
//
// Before it runs, q3s-lpmap must have mapped the slot's logical partitions as device-mapper devices q3s-<name>_<slot>.
// Layout, as on Android (system as root):
//   /                 system_<slot>, ext4, read only
//   /vendor /odm /product /system_ext /vendor_dlkm /odm_dlkm   their partitions, read only
//   /apex/<name>      the payload of system/apex/<name>.apex, through a read-only loop device; apex-info-list.xml
//   /dev              a new tmpfs with only the device nodes the services need (ueventd's modes), and a private
//                     binderfs (its own binder contexts, nodes 0666 as ueventd makes them)
//   /data /vision /linkerconfig /mnt /metadata   new tmpfs folders (nothing is kept)
//   /persist /mnt/vendor/persist                 SteamOS's /persist, which is mounted read only
//   /proc /sys        proc, and SteamOS's /sys, with selinuxfs (SELinux has no policy loaded)
// Everything it mounts belongs to its own mount namespace and goes away with the last process in it.
//
//   /postinstall      the tools folder given on the command line, read only (Android uses it only for updates)
//
// Usage: q3s-androidbase <slot suffix> <root dir> <tools dir> <program> [args...]
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/loop.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static void die(const char *what) { fprintf(stderr, "q3s-androidbase: %s: %s\n", what, strerror(errno)); exit(1); }
static void fail(const char *what) { fprintf(stderr, "q3s-androidbase: %s\n", what); exit(1); }

static char root[256];

static const char *at(const char *path)
{
	static char buf[4][512];
	static int i;
	i = (i + 1) & 3;
	snprintf(buf[i], sizeof(buf[i]), "%s%s", root, path);
	return buf[i];
}

static void do_mount(const char *src, const char *dst, const char *type, unsigned long flags, const char *data)
{
	if (mount(src, dst, type, flags, data) < 0) {
		fprintf(stderr, "q3s-androidbase: mount %s on %s: %s\n", src, dst, strerror(errno));
		exit(1);
	}
}

static void ro_ext4(const char *dev, const char *dst) { do_mount(dev, dst, "ext4", MS_RDONLY | MS_NODEV | MS_NOSUID, "noload"); }
static void tmpfs(const char *dst, const char *mode) { do_mount("tmpfs", dst, "tmpfs", MS_NOSUID | MS_NODEV, mode); }

// ---- APEX: the payload is a stored (uncompressed) zip entry, so it can be mounted in place ----

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// Offset and size of a stored entry in a zip file, or -1.
static int zip_stored_entry(int fd, const char *want, uint64_t *off, uint64_t *size)
{
	struct stat st;
	if (fstat(fd, &st) < 0) return -1;
	size_t tail = st.st_size < 65557 ? (size_t)st.st_size : 65557;
	uint8_t *buf = malloc(tail);
	if (!buf || pread(fd, buf, tail, st.st_size - tail) != (ssize_t)tail) { free(buf); return -1; }
	ssize_t eocd = -1;
	for (ssize_t i = (ssize_t)tail - 22; i >= 0; i--)
		if (le32(buf + i) == 0x06054b50) { eocd = i; break; }
	if (eocd < 0) { free(buf); return -1; }
	uint32_t cd_size = le32(buf + eocd + 12), cd_off = le32(buf + eocd + 16);
	free(buf);
	uint8_t *cd = malloc(cd_size);
	if (!cd || pread(fd, cd, cd_size, cd_off) != (ssize_t)cd_size) { free(cd); return -1; }
	int found = -1;
	for (uint32_t p = 0; p + 46 <= cd_size && le32(cd + p) == 0x02014b50;) {
		uint16_t method = le16(cd + p + 10), nlen = le16(cd + p + 28), xlen = le16(cd + p + 30), clen = le16(cd + p + 32);
		uint32_t csize = le32(cd + p + 20), usize = le32(cd + p + 24), loff = le32(cd + p + 42);
		if (nlen == strlen(want) && !memcmp(cd + p + 46, want, nlen) && method == 0 && csize == usize) {
			uint8_t lh[30];
			if (pread(fd, lh, 30, loff) == 30 && le32(lh) == 0x04034b50) {
				*off = loff + 30 + le16(lh + 26) + le16(lh + 28);
				*size = usize;
				found = 0;
			}
			break;
		}
		p += 46 + nlen + xlen + clen;
	}
	free(cd);
	return found;
}

static void read_entry(int fd, const char *name, uint8_t *out, size_t max, size_t *len)
{
	uint64_t off, size;
	*len = 0;
	if (zip_stored_entry(fd, name, &off, &size) == 0 && size <= max && pread(fd, out, size, (off_t)off) == (ssize_t)size) *len = size;
}

// apex_manifest.pb: field 1 = name (string), field 2 = version (varint).
static void parse_manifest(const uint8_t *p, size_t n, char *name, size_t nmax, uint64_t *version)
{
	size_t i = 0;
	name[0] = 0;
	*version = 0;
	while (i < n) {
		uint64_t key = 0;
		for (int s = 0; i < n; s += 7) { key |= (uint64_t)(p[i] & 0x7f) << s; if (!(p[i++] & 0x80)) break; }
		uint64_t v = 0;
		if ((key & 7) == 0) {
			for (int s = 0; i < n; s += 7) { v |= (uint64_t)(p[i] & 0x7f) << s; if (!(p[i++] & 0x80)) break; }
			if (key >> 3 == 2) *version = v;
		} else if ((key & 7) == 2) {
			for (int s = 0; i < n; s += 7) { v |= (uint64_t)(p[i] & 0x7f) << s; if (!(p[i++] & 0x80)) break; }
			if (key >> 3 == 1 && v < nmax) { memcpy(name, p + i, v); name[v] = 0; }
			i += v;
		} else
			break;
	}
}

static FILE *apex_info;

static void mount_apex(const char *name, const char *alias)
{
	char path[512], mnt[512];
	snprintf(path, sizeof(path), "%s/system/apex/%s.apex", root, name);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) die(path);
	uint64_t off, size;
	if (zip_stored_entry(fd, "apex_payload.img", &off, &size)) fail("apex payload not found or compressed");
	uint8_t man[4096];
	size_t mlen;
	read_entry(fd, "apex_manifest.pb", man, sizeof(man), &mlen);
	char mname[256];
	uint64_t version;
	parse_manifest(man, mlen, mname, sizeof(mname), &version);

	int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) die("/dev/loop-control");
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	if (n < 0) die("LOOP_CTL_GET_FREE");
	close(ctl);
	char loopdev[64];
	snprintf(loopdev, sizeof(loopdev), "/dev/loop%d", n);
	int lfd = open(loopdev, O_RDONLY | O_CLOEXEC);
	if (lfd < 0) die(loopdev);
	struct loop_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.fd = (uint32_t)fd;
	cfg.info.lo_offset = off;
	cfg.info.lo_sizelimit = size;
	cfg.info.lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR;
	snprintf((char *)cfg.info.lo_file_name, sizeof(cfg.info.lo_file_name), "q3s-apex-%s", name);
	if (ioctl(lfd, LOOP_CONFIGURE, &cfg) < 0) die("LOOP_CONFIGURE");
	snprintf(mnt, sizeof(mnt), "%s/apex/%s", root, name);
	mkdir(mnt, 0755);
	ro_ext4(loopdev, mnt);
	close(lfd);   // with LO_FLAGS_AUTOCLEAR the loop device goes away once the mount does
	close(fd);
	if (alias) {
		snprintf(mnt, sizeof(mnt), "%s/apex/%s", root, alias);
		mkdir(mnt, 0755);
		char src[512];
		snprintf(src, sizeof(src), "%s/apex/%s", root, name);
		do_mount(src, mnt, NULL, MS_BIND, NULL);
	}
	fprintf(apex_info, " <apex-info moduleName=\"%s\" modulePath=\"/system/apex/%s.apex\" preinstalledModulePath=\"/system/apex/%s.apex\""
		" versionCode=\"%" PRIu64 "\" versionName=\"\" isFactory=\"true\" isActive=\"true\" lastUpdateMillis=\"0\" provideSharedApexLibs=\"false\"/>\n",
		mname[0] ? mname : name, name, name, version);
	printf("apex %s (%s, version %" PRIu64 ") on %s%s%s\n", name, mname, version, loopdev, alias ? ", also as " : "", alias ? alias : "");
}

// The kernel's node for the device-mapper device <name> (/dev/dm-N), found through sysfs, so that nothing waits
// for udev to make the /dev/mapper links. Returns 0 when found.
static int dm_node(const char *name, char *out, size_t len)
{
	for (int n = 0; n < 256; n++) {
		char p[64], got[128];
		snprintf(p, sizeof(p), "/sys/block/dm-%d/dm/name", n);
		FILE *f = fopen(p, "r");
		if (!f) continue;
		int ok = fgets(got, sizeof(got), f) != NULL;
		fclose(f);
		if (!ok) continue;
		got[strcspn(got, "\n")] = 0;
		if (!strcmp(got, name)) { snprintf(out, len, "/dev/dm-%d", n); return 0; }
	}
	return -1;
}

// ---- /dev ----

// A device node in the root's own /dev, with the same device numbers as SteamOS's node and the owner and mode
// that Android's ueventd.rc gives it.
static void make_node(const char *name, mode_t mode, uid_t uid, gid_t gid)
{
	char src[128], dst[512];
	snprintf(src, sizeof(src), "/dev/%s", name);
	snprintf(dst, sizeof(dst), "%s/dev/%s", root, name);
	struct stat st;
	if (stat(src, &st) < 0 || !S_ISCHR(st.st_mode)) { fprintf(stderr, "q3s-androidbase: %s missing, skipped\n", src); return; }
	if (mknod(dst, S_IFCHR | mode, st.st_rdev) < 0) die(dst);
	if (chown(dst, uid, gid) < 0 || chmod(dst, mode) < 0) die(dst);
}

int main(int argc, char **argv)
{
	if (argc < 5) { fprintf(stderr, "usage: q3s-androidbase <slot suffix> <root dir> <tools dir> <program> [args...]\n"); return 2; }
	const char *slot = argv[1];
	snprintf(root, sizeof(root), "%s", argv[2]);

	if (unshare(CLONE_NEWNS) < 0) die("unshare(CLONE_NEWNS)");
	do_mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	mkdir(root, 0755);

	char dev[128], name[64];
	snprintf(name, sizeof(name), "q3s-system%s", slot);
	if (dm_node(name, dev, sizeof(dev))) { fprintf(stderr, "q3s-androidbase: %s is not mapped (run q3s-lpmap map first)\n", name); return 1; }
	ro_ext4(dev, root);
	static const char *parts[] = { "vendor", "odm", "product", "system_ext", "vendor_dlkm", "odm_dlkm" };
	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		char mp[64];
		snprintf(name, sizeof(name), "q3s-%s%s", parts[i], slot);
		snprintf(mp, sizeof(mp), "/%s", parts[i]);
		if (dm_node(name, dev, sizeof(dev)) == 0) ro_ext4(dev, at(mp));
		else fprintf(stderr, "q3s-androidbase: %s not mapped, %s stays empty\n", name, mp);
	}

	do_mount("tmpfs", at("/dev"), "tmpfs", MS_NOSUID, "mode=0755");
	tmpfs(at("/data"), "mode=0771");
	tmpfs(at("/vision"), "mode=0771");
	tmpfs(at("/linkerconfig"), "mode=0755");
	tmpfs(at("/mnt"), "mode=0755");
	tmpfs(at("/metadata"), "mode=0755");
	tmpfs(at("/apex"), "mode=0755");
	do_mount(argv[3], at("/postinstall"), NULL, MS_BIND, NULL);
	do_mount(NULL, at("/postinstall"), NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL);
	do_mount("proc", at("/proc"), "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	do_mount("/sys", at("/sys"), NULL, MS_BIND | MS_REC, NULL);
	// Android's libselinux needs selinuxfs (servicemanager checks selinux_status_open), and it ignores a read-only
	// selinuxfs on purpose (the container convention for "SELinux disabled"). The kernel has SELinux with no policy
	// loaded, which allows every access. Only root can change SELinux state through it; Meta's services run as
	// their own non-root users, and nothing in this root loads a policy (Android's init never runs).
	do_mount("selinuxfs", at("/sys/fs/selinux"), "selinuxfs", MS_NOSUID | MS_NOEXEC, NULL);
	// With no policy every class is unknown to libselinux, and deny_unknown (1 here) makes selinux_check_access
	// refuse before it asks the kernel, which would allow. In this namespace only, deny_unknown reads 0.
	FILE *du = fopen(at("/mnt/.selinux_deny_unknown"), "w");
	if (!du || fputs("0\n", du) < 0 || fclose(du)) die("deny_unknown file");
	do_mount(at("/mnt/.selinux_deny_unknown"), at("/sys/fs/selinux/deny_unknown"), NULL, MS_BIND | MS_RDONLY, NULL);
	do_mount(NULL, at("/sys/fs/selinux/deny_unknown"), NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	if (access("/persist/calibration", F_OK) == 0) {
		do_mount("/persist", at("/persist"), NULL, MS_BIND, NULL);
		do_mount(NULL, at("/persist"), NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
		mkdir(at("/mnt/vendor"), 0755);
		mkdir(at("/mnt/vendor/persist"), 0755);
		do_mount(at("/persist"), at("/mnt/vendor/persist"), NULL, MS_BIND, NULL);
		do_mount(NULL, at("/mnt/vendor/persist"), NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	}

	static const char *nodes[] = { "null", "zero", "full", "random", "urandom", "ashmem" };
	for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) make_node(nodes[i], 0666, 0, 0);
	make_node("kmsg", 0620, 0, 1000);
	mkdir(at("/dev/socket"), 0755);
	mkdir(at("/dev/__properties__"), 0711);
	mkdir(at("/dev/binderfs"), 0755);
	do_mount("binder", at("/dev/binderfs"), "binder", MS_NOSUID | MS_NOEXEC, "max=1048576");
	static const char *binders[] = { "binder", "hwbinder", "vndbinder" };
	for (size_t i = 0; i < 3; i++) {
		char node[64];
		snprintf(node, sizeof(node), "/dev/binderfs/%s", binders[i]);
		if (chmod(at(node), 0666) < 0) die(node);   // this binderfs instance is the root's own
		char target[64], link[64];
		snprintf(target, sizeof(target), "binderfs/%s", binders[i]);
		snprintf(link, sizeof(link), "/dev/%s", binders[i]);
		if (symlink(target, at(link)) < 0) die("binder link");
	}

	char path[512];
	snprintf(path, sizeof(path), "%s/apex/apex-info-list.xml", root);
	apex_info = fopen(path, "w");
	if (!apex_info) die(path);
	fprintf(apex_info, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<apex-info-list>\n");
	mount_apex("com.android.runtime", NULL);
	mount_apex("com.android.i18n", NULL);
	mount_apex("com.android.tzdata", NULL);
	char vndk[64];
	FILE *bp = fopen(at("/vendor/build.prop"), "r");
	vndk[0] = 0;
	if (bp) {
		char line[256];
		while (fgets(line, sizeof(line), bp))
			if (!strncmp(line, "ro.vndk.version=", 16)) { snprintf(vndk, sizeof(vndk), "com.android.vndk.v%.16s", line + 16); vndk[strcspn(vndk, "\r\n")] = 0; }
		fclose(bp);
	}
	mount_apex("com.android.vndk.current", vndk[0] ? vndk : NULL);
	fprintf(apex_info, "</apex-info-list>\n");
	fclose(apex_info);

	if (chroot(root) < 0) die("chroot");
	if (chdir("/") < 0) die("chdir");
	fflush(stdout);
	execv(argv[4], argv + 4);
	die(argv[4]);
}
