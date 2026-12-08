// Cost of carrying I/O requests over upcie_ipc's socket versus a shared-memory ring
//
//   gcc -O2 -Iinclude -o ipc_bench docs/design/bench/ipc_bench.c && ./ipc_bench
#define _GNU_SOURCE
#include <upcie/upcie.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/wait.h>

#define REQ_NBYTES 64
#define N_RR 200000
#define N_POST 2000000
#define BATCH 64
#define N_RING 20000000
#define RING_SLOTS 1024

static double
now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	sched_setaffinity(0, sizeof(set), &set);
}

static void
sock_pair(int sv[2])
{
	int sz = 4 << 20;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
		exit(1);
	}
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
}

// One request, one reply, one outstanding
static void
bench_rr(void)
{
	uint64_t buf[4096 / 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int sv[2], fds[8];
	uint32_t nfds;
	double t;
	pid_t pid;

	sock_pair(sv);
	pid = fork();
	if (!pid) {
		pin(4);
		for (int i = 0; i < N_RR; ++i) {
			upcie_ipc_recv(sv[1], msg, sizeof(buf), fds, &nfds, 0);
			msg->flags = UPCIE_IPC_HDR_TYPE_REPLY;
			upcie_ipc_send(sv[1], msg, NULL, 0);
		}
		_exit(0);
	}
	pin(2);
	t = now_s();
	for (int i = 0; i < N_RR; ++i) {
		msg->nbytes = REQ_NBYTES;
		msg->nfds = 0;
		upcie_ipc_send(sv[0], msg, NULL, 0);
		upcie_ipc_recv(sv[0], msg, sizeof(buf), fds, &nfds, 0);
	}
	t = now_s() - t;
	waitpid(pid, NULL, 0);
	printf("socket request/reply, 1 outstanding: %.0f per s, %.2f us each\n", N_RR / t,
	       t / N_RR * 1e6);
	printf("json: {\"bench\": \"socket_request_reply\", \"rate\": %.0f}\n", N_RR / t);
	close(sv[0]);
	close(sv[1]);
}

// Posts without a reply, per request or batch requests to one message
static void
bench_post(int batch)
{
	uint64_t buf[8192 / 8] = {0};
	struct upcie_ipc_hdr *msg = (void *)buf;
	int n = N_POST / batch, sv[2], fds[8];
	uint32_t nfds;
	double t;
	pid_t pid;

	sock_pair(sv);
	pid = fork();
	if (!pid) {
		pin(4);
		for (int i = 0; i < n; ++i) {
			upcie_ipc_recv(sv[1], msg, sizeof(buf), fds, &nfds, 0);
		}
		msg->nbytes = sizeof(*msg);
		upcie_ipc_send(sv[1], msg, NULL, 0);
		_exit(0);
	}
	pin(2);
	t = now_s();
	for (int i = 0; i < n; ++i) {
		msg->nbytes = sizeof(*msg) + batch * REQ_NBYTES;
		msg->nfds = 0;
		upcie_ipc_send(sv[0], msg, NULL, 0);
	}
	upcie_ipc_recv(sv[0], msg, sizeof(buf), fds, &nfds, 0);
	t = now_s() - t;
	waitpid(pid, NULL, 0);
	printf("socket posts, %d requests per message: %.0f requests per s\n", batch, N_POST / t);
	printf("json: {\"bench\": \"socket_posts\", \"batch\": %d, \"rate\": %.0f}\n", batch,
	       N_POST / t);
	close(sv[0]);
	close(sv[1]);
}

struct ring {
	_Alignas(64) _Atomic uint64_t head;
	_Alignas(64) _Atomic uint64_t tail;
	_Alignas(64) uint8_t slots[RING_SLOTS][REQ_NBYTES];
};

// Requests in a ring, completions in another, both polled; no system call per request
static void
bench_ring(void)
{
	struct ring *sq, *cq;
	double t;
	pid_t pid;

	sq = mmap(NULL, 2 * sizeof(struct ring), PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sq == MAP_FAILED) {
		exit(1);
	}
	memset(sq, 0, 2 * sizeof(*sq));
	cq = sq + 1;

	pid = fork();
	if (!pid) {
		uint64_t head = 0, ctail = 0;

		pin(4);
		while (head < N_RING) {
			uint64_t tail = atomic_load_explicit(&sq->tail, memory_order_acquire);

			while (head < tail) {
				uint8_t req[REQ_NBYTES];

				memcpy(req, sq->slots[head % RING_SLOTS], REQ_NBYTES);
				while (ctail - atomic_load_explicit(&cq->head,
								    memory_order_acquire) >=
				       RING_SLOTS) {
				}
				memcpy(cq->slots[ctail % RING_SLOTS], req, 16);
				head += 1;
				ctail += 1;
			}
			atomic_store_explicit(&sq->head, head, memory_order_release);
			atomic_store_explicit(&cq->tail, ctail, memory_order_release);
		}
		_exit(0);
	}
	pin(2);
	t = now_s();
	{
		uint64_t tail = 0, chead = 0;

		while (chead < N_RING) {
			uint64_t shead = atomic_load_explicit(&sq->head, memory_order_acquire);
			uint64_t ctail;

			while ((tail < N_RING) && (tail - shead < RING_SLOTS)) {
				memset(sq->slots[tail % RING_SLOTS], (int)tail, REQ_NBYTES);
				tail += 1;
			}
			atomic_store_explicit(&sq->tail, tail, memory_order_release);
			ctail = atomic_load_explicit(&cq->tail, memory_order_acquire);
			chead = ctail;
			atomic_store_explicit(&cq->head, chead, memory_order_release);
		}
	}
	t = now_s() - t;
	waitpid(pid, NULL, 0);
	printf("shared-memory rings, polled, request and completion: %.0f requests per s\n",
	       N_RING / t);
	printf("json: {\"bench\": \"rings\", \"rate\": %.0f}\n", N_RING / t);
}

int
main(void)
{
	bench_rr();
	bench_post(1);
	bench_post(BATCH);
	bench_ring();
	return 0;
}
