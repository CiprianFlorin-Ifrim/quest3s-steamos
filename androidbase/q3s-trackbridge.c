// q3s-trackbridge: a tracking client of Meta's trackingservice, through its memory broker.
//
// It registers its own ITrackingServiceClient binder, asks IMemoryBrokerService for the file descriptor of a shared
// memory region (getSharedMemoryFileDescriptor, code 1, with the region type as a byte) and maps it read only.
// Interface details come from Meta's NDK library memorybrokerservice-aidl-V2-ndk_platform.so: the reply is a status
// header, a non-null marker, then a MemoryAllocation (size, ParcelFileDescriptor, three int32). Region types from
// trackingservice: CONTROLLER 3, HAND_TRACKER 6, HEAD_TRACKER 7.
//
// This first stage reads the head region and reports what it holds, for check T3 of prd-18: the allocation, then
// the newest head state twice a second. Layout of the head region, from Meta's reader (libheadtracker.oculus.so,
// getSharedMemory(HEAD_TRACKER, 5552)); the data starts at the allocation's offset (16):
//   +0x0000  u32 sequence, u32 sequence copy        seqlock of the newest state (bit 0 picks the copy)
//   +0x0008  HeadTrackingStateV5[2] (0xa0 bytes each) the newest state, double buffered
//   +0x0148  history used for interpolation (not read here)
//   +0x15a0  u32 sequence, u32 sequence copy, i32[2]  seqlock of the tracking status (1: tracking)
// HeadTrackingStateV5: valid byte at 0x00, orientation quaternion (x, y, z, w) at 0x10, position (m) at 0x20,
// time (ns, tracking clock) at 0x60.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system. VR focus (the access rule of the
// memory broker) is given to this program by name in q3s-standins.
// Usage: q3s-trackbridge [seconds]
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BROKER_NAME "oculus.internal.tracking.IMemoryBrokerService/default"
#define BROKER_DESCRIPTOR "oculus.internal.tracking.IMemoryBrokerService"
#define CLIENT_DESCRIPTOR "oculus.internal.tracking.ITrackingServiceClient"
#define BROKER_GET_SHARED_MEMORY_FD 1
#define REGION_HEAD_TRACKER 7

#define HTS_SIZE 0xa0
#define HEAD_DATA_SIZE 5552
#define HEAD_STATUS 0x15a0
#define ASHMEM_GET_SIZE _IO(0x77, 4)   // the broker's regions are ashmem: fstat gives no size

static AIBinder *(*sm_wait)(const char *);

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

// ITrackingServiceClient has no methods of its own; it only names the client to the broker.
static binder_status_t client_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b; (void)code; (void)in; (void)out;
	return STATUS_UNKNOWN_TRANSACTION;
}

static binder_status_t no_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b; (void)code; (void)in; (void)out;
	return STATUS_UNKNOWN_TRANSACTION;
}

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

// Ask the broker for one region. Returns the descriptor, or -1. size_out gets the mapped size.
static int get_region(AIBinder *broker, AIBinder *client, int8_t type, int32_t fields[3])
{
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(broker, &in) != STATUS_OK) return -1;
	AParcel_writeStrongBinder(in, client);
	AParcel_writeByte(in, type);
	binder_status_t r = AIBinder_transact(broker, BROKER_GET_SHARED_MEMORY_FD, &in, &out, 0);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: transact failed: %d\n", r); return -1; }
	AStatus *st = NULL;
	int fd = -1;
	if (AParcel_readStatusHeader(out, &st) != STATUS_OK || !AStatus_isOk(st)) {
		fprintf(stderr, "q3s-trackbridge: broker refused region %d: %s\n", type, st ? AStatus_getDescription(st) : "?");
		goto done;
	}
	int32_t present = 0, psize = 0;
	AParcel_readInt32(out, &present);
	if (!present) { fprintf(stderr, "q3s-trackbridge: no allocation returned\n"); goto done; }
	AParcel_readInt32(out, &psize);
	if (AParcel_readParcelFileDescriptor(out, &fd) != STATUS_OK) fd = -1;
	for (int i = 0; i < 3; i++) AParcel_readInt32(out, &fields[i]);
	printf("q3s-trackbridge: region %d: fd %d, parcelable size %d, fields %d %d %d\n", type, fd, psize, fields[0], fields[1], fields[2]);
done:
	if (st) AStatus_delete(st);
	AParcel_delete(out);
	return fd;
}

static float qlen2(const uint8_t *p)
{
	float q[4];
	memcpy(q, p, sizeof(q));
	return q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
}

// Meta's seqlock read of a double-buffered value: read the copy that "sequence copy" points at, then accept it when
// "sequence" still matches; else read the other copy and check again.
static uint32_t seq_load(const uint8_t *p)
{
	return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
}

static uint32_t read_latest(const uint8_t *base, size_t value_off, size_t size, void *out)
{
	uint32_t s = seq_load(base + 4);
	for (;;) {
		memcpy(out, base + value_off + (s & 1) * size, size);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint32_t now = seq_load(base);
		if (now == s) return s;
		memcpy(out, base + value_off + (~now & 1) * size, size);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		s = seq_load(base);
		if (s == now) return s;
	}
}

static void print_state(int round, uint32_t seq, int32_t status, const uint8_t *e)
{
	float q[4], p[3];
	int64_t t;
	memcpy(q, e + 0x10, 16);
	memcpy(p, e + 0x20, 12);
	memcpy(&t, e + 0x60, 8);
	printf("round %d: seq %u, status %d, valid %d, t %.6f s, q (%.5f %.5f %.5f %.5f) |q|^2 %.5f, p (%.4f %.4f %.4f) m\n",
	       round, seq, status, e[0], t * 1e-9, q[0], q[1], q[2], q[3], qlen2(e + 0x10), p[0], p[1], p[2]);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 5;
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	sm_wait = h ? (AIBinder *(*)(const char *))dlsym(h, "AServiceManager_waitForService") : NULL;
	if (!sm_wait) { fprintf(stderr, "q3s-trackbridge: no AServiceManager_waitForService\n"); return 1; }

	AIBinder_Class *client_cls = AIBinder_Class_define(CLIENT_DESCRIPTOR, on_create, on_destroy, client_tx);
	AIBinder_Class *broker_cls = AIBinder_Class_define(BROKER_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder *client = AIBinder_new(client_cls, NULL);
	AIBinder *broker = sm_wait(BROKER_NAME);
	if (!broker || !AIBinder_associateClass(broker, broker_cls)) { fprintf(stderr, "q3s-trackbridge: no memory broker\n"); return 1; }
	printf("q3s-trackbridge: connected to %s\n", BROKER_NAME);

	int32_t fields[3] = { 0 };
	int fd = -1;
	for (int attempt = 0; attempt < 30 && fd < 0; attempt++) {
		fd = get_region(broker, client, REGION_HEAD_TRACKER, fields);
		if (fd < 0) sleep(1);
	}
	if (fd < 0) return 1;
	struct stat st;
	long long size = 0;
	int ashmem = ioctl(fd, ASHMEM_GET_SIZE, 0);
	if (ashmem > 0) size = ashmem;
	else if (fstat(fd, &st) == 0 && st.st_size > 0) size = st.st_size;
	printf("q3s-trackbridge: region size %lld (ashmem %d)\n", size, ashmem);
	if (size <= 0) { fprintf(stderr, "q3s-trackbridge: region has no size\n"); return 1; }
	const uint8_t *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); return 1; }
	st.st_size = size;
	printf("q3s-trackbridge: head region mapped read only, %lld bytes\n", size);
	printf("  first 64 bytes:");
	for (int i = 0; i < 64 && i < st.st_size; i++) printf("%s%02x", i % 16 ? " " : "\n   ", m[i]);
	printf("\n");

	if (fields[1] != HEAD_DATA_SIZE || fields[2] < 0 || fields[2] + HEAD_DATA_SIZE > size) { fprintf(stderr, "q3s-trackbridge: unexpected head region layout\n"); return 1; }
	const uint8_t *data = m + fields[2];
	double start = now_s(), end = start + seconds;
	uint32_t first = 0;
	int round = 0;
	while (now_s() < end) {
		uint8_t state[HTS_SIZE];
		int32_t status = 0;
		uint32_t seq = read_latest(data, 8, HTS_SIZE, state);
		read_latest(data + HEAD_STATUS, 8, sizeof(status), &status);
		if (round == 0) first = seq;
		print_state(round++, seq, status, state);
		usleep(500 * 1000);
	}
	uint8_t state[HTS_SIZE];
	uint32_t last = read_latest(data, 8, HTS_SIZE, state);
	printf("q3s-trackbridge: %u state updates in %.1f s (%.0f Hz)\n", last - first, now_s() - start, (last - first) / (now_s() - start));
	return 0;
}
