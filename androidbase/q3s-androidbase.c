// q3s-androidbase: build the Android root for Meta's tracking services from the headset's own partitions, read
// only, in a private mount namespace, then run a program in it (the supervisor).
//
// Before it runs, q3s-lpmap must have mapped the slot's logical partitions as device-mapper devices q3s-<name>_<slot>.
// Layout, as on Android (system as root):
//   /                 system_<slot>, ext4, read only
//   /vendor /odm /product /system_ext /vendor_dlkm /odm_dlkm   their partitions, read only
//   /apex/<name>      the payload of system/apex/<name>.apex (runtime, i18n, tzdata, os.statsd, vndk), through a
//                     read-only loop device; apex-info-list.xml
//   /dev              a new tmpfs with only the device nodes the services need (ueventd's modes), and a private
//                     binderfs (its own binder contexts, nodes 0666 as ueventd makes them)
//   /data /vision /linkerconfig /mnt /metadata   new tmpfs folders (nothing is kept), except:
//   /data/vendor/wifi /var/lib/q3s/android/data/vendor/wifi, kept across boots as Android keeps /data: Qualcomm's
//                     cnss-daemon stores what it learns there (the list of access points with power save
//                     problems, calibration files when the firmware asks for them)
//   /data/vendor/q3s  /var/lib/q3s/android/data/vendor/q3s, kept the same way: the preferences that Meta's services
//                     write to q3s-standins' preferences service (Horizon keeps them in /data too)
//   /vision/insideout /var/lib/q3s/android/vision/insideout, kept the same way: the head tracker's map database
//                     (mapdb) and anchor cache. Horizon keeps them on its own 512 MiB vision partition; the
//                     tracker prunes the database to its size limit itself
//   /persist /mnt/vendor/persist                 SteamOS's /persist, which is mounted read only
//   /mnt/q3s-audio    SteamOS's /run/q3s-audio: the audio pipes to SteamOS's PipeWire (q3s-audiobridge)
//   /mnt/q3s-sensorlock   SteamOS's /run/q3s-sensorlock: the sensor lock state (q3s-sensorlockstate)
//   /vendor/firmware /odm/firmware /system/etc/firmware   filtered: no SyncBoss, controller or update images
//   /system /vendor /odm etc/vintf/manifest   filtered: HALs the base never runs are not declared
//   /dev/cpuset       Android's cpuset hierarchy (cgroup v1, cpuset only), and /dev/cgroup_info/cgroup.rc
//   SyncBoss swd/update_firmware                 /dev/null bound over it (no microcontroller flashing)
//   /sys/power/state wakeup_count wake_lock wake_unlock   RAM copies (SteamOS keeps power control)
//   /sys/class/backlight/panel0-backlight/brightness      RAM copy (SteamOS keeps the display)
// On the SteamOS side it gives the SyncBoss control files and the camera indicator's LED files to system, as Meta's init
// scripts do.
//   /proc /sys        proc, and SteamOS's /sys, with selinuxfs (SELinux has no policy loaded; in this namespace
//                     deny_unknown reads 0 and the class names of Android's policy are listed)
// Everything it mounts belongs to its own mount namespace and goes away with the last process in it.
//
//   /postinstall      the tools folder given on the command line, read only (Android uses it only for updates)
//
// Usage: q3s-androidbase <slot suffix> <root dir> <tools dir> <program> [args...]
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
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

// mkdir -p: every folder of path, each made with mode when it is missing.
static void mkdir_p(const char *path, mode_t mode)
{
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *q = buf + 1;; q++) {
		char *slash = strchr(q, '/');
		if (slash) *slash = 0;
		if (mkdir(buf, mode) < 0 && errno != EEXIST) die(buf);
		if (!slash) return;
		*slash = '/';
		q = slash;
	}
}

// A folder of the Android root kept across boots in SteamOS's /var/lib/q3s (/var is kept, as on SteamOS; the init
// bound it before SteamOS started). The folder there gets the owner and mode that Android gives the folder.
#define PERSIST_HOME "/var/lib/q3s/android"
static void persistent_dir(const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	char host[256];
	snprintf(host, sizeof(host), "%s%s", PERSIST_HOME, path);
	mkdir_p(host, 0755);
	if (chown(host, uid, gid) < 0 || chmod(host, mode) < 0) die(host);
	mkdir_p(at(path), 0771);
	if (chmod(at(path), mode) < 0) die(at(path));
	do_mount(host, at(path), NULL, MS_BIND, NULL);
	do_mount(NULL, at(path), NULL, MS_REMOUNT | MS_BIND | MS_NOSUID | MS_NODEV, NULL);
}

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

// Device nodes Meta's services open, with the owner and mode of Meta's ueventd.rc (vendor and system). The first
// matching rule wins. SteamOS's /dev is the source of the device numbers.
static const struct { const char *pattern; mode_t mode; uid_t uid; gid_t gid; } dev_rules[] = {
	{ "syncboss*", 0664, 1000, 1000 },        // SyncBoss: IMU, controllers, camera timing
	{ "powerstate_mgr0", 0664, 1000, 1000 },
	{ "vd6281*", 0664, 1000, 1000 },
	{ "video32", 0666, 1000, 1006 },
	{ "video33", 0666, 1000, 1006 },
	{ "video*", 0660, 1000, 1006 },           // camera (group camera)
	{ "media*", 0660, 1000, 1006 },
	{ "v4l-subdev*", 0660, 1000, 1006 },
	{ "cvp*", 0666, 1000, 1006 },             // EVA computer vision engine
	{ "kgsl-3d0", 0666, 1000, 1000 },
	{ "synx_device", 0660, 0, 1006 },         // Qualcomm synx hardware fences (mrsystemservice; group camera)
	{ "adsprpc-smd", 0664, 1000, 1000 },      // FastRPC to the DSPs
	{ "adsprpc-smd-secure", 0644, 1000, 1000 },
	{ "iio:device*", 0664, 1000, 1000 },
	{ "uhid", 0660, 3011, 3011 },
	{ "ion", 0664, 1000, 1000 },
	{ "aud_pasthru_adsp", 0660, 1000, 1005 }, // audio: the packet router to the ADSP (system:audio, as Meta's ueventd.rc)
	{ "msm_audio_ion*", 0660, 1000, 1005 },   // audio: DSP shared memory
	{ "msm_audio_cal", 0660, 1000, 1005 },
	{ "qseecom", 0660, 1000, 1026 },          // TrustZone: Meta's listener daemon and clients (system:drmrpc)
	{ "smcinvoke", 0660, 1000, 1026 },
};

// TrustZone's storage for Meta's listener daemon qseecomd (task 16.4), as Meta's ueventd.rc and fstab give them:
// the UFS RPMB unit's bsg node flat in /dev (system 0600), the UFS query node, and the raw ssd partition at its
// by-name path. The persist partition stays read-only in the root, so its file listener cannot write there.
static void make_tz_nodes(void)
{
	static const struct { const char *src, *dst; mode_t mode; uid_t uid; gid_t gid; } bsg[] = {
		{ "/dev/bsg/0:0:0:49476", "/dev/0:0:0:49476", 0600, 1000, 1000 },
		{ "/dev/bsg/ufs-bsg0", "/dev/ufs-bsg0", 0600, 0, 0 },
	};
	char dst[512];
	struct stat st;
	for (size_t i = 0; i < sizeof(bsg) / sizeof(bsg[0]); i++) {
		snprintf(dst, sizeof(dst), "%s%s", root, bsg[i].dst);
		if (stat(bsg[i].src, &st) < 0 || !S_ISCHR(st.st_mode)) { fprintf(stderr, "q3s-androidbase: %s missing, skipped\n", bsg[i].src); continue; }
		if (mknod(dst, S_IFCHR | bsg[i].mode, st.st_rdev) < 0 || chown(dst, bsg[i].uid, bsg[i].gid) < 0) die(dst);
	}
	if (stat("/dev/disk/by-partlabel/ssd", &st) < 0 || !S_ISBLK(st.st_mode)) { fprintf(stderr, "q3s-androidbase: no ssd partition, skipped\n"); return; }
	// /dev/block/bootdevice is a link to the UFS controller's folder, as ueventd makes it: Meta's librpmb reads the
	// link to tell UFS from eMMC, and with a plain folder its RPMB listener fails ("Unable to read boot device", then
	// TrustZone cannot load an app).
	char real[PATH_MAX], ufs[128] = "", link[256];   // realpath needs PATH_MAX (glibc's fortify aborts otherwise)
	if (realpath("/sys/block/sda/device", real))
		for (char *t = strtok(real, "/"); t; t = strtok(NULL, "/")) if (strstr(t, ".ufshc")) { snprintf(ufs, sizeof(ufs), "%s", t); break; }
	if (!ufs[0]) { fprintf(stderr, "q3s-androidbase: no UFS controller for sda, ssd skipped\n"); return; }
	mkdir(at("/dev/block"), 0755);
	mkdir(at("/dev/block/platform"), 0755);
	mkdir(at("/dev/block/platform/soc"), 0755);
	snprintf(link, sizeof(link), "/dev/block/platform/soc/%s", ufs);
	mkdir(at(link), 0755);
	snprintf(link, sizeof(link), "/dev/block/platform/soc/%s/by-name", ufs);
	mkdir(at(link), 0755);
	snprintf(dst, sizeof(dst), "%s/dev/block/ssd", root);
	if (mknod(dst, S_IFBLK | 0600, st.st_rdev) < 0) die(dst);
	snprintf(link, sizeof(link), "/dev/block/platform/soc/%s/by-name/ssd", ufs);
	if (symlink("/dev/block/ssd", at(link)) < 0) die("ssd link");
	snprintf(link, sizeof(link), "/dev/block/platform/soc/%s", ufs);
	if (symlink(link, at("/dev/block/bootdevice")) < 0) die("bootdevice link");
}

static void make_rule_nodes(void)
{
	DIR *d = opendir("/dev");
	if (!d) die("/dev");
	struct dirent *e;
	int n = 0;
	while ((e = readdir(d))) {
		for (size_t i = 0; i < sizeof(dev_rules) / sizeof(dev_rules[0]); i++) {
			if (fnmatch(dev_rules[i].pattern, e->d_name, 0)) continue;
			char src[300];
			struct stat st;
			snprintf(src, sizeof(src), "/dev/%s", e->d_name);
			if (stat(src, &st) == 0 && S_ISCHR(st.st_mode)) { make_node(e->d_name, dev_rules[i].mode, dev_rules[i].uid, dev_rules[i].gid); n++; }
			break;
		}
	}
	closedir(d);
	// The sound card's ALSA nodes (/dev/snd/*, system:audio 0660, as ueventd.rc), for Meta's audio HAL (task 16.3).
	d = opendir("/dev/snd");
	if (d) {
		mkdir(at("/dev/snd"), 0755);
		while ((e = readdir(d))) {
			char rel[300], src[320];
			struct stat st;
			snprintf(rel, sizeof(rel), "snd/%s", e->d_name);
			snprintf(src, sizeof(src), "/dev/%s", rel);
			if (stat(src, &st) < 0 || !S_ISCHR(st.st_mode)) continue;
			make_node(rel, 0660, 1000, 1005);
			n++;
		}
		closedir(d);
	}
	// DMA-BUF heaps: every heap 0444 system system, as ueventd.rc.
	d = opendir("/dev/dma_heap");
	if (d) {
		mkdir(at("/dev/dma_heap"), 0755);
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.') continue;
			char rel[300];
			snprintf(rel, sizeof(rel), "dma_heap/%s", e->d_name);
			make_node(rel, 0444, 1000, 1000);
			n++;
		}
		closedir(d);
	}
	printf("device nodes: %d from the ueventd rules\n", n);
}

// Firmware images that must never be visible to Meta's services: SyncBoss (nRF) and controller images and
// firmware-update tools. With them hidden, nothing in the root can flash the microcontroller or the controllers.
static const char *fw_blocked[] = { "syncboss", "jedi", "lcon", "ruby", "archive", "pacific", "starlet", "coulee",
	"barista", "cobalt", "captouch", "nrf", "unwind", "downgrade", "elk", "fwupdate" };

// VINTF manifest fragments of HALs that the base never runs: power, thermal and clocks (Meta's perf_service), the
// display composers and the GPU control HAL, whose hardware SteamOS owns, and Android's stats service (statsd:
// there is no telemetry collection here). Meta's sensor lock HAL runs since task 16.4 (TrustZone, the microphones).
// Hidden, they are not declared, and a client's getService() returns at once instead of waiting forever for a
// HAL that never starts.
static const char *vintf_blocked[] = { "perfservice", "graphics.composer", "display.composer", "gpucontrol", "frameworks.stats" };

#define LIST(a) a, sizeof(a) / sizeof(a[0])

static int is_blocked(const char *name, const char *const *list, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (strcasestr(name, list[i])) return 1;
	return 0;
}

// Replace a folder by a read-only tmpfs that holds bind mounts of every entry except the blocked ones.
static void filter_dir(const char *dir, const char *const *list, size_t nlist, const char *what)
{
	char orig[512], path[1024], src[1024];
	if (access(at(dir), F_OK)) return;
	static int count;
	snprintf(orig, sizeof(orig), "%s/mnt/.filter%d", root, count++);
	mkdir(orig, 0700);
	do_mount(at(dir), orig, NULL, MS_BIND, NULL);
	tmpfs(at(dir), "mode=0755");
	DIR *d = opendir(orig);
	if (!d) die(orig);
	struct dirent *e;
	int kept = 0, hidden = 0;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (is_blocked(e->d_name, list, nlist)) { hidden++; printf("%s hidden: %s/%s\n", what, dir, e->d_name); continue; }
		snprintf(src, sizeof(src), "%s/%s", orig, e->d_name);
		snprintf(path, sizeof(path), "%s%s/%s", root, dir, e->d_name);
		struct stat st;
		if (lstat(src, &st) < 0) continue;
		if (S_ISLNK(st.st_mode)) {
			char t[512];
			ssize_t l = readlink(src, t, sizeof(t) - 1);
			if (l < 0) continue;
			t[l] = 0;
			if (is_blocked(t, list, nlist)) { hidden++; continue; }
			if (symlink(t, path) < 0) die(path);
		} else {
			if (S_ISDIR(st.st_mode)) mkdir(path, 0755);
			else { int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644); if (fd < 0) die(path); close(fd); }
			do_mount(src, path, NULL, MS_BIND | MS_REC, NULL);
		}
		kept++;
	}
	closedir(d);
	do_mount(NULL, at(dir), NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "mode=0755");
	umount2(orig, MNT_DETACH);
	printf("%s %s: %d entries kept, %d hidden\n", what, dir, kept, hidden);
}

// Bind /dev/null over a sysfs file, so that a write to it goes nowhere, and check that it took.
static void cover_sysfs(const char *path)
{
	if (access(at(path), F_OK)) return;
	do_mount(at("/dev/null"), at(path), NULL, MS_BIND, NULL);
	struct stat st;
	if (stat(at(path), &st) < 0 || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(1, 3)) fail("sysfs cover did not take");
	printf("covered with /dev/null: %s\n", path);
}

// Bind a RAM file with the given content over a sysfs file, so that Android's code reads and writes the copy.
static void shadow_sysfs(const char *path, const char *content)
{
	if (access(at(path), F_OK)) return;
	char file[512];
	static int count;
	mkdir(at("/mnt/.shadow"), 0755);
	snprintf(file, sizeof(file), "%s/mnt/.shadow/%d", root, count++);
	int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0664);
	if (fd < 0 || write(fd, content, strlen(content)) < 0) die(file);
	if (fchown(fd, 1000, 1000) < 0) die(file);   // Android's init gives these files to system
	close(fd);
	do_mount(file, at(path), NULL, MS_BIND, NULL);
	printf("shadowed in RAM: %s\n", path);
}

// The SyncBoss control files that Meta's init.anorak.rc gives to system (chown system system, chmod 664) once the
// modules are loaded ("Change permissions for Syncboss nodes"). swd/update_firmware is deliberately not in this
// list: it stays root's on SteamOS and is /dev/null inside the root.
static const char *syncboss_control[] = { "cpu_affinity", "enable_data_headers", "minimum_time_between_transactions_us",
	"next_avail_seq_num", "num_rejected_transactions", "poll_prio", "power", "reset", "spi_max_clk_rate", "stats",
	"streaming", "transaction_length", "transaction_period_us" };

// Android's cpuset hierarchy at /dev/cpuset: cgroup v1, cpuset only, "noprefix" (files "cpus", "tasks"), owned by
// system, as Android's cgroups.json mounts it. systemd keeps the cgroup v2 tree and every other controller; SteamOS
// enables no cpuset controller in v2, so the kernel lets cpuset be bound to this v1 hierarchy instead. The
// hierarchy is kernel-wide: the supervisor removes the cpusets it makes when it stops, which frees cpuset again.
// /dev/cgroup_info/cgroup.rc tells Android's libprocessgroup (in Meta's services) which controllers exist, in
// the format of the headset's libcgrouprc: header {version 1, count}, then {version, flags, name[16], path[32]}
// per controller (flags 1: mounted). Only cpuset is listed; task profile actions on other controllers are skipped
// by libprocessgroup.
static void cpuset_hierarchy(void)
{
	mkdir(at("/dev/cpuset"), 0755);
	do_mount("none", at("/dev/cpuset"), "cgroup", MS_NOSUID | MS_NODEV | MS_NOEXEC, "cpuset,noprefix");
	if (chown(at("/dev/cpuset"), 1000, 1000) < 0 || chmod(at("/dev/cpuset"), 0755) < 0) die("/dev/cpuset");
	struct { uint32_t version, flags; char name[16], path[32]; } c = { 1, 1, "cpuset", "/dev/cpuset" };
	struct { uint32_t version, count; } h = { 1, 1 };
	_Static_assert(sizeof(c) == 56, "libcgrouprc controller entry is 56 bytes");
	mkdir(at("/dev/cgroup_info"), 0711);
	if (chown(at("/dev/cgroup_info"), 1000, 1000) < 0) die("/dev/cgroup_info");
	int fd = open(at("/dev/cgroup_info/cgroup.rc"), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0444);
	if (fd < 0 || write(fd, &h, sizeof(h)) != sizeof(h) || write(fd, &c, sizeof(c)) != sizeof(c) || close(fd) < 0) die("cgroup.rc");
	if (chown(at("/dev/cgroup_info/cgroup.rc"), 1000, 1000) < 0) die("cgroup.rc");
	printf("cpuset hierarchy at /dev/cpuset, cgroup.rc written\n");
}

static void syncboss_sysfs(void)
{
	int n = 0;
	for (size_t i = 0; i < sizeof(syncboss_control) / sizeof(syncboss_control[0]); i++) {
		char p[256];
		snprintf(p, sizeof(p), "/sys/devices/virtual/misc/syncboss0/spi/control/%s", syncboss_control[i]);
		if (chown(p, 1000, 1000) == 0 && chmod(p, 0664) == 0) n++;
		else fprintf(stderr, "q3s-androidbase: %s: %s\n", p, strerror(errno));
	}
	// Meta's init: "Set cpu affinity for kthreads contributing to tracking (eg syncboss, spi)".
	FILE *f = fopen("/sys/devices/virtual/misc/syncboss0/spi/control/cpu_affinity", "w");
	if (f) { fputs("07", f); fclose(f); }
	printf("SyncBoss control files given to system: %d\n", n);
}

// The class and permission names of Android's own policy, in selinuxfs, in this namespace only. With no policy
// loaded, selinuxfs lists no class, so libselinux cannot name the classes that servicemanager and hwservicemanager
// check (service_manager, hwservice_manager) and logs "Unknown class" on every request (hundreds of lines a
// second). With the names from plat_sepolicy.cil (classorder for the class values; common permissions first, then
// the class's own, as the kernel numbers them), libselinux names them and asks the kernel, which has no policy
// and allows, as before.
static void selinux_classes(void)
{
	enum { MAXC = 192, MAXCOMMON = 32 };
	static char buf[4 << 20];
	static struct { char name[64]; const char *perms; size_t plen; const char *common; } cls[MAXC];
	static struct { char name[64]; const char *perms; size_t plen; } com[MAXCOMMON];
	int ncls = 0, ncom = 0;
	FILE *f = fopen(at("/system/etc/selinux/plat_sepolicy.cil"), "r");
	if (!f) die("plat_sepolicy.cil");
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	const char *order = NULL;
	for (char *l = buf; l && *l; ) {
		char *e = strchr(l, '\n');
		if (e) *e = 0;
		// Keywords are matched with their space: "(class " is not "(classcommon " or "(classpermission ".
		char name[64], other[64];
		const char *list = strchr(l, ' ') ? strchr(strchr(l, ' ') + 1, '(') : NULL;
		if (!strncmp(l, "(common ", 8) && list && ncom < MAXCOMMON && sscanf(l + 8, "%63s", name) == 1) {
			snprintf(com[ncom].name, sizeof(com[0].name), "%s", name);
			com[ncom].perms = list + 1;
			com[ncom].plen = strcspn(list + 1, ")");
			ncom++;
		} else if (!strncmp(l, "(class ", 7) && list && ncls < MAXC && sscanf(l + 7, "%63s", name) == 1) {
			snprintf(cls[ncls].name, sizeof(cls[0].name), "%s", name);
			cls[ncls].perms = list + 1;
			cls[ncls].plen = strcspn(list + 1, ")");
			ncls++;
		} else if (!strncmp(l, "(classcommon ", 13) && sscanf(l + 13, "%63s %63[^)]", name, other) == 2) {
			for (int i = 0; i < ncls; i++)
				if (!strcmp(cls[i].name, name))
					for (int j = 0; j < ncom; j++)
						if (!strcmp(com[j].name, other)) cls[i].common = com[j].name;
		} else if (!strncmp(l, "(classorder (", 13) && !order) {
			order = l + 13;
		}
		l = e ? e + 1 : NULL;
	}
	if (!order || !ncls) fail("plat_sepolicy.cil has no classes");
	tmpfs(at("/sys/fs/selinux/class"), "mode=0555");
	int value = 0, written = 0;
	for (const char *o = order; *o && *o != ')'; ) {
		size_t len = strcspn(o, " )");
		if (len) {
			char name[64];
			snprintf(name, sizeof(name), "%.*s", (int)len, o);
			value++;
			for (int i = 0; i < ncls; i++) {
				if (strcmp(cls[i].name, name)) continue;
				char dir[512], file[640], num[16];
				snprintf(dir, sizeof(dir), "%s/sys/fs/selinux/class/%s", root, name);
				if (mkdir(dir, 0555) < 0) die(dir);
				snprintf(file, sizeof(file), "%s/index", dir);
				snprintf(num, sizeof(num), "%d", value);
				FILE *x = fopen(file, "w");
				if (!x || fputs(num, x) < 0 || fclose(x)) die(file);
				snprintf(file, sizeof(file), "%s/perms", dir);
				if (mkdir(file, 0555) < 0) die(file);
				int perm = 0;
				const char *lists[2] = { NULL, cls[i].perms };
				size_t lens[2] = { 0, cls[i].plen };
				for (int j = 0; j < ncom && cls[i].common; j++)
					if (com[j].name == cls[i].common) { lists[0] = com[j].perms; lens[0] = com[j].plen; }
				for (int k = 0; k < 2; k++)
					for (const char *pp = lists[k], *end = pp ? pp + lens[k] : NULL; pp && pp < end; ) {
						size_t pl = strcspn(pp, " )");
						if (pl && pp + pl <= end) {
							snprintf(file, sizeof(file), "%s/perms/%.*s", dir, (int)pl, pp);
							snprintf(num, sizeof(num), "%d", ++perm);
							x = fopen(file, "w");
							if (!x || fputs(num, x) < 0 || fclose(x)) die(file);
						}
						pp += pl + (pp[pl] == ' ');
						if (!pl) break;
					}
				written++;
			}
		}
		o += len + (o[len] == ' ');
		if (!len) break;
	}
	do_mount(NULL, at("/sys/fs/selinux/class"), NULL, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, "mode=0555");
	printf("SELinux class names from plat_sepolicy.cil: %d classes\n", written);
}

// The sound card's state node, which Qualcomm's AGM (in Meta's audio HAL) waits on before it starts. Meta's init gives
// it to media:audio; here group media too, because SteamOS's gid 1005 is its "fpga" group, which the steamos user is
// in. The HAL's user (audioserver) is in the media group, so it gets the same access as on Android (task 16.3).
static void snd_sysfs(void)
{
	const char *p = "/sys/kernel/snd_card/card_state";
	if (access(p, F_OK) < 0) { printf("%s missing: no sound card yet\n", p); return; }
	if (chown(p, 1013, 1013) < 0) fprintf(stderr, "q3s-androidbase: %s: %s\n", p, strerror(errno));
}

// Meta's light HAL drives the white camera indicator. Give it the files of that LED that Android's ueventd.rc
// (/sys/class/leds/*: delay_on, delay_off, breath, brightness, trigger) and the light HAL's init script
// (max_brightness) give to system. The owner changes only, so SteamOS's "leds" group keeps its access. The status LED
// (red, green, blue) stays SteamOS's, driven by q3s-led as the Frame's ledcontrol drives its LED (task 50.2.2): Meta's
// sensors HAL asks the light HAL to switch it off while the cameras run, and the two would fight over it. The other
// LEDs (the camera torches) are not touched.
// The light HAL aborts when it cannot open a status LED file ("/sys/class/leds/blue: Failed to open breath"), and the sensors HAL, which waits for it after the sensor lock opens, then died and took head tracking with it. So inside the root the status LED's files are RAM copies (shadow_sysfs, starting from the real values): the light HAL works and its writes reach no LED.
static void status_led_shadow(void)
{
	static const char *leds[] = { "red", "green", "blue" };
	static const char *files[] = { "delay_on", "delay_off", "breath", "brightness", "trigger", "max_brightness" };
	for (size_t i = 0; i < sizeof(leds) / sizeof(leds[0]); i++)
		for (size_t j = 0; j < sizeof(files) / sizeof(files[0]); j++) {
			char p[256], v[256] = "0\n";
			snprintf(p, sizeof(p), "/sys/class/leds/%s/%s", leds[i], files[j]);
			const int fd = open(p, O_RDONLY | O_CLOEXEC);
			if (fd < 0) continue;   // delay_on and delay_off exist only with the timer trigger
			const ssize_t n = read(fd, v, sizeof(v) - 1);
			close(fd);
			if (n > 0) v[n] = 0;
			else strcpy(v, "0\n");
			shadow_sysfs(p, v);
		}
}

static void led_sysfs(void)
{
	static const char *leds[] = { "white:indicator" };
	static const char *files[] = { "delay_on", "delay_off", "breath", "brightness", "trigger", "max_brightness" };
	int n = 0;
	for (size_t i = 0; i < sizeof(leds) / sizeof(leds[0]); i++)
		for (size_t j = 0; j < sizeof(files) / sizeof(files[0]); j++) {
			char p[256];
			struct stat st;
			snprintf(p, sizeof(p), "/sys/class/leds/%s/%s", leds[i], files[j]);
			if (stat(p, &st) < 0) continue;   // delay_on and delay_off exist only with the timer trigger
			if (chown(p, 1000, (gid_t)-1) == 0) n++;
			else fprintf(stderr, "q3s-androidbase: %s: %s\n", p, strerror(errno));
		}
	printf("LED files given to system: %d\n", n);
}

// The user's mains frequency for Meta's camera stack (task 63, docs/design/prd-63-mains-frequency.md): the value in
// SteamOS's /etc/q3s/mains-frequency (50 or 60), when the user wrote one, goes to the supervisor (Q3S_MAINS_USER_HZ),
// which makes it the property ro.q3s.mains_frequency_user for q3s-standins' preferences service, as Horizon's user
// setting. The time zone is not used: SteamOS keeps its default zone (America/Los_Angeles) until the user changes it.
static void set_mains_frequency(void)
{
	int user = 0;
	FILE *f = fopen("/etc/q3s/mains-frequency", "r");
	if (f) {
		if (fscanf(f, "%d", &user) != 1 || (user != 50 && user != 60)) user = 0;
		fclose(f);
	}
	if (user) {
		char v[8];
		snprintf(v, sizeof(v), "%d", user);
		setenv("Q3S_MAINS_USER_HZ", v, 1);
		printf("q3s-androidbase: mains frequency %d Hz from /etc/q3s/mains-frequency\n", user);
	}
}

int main(int argc, char **argv)
{
	if (argc < 5) { fprintf(stderr, "usage: q3s-androidbase <slot suffix> <root dir> <tools dir> <program> [args...]\n"); return 2; }
	const char *slot = argv[1];
	snprintf(root, sizeof(root), "%s", argv[2]);

	syncboss_sysfs();
	led_sysfs();
	snd_sysfs();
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
	persistent_dir("/data/vendor/wifi", 0770, 1010, 1010);   // wifi:wifi 0770, as Meta's init.anorak.rc makes it
	persistent_dir("/data/vendor/q3s", 0770, 1000, 1000);    // system: q3s-standins' preferences
	tmpfs(at("/vision"), "mode=0771");
	persistent_dir("/vision/insideout", 0700, 1000, 1000);   // system 0700, as q3s-tracking.conf makes it (task 45.1)
	tmpfs(at("/linkerconfig"), "mode=0755");
	tmpfs(at("/mnt"), "mode=0755");
	// The audio pipes between SteamOS's PipeWire (user steamos, uid 1000) and q3s-audiobridge (Android's system, the
	// same uid 1000): SteamOS's /run/q3s-audio as the base's /mnt/q3s-audio (task 16.3).
	mkdir_p("/run/q3s-audio", 0700);
	if (chown("/run/q3s-audio", 1000, 1000) < 0 || chmod("/run/q3s-audio", 0700) < 0) die("/run/q3s-audio");
	mkdir_p(at("/mnt/q3s-audio"), 0700);
	do_mount("/run/q3s-audio", at("/mnt/q3s-audio"), NULL, MS_BIND, NULL);
	// The sensor lock state for SteamOS (q3s-sensorlockstate, system, writes it; SteamOS reads it): SteamOS's
	// /run/q3s-sensorlock as the base's /mnt/q3s-sensorlock (task 16.4).
	mkdir_p("/run/q3s-sensorlock", 0755);
	if (chown("/run/q3s-sensorlock", 1000, 1000) < 0 || chmod("/run/q3s-sensorlock", 0755) < 0) die("/run/q3s-sensorlock");
	mkdir_p(at("/mnt/q3s-sensorlock"), 0755);
	do_mount("/run/q3s-sensorlock", at("/mnt/q3s-sensorlock"), NULL, MS_BIND, NULL);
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
	selinux_classes();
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
	make_rule_nodes();
	make_tz_nodes();
	cpuset_hierarchy();
	filter_dir("/vendor/firmware", LIST(fw_blocked), "firmware");
	filter_dir("/odm/firmware", LIST(fw_blocked), "firmware");
	filter_dir("/system/etc/firmware", LIST(fw_blocked), "firmware");
	filter_dir("/vendor/etc/vintf/manifest", LIST(vintf_blocked), "vintf");
	filter_dir("/odm/etc/vintf/manifest", LIST(vintf_blocked), "vintf");
	filter_dir("/system/etc/vintf/manifest", LIST(vintf_blocked), "vintf");
	cover_sysfs("/sys/devices/virtual/misc/syncboss0/swd/update_firmware");
	// SteamOS owns power. Android's suspend service (system_suspend) suspends through /sys/power/state and
	// wakeup_count and takes kernel wakelocks through wake_lock and wake_unlock; here it gets RAM copies.
	shadow_sysfs("/sys/power/state", "freeze mem\n");
	shadow_sysfs("/sys/power/wakeup_count", "0\n");
	shadow_sysfs("/sys/power/wake_lock", "\n");
	shadow_sysfs("/sys/power/wake_unlock", "\n");
	// SteamOS owns the display. Meta's light HAL opens the panel backlight at start (Android's backlight light,
	// which only Android's system server would set); it gets a RAM copy.
	shadow_sysfs("/sys/class/backlight/panel0-backlight/brightness", "255\n");
	status_led_shadow();   // here, with the root's sysfs mounted: shadow_sysfs needs its target inside the root
	{
		// The same file through the SPI device path, if the swd device is also listed there.
		char p[256];
		snprintf(p, sizeof(p), "/sys/devices/platform/soc/a88000.spi/spi_master/spi0/spi0.0/a88000.spi:syncboss_nrf@0:swd@0/update_firmware");
		cover_sysfs(p);
	}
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
	mount_apex("com.android.os.statsd", NULL);   // libstatssocket (trackingservice's stats reporting)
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

	set_mains_frequency();   // from SteamOS's /etc, before the chroot hides it

	if (chroot(root) < 0) die("chroot");
	if (chdir("/") < 0) die("chdir");
	fflush(stdout);
	setenv("Q3S_SLOT_SUFFIX", slot, 1);   // the supervisor sets ro.boot.slot_suffix from it
	execv(argv[4], argv + 4);
	die(argv[4]);
}
