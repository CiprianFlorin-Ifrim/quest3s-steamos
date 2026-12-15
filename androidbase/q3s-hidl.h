// q3s-hidl.h: a small HIDL client and callback host on the kernel's hwbinder interface, for programs in the Android
// base that are built against the NDK (which has no HIDL library). It talks to /dev/hwbinder directly, in the HIDL
// wire format of Android's libhwbinder, so it does not depend on the C++ ABI of the platform's libhidlbase.
//
// What it covers, and nothing more:
//   - getting a service from hwservicemanager (android.hidl.manager@1.0::IServiceManager::get, code 1);
//   - calls with int32 and bool arguments and results, and with one binder argument;
//   - buffer objects, embedded buffers and native handles with file descriptors (structs, hidl_vec, hidl_handle,
//     MQDescriptor), and replies kept for the caller to read them;
//   - one local callback object, whose incoming calls are handed to the program (with a reply parcel for two-way
//     calls), with the IBase calls ping and interfaceDescriptor answered here;
//   - a death notice for a remote service.
// Wire format (libhwbinder Parcel): the interface token is a NUL-terminated string padded to 4 bytes; int32 and bool
// are 4 bytes each; a reply starts with an int32 status (0 for OK); a hidl_string is a 16-byte buffer object
// {pointer, size, owns} with its characters in a second buffer object that names the first as its parent. Buffer
// objects need BC_TRANSACTION_SG / BC_REPLY_SG.
#ifndef Q3S_HIDL_H
#define Q3S_HIDL_H

#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define HIDL_MANAGER_DESCRIPTOR "android.hidl.manager@1.0::IServiceManager"
#define HIDL_BASE_DESCRIPTOR "android.hidl.base@1.0::IBase"
#define HIDL_MANAGER_GET 1
#define HIDL_PING 256921159                   // IBase::ping
#define HIDL_INTERFACE_DESCRIPTOR 256136003   // IBase::interfaceDescriptor
#define HIDL_UNKNOWN_TRANSACTION (-EBADMSG)   // Android's UNKNOWN_TRANSACTION
#define HIDL_MAP_SIZE (128 * 1024)

struct hidl_str {   // hidl_string as it is laid out in a buffer object
	uint64_t ptr;
	uint32_t size;
	uint8_t owns;
	uint8_t pad[3];
};

// An outgoing parcel. Objects are flat_binder_object or binder_buffer_object; their offsets go in offs.
struct hidl_parcel {
	uint8_t data[1024];
	size_t len;
	binder_size_t offs[16];
	size_t noffs;
	binder_size_t buffers_size;
	struct hidl_str strs[8];
	size_t nstrs;
	int bad;
};

// The connection, the local callback (one per program) and what the program does with its calls.
struct hidl_conn {
	int fd;
	void *map;
	const char *cb_descriptor;   // the local callback's interface
	// Called for every incoming call on the local callback other than the IBase ones; returns 0 when handled.
	// data and len are the request after the interface token. Only one-way calls are expected.
	int (*on_call)(void *ctx, uint32_t code, const uint8_t *data, size_t len);
	// Used instead of on_call when set: reply already holds status 0; the program appends the results of a two-way
	// call to it (unused for one-way calls).
	int (*on_call_reply)(void *ctx, uint32_t code, const uint8_t *data, size_t len, struct hidl_parcel *reply);
	void *on_call_ctx;
	void (*on_death)(void *ctx, uint64_t cookie);
	void *on_death_ctx;
};

static uint8_t hidl_cb_node, hidl_cb_cookie;   // their addresses name the local callback to the kernel

static void hidl_put(struct hidl_parcel *p, const void *v, size_t n)
{
	size_t padded = (n + 3) & ~(size_t)3;
	if (p->len + padded > sizeof(p->data)) { p->bad = 1; return; }
	memcpy(p->data + p->len, v, n);
	memset(p->data + p->len + n, 0, padded - n);
	p->len += padded;
}

static void hidl_token(struct hidl_parcel *p, const char *descriptor) { hidl_put(p, descriptor, strlen(descriptor) + 1); }
static void hidl_i32(struct hidl_parcel *p, int32_t v) { hidl_put(p, &v, 4); }

static size_t hidl_object(struct hidl_parcel *p, const void *obj, size_t n)
{
	if (p->noffs == sizeof(p->offs) / sizeof(p->offs[0])) { p->bad = 1; return 0; }
	p->offs[p->noffs] = p->len;
	hidl_put(p, obj, n);
	return p->noffs++;
}

static void hidl_string(struct hidl_parcel *p, const char *s)
{
	if (p->nstrs == sizeof(p->strs) / sizeof(p->strs[0])) { p->bad = 1; return; }
	struct hidl_str *hs = &p->strs[p->nstrs++];
	*hs = (struct hidl_str){ (uint64_t)(uintptr_t)s, (uint32_t)strlen(s), 0, { 0 } };
	struct binder_buffer_object top = { .hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)hs, .length = sizeof(*hs) };
	size_t parent = hidl_object(p, &top, sizeof(top));
	struct binder_buffer_object chars = { .hdr.type = BINDER_TYPE_PTR, .flags = BINDER_BUFFER_FLAG_HAS_PARENT,
		.buffer = (uintptr_t)s, .length = strlen(s) + 1, .parent = parent, .parent_offset = offsetof(struct hidl_str, ptr) };
	hidl_object(p, &chars, sizeof(chars));
	p->buffers_size += ((sizeof(*hs) + 7) & ~(size_t)7) + ((strlen(s) + 1 + 7) & ~(size_t)7);
}

// A buffer object for a struct passed by value (Parcel::writeBuffer); returns its object index, the parent of
// what it embeds. buf must stay valid until the call returns.
static inline size_t hidl_buffer(struct hidl_parcel *p, const void *buf, size_t len)
{
	struct binder_buffer_object o = { .hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)buf, .length = len };
	p->buffers_size += (len + 7) & ~(size_t)7;
	return hidl_object(p, &o, sizeof(o));
}

// A buffer that a pointer at parent_offset inside the parent buffer points to (hidl_vec data, hidl_string
// characters, a native handle): Parcel::writeEmbeddedBuffer.
static inline size_t hidl_embedded_buffer(struct hidl_parcel *p, const void *buf, size_t len, size_t parent, size_t parent_offset)
{
	struct binder_buffer_object o = { .hdr.type = BINDER_TYPE_PTR, .flags = BINDER_BUFFER_FLAG_HAS_PARENT,
		.buffer = (uintptr_t)buf, .length = len, .parent = parent, .parent_offset = parent_offset };
	p->buffers_size += (len + 7) & ~(size_t)7;
	return hidl_object(p, &o, sizeof(o));
}

// A native handle as the kernel and libhwbinder lay it out (native_handle_t with room for a few descriptors).
struct hidl_native_handle {
	int32_t version;   // sizeof(native_handle_t) = 12
	int32_t num_fds;
	int32_t num_ints;
	int32_t data[4];
};

// An embedded native handle (libhwbinder's writeNativeHandleNoDup, embedded): its size as a uint64, the handle as a
// buffer, then a descriptor array object so that the kernel passes the descriptors on. A null handle is the size 0
// alone.
static inline void hidl_embedded_native_handle(struct hidl_parcel *p, const struct hidl_native_handle *h, size_t parent, size_t parent_offset)
{
	uint64_t size = h ? 12 + 4 * (uint64_t)(h->num_fds + h->num_ints) : 0;
	hidl_put(p, &size, sizeof(size));
	if (!h) return;
	size_t hb = hidl_embedded_buffer(p, h, (size_t)size, parent, parent_offset);
	struct binder_fd_array_object fda = { .hdr.type = BINDER_TYPE_FDA, .num_fds = (binder_size_t)h->num_fds,
		.parent = hb, .parent_offset = 12 };
	hidl_object(p, &fda, sizeof(fda));
}

static inline void hidl_local_binder(struct hidl_parcel *p)
{
	struct flat_binder_object o = { .hdr.type = BINDER_TYPE_BINDER, .flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS,
		.binder = (uintptr_t)&hidl_cb_node, .cookie = (uintptr_t)&hidl_cb_cookie };
	hidl_object(p, &o, sizeof(o));
}

static int hidl_write(struct hidl_conn *c, const void *buf, size_t n)
{
	struct binder_write_read bwr = { .write_size = n, .write_buffer = (uintptr_t)buf };
	while (ioctl(c->fd, BINDER_WRITE_READ, &bwr) < 0) if (errno != EINTR) return -1;
	return 0;
}

static void hidl_free_buffer(struct hidl_conn *c, binder_uintptr_t buffer)
{
	struct __attribute__((packed)) { uint32_t cmd; binder_uintptr_t ptr; } f = { BC_FREE_BUFFER, buffer };
	hidl_write(c, &f, sizeof(f));
}

static int hidl_open(struct hidl_conn *c)
{
	struct binder_version v = { 0 };
	uint32_t zero = 0;
	c->fd = open("/dev/hwbinder", O_RDWR | O_CLOEXEC);
	if (c->fd < 0) return -1;
	if (ioctl(c->fd, BINDER_VERSION, &v) < 0 || v.protocol_version != BINDER_CURRENT_PROTOCOL_VERSION) {
		fprintf(stderr, "q3s-hidl: hwbinder protocol %d, expected %d\n", v.protocol_version, BINDER_CURRENT_PROTOCOL_VERSION);
		return -1;
	}
	c->map = mmap(NULL, HIDL_MAP_SIZE, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, c->fd, 0);
	if (c->map == MAP_FAILED) return -1;
	ioctl(c->fd, BINDER_SET_MAX_THREADS, &zero);   // no extra threads: the program's own loop takes all calls
	uint32_t enter = BC_ENTER_LOOPER;
	return hidl_write(c, &enter, sizeof(enter));
}

// Send a reply parcel (status 0 first), or a status code alone when status is not 0.
static void hidl_send_reply(struct hidl_conn *c, int32_t status, struct hidl_parcel *p)
{
	struct hidl_parcel st = { 0 };
	struct __attribute__((packed)) { uint32_t cmd; struct binder_transaction_data_sg sg; } r = { 0 };
	if (status != 0 || p->bad) {
		p = &st;
		r.cmd = BC_REPLY;
		r.sg.transaction_data.flags = TF_STATUS_CODE;
		hidl_i32(p, status ? status : -EOVERFLOW);
	} else {
		r.cmd = BC_REPLY_SG;
	}
	r.sg.transaction_data.data_size = p->len;
	r.sg.transaction_data.offsets_size = p->noffs * sizeof(binder_size_t);
	r.sg.transaction_data.data.ptr.buffer = (uintptr_t)p->data;
	r.sg.transaction_data.data.ptr.offsets = (uintptr_t)p->offs;
	r.sg.buffers_size = p->buffers_size;
	hidl_write(c, &r, r.cmd == BC_REPLY ? sizeof(uint32_t) + sizeof(struct binder_transaction_data) : sizeof(r));
}

// Reply to an incoming call: status 0 and an optional hidl_string, or a status code alone.
static void hidl_reply(struct hidl_conn *c, int32_t status, const char *str)
{
	struct hidl_parcel p = { 0 };
	hidl_i32(&p, 0);
	if (status == 0 && str) hidl_string(&p, str);
	hidl_send_reply(c, status, &p);
}

// An incoming call on the local callback.
static void hidl_incoming(struct hidl_conn *c, const struct binder_transaction_data *tr)
{
	const uint8_t *d = (const uint8_t *)(uintptr_t)tr->data.ptr.buffer;
	size_t n = tr->data_size, tl = strnlen((const char *)d, n);
	int oneway = tr->flags & TF_ONE_WAY;
	size_t body = (tl + 1 + 3) & ~(size_t)3;
	const char *token = tl < n ? (const char *)d : "";
	int32_t status = HIDL_UNKNOWN_TRANSACTION;
	const char *str = NULL;
	if (tr->target.ptr == (uintptr_t)&hidl_cb_node && body <= n && tr->code < 0x0f000000 && c->on_call_reply &&
	    !strcmp(token, c->cb_descriptor)) {
		struct hidl_parcel rp = { 0 };
		hidl_i32(&rp, 0);
		status = c->on_call_reply(c->on_call_ctx, tr->code, d + body, n - body, &rp) == 0 ? 0 : HIDL_UNKNOWN_TRANSACTION;
		if (!oneway) hidl_send_reply(c, status, &rp);
		hidl_free_buffer(c, tr->data.ptr.buffer);
		return;
	}
	if (tr->target.ptr != (uintptr_t)&hidl_cb_node || body > n) {
		status = HIDL_UNKNOWN_TRANSACTION;
	} else if (tr->code == HIDL_PING && !strcmp(token, HIDL_BASE_DESCRIPTOR)) {
		status = 0;
	} else if (tr->code == HIDL_INTERFACE_DESCRIPTOR && !strcmp(token, HIDL_BASE_DESCRIPTOR)) {
		status = 0;
		str = c->cb_descriptor;
	} else if (tr->code < 0x0f000000 && !strcmp(token, c->cb_descriptor) && c->on_call) {
		status = c->on_call(c->on_call_ctx, tr->code, d + body, n - body) == 0 ? 0 : HIDL_UNKNOWN_TRANSACTION;
	}
	if (!oneway) hidl_reply(c, status, str);
	hidl_free_buffer(c, tr->data.ptr.buffer);
}

// Read and handle what the driver has for this thread. With reply set, wait for the reply to a call of ours and
// return its status (0, or a negative error); the reply's buffer is left for the caller to free. Without, handle
// what is queued and return 0 (call it when the descriptor polls readable).
static int hidl_run(struct hidl_conn *c, struct binder_transaction_data *reply)
{
	uint8_t rb[512];
	for (;;) {
		struct binder_write_read bwr = { .read_size = sizeof(rb), .read_buffer = (uintptr_t)rb };
		if (ioctl(c->fd, BINDER_WRITE_READ, &bwr) < 0) { if (errno == EINTR) continue; return -errno; }
		size_t i = 0;
		while (i + 4 <= bwr.read_consumed) {
			uint32_t cmd;
			memcpy(&cmd, rb + i, 4);
			i += 4;
			const uint8_t *arg = rb + i;
			i += _IOC_SIZE(cmd);
			switch (cmd) {
			case BR_NOOP:
			case BR_TRANSACTION_COMPLETE:
			case BR_SPAWN_LOOPER:
			case BR_DECREFS:
			case BR_RELEASE:
			case BR_CLEAR_DEATH_NOTIFICATION_DONE:
				break;
			case BR_INCREFS:
			case BR_ACQUIRE: {   // the kernel's references on our callback: confirm them
				struct __attribute__((packed)) { uint32_t cmd; struct binder_ptr_cookie pc; } done;
				done.cmd = cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE;
				memcpy(&done.pc, arg, sizeof(done.pc));
				hidl_write(c, &done, sizeof(done));
				break;
			}
			case BR_TRANSACTION: {
				struct binder_transaction_data tr;
				memcpy(&tr, arg, sizeof(tr));
				hidl_incoming(c, &tr);
				break;
			}
			case BR_DEAD_BINDER: {
				binder_uintptr_t cookie;
				memcpy(&cookie, arg, sizeof(cookie));
				struct __attribute__((packed)) { uint32_t cmd; binder_uintptr_t cookie; } done = { BC_DEAD_BINDER_DONE, cookie };
				hidl_write(c, &done, sizeof(done));
				if (c->on_death) c->on_death(c->on_death_ctx, cookie);
				break;
			}
			case BR_REPLY:
				if (!reply) break;
				memcpy(reply, arg, sizeof(*reply));
				if (reply->flags & TF_STATUS_CODE) {
					int32_t st = -EPROTO;
					if (reply->data_size >= 4) memcpy(&st, (const void *)(uintptr_t)reply->data.ptr.buffer, 4);
					hidl_free_buffer(c, reply->data.ptr.buffer);
					return st ? st : -EPROTO;
				}
				return 0;
			case BR_DEAD_REPLY:
				if (reply) return -EPIPE;
				break;
			case BR_FAILED_REPLY:
				if (reply) return -ECOMM;
				break;
			default:
				fprintf(stderr, "q3s-hidl: unexpected binder command 0x%x\n", cmd);
				return -EPROTO;
			}
		}
		if (!reply) return 0;
	}
}

// A two-way call whose reply stays in the binder buffer for the caller to read (its buffer objects point into it,
// with the kernel's fixups of embedded pointers and descriptors); the caller frees it with hidl_free_buffer.
// The descriptors of the reply's descriptor arrays belong to the buffer: the kernel closes them when it is freed
// (libhwbinder clones the handles it keeps), so duplicate or map them first.
// References are taken on the handles in the reply. Returns the HIDL status (0) or a negative error.
static int hidl_call_keep(struct hidl_conn *c, uint32_t handle, uint32_t code, struct hidl_parcel *in,
                          struct binder_transaction_data *r);

// A call. For a two-way call, the reply's data is copied to out (up to *outlen bytes; *outlen is set to the reply
// size) and checked for HIDL status 0. Returns 0 or a negative error.
static int hidl_call(struct hidl_conn *c, uint32_t handle, uint32_t code, struct hidl_parcel *in, int oneway,
                     void *out, size_t *outlen)
{
	if (in->bad) return -EOVERFLOW;
	if (!oneway) {
		struct binder_transaction_data r;
		int st = hidl_call_keep(c, handle, code, in, &r);
		if (!r.data.ptr.buffer) return st;   // no reply buffer: an error before or instead of a reply
		if (out && outlen) {
			size_t n = r.data_size < *outlen ? r.data_size : *outlen;
			memcpy(out, (const void *)(uintptr_t)r.data.ptr.buffer, n);
			*outlen = r.data_size;
		}
		hidl_free_buffer(c, r.data.ptr.buffer);
		return st;
	}
	struct __attribute__((packed)) { uint32_t cmd; struct binder_transaction_data_sg sg; } t = { BC_TRANSACTION_SG, { { 0 }, 0 } };
	t.sg.transaction_data.target.handle = handle;
	t.sg.transaction_data.code = code;
	t.sg.transaction_data.flags = TF_ACCEPT_FDS | (oneway ? TF_ONE_WAY : 0);
	t.sg.transaction_data.data_size = in->len;
	t.sg.transaction_data.offsets_size = in->noffs * sizeof(binder_size_t);
	t.sg.transaction_data.data.ptr.buffer = (uintptr_t)in->data;
	t.sg.transaction_data.data.ptr.offsets = (uintptr_t)in->offs;
	t.sg.buffers_size = in->buffers_size;
	if (hidl_write(c, &t, sizeof(t)) < 0) return -errno;
	return 0;
}

static int hidl_call_keep(struct hidl_conn *c, uint32_t handle, uint32_t code, struct hidl_parcel *in,
                          struct binder_transaction_data *r)
{
	memset(r, 0, sizeof(*r));
	if (in->bad) return -EOVERFLOW;
	struct __attribute__((packed)) { uint32_t cmd; struct binder_transaction_data_sg sg; } t = { BC_TRANSACTION_SG, { { 0 }, 0 } };
	t.sg.transaction_data.target.handle = handle;
	t.sg.transaction_data.code = code;
	t.sg.transaction_data.flags = TF_ACCEPT_FDS;
	t.sg.transaction_data.data_size = in->len;
	t.sg.transaction_data.offsets_size = in->noffs * sizeof(binder_size_t);
	t.sg.transaction_data.data.ptr.buffer = (uintptr_t)in->data;
	t.sg.transaction_data.data.ptr.offsets = (uintptr_t)in->offs;
	t.sg.buffers_size = in->buffers_size;
	if (hidl_write(c, &t, sizeof(t)) < 0) return -errno;
	int st = hidl_run(c, r);
	if (st < 0) { memset(r, 0, sizeof(*r)); return st; }
	const uint8_t *d = (const uint8_t *)(uintptr_t)r->data.ptr.buffer;
	int32_t hst = -EPROTO;
	if (r->data_size >= 4) memcpy(&hst, d, 4);
	// A handle in the reply lives as long as the reply's buffer; take a reference of our own first.
	for (size_t k = 0; k < r->offsets_size / sizeof(binder_size_t); k++) {
		binder_size_t off;
		memcpy(&off, (const void *)(uintptr_t)(r->data.ptr.offsets + k * sizeof(binder_size_t)), sizeof(off));
		struct flat_binder_object o;
		if (off + sizeof(o) > r->data_size) continue;
		memcpy(&o, d + off, sizeof(o));
		if (o.hdr.type != BINDER_TYPE_HANDLE) continue;
		struct __attribute__((packed)) { uint32_t c1; uint32_t h1; uint32_t c2; uint32_t h2; } refs = { BC_INCREFS, o.handle, BC_ACQUIRE, o.handle };
		hidl_write(c, &refs, sizeof(refs));
	}
	return hst == 0 ? 0 : (hst < 0 ? hst : -EPROTO);
}

// The n-th object of a kept reply, by its offset; NULL when there is none or it does not fit.
static inline const void *hidl_reply_object(const struct binder_transaction_data *r, size_t n, size_t size)
{
	if (n >= r->offsets_size / sizeof(binder_size_t)) return NULL;
	binder_size_t off;
	memcpy(&off, (const void *)(uintptr_t)(r->data.ptr.offsets + n * sizeof(binder_size_t)), sizeof(off));
	if (off + size > r->data_size) return NULL;
	return (const uint8_t *)(uintptr_t)r->data.ptr.buffer + off;
}

// The handle of a service, from hwservicemanager; 0 when it is not there (handle 0 is the manager itself).
static uint32_t hidl_get_service(struct hidl_conn *c, const char *fqname, const char *instance)
{
	struct hidl_parcel p = { 0 };
	hidl_token(&p, HIDL_MANAGER_DESCRIPTOR);
	hidl_string(&p, fqname);
	hidl_string(&p, instance);
	uint8_t out[64];
	size_t n = sizeof(out);
	if (hidl_call(c, 0, HIDL_MANAGER_GET, &p, 0, out, &n) < 0 || n < 4 + sizeof(struct flat_binder_object)) return 0;
	struct flat_binder_object o;
	memcpy(&o, out + 4, sizeof(o));
	return o.hdr.type == BINDER_TYPE_HANDLE ? o.handle : 0;
}

static inline int hidl_link_to_death(struct hidl_conn *c, uint32_t handle, uint64_t cookie)
{
	struct __attribute__((packed)) { uint32_t cmd; uint32_t handle; binder_uintptr_t cookie; } d = { BC_REQUEST_DEATH_NOTIFICATION, handle, cookie };
	return hidl_write(c, &d, sizeof(d));
}

#endif
