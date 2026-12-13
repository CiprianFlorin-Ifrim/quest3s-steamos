// q3s-lpmap: map the logical partitions of Android's super partition as read-only device-mapper devices.
//
// It reads the logical partition metadata (liblp format, version 10) from super, opened read only, and for each
// partition of the chosen slot creates a device-mapper device "q3s-<name>" made of linear targets, loaded with
// DM_READONLY_FLAG. It never writes to super.
//
// Usage:
//   q3s-lpmap list <super>                    print the metadata: geometry, groups, partitions and extents
//   q3s-lpmap map <super> <suffix> [name...]  create read-only devices for the partitions ending in <suffix>
//                                             (for example _a), or only for the names given
//   q3s-lpmap unmap <suffix> [name...]        remove the devices that map created
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dm-ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define LP_PARTITION_RESERVED_BYTES 4096
#define LP_METADATA_GEOMETRY_SIZE 4096
#define LP_METADATA_GEOMETRY_MAGIC 0x616c4467u
#define LP_METADATA_HEADER_MAGIC 0x414c5030u
#define LP_SECTOR_SIZE 512
#define LP_TARGET_TYPE_LINEAR 0
#define LP_PARTITION_ATTR_READONLY 1u

struct lp_geometry {
	uint32_t magic, struct_size;
	uint8_t checksum[32];
	uint32_t metadata_max_size, metadata_slot_count, logical_block_size;
} __attribute__((packed));

struct lp_table { uint32_t offset, num_entries, entry_size; } __attribute__((packed));

struct lp_header {
	uint32_t magic;
	uint16_t major_version, minor_version;
	uint32_t header_size;
	uint8_t header_checksum[32];
	uint32_t tables_size;
	uint8_t tables_checksum[32];
	struct lp_table partitions, extents, groups, block_devices;
} __attribute__((packed));

struct lp_partition {
	char name[36];
	uint32_t attributes, first_extent_index, num_extents, group_index;
} __attribute__((packed));

struct lp_extent {
	uint64_t num_sectors;
	uint32_t target_type;
	uint64_t target_data;
	uint32_t target_source;
} __attribute__((packed));

struct lp_group { char name[36]; uint32_t flags; uint64_t maximum_size; } __attribute__((packed));

struct lp_block_device {
	uint64_t first_logical_sector;
	uint32_t alignment, alignment_offset;
	uint64_t size;
	char partition_name[36];
	uint32_t flags;
} __attribute__((packed));

struct metadata {
	struct lp_geometry geo;
	struct lp_header hdr;
	uint8_t *tables;
	uint64_t super_bytes;
	dev_t super_dev;
};

static void die(const char *what) { fprintf(stderr, "q3s-lpmap: %s: %s\n", what, strerror(errno)); exit(1); }
static void fail(const char *what) { fprintf(stderr, "q3s-lpmap: %s\n", what); exit(1); }

static void read_at(int fd, void *buf, size_t len, uint64_t off)
{
	ssize_t n = pread(fd, buf, len, (off_t)off);
	if (n < 0) die("read");
	if ((size_t)n != len) fail("short read");
}

// A table is valid when its entries are the size this program knows and lie inside the tables area.
static void check_table(const struct lp_header *h, const struct lp_table *t, size_t entry, const char *name)
{
	if (t->num_entries && t->entry_size != entry) { fprintf(stderr, "q3s-lpmap: %s entry size %u, expected %zu\n", name, t->entry_size, entry); exit(1); }
	if ((uint64_t)t->offset + (uint64_t)t->num_entries * t->entry_size > h->tables_size) { fprintf(stderr, "q3s-lpmap: %s table outside the metadata\n", name); exit(1); }
}

static void load(const char *path, struct metadata *m)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) die(path);
	struct stat st;
	if (fstat(fd, &st) < 0) die("fstat");
	if (!S_ISBLK(st.st_mode)) fail("super must be a block device");
	m->super_dev = st.st_rdev;
	if (ioctl(fd, _IOR(0x12, 114, size_t), &m->super_bytes) < 0) die("BLKGETSIZE64");

	read_at(fd, &m->geo, sizeof(m->geo), LP_PARTITION_RESERVED_BYTES);
	if (m->geo.magic != LP_METADATA_GEOMETRY_MAGIC || m->geo.struct_size != sizeof(m->geo)) fail("no liblp geometry at 4096");
	if (m->geo.metadata_max_size == 0 || m->geo.metadata_max_size > (1u << 20) || m->geo.metadata_slot_count == 0) fail("bad geometry");

	// Primary metadata for slot 0 follows the geometry and its backup. Every slot's metadata describes all
	// partitions of every slot; the one for slot 0 is what Android reads when slot a is active.
	uint64_t off = LP_PARTITION_RESERVED_BYTES + 2 * LP_METADATA_GEOMETRY_SIZE;
	read_at(fd, &m->hdr, sizeof(m->hdr), off);
	if (m->hdr.magic != LP_METADATA_HEADER_MAGIC) fail("no liblp metadata header");
	if (m->hdr.major_version != 10) { fprintf(stderr, "q3s-lpmap: metadata version %u.%u not supported\n", m->hdr.major_version, m->hdr.minor_version); exit(1); }
	if (m->hdr.header_size < sizeof(m->hdr) || m->hdr.header_size + (uint64_t)m->hdr.tables_size > m->geo.metadata_max_size) fail("bad header sizes");
	m->tables = malloc(m->hdr.tables_size);
	if (!m->tables) die("malloc");
	read_at(fd, m->tables, m->hdr.tables_size, off + m->hdr.header_size);
	close(fd);

	check_table(&m->hdr, &m->hdr.partitions, sizeof(struct lp_partition), "partition");
	check_table(&m->hdr, &m->hdr.extents, sizeof(struct lp_extent), "extent");
	check_table(&m->hdr, &m->hdr.groups, sizeof(struct lp_group), "group");
	check_table(&m->hdr, &m->hdr.block_devices, sizeof(struct lp_block_device), "block device");
	if (m->hdr.block_devices.num_entries != 1) fail("only metadata with one block device (super) is supported");
}

static const struct lp_partition *part(const struct metadata *m, uint32_t i) { return (const void *)(m->tables + m->hdr.partitions.offset + i * sizeof(struct lp_partition)); }
static const struct lp_extent *ext(const struct metadata *m, uint32_t i) { return (const void *)(m->tables + m->hdr.extents.offset + i * sizeof(struct lp_extent)); }
static const struct lp_group *grp(const struct metadata *m, uint32_t i) { return (const void *)(m->tables + m->hdr.groups.offset + i * sizeof(struct lp_group)); }

static void pname(const char *raw, char out[37]) { memcpy(out, raw, 36); out[36] = 0; }

// The extents of a partition must be linear, on super, and inside it.
static int check_extents(const struct metadata *m, const struct lp_partition *p)
{
	if ((uint64_t)p->first_extent_index + p->num_extents > m->hdr.extents.num_entries) return -1;
	for (uint32_t i = 0; i < p->num_extents; i++) {
		const struct lp_extent *e = ext(m, p->first_extent_index + i);
		if (e->target_type != LP_TARGET_TYPE_LINEAR || e->target_source != 0) return -1;
		if ((e->target_data + e->num_sectors) * LP_SECTOR_SIZE > m->super_bytes) return -1;
	}
	return 0;
}

static void list(const struct metadata *m)
{
	printf("super: %" PRIu64 " bytes, metadata %u.%u, max size %u, %u slots, block size %u\n", m->super_bytes,
	       m->hdr.major_version, m->hdr.minor_version, m->geo.metadata_max_size, m->geo.metadata_slot_count, m->geo.logical_block_size);
	for (uint32_t i = 0; i < m->hdr.groups.num_entries; i++) {
		char n[37];
		pname(grp(m, i)->name, n);
		printf("group %u: %s, maximum %" PRIu64 " bytes\n", i, n, grp(m, i)->maximum_size);
	}
	for (uint32_t i = 0; i < m->hdr.partitions.num_entries; i++) {
		const struct lp_partition *p = part(m, i);
		char n[37];
		pname(p->name, n);
		uint64_t sectors = 0;
		int ok = check_extents(m, p) == 0;
		for (uint32_t j = 0; ok && j < p->num_extents; j++) sectors += ext(m, p->first_extent_index + j)->num_sectors;
		printf("partition %-20s group %u, %u extent(s), %" PRIu64 " bytes%s%s\n", n, p->group_index, p->num_extents,
		       sectors * LP_SECTOR_SIZE, p->attributes & LP_PARTITION_ATTR_READONLY ? ", read only" : "", ok ? "" : ", BAD EXTENTS");
		for (uint32_t j = 0; ok && j < p->num_extents; j++) {
			const struct lp_extent *e = ext(m, p->first_extent_index + j);
			printf("    sectors %" PRIu64 "..%" PRIu64 " (offset %" PRIu64 " bytes)\n", e->target_data, e->target_data + e->num_sectors - 1,
			       e->target_data * LP_SECTOR_SIZE);
		}
	}
}

// ---- device mapper ----

#define DM_BUF 16384

static int dm_fd(void)
{
	int fd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
	if (fd < 0) die("/dev/mapper/control");
	return fd;
}

static struct dm_ioctl *dm_init(void *buf, const char *name, uint32_t flags)
{
	memset(buf, 0, DM_BUF);
	struct dm_ioctl *io = buf;
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = 0;
	io->version[2] = 0;
	io->data_size = DM_BUF;
	io->data_start = sizeof(*io);
	io->flags = flags;
	snprintf(io->name, sizeof(io->name), "%s", name);
	return io;
}

static int map_one(int ctl, const struct metadata *m, const struct lp_partition *p, const char *devname)
{
	static uint8_t buf[DM_BUF];
	struct dm_ioctl *io = dm_init(buf, devname, 0);
	if (ioctl(ctl, DM_DEV_CREATE, io) < 0) { fprintf(stderr, "q3s-lpmap: create %s: %s\n", devname, strerror(errno)); return -1; }

	io = dm_init(buf, devname, DM_READONLY_FLAG);
	uint8_t *at = buf + sizeof(*io);
	uint64_t start = 0;
	for (uint32_t i = 0; i < p->num_extents; i++) {
		const struct lp_extent *e = ext(m, p->first_extent_index + i);
		struct dm_target_spec *t = (void *)at;
		memset(t, 0, sizeof(*t));
		t->sector_start = start;
		t->length = e->num_sectors;
		snprintf(t->target_type, sizeof(t->target_type), "linear");
		char *params = (char *)(t + 1);
		int n = snprintf(params, 64, "%u:%u %" PRIu64, major(m->super_dev), minor(m->super_dev), e->target_data);
		size_t used = sizeof(*t) + (size_t)n + 1;
		used = (used + 7) & ~(size_t)7;
		t->next = (uint32_t)used;
		at += used;
		start += e->num_sectors;
		io->target_count++;
	}
	if (ioctl(ctl, DM_TABLE_LOAD, io) < 0) {
		fprintf(stderr, "q3s-lpmap: load %s: %s\n", devname, strerror(errno));
		io = dm_init(buf, devname, 0);
		ioctl(ctl, DM_DEV_REMOVE, io);
		return -1;
	}
	io = dm_init(buf, devname, 0);   // resume: makes the loaded table live
	if (ioctl(ctl, DM_DEV_SUSPEND, io) < 0) { fprintf(stderr, "q3s-lpmap: resume %s: %s\n", devname, strerror(errno)); return -1; }
	printf("%s: /dev/dm-%u, %u extent(s), %" PRIu64 " bytes, read only\n", devname, minor(io->dev), p->num_extents, start * LP_SECTOR_SIZE);
	return 0;
}

static int wanted(const char *name, const char *suffix, int argc, char **argv)
{
	size_t nl = strlen(name), sl = strlen(suffix);
	if (nl <= sl || strcmp(name + nl - sl, suffix)) return 0;
	if (argc == 0) return 1;
	for (int i = 0; i < argc; i++)
		if (!strcmp(argv[i], name)) return 1;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "list")) {
		struct metadata m;
		load(argv[2], &m);
		list(&m);
		return 0;
	}
	if (argc >= 4 && !strcmp(argv[1], "map")) {
		struct metadata m;
		load(argv[2], &m);
		int ctl = dm_fd(), bad = 0, done = 0;
		for (uint32_t i = 0; i < m.hdr.partitions.num_entries; i++) {
			const struct lp_partition *p = part(&m, i);
			char n[37], dev[64];
			pname(p->name, n);
			if (!wanted(n, argv[3], argc - 4, argv + 4) || p->num_extents == 0) continue;
			if (check_extents(&m, p)) { fprintf(stderr, "q3s-lpmap: %s has extents this program does not map\n", n); bad++; continue; }
			snprintf(dev, sizeof(dev), "q3s-%s", n);
			if (map_one(ctl, &m, p, dev)) bad++; else done++;
		}
		printf("%d mapped, %d failed\n", done, bad);
		return bad ? 1 : 0;
	}
	if (argc >= 3 && !strcmp(argv[1], "unmap")) {
		// Remove the q3s-<name> devices; with no names, the ones ending in <suffix> that exist.
		int ctl = dm_fd(), bad = 0;
		static uint8_t buf[DM_BUF];
		struct dm_ioctl *io = dm_init(buf, "", 0);
		if (ioctl(ctl, DM_LIST_DEVICES, io) < 0) die("DM_LIST_DEVICES");
		struct dm_name_list *nl = (void *)(buf + io->data_start);
		static char names[64][128];
		int count = 0;
		if (io->data_size > io->data_start && nl->dev) {
			for (;;) {
				if (!strncmp(nl->name, "q3s-", 4) && wanted(nl->name + 4, argv[2], argc - 3, argv + 3) && count < 64)
					snprintf(names[count++], sizeof(names[0]), "%s", nl->name);
				if (!nl->next) break;
				nl = (void *)((uint8_t *)nl + nl->next);
			}
		}
		for (int i = 0; i < count; i++) {
			io = dm_init(buf, names[i], 0);
			if (ioctl(ctl, DM_DEV_REMOVE, io) < 0) { fprintf(stderr, "q3s-lpmap: remove %s: %s\n", names[i], strerror(errno)); bad++; }
			else printf("%s removed\n", names[i]);
		}
		return bad ? 1 : 0;
	}
	fprintf(stderr, "usage: q3s-lpmap list <super> | map <super> <suffix> [name...] | unmap <suffix> [name...]\n");
	return 2;
}
