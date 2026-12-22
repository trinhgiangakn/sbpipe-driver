#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static size_t g_capacity = 4096;

#define ASSERT_TRUE(cond, msg)                                                 \
	do {                                                                   \
		if (!(cond)) {                                                 \
			fprintf(stderr, "FAIL [%s:%d]: %s (errno=%d: %s)\n",   \
				__func__, __LINE__, msg, errno,                \
				strerror(errno));                              \
			return -1;                                             \
		}                                                              \
	} while (0)

static volatile sig_atomic_t got_sig = 0;
static void sigusr1_handler(int sig)
{
	(void)sig;
	got_sig = 1;
}

/* TC01: Doc/ghi FIFO, wrap-around, 2 thiet bi doc lap */
static int test_tc01_fifo_and_isolation(void)
{
	int w0 = open(DEV0, O_WRONLY);
	int r0 = open(DEV0, O_RDONLY);
	int w1 = open(DEV1, O_WRONLY);
	int r1 = open(DEV1, O_RDONLY);
	char buf[64];
	ssize_t n;

	ASSERT_TRUE(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0, "open devices");

	ASSERT_TRUE(write(w0, "AAAA", 4) == 4, "write dev0 AAAA");
	ASSERT_TRUE(write(w0, "BBBB", 4) == 4, "write dev0 BBBB");
	ASSERT_TRUE(write(w1, "1111", 4) == 4, "write dev1 1111");

	memset(buf, 0, sizeof(buf));
	n = read(r0, buf, 4);
	ASSERT_TRUE(n == 4 && memcmp(buf, "AAAA", 4) == 0, "FIFO oldest first");

	n = read(r1, buf, 4);
	ASSERT_TRUE(n == 4 && memcmp(buf, "1111", 4) == 0, "dev1 isolated");

	n = read(r0, buf, 4);
	ASSERT_TRUE(n == 4 && memcmp(buf, "BBBB", 4) == 0, "FIFO second chunk");

	close(w0);
	close(r0);
	close(w1);
	close(r1);
	printf("[PASS] TC01: FIFO ordering & 2 independent devices\n");
	return 0;
}

/* TC02: stream_open -> lseek tra ve -1 (ESPIPE) */
static int test_tc02_lseek_espipe(void)
{
	int fd = open(DEV0, O_RDWR);
	off_t pos;

	ASSERT_TRUE(fd >= 0, "open dev0");
	errno = 0;
	pos = lseek(fd, 0, SEEK_SET);
	ASSERT_TRUE(pos == -1 && errno == ESPIPE, "lseek must fail with ESPIPE");
	close(fd);
	printf("[PASS] TC02: lseek() returns ESPIPE\n");
	return 0;
}

/* TC03: read() block khi rong & co writer; tra ve 0 (EOF) khi het writer */
struct delayed_arg {
	int fd;
	int close_only;
};

static void *delayed_writer_fn(void *arg)
{
	struct delayed_arg *a = arg;
	usleep(120000);
	if (a->close_only) {
		close(a->fd);
	} else {
		if (write(a->fd, "WAKE", 4) != 4)
			perror("delayed write");
	}
	return NULL;
}

static int test_tc03_read_block_and_eof(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	struct delayed_arg arg = { .fd = wfd, .close_only = 0 };
	pthread_t th;
	char buf[16];
	ssize_t n;

	ASSERT_TRUE(rfd >= 0 && wfd >= 0, "open");
	pthread_create(&th, NULL, delayed_writer_fn, &arg);
	n = read(rfd, buf, sizeof(buf));
	pthread_join(th, NULL);
	ASSERT_TRUE(n == 4 && memcmp(buf, "WAKE", 4) == 0, "read woke up");

	/* Khong con writer -> EOF (0) */
	arg.close_only = 1;
	pthread_create(&th, NULL, delayed_writer_fn, &arg);
	n = read(rfd, buf, sizeof(buf));
	pthread_join(th, NULL);
	ASSERT_TRUE(n == 0, "read EOF when no writers left");

	close(rfd);
	printf("[PASS] TC03: read() blocks when empty & returns 0 on EOF\n");
	return 0;
}

/* TC04: write() block khi day & tinh day khi reader doc bot */
static void *delayed_reader_fn(void *arg)
{
	int rfd = *(int *)arg;
	char tmp[128];
	usleep(120000);
	if (read(rfd, tmp, sizeof(tmp)) < 0)
		perror("delayed read");
	return NULL;
}

static int test_tc04_write_block_when_full(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	char *full = malloc(g_capacity);
	char extra[64];
	pthread_t th;
	ssize_t n;
	int ret = -1;

	if (!full) {
		perror("malloc");
		if (wfd >= 0) close(wfd);
		if (rfd >= 0) close(rfd);
		return -1;
	}
	if (rfd < 0 || wfd < 0) {
		fprintf(stderr, "FAIL [%s:%d]: open (errno=%d: %s)\n",
			__func__, __LINE__, errno, strerror(errno));
		goto out;
	}

	memset(full, 'X', g_capacity);
	memset(extra, 'Y', sizeof(extra));

	n = write(wfd, full, g_capacity);
	if (n != (ssize_t)g_capacity) {
		fprintf(stderr, "FAIL [%s:%d]: fill buffer to capacity (got %zd, expected %zu)\n",
			__func__, __LINE__, n, g_capacity);
		goto out;
	}

	pthread_create(&th, NULL, delayed_reader_fn, &rfd);
	n = write(wfd, extra, sizeof(extra));
	pthread_join(th, NULL);
	if (n != (ssize_t)sizeof(extra)) {
		fprintf(stderr, "FAIL [%s:%d]: blocked write succeeded after read (got %zd)\n",
			__func__, __LINE__, n);
		goto out;
	}

	/* Don sach buffer */
	fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL, 0) | O_NONBLOCK);
	while (read(rfd, full, g_capacity) > 0)
		;

	/* Kiem tra ghi nguyen tu <= 64B va ghi mot phan > 64B khi gan day (con 10 byte) */
	fcntl(wfd, F_SETFL, fcntl(wfd, F_GETFL, 0) | O_NONBLOCK);
	memset(full, 0, g_capacity);
	n = write(wfd, full, g_capacity - 10);
	if (n != (ssize_t)(g_capacity - 10)) {
		fprintf(stderr, "FAIL [%s:%d]: fill to capacity-10 (got %zd, expected %zu)\n",
			__func__, __LINE__, n, g_capacity - 10);
		goto out;
	}
	errno = 0;
	n = write(wfd, full, 64);
	if (!(n == -1 && errno == EAGAIN)) {
		fprintf(stderr, "FAIL [%s:%d]: 64B must not partially write (n=%zd, errno=%d)\n",
			__func__, __LINE__, n, errno);
		goto out;
	}
	n = write(wfd, full, 100);
	if (n != 10) {
		fprintf(stderr, "FAIL [%s:%d]: 100B must partially write 10B (got %zd)\n",
			__func__, __LINE__, n);
		goto out;
	}
	n = read(rfd, full, g_capacity);
	if (n != (ssize_t)g_capacity) {
		fprintf(stderr, "FAIL [%s:%d]: drain after partial write (got %zd, expected %zu)\n",
			__func__, __LINE__, n, g_capacity);
		goto out;
	}

	printf("[PASS] TC04: write() blocks when full & wakes on read (capacity=%zu)\n",
	       g_capacity);
	ret = 0;

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	free(full);
	return ret;
}

/* TC05: write() <= 64 byte atomic, khong bao gio xen ke */
struct atomic_w_arg {
	int fd;
	char ch;
	int iters;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_w_arg *a = arg;
	char pkt[64];
	memset(pkt, a->ch, sizeof(pkt));
	for (int i = 0; i < a->iters; i++) {
		ssize_t n = write(a->fd, pkt, sizeof(pkt));
		if (n != (ssize_t)sizeof(pkt)) {
			fprintf(stderr, "atomic write failed: %zd\n", n);
			return (void *)-1;
		}
	}
	return NULL;
}

static int test_tc05_atomic_64(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd1 = open(DEV0, O_WRONLY);
	int wfd2 = open(DEV0, O_WRONLY);
	struct atomic_w_arg a1 = { wfd1, 'A', 500 };
	struct atomic_w_arg a2 = { wfd2, 'B', 500 };
	pthread_t t1, t2;
	char pkt[64];
	int total = 0;

	ASSERT_TRUE(rfd >= 0 && wfd1 >= 0 && wfd2 >= 0, "open");
	pthread_create(&t1, NULL, atomic_writer_fn, &a1);
	pthread_create(&t2, NULL, atomic_writer_fn, &a2);

	/* Cho 2 luong ghi trong khi ta doc lien tuc */
	for (int i = 0; i < 1000; i++) {
		ssize_t n = read(rfd, pkt, sizeof(pkt));
		ASSERT_TRUE(n == (ssize_t)sizeof(pkt), "read 64B packet");
		for (int j = 1; j < 64; j++) {
			ASSERT_TRUE(pkt[j] == pkt[0],
				    "packet bytes interleaved!");
		}
		total++;
	}

	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	close(wfd1);
	close(wfd2);
	close(rfd);
	ASSERT_TRUE(total == 1000, "received all 1000 packets");
	printf("[PASS] TC05: atomic write <= 64 bytes (no interleaving)\n");
	return 0;
}

/* TC06: O_NONBLOCK tra ve -EAGAIN */
static int test_tc06_nonblock(void)
{
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	char *buf = malloc(g_capacity);
	ssize_t n;
	int ret = -1;

	if (!buf) {
		perror("malloc");
		if (wfd >= 0) close(wfd);
		if (rfd >= 0) close(rfd);
		return -1;
	}
	if (rfd < 0 || wfd < 0) {
		fprintf(stderr, "FAIL [%s:%d]: open nonblock (errno=%d: %s)\n",
			__func__, __LINE__, errno, strerror(errno));
		goto out;
	}

	errno = 0;
	n = read(rfd, buf, 10);
	if (!(n == -1 && errno == EAGAIN)) {
		fprintf(stderr, "FAIL [%s:%d]: nonblock read empty -> EAGAIN (n=%zd, errno=%d)\n",
			__func__, __LINE__, n, errno);
		goto out;
	}

	memset(buf, 'Z', g_capacity);
	if (write(wfd, buf, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "FAIL [%s:%d]: fill\n", __func__, __LINE__);
		goto out;
	}

	errno = 0;
	n = write(wfd, "X", 1);
	if (!(n == -1 && errno == EAGAIN)) {
		fprintf(stderr, "FAIL [%s:%d]: nonblock write full -> EAGAIN (n=%zd, errno=%d)\n",
			__func__, __LINE__, n, errno);
		goto out;
	}

	while (read(rfd, buf, g_capacity) > 0)
		;
	printf("[PASS] TC06: O_NONBLOCK returns EAGAIN (capacity=%zu)\n",
	       g_capacity);
	ret = 0;

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	free(buf);
	return ret;
}

/* TC07: Signal ngat read()/write() dang ngu -> EINTR (-ERESTARTSYS) */
struct sig_arg {
	pthread_t target;
};
static void *send_sig_fn(void *arg)
{
	struct sig_arg *s = arg;
	usleep(100000);
	pthread_kill(s->target, SIGUSR1);
	return NULL;
}

static int test_tc07_signal_erestartsys(void)
{
	struct sigaction sa = { 0 };
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	struct sig_arg sarg = { .target = pthread_self() };
	pthread_t th;
	char *buf = malloc(g_capacity);
	ssize_t n;
	int ret = -1;

	if (!buf) {
		perror("malloc");
		if (wfd >= 0) close(wfd);
		if (rfd >= 0) close(rfd);
		return -1;
	}
	if (rfd < 0 || wfd < 0) {
		fprintf(stderr, "FAIL [%s:%d]: open (errno=%d: %s)\n",
			__func__, __LINE__, errno, strerror(errno));
		goto out;
	}

	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0; /* Khong dat SA_RESTART de bat duoc EINTR */
	sigaction(SIGUSR1, &sa, NULL);

	got_sig = 0;
	pthread_create(&th, NULL, send_sig_fn, &sarg);
	errno = 0;
	n = read(rfd, buf, 10);
	pthread_join(th, NULL);
	if (!(n == -1 && errno == EINTR && got_sig)) {
		fprintf(stderr, "FAIL [%s:%d]: read -> EINTR (n=%zd, errno=%d, got_sig=%d)\n",
			__func__, __LINE__, n, errno, (int)got_sig);
		goto out;
	}

	memset(buf, 'S', g_capacity);
	if (write(wfd, buf, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "FAIL [%s:%d]: fill\n", __func__, __LINE__);
		goto out;
	}
	got_sig = 0;
	pthread_create(&th, NULL, send_sig_fn, &sarg);
	errno = 0;
	n = write(wfd, "A", 1);
	pthread_join(th, NULL);
	if (!(n == -1 && errno == EINTR && got_sig)) {
		fprintf(stderr, "FAIL [%s:%d]: write -> EINTR (n=%zd, errno=%d, got_sig=%d)\n",
			__func__, __LINE__, n, errno, (int)got_sig);
		goto out;
	}

	/* Don sach */
	fcntl(rfd, F_SETFL, O_RDONLY | O_NONBLOCK);
	while (read(rfd, buf, g_capacity) > 0)
		;
	printf("[PASS] TC07: signal interrupts blocking I/O (EINTR / -ERESTARTSYS)\n");
	ret = 0;

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	free(buf);
	return ret;
}

/* TC08: Con tro loi -> -EFAULT va buffer khong thay doi */
static int test_tc08_efault(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	char out[16];
	ssize_t n;
	void * volatile bad_ptr = (void *)0x1;

	ASSERT_TRUE(rfd >= 0 && wfd >= 0, "open");
	ASSERT_TRUE(write(wfd, "KEEP_ME", 7) == 7, "seed buffer");

	errno = 0;
	n = write(wfd, bad_ptr, 8);
	ASSERT_TRUE(n == -1 && errno == EFAULT, "bad user ptr write -> EFAULT");

	errno = 0;
	n = read(rfd, bad_ptr, 4);
	ASSERT_TRUE(n == -1 && errno == EFAULT, "bad user ptr read -> EFAULT");

	memset(out, 0, sizeof(out));
	n = read(rfd, out, sizeof(out));
	ASSERT_TRUE(n == 7 && memcmp(out, "KEEP_ME", 7) == 0,
		    "buffer unchanged after EFAULT");

	close(wfd);
	close(rfd);
	printf("[PASS] TC08: invalid user pointer returns EFAULT, buffer intact\n");
	return 0;
}

/* TC09: poll() bao POLLOUT / POLLIN / !POLLOUT (full) / POLLIN|POLLHUP (EOF) */
static int test_tc09_poll(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	struct pollfd pfd[2];
	char *buf = malloc(g_capacity);
	int ret = -1;

	if (!buf) {
		perror("malloc");
		if (wfd >= 0) close(wfd);
		if (rfd >= 0) close(rfd);
		return -1;
	}
	if (rfd < 0 || wfd < 0) {
		fprintf(stderr, "FAIL [%s:%d]: open (errno=%d: %s)\n",
			__func__, __LINE__, errno, strerror(errno));
		goto out;
	}

	pfd[0].fd = rfd;
	pfd[0].events = POLLIN;
	pfd[1].fd = wfd;
	pfd[1].events = POLLOUT;

	/* EMPTY: chi wfd san sang ghi */
	if (poll(pfd, 2, 100) != 1 ||
	    (pfd[0].revents & POLLIN) != 0 ||
	    (pfd[1].revents & POLLOUT) == 0) {
		fprintf(stderr, "FAIL [%s:%d]: EMPTY poll state (r=0x%x w=0x%x)\n",
			__func__, __LINE__, pfd[0].revents, pfd[1].revents);
		goto out;
	}

	/* PARTIAL: ca 2 san sang */
	if (write(wfd, "HI", 2) != 2 ||
	    poll(pfd, 2, 100) != 2 ||
	    (pfd[0].revents & POLLIN) == 0 ||
	    (pfd[1].revents & POLLOUT) == 0) {
		fprintf(stderr, "FAIL [%s:%d]: PARTIAL poll state (r=0x%x w=0x%x)\n",
			__func__, __LINE__, pfd[0].revents, pfd[1].revents);
		goto out;
	}
	if (read(rfd, buf, 2) != 2) {
		fprintf(stderr, "FAIL [%s:%d]: drain HI\n", __func__, __LINE__);
		goto out;
	}

	/* FULL: chi rfd san sang doc, wfd KHONG co POLLOUT */
	memset(buf, 'P', g_capacity);
	if (write(wfd, buf, g_capacity) != (ssize_t)g_capacity ||
	    poll(pfd, 2, 100) != 1 ||
	    (pfd[0].revents & POLLIN) == 0 ||
	    (pfd[1].revents & POLLOUT) != 0) {
		fprintf(stderr, "FAIL [%s:%d]: FULL poll state (r=0x%x w=0x%x)\n",
			__func__, __LINE__, pfd[0].revents, pfd[1].revents);
		goto out;
	}
	if (read(rfd, buf, g_capacity) != (ssize_t)g_capacity) {
		fprintf(stderr, "FAIL [%s:%d]: drain full\n", __func__, __LINE__);
		goto out;
	}

	/* EOF: dong writer cuoi -> bat buoc co CA POLLIN va POLLHUP */
	close(wfd);
	wfd = -1;
	if (poll(&pfd[0], 1, 100) != 1 ||
	    (pfd[0].revents & (POLLIN | POLLHUP)) != (POLLIN | POLLHUP)) {
		fprintf(stderr, "FAIL [%s:%d]: EOF poll state (r=0x%x, expected POLLIN|POLLHUP)\n",
			__func__, __LINE__, pfd[0].revents);
		goto out;
	}

	printf("[PASS] TC09: poll() reports EMPTY, PARTIAL, FULL (!POLLOUT), and EOF (POLLIN|POLLHUP)\n");
	ret = 0;

out:
	if (wfd >= 0) close(wfd);
	if (rfd >= 0) close(rfd);
	free(buf);
	return ret;
}

/* TC11: Stress test 4 luong ghi + 4 luong doc >= 60 giay */
#define N_WRITERS 4
#define N_READERS 4

struct __attribute__((packed)) stress_pkt {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint64_t payload;
	uint64_t checksum;
}; /* 32 bytes <= 64 bytes -> atomic write */

static volatile int stop_writers = 0;
static volatile int err_prints = 0;
static pthread_mutex_t stat_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t sent_cnt[N_WRITERS];
static uint64_t sent_seq_sum[N_WRITERS];
static uint64_t recv_cnt[N_WRITERS];
static uint64_t recv_seq_sum[N_WRITERS];
static int stress_error = 0;

static void *stress_writer(void *arg)
{
	uint32_t id = (uint32_t)(uintptr_t)arg;
	int fd = open(DEV0, O_WRONLY);
	uint64_t seq = 1;
	uint64_t local_sum = 0;

	if (fd < 0) {
		perror("stress writer open");
		stress_error = 1;
		stop_writers = 1;
		return NULL;
	}
	while (!stop_writers) {
		struct stress_pkt p;
		p.magic = 0xCAFEBABEU;
		p.writer_id = id;
		p.seq = seq;
		p.payload = seq * 1315423911ULL + id;
		p.checksum = p.magic ^ p.writer_id ^ p.seq ^ p.payload;

		ssize_t n = write(fd, &p, sizeof(p));
		if (n != (ssize_t)sizeof(p)) {
			if (errno == EINTR)
				continue;
			perror("stress write");
			stress_error = 1;
			stop_writers = 1;
			break;
		}
		local_sum += seq;
		seq++;
	}
	close(fd);

	pthread_mutex_lock(&stat_lock);
	sent_cnt[id] = seq - 1;
	sent_seq_sum[id] = local_sum;
	pthread_mutex_unlock(&stat_lock);
	return NULL;
}

static void *stress_reader(void *arg)
{
	(void)arg;
	int fd = open(DEV0, O_RDONLY);
	uint64_t l_cnt[N_WRITERS] = { 0 };
	uint64_t l_sum[N_WRITERS] = { 0 };
	uint64_t last_seq[N_WRITERS] = { 0 };

	if (fd < 0) {
		perror("stress reader open");
		stress_error = 1;
		stop_writers = 1;
		return NULL;
	}
	for (;;) {
		struct stress_pkt p;
		ssize_t n = read(fd, &p, sizeof(p));
		if (n == 0)
			break; /* EOF */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			perror("stress read");
			stress_error = 1;
			stop_writers = 1;
			continue;
		}
		if (n != (ssize_t)sizeof(p) || p.magic != 0xCAFEBABEU ||
		    p.writer_id >= N_WRITERS ||
		    p.checksum != (p.magic ^ p.writer_id ^ p.seq ^ p.payload)) {
			if (__sync_fetch_and_add(&err_prints, 1) < 4) {
				fprintf(stderr,
					"CORRUPT PACKET! n=%zd magic=0x%x wid=%u seq=%llu\n",
					n, p.magic, p.writer_id,
					(unsigned long long)p.seq);
			}
			stress_error = 1;
			stop_writers = 1;
			continue; /* tiep tuc xa het den EOF tranh treo writer */
		}
		if (p.seq <= last_seq[p.writer_id]) {
			if (__sync_fetch_and_add(&err_prints, 1) < 4) {
				fprintf(stderr,
					"OUT-OF-ORDER/DUP SEQ! wid=%u prev=%llu got=%llu\n",
					p.writer_id,
					(unsigned long long)last_seq[p.writer_id],
					(unsigned long long)p.seq);
			}
			stress_error = 1;
			stop_writers = 1;
			continue;
		}
		last_seq[p.writer_id] = p.seq;
		l_cnt[p.writer_id]++;
		l_sum[p.writer_id] += p.seq;
	}
	close(fd);

	pthread_mutex_lock(&stat_lock);
	for (int i = 0; i < N_WRITERS; i++) {
		recv_cnt[i] += l_cnt[i];
		recv_seq_sum[i] += l_sum[i];
	}
	pthread_mutex_unlock(&stat_lock);
	return NULL;
}

static int test_tc11_stress(int seconds)
{
	pthread_t wt[N_WRITERS], rt[N_READERS];
	int keep_wfd = open(DEV0, O_WRONLY);
	if (keep_wfd < 0) {
		perror("open keep_wfd");
		return -1;
	}

	stop_writers = 0;
	err_prints = 0;
	stress_error = 0;
	memset(sent_cnt, 0, sizeof(sent_cnt));
	memset(sent_seq_sum, 0, sizeof(sent_seq_sum));
	memset(recv_cnt, 0, sizeof(recv_cnt));
	memset(recv_seq_sum, 0, sizeof(recv_seq_sum));

	printf("[INFO] TC11: Starting 4 writers + 4 readers stress test for %d s (capacity=%zu)...\n",
	       seconds, g_capacity);
	for (int i = 0; i < N_READERS; i++)
		pthread_create(&rt[i], NULL, stress_reader, NULL);
	for (int i = 0; i < N_WRITERS; i++)
		pthread_create(&wt[i], NULL, stress_writer, (void *)(uintptr_t)i);

	for (int ms = 0; ms < seconds * 1000 && !stop_writers; ms += 100)
		usleep(100000);
	stop_writers = 1;

	for (int i = 0; i < N_WRITERS; i++)
		pthread_join(wt[i], NULL);
	close(keep_wfd);

	for (int i = 0; i < N_READERS; i++)
		pthread_join(rt[i], NULL);

	ASSERT_TRUE(!stress_error, "packet corruption/order error during stress test");

	uint64_t total_r = 0;
	for (int i = 0; i < N_WRITERS; i++) {
		printf("       Writer %d: sent=%llu, recv=%llu, seq_sum_match=%s\n",
		       i, (unsigned long long)sent_cnt[i],
		       (unsigned long long)recv_cnt[i],
		       (sent_seq_sum[i] == recv_seq_sum[i]) ? "YES" : "NO");
		ASSERT_TRUE(sent_cnt[i] > 0, "writer actually sent packets");
		ASSERT_TRUE(sent_cnt[i] == recv_cnt[i], "lost or duplicate packets");
		ASSERT_TRUE(sent_seq_sum[i] == recv_seq_sum[i], "seq sum mismatch");
		total_r += recv_cnt[i];
	}
	printf("[PASS] TC11: Stress test passed (%llu packets = %llu bytes verified, monotonic seq OK)\n",
	       (unsigned long long)total_r,
	       (unsigned long long)(total_r * sizeof(struct stress_pkt)));
	return 0;
}

int main(int argc, char **argv)
{
	int stress_secs = 60;
	int stress_only = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--stress-only") == 0) {
			stress_only = 1;
		} else if (strcmp(argv[i], "--capacity") == 0 && i + 1 < argc) {
			long cap = strtol(argv[++i], NULL, 10);
			if (cap <= 0) {
				fprintf(stderr, "Invalid --capacity value\n");
				return 1;
			}
			g_capacity = (size_t)cap;
		} else {
			stress_secs = atoi(argv[i]);
			if (stress_secs <= 0)
				stress_secs = 60;
		}
	}

	if (stress_only) {
		if (test_tc11_stress(stress_secs))
			return 1;
		printf("=== STRESS-ONLY TEST PASSED ===\n");
		return 0;
	}

	if (test_tc01_fifo_and_isolation()) return 1;
	if (test_tc02_lseek_espipe()) return 1;
	if (test_tc03_read_block_and_eof()) return 1;
	if (test_tc04_write_block_when_full()) return 1;
	if (test_tc05_atomic_64()) return 1;
	if (test_tc06_nonblock()) return 1;
	if (test_tc07_signal_erestartsys()) return 1;
	if (test_tc08_efault()) return 1;
	if (test_tc09_poll()) return 1;
	if (test_tc11_stress(stress_secs)) return 1;

	printf("=== ALL C TESTS PASSED ===\n");
	return 0;
}