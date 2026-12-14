// q3s-trackbridge: a tracking client of Meta's trackingservice, through its memory broker, and the hand-off of the
// head tracking region to SteamVR's driver.
//
// It registers its own ITrackingServiceClient binder, asks IMemoryBrokerService for the file descriptor of the
// HEAD_TRACKER region (getSharedMemoryFileDescriptor, code 1, with the region type as a byte) and checks it.
// Interface details come from Meta's NDK library memorybrokerservice-aidl-V2-ndk_platform.so: the reply is a status
// header, a non-null marker, then a MemoryAllocation (size, ParcelFileDescriptor, total size, data size, data
// offset). Region types from trackingservice: CONTROLLER 3, HAND_TRACKER 6, HEAD_TRACKER 7. The broker gives the
// region only to the client with VR focus, which q3s-standins gives to this program by name.
//
// Then it serves the descriptor to driver_q3s over an abstract Unix socket, as include/q3s_headregion.h describes
// (with the region layout). The driver maps the region itself, so no program copies poses. When Meta's tracker
// dies, the region goes with it: the bridge exits, the supervisor starts it again, and the driver's connection
// closes, so it connects again for the new region.
//
// It runs inside the Android base (bionic, Meta's libbinder_ndk), as user system.
// Usage: q3s-trackbridge                 serve the region
//        q3s-trackbridge --print <s>     print the newest state twice a second for <s> seconds (check T3), then exit
//        q3s-trackbridge --probe <type>  ask for any region (CONTROLLER 3, HAND_TRACKER 6, ...), print its sizes and the
//                                        first bytes of its data, then exit (to learn a region before using it)
//        q3s-trackbridge --fidelity <feature> <level> [s]  ask Meta's tracking fidelity service for a feature at a
//                                        fidelity level (setFeatureFidelity), hold it for <s> seconds, then exit
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "q3s_headregion.h"

#define BROKER_NAME "oculus.internal.tracking.IMemoryBrokerService/default"
#define BROKER_DESCRIPTOR "oculus.internal.tracking.IMemoryBrokerService"
#define CLIENT_DESCRIPTOR "oculus.internal.tracking.ITrackingServiceClient"
#define BROKER_GET_SHARED_MEMORY_FD 1
#define FIDELITY_NAME "oculus.internal.ITrackingFidelityService/default"
#define FIDELITY_DESCRIPTOR "oculus.internal.ITrackingFidelityService"
#define FIDELITY_SET_FEATURE_FIDELITY 1   // setFeatureFidelity(int feature, int fidelity) -> bool, from libossdk's proxy
#define REGION_HEAD_TRACKER 7
#define ASHMEM_GET_SIZE _IO(0x77, 4)   // the broker's regions are ashmem: fstat gives no size
#define MAX_PEERS 8

static AIBinder *(*sm_wait)(const char *);

static void *on_create(void *args) { return args; }
static void on_destroy(void *data) { (void)data; }

// ITrackingServiceClient has no methods of its own; it only names the client to the broker.
static binder_status_t no_tx(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
	(void)b; (void)code; (void)in; (void)out;
	return STATUS_UNKNOWN_TRANSACTION;
}

static void on_broker_death(void *cookie)
{
	(void)cookie;
	fprintf(stderr, "q3s-trackbridge: trackingservice died; exiting so that the region is asked for again\n");
	_exit(1);
}

static double clock_s(clockid_t id)
{
	struct timespec t;
	clock_gettime(id, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

// Ask the broker for one region. Returns the descriptor, or -1. fields: total size, data size, data offset.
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
	printf("q3s-trackbridge: region %d: total %d, data %d at offset %d\n", type, fields[0], fields[1], fields[2]);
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

static void print_state(int round, uint32_t seq, int32_t status, const uint8_t *e)
{
	float q[4], p[3];
	int64_t t;
	memcpy(q, e + Q3S_HTS_ORIENTATION, 16);
	memcpy(p, e + Q3S_HTS_POSITION, 12);
	memcpy(&t, e + Q3S_HTS_TIME, 8);
	printf("round %d: seq %u, status %d, valid %d, t %.6f s, q (%.5f %.5f %.5f %.5f) |q|^2 %.5f, p (%.4f %.4f %.4f) m\n",
	       round, seq, status, e[Q3S_HTS_VALID], t * 1e-9, q[0], q[1], q[2], q[3], qlen2(e + Q3S_HTS_ORIENTATION), p[0], p[1], p[2]);
	fflush(stdout);
}

// The clock of the state times: the one that the newest state's time is closest to (Meta calls it the tracking
// clock). Both are read around the state; the newest state is at most a few milliseconds old.
static int state_clock(const uint8_t *data)
{
	uint8_t s[Q3S_HTS_SIZE];
	int64_t t;
	q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, s);
	memcpy(&t, s + Q3S_HTS_TIME, 8);
	double mono = clock_s(CLOCK_MONOTONIC) - t * 1e-9, boot = clock_s(CLOCK_BOOTTIME) - t * 1e-9;
	printf("q3s-trackbridge: newest state is %.3f ms behind CLOCK_MONOTONIC, %.3f ms behind CLOCK_BOOTTIME\n", mono * 1e3, boot * 1e3);
	return (mono >= -0.001 && mono < 0.1) ? CLOCK_MONOTONIC : (boot >= -0.001 && boot < 0.1) ? CLOCK_BOOTTIME : -1;
}

static int print_mode(const uint8_t *data, double seconds)
{
	double start = clock_s(CLOCK_MONOTONIC), end = start + seconds;
	uint32_t first = 0;
	int round = 0;
	while (clock_s(CLOCK_MONOTONIC) < end) {
		uint8_t state[Q3S_HTS_SIZE];
		int32_t status = 0;
		uint32_t seq = q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, state);
		q3s_read_latest(data + Q3S_HEAD_STATUS_OFFSET, 8, sizeof(status), &status);
		if (round == 0) first = seq;
		print_state(round++, seq, status, state);
		usleep(500 * 1000);
	}
	uint8_t state[Q3S_HTS_SIZE];
	uint32_t last = q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, state);
	double dt = clock_s(CLOCK_MONOTONIC) - start;
	printf("q3s-trackbridge: %u state updates in %.1f s (%.0f Hz)\n", last - first, dt, (last - first) / dt);
	return 0;
}

static int send_region(int peer, int fd, const struct q3s_region_msg *m)
{
	struct iovec iov = { (void *)m, sizeof(*m) };
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u;
	struct msghdr msg = { 0 };
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = u.buf;
	msg.msg_controllen = sizeof(u.buf);
	struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return sendmsg(peer, &msg, MSG_NOSIGNAL) == (ssize_t)sizeof(*m) ? 0 : -1;
}

static int serve(int fd, const struct q3s_region_msg *m)
{
	int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	memcpy(a.sun_path + 1, Q3S_REGION_SOCKET, strlen(Q3S_REGION_SOCKET));
	socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(Q3S_REGION_SOCKET));
	if (ls < 0 || bind(ls, (struct sockaddr *)&a, alen) < 0 || listen(ls, 4) < 0) {
		fprintf(stderr, "q3s-trackbridge: socket @%s: %s\n", Q3S_REGION_SOCKET, strerror(errno));
		return 1;
	}
	printf("q3s-trackbridge: serving the head region on @%s\n", Q3S_REGION_SOCKET);
	fflush(stdout);
	struct pollfd pf[1 + MAX_PEERS];
	int npeers = 0;
	for (;;) {
		pf[0] = (struct pollfd){ ls, POLLIN, 0 };
		if (poll(pf, (nfds_t)(1 + npeers), -1) < 0) { if (errno == EINTR) continue; return 1; }
		for (int i = npeers; i >= 1; i--) {
			if (!(pf[i].revents & (POLLHUP | POLLERR | POLLIN))) continue;
			char b[16];
			if ((pf[i].revents & POLLIN) && recv(pf[i].fd, b, sizeof(b), MSG_DONTWAIT) > 0) continue;   // nothing is expected
			close(pf[i].fd);
			pf[i] = pf[npeers--];
			printf("q3s-trackbridge: a client left (%d connected)\n", npeers);
		}
		if (!(pf[0].revents & POLLIN)) continue;
		int p = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
		if (p < 0) continue;
		struct ucred cr;
		socklen_t cl = sizeof(cr);
		if (getsockopt(p, SOL_SOCKET, SO_PEERCRED, &cr, &cl) < 0 || (cr.uid != 0 && cr.uid != 1000)) {
			fprintf(stderr, "q3s-trackbridge: refused a client (pid %d, uid %d)\n", cr.pid, (int)cr.uid);
			close(p);
			continue;
		}
		if (npeers == MAX_PEERS || send_region(p, fd, m) < 0) {
			fprintf(stderr, "q3s-trackbridge: could not serve pid %d: %s\n", cr.pid, npeers == MAX_PEERS ? "too many clients" : strerror(errno));
			close(p);
			continue;
		}
		pf[1 + npeers++] = (struct pollfd){ p, POLLIN, 0 };
		printf("q3s-trackbridge: gave the head region to pid %d, uid %d (%d connected)\n", cr.pid, (int)cr.uid, npeers);
		fflush(stdout);
	}
}

// --probe: the sizes of one region and a hex dump of the start of its data, with the offsets of nonzero 16-byte rows.
static int probe_mode(AIBinder *broker, AIBinder *client, int type)
{
	int32_t fields[3] = { 0 };
	int fd = -1;
	for (int attempt = 0; attempt < 5 && fd < 0; attempt++) {
		fd = get_region(broker, client, (int8_t)type, fields);
		if (fd < 0) sleep(1);
	}
	if (fd < 0) return 1;
	int size = ioctl(fd, ASHMEM_GET_SIZE, 0);
	printf("q3s-trackbridge: region %d is %d bytes\n", type, size);
	if (size <= 0 || fields[2] < 0 || fields[2] + fields[1] > size) return 1;
	const uint8_t *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); return 1; }
	const uint8_t *d = m + fields[2];
	int nonzero = 0;
	for (int off = 0; off + 16 <= fields[1]; off += 16) {
		int z = 1;
		for (int i = 0; i < 16; i++) z &= d[off + i] == 0;
		if (z) continue;
		if (nonzero++ < 48) {
			printf("%06x:", off);
			for (int i = 0; i < 16; i++) printf(" %02x", d[off + i]);
			printf("\n");
		}
	}
	printf("q3s-trackbridge: %d nonzero 16-byte rows in %d data bytes\n", nonzero, fields[1]);
	return 0;
}

// --fidelity: one setFeatureFidelity request, held while this process lives.
static int fidelity_mode(AIBinder_Class *cls, int feature, int level, int seconds)
{
	AIBinder *svc = sm_wait(FIDELITY_NAME);
	if (!svc || !AIBinder_associateClass(svc, cls)) { fprintf(stderr, "q3s-trackbridge: no fidelity service\n"); return 1; }
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(svc, &in) != STATUS_OK) return 1;
	AParcel_writeInt32(in, feature);
	AParcel_writeInt32(in, level);
	binder_status_t r = AIBinder_transact(svc, FIDELITY_SET_FEATURE_FIDELITY, &in, &out, 0);
	if (r != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: transact failed: %d\n", r); return 1; }
	AStatus *st = NULL;
	bool ok = false;
	if (AParcel_readStatusHeader(out, &st) != STATUS_OK || !AStatus_isOk(st)) {
		fprintf(stderr, "q3s-trackbridge: fidelity service refused: %s\n", st ? AStatus_getDescription(st) : "?");
		return 1;
	}
	AParcel_readBool(out, &ok);
	printf("q3s-trackbridge: setFeatureFidelity(%d, %d) -> %d\n", feature, level, ok);
	AStatus_delete(st);
	AParcel_delete(out);
	if (seconds > 0) sleep((unsigned)seconds);
	return ok ? 0 : 2;
}

int main(int argc, char **argv)
{
	if (argc > 3 && !strcmp(argv[1], "--fidelity")) {
		setvbuf(stdout, NULL, _IOLBF, 0);
		void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
		sm_wait = hb ? (AIBinder *(*)(const char *))dlsym(hb, "AServiceManager_waitForService") : NULL;
		if (!sm_wait) return 1;
		AIBinder_Class *cls = AIBinder_Class_define(FIDELITY_DESCRIPTOR, on_create, on_destroy, no_tx);
		return fidelity_mode(cls, atoi(argv[2]), atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 0);
	}
	int probe_type = argc > 2 && !strcmp(argv[1], "--probe") ? atoi(argv[2]) : -1;
	double print_seconds = argc > 2 && !strcmp(argv[1], "--print") ? atof(argv[2]) : 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
	sm_wait = h ? (AIBinder *(*)(const char *))dlsym(h, "AServiceManager_waitForService") : NULL;
	void (*pool_start)(void) = h ? (void (*)(void))dlsym(h, "ABinderProcess_startThreadPool") : NULL;
	if (!sm_wait || !pool_start) { fprintf(stderr, "q3s-trackbridge: libbinder_ndk lacks a platform symbol\n"); return 1; }
	pool_start();   // a binder thread delivers the death notice

	AIBinder_Class *client_cls = AIBinder_Class_define(CLIENT_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder_Class *broker_cls = AIBinder_Class_define(BROKER_DESCRIPTOR, on_create, on_destroy, no_tx);
	AIBinder *client = AIBinder_new(client_cls, NULL);
	AIBinder *broker = sm_wait(BROKER_NAME);
	if (!broker || !AIBinder_associateClass(broker, broker_cls)) { fprintf(stderr, "q3s-trackbridge: no memory broker\n"); return 1; }
	AIBinder_DeathRecipient *death = AIBinder_DeathRecipient_new(on_broker_death);
	if (AIBinder_linkToDeath(broker, death, NULL) != STATUS_OK) { fprintf(stderr, "q3s-trackbridge: cannot watch trackingservice\n"); return 1; }

	if (probe_type >= 0) return probe_mode(broker, client, probe_type);

	int32_t fields[3] = { 0 };
	int fd = -1;
	for (int attempt = 0; attempt < 30 && fd < 0; attempt++) {
		fd = get_region(broker, client, REGION_HEAD_TRACKER, fields);
		if (fd < 0) sleep(1);
	}
	if (fd < 0) return 1;
	int size = ioctl(fd, ASHMEM_GET_SIZE, 0);
	if (size <= 0) { struct stat st; size = fstat(fd, &st) == 0 ? (int)st.st_size : 0; }
	if (size <= 0 || fields[1] != (int32_t)Q3S_HEAD_DATA_SIZE || fields[2] < 0 || fields[2] + fields[1] > size) {
		fprintf(stderr, "q3s-trackbridge: unexpected head region (size %d, data %d at %d)\n", size, fields[1], fields[2]);
		return 1;
	}
	const uint8_t *m = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { fprintf(stderr, "q3s-trackbridge: mmap: %s\n", strerror(errno)); return 1; }
	const uint8_t *data = m + fields[2];
	if (print_seconds > 0) return print_mode(data, print_seconds);

	// The tracker fills the region once it runs; wait for a valid state before naming the clock.
	uint8_t s[Q3S_HTS_SIZE];
	for (int i = 0; i < 300; i++) {
		q3s_read_latest(data, Q3S_HEAD_STATE_OFFSET, Q3S_HTS_SIZE, s);
		if (s[Q3S_HTS_VALID]) break;
		usleep(100 * 1000);
	}
	int clock = state_clock(data);
	if (clock < 0) { fprintf(stderr, "q3s-trackbridge: the state times follow neither CLOCK_MONOTONIC nor CLOCK_BOOTTIME\n"); return 1; }
	struct q3s_region_msg msg = { Q3S_REGION_MAGIC, Q3S_REGION_VERSION, REGION_HEAD_TRACKER, (uint32_t)size, (uint32_t)fields[2],
		(uint32_t)fields[1], clock, 0 };
	return serve(fd, &msg);
}
