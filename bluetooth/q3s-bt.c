// q3s-bt: the parts of Meta's Bluetooth HAL that BlueZ needs on the Quest 3S (task 37, docs/design/prd-37-bluetooth-gamepad.md).
//
//   q3s-bt power on|off   Switch the QCA6490's Bluetooth on or off through the rfkill switch of Meta's power driver
//                         (btpower registers it as "bt_power"), as Meta's HAL (android.hardware.bluetooth@1.0-impl-qti,
//                         PowerManager::ControlRfkill) does before it opens /dev/ttyHS0: it writes the switch's state.
//                         btpower owns the chip's rails, reset and software control. Its ioctl (BT_CMD_PWR_CTRL) keeps
//                         a second power state of its own: when both are used, an "rfkill unblock bluetooth" (Steam runs
//                         one when its Bluetooth setting is on) powers the chip a second time, fails on the reset GPIO
//                         and its error path frees that GPIO and turns the rails off under the running controller. So
//                         the switch is the only way in.
//   q3s-bt address        Print the headset's Bluetooth address, as BlueZ writes it (AA:BB:CC:DD:EE:FF), from Meta's NV
//                         file /persist/bluetooth/.bt_nv.bin (read by Meta's libbtnv): a count of items, then for each an
//                         item id, a length and the data; item 1 is the address, 6 bytes, lowest byte first (checked
//                         against the address Android reports).
//   q3s-bt nvm            Put that address into the BD_ADDR tag (2) of each of Meta's NVM files, as Qualcomm's HAL does
//                         before it downloads the NVM, and write the result where the kernel's hci_qca loads it
//                         (/usr/lib/firmware/qca/, in place of the links to /vendor/bt_firmware/image/). The root's upper
//                         layer is RAM, so the copies last until the next boot. Without it the controller would keep the
//                         default address in Meta's NVM, the same on every headset.
//
// Usage: q3s-bt power on|off | address | nvm
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>

#define RFKILL_DIR "/sys/class/rfkill"
#define BT_RFKILL_NAME "bt_power"   // drivers/bluetooth/btpower.c in Meta's kernel
#define BT_NV_FILE "/persist/bluetooth/.bt_nv.bin"
#define NV_BD_ADDR 1
#define NVM_SRC "/vendor/bt_firmware/image"
#define NVM_DST "/usr/lib/firmware/qca"
#define TLV_TYPE_NVM 2
#define NVM_TAG_BD_ADDR 2
#define NVM_MAX (64 * 1024)

static const char *const kNvmFiles[] = { "hpnv20.bin", "hpnv20g.bin", "hpnv21.bin", "hpnv21g.bin" };

// Read the first line of a small sysfs file into buf, without the newline. Returns 0 on success.
static int read_line(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 1;
	ssize_t n = read(fd, buf, size - 1);
	close(fd);
	if (n <= 0)
		return 1;
	buf[n] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

// snprintf into a path buffer; returns 0 when the whole path fit, else reports it and returns 1, so that a path is
// never used cut short.
static int path_fmt(char *out, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int path_fmt(char *out, size_t size, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(out, size, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= size) {
		fprintf(stderr, "q3s-bt: path too long (format %s)\n", fmt);
		return 1;
	}
	return 0;
}

// The sysfs directory of btpower's rfkill switch. Returns 0 on success.
static int find_rfkill(char *dir, size_t size)
{
	DIR *d = opendir(RFKILL_DIR);
	if (!d) {
		fprintf(stderr, "q3s-bt: %s: %s\n", RFKILL_DIR, strerror(errno));
		return 1;
	}
	struct dirent *e;
	int found = 0;
	while (!found && (e = readdir(d))) {
		char path[256], name[64];
		if (strncmp(e->d_name, "rfkill", 6))
			continue;
		if (path_fmt(path, sizeof(path), "%s/%s/name", RFKILL_DIR, e->d_name))
			continue;
		if (!read_line(path, name, sizeof(name)) && !strcmp(name, BT_RFKILL_NAME))
			found = !path_fmt(dir, size, "%s/%s", RFKILL_DIR, e->d_name);
	}
	closedir(d);
	if (!found)
		fprintf(stderr, "q3s-bt: no rfkill switch named %s\n", BT_RFKILL_NAME);
	return !found;
}

static int power(int on)
{
	char dir[256], path[300], state[8] = "";
	if (find_rfkill(dir, sizeof(dir)))
		return 1;
	if (path_fmt(path, sizeof(path), "%s/state", dir))
		return 1;
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0 || write(fd, on ? "1" : "0", 1) != 1) {
		fprintf(stderr, "q3s-bt: %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	close(fd);
	// rfkill does not pass the driver's error back to the writer: it keeps the old state. So read it back.
	if (read_line(path, state, sizeof(state)) || strcmp(state, on ? "1" : "0")) {
		fprintf(stderr, "q3s-bt: power %s: btpower refused it (state %s)\n", on ? "on" : "off", state);
		return 1;
	}
	printf("q3s-bt: Bluetooth power %s\n", on ? "on" : "off");
	return 0;
}

// The address from Meta's NV file, lowest byte first (the NVM's order). Returns 0 on success.
static int read_address(uint8_t out[6])
{
	uint8_t buf[256];
	int fd = open(BT_NV_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "q3s-bt: %s: %s\n", BT_NV_FILE, strerror(errno));
		return 1;
	}
	ssize_t n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n < 1) {
		fprintf(stderr, "q3s-bt: %s is empty\n", BT_NV_FILE);
		return 1;
	}
	size_t pos = 1;
	for (unsigned item = 0; item < buf[0] && pos + 2 <= (size_t)n; item++) {
		uint8_t id = buf[pos], len = buf[pos + 1];
		pos += 2;
		if (pos + len > (size_t)n)
			break;
		if (id == NV_BD_ADDR && len == 6) {
			memcpy(out, &buf[pos], 6);
			return 0;
		}
		pos += len;
	}
	fprintf(stderr, "q3s-bt: no address in %s\n", BT_NV_FILE);
	return 1;
}

static int address(void)
{
	uint8_t a[6];
	if (read_address(a))
		return 1;
	printf("%02X:%02X:%02X:%02X:%02X:%02X\n", a[5], a[4], a[3], a[2], a[1], a[0]);
	return 0;
}

// Read a whole file into buf (at most max bytes); returns its size, or -1.
static ssize_t read_file(const char *path, uint8_t *buf, size_t max)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	size_t got = 0;
	ssize_t n;
	while (got < max && (n = read(fd, buf + got, max - got)) > 0)
		got += (size_t)n;
	close(fd);
	return (ssize_t)got;
}

// One NVM file: the TLV header (type 2, 24-bit length), then tags of id (16 bits), length (16 bits), 8 bytes the
// kernel skips, and the data, as btqca's qca_tlv_check_data reads them. Returns 0 when the address was written.
static int patch_nvm(const char *name, const uint8_t a[6])
{
	static uint8_t d[NVM_MAX];
	char src[256], dst[256], tmp[256];
	if (path_fmt(src, sizeof(src), "%s/%s", NVM_SRC, name) || path_fmt(dst, sizeof(dst), "%s/%s", NVM_DST, name) ||
	    path_fmt(tmp, sizeof(tmp), "%s/.%s.new", NVM_DST, name))
		return 1;
	ssize_t n = read_file(src, d, sizeof(d));
	if (n < 4 || n == (ssize_t)sizeof(d)) {
		fprintf(stderr, "q3s-bt: %s: cannot read it\n", src);
		return 1;
	}
	uint32_t type_len = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24;
	if ((type_len & 0xff) != TLV_TYPE_NVM || 4 + (type_len >> 8) > (uint32_t)n) {
		fprintf(stderr, "q3s-bt: %s: not an NVM file\n", src);
		return 1;
	}
	const size_t end = 4 + (type_len >> 8);
	int done = 0;
	for (size_t i = 4; i + 12 <= end;) {
		uint16_t tag = d[i] | d[i + 1] << 8, len = d[i + 2] | d[i + 3] << 8;
		if (i + 12 + len > end)
			break;
		if (tag == NVM_TAG_BD_ADDR && len == 6) {
			memcpy(&d[i + 12], a, 6);
			done = 1;
			break;
		}
		i += 12 + len;
	}
	if (!done) {
		fprintf(stderr, "q3s-bt: %s: no BD_ADDR tag\n", src);
		return 1;
	}
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || write(fd, d, (size_t)n) != n || close(fd) != 0 || rename(tmp, dst) != 0) {
		fprintf(stderr, "q3s-bt: %s: %s\n", dst, strerror(errno));
		unlink(tmp);
		return 1;
	}
	return 0;
}

static int nvm(void)
{
	uint8_t a[6];
	if (read_address(a))
		return 1;
	int ok = 0;
	for (size_t i = 0; i < sizeof(kNvmFiles) / sizeof(kNvmFiles[0]); i++)
		ok += patch_nvm(kNvmFiles[i], a) == 0;
	printf("q3s-bt: the headset's address put into %d of %zu NVM files\n", ok, sizeof(kNvmFiles) / sizeof(kNvmFiles[0]));
	return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "power") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off")))
		return power(!strcmp(argv[2], "on"));
	if (argc == 2 && !strcmp(argv[1], "address"))
		return address();
	if (argc == 2 && !strcmp(argv[1], "nvm"))
		return nvm();
	fprintf(stderr, "usage: q3s-bt power on|off | address | nvm\n");
	return 2;
}
