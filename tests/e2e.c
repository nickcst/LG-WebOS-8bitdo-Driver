/*
 * End-to-end test, run as root inside a throwaway VM (see tests/run-vm.sh).
 *
 * Emulates USB adapters on the kernel's virtual USB controller (vhci-hcd, USB/IP protocol)
 * and checks what the driver publishes through uinput. The emulated X-input adapter behaves
 * like the real one: it reports nothing until it receives the Xbox 360 LED packet.
 *
 * usage: e2e <path to 8bitdo-driver>
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/uinput.h>

/* without the number in old kernels */
#define VHCI_FILE(name) (access("/sys/devices/platform/vhci_hcd.0", F_OK) ? "/sys/devices/platform/vhci_hcd/" name : \
	"/sys/devices/platform/vhci_hcd.0/" name)
#define MAXQ 64

static int failures;
#define CHECK(c, ...) do { int ok_ = !!(c); if (!ok_) failures++; \
	printf("%s  ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); fflush(stdout); } while (0)

/* ---------------------------------------------------------------- emulator */

struct emu {
	uint16_t vid, pid;
	const char *product;
	int silent;
	int hid;                /* 0, or which of hids[] */
	uint8_t ep_in, ep_out;
	int port, sock;
	pthread_t thr;
	pthread_mutex_t mu;
	int awake, led, caps;
	uint8_t rumble[MAXQ][2];
	int n_rumble;
	uint32_t pend[MAXQ];
	int n_pend;
	uint8_t q[MAXQ][64];
	int qlen[MAXQ], n_q;
};

/* Gamepad: 16 buttons, hat, X Y Z Rz, Accelerator, Brake (8BitDo D-input layout) */
static const uint8_t hid_desc[] = {
	0x05, 0x01, 0x09, 0x05, 0xa1, 0x01,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02,
	0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
	0x75, 0x04, 0x95, 0x01, 0x81, 0x01,
	0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x04, 0x81, 0x02,
	0x05, 0x02, 0x09, 0xc4, 0x09, 0xc5, 0x95, 0x02, 0x81, 0x02,
	0xc0,
};

/* Ultimate 2C, 2.4 GHz: report ID 1, 16 buttons, hat in a byte of its own, 4 axes, R2, L2 */
static const uint8_t hid_2c[] = {
	0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x01,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02,
	0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01, 0x81, 0x42,
	0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x04, 0x81, 0x02,
	0x05, 0x02, 0x09, 0xc4, 0x09, 0xc5, 0x95, 0x02, 0x81, 0x02,
	0xc0,
};

/* Ultimate 2 Wireless: hat, 4 axes, R2, L2, 16 buttons, 24 bytes the kernel gets no meaning for
 * (the first has L4 and R4), and output report 5 for the motors */
static const uint8_t hid_u2[] = {
	0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x01,
	0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01, 0x81, 0x42,
	0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x04, 0x81, 0x02,
	0x05, 0x02, 0x09, 0xc4, 0x09, 0xc5, 0x95, 0x02, 0x81, 0x02,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02,
	0x75, 0x08, 0x95, 0x18, 0x81, 0x01,
	0x06, 0x00, 0xff, 0x85, 0x05, 0x09, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x04, 0x91, 0x02,
	0xc0,
};
/* what an Ultimate 2 adapter is without a controller: HID, but no gamepad */
static const uint8_t hid_wait[] = { 0x06, 0xa0, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08,
	0x95, 0x40, 0x09, 0x02, 0x81, 0x02, 0x95, 0x40, 0x09, 0x03, 0x91, 0x02, 0xc0 };
static const struct { const uint8_t *d; int len; } hids[] = {
	{ 0 }, { hid_desc, sizeof hid_desc }, { hid_2c, sizeof hid_2c }, { hid_u2, sizeof hid_u2 },
	{ hid_wait, sizeof hid_wait } };

static int rd(int fd, void *b, size_t n)
{
	size_t o = 0;
	while (o < n) {
		ssize_t r = read(fd, (char *)b + o, n - o);
		if (r <= 0)
			return -1;
		o += r;
	}
	return 0;
}

static void reply(struct emu *e, uint32_t cmd, uint32_t seq, int status, int actual, const void *data, int len)
{
	uint32_t h[12] = { htonl(cmd), htonl(seq), 0, 0, 0, htonl(status), htonl(actual), 0, 0, 0, 0, 0 };
	uint8_t out[48 + 256];
	memcpy(out, h, 48);
	if (len)
		memcpy(out + 48, data, len);
	if (write(e->sock, out, 48 + len) < 0) { }
}

static void pump(struct emu *e)
{
	while (e->n_pend && e->n_q) {
		reply(e, 3, e->pend[0], 0, e->qlen[0], e->q[0], e->qlen[0]);
		memmove(e->pend, e->pend + 1, --e->n_pend * sizeof *e->pend);
		memmove(e->q, e->q + 1, --e->n_q * sizeof *e->q);
		memmove(e->qlen, e->qlen + 1, e->n_q * sizeof *e->qlen);
	}
}

static int descriptor(struct emu *e, const uint8_t *s, uint8_t *o)
{
	const char *str;
	int i;

	switch (s[3]) {
	case 1: {
		uint8_t d[18] = { 18, 1, 0, 2, e->hid ? 0 : 0xff, e->hid ? 0 : 0xff, e->hid ? 0 : 0xff, 64,
			e->vid, e->vid >> 8, e->pid, e->pid >> 8, 0x14, 1, 1, 2, 0, 1 };
		memcpy(o, d, 18);
		return 18;
	}
	case 2:
		if (e->hid) {
			uint8_t d[34] = { 9, 2, 34, 0, 1, 1, 0, 0xa0, 250, 9, 4, 0, 0, 1, 3, 0, 0, 0,
				9, 0x21, 0x11, 1, 0, 1, 0x22, hids[e->hid].len, 0, 7, 5, e->ep_in, 3, 64, 0, 4 };
			memcpy(o, d, sizeof d);
			return sizeof d;
		} else {
			uint8_t d[49] = { 9, 2, 49, 0, 1, 1, 0, 0xa0, 250, 9, 4, 0, 0, 2, 0xff, 0x5d, 1, 0,
				17, 0x21, 0, 1, 1, 0x25, e->ep_in, 20, 0, 0, 0, 0, 0x13, e->ep_out, 8, 0, 0,
				7, 5, e->ep_in, 3, 32, 0, 4, 7, 5, e->ep_out, 3, 32, 0, 8 };
			memcpy(o, d, sizeof d);
			return sizeof d;
		}
	case 3:
		if (!s[2]) {
			memcpy(o, "\x04\x03\x09\x04", 4);
			return 4;
		}
		str = s[2] == 1 ? "8BitDo" : e->product;
		if (e->vid != 0x2dc8 && s[2] == 1)
			str = "Other";
		o[0] = 2 + 2 * strlen(str);
		o[1] = 3;
		for (i = 0; str[i]; i++)
			o[2 + 2 * i] = str[i], o[3 + 2 * i] = 0;
		return o[0];
	case 0x22:
		if (!e->hid)
			return -1;
		memcpy(o, hids[e->hid].d, hids[e->hid].len);
		return hids[e->hid].len;
	}
	return -1;
}

static void *emu_main(void *arg)
{
	struct emu *e = arg;
	uint32_t h[12];

	while (!rd(e->sock, h, 48)) {
		uint32_t cmd = ntohl(h[0]), seq = ntohl(h[1]), in = ntohl(h[3]), ep = ntohl(h[4]);
		int len = ntohl(h[6]), n = 0, i;
		uint8_t data[4096], *setup = (uint8_t *)&h[10];

		pthread_mutex_lock(&e->mu);
		if (cmd == 2) {
			uint32_t victim = ntohl(h[5]);
			int st = 0;
			for (i = 0; i < e->n_pend; i++)
				if (e->pend[i] == victim) {
					memmove(e->pend + i, e->pend + i + 1, (--e->n_pend - i) * sizeof *e->pend);
					st = -ECONNRESET;
					break;
				}
			reply(e, 4, seq, st, 0, NULL, 0);
		} else if (ep == 0) {
			if (!in && len)
				rd(e->sock, data, len);
			if (!in && len == 5 && data[0] == 5 && e->n_rumble < MAXQ) {
				e->rumble[e->n_rumble][0] = data[1];
				e->rumble[e->n_rumble++][1] = data[2];
			}
			if ((setup[0] & 0x80) && setup[1] == 6)
				n = descriptor(e, setup, data);
			else if (setup[0] == 0xc1 && setup[1] == 1 && !e->hid)
				memset(data, 0, n = 20), e->caps++;
			else if (setup[0] == 0x80 && !setup[1] && e->silent)
				n = -1;
			else if (setup[0] & 0x80)
				memset(data, 0, n = 2);
			if (n > len)
				n = len;
			if (!in)
				reply(e, 3, seq, 0, len, NULL, 0);
			else if (n < 0)
				reply(e, 3, seq, -EPIPE, 0, NULL, 0);
			else
				reply(e, 3, seq, 0, n, data, n);
		} else if (in) {
			if (e->n_pend < MAXQ)
				e->pend[e->n_pend++] = seq;
			pump(e);
		} else {
			rd(e->sock, data, len);
			reply(e, 3, seq, 0, len, NULL, 0);
			if (len == 3 && data[0] == 1 && data[1] == 3)
				e->awake = 1, e->led = data[2];
			if (len == 8 && data[0] == 0 && data[1] == 8 && e->n_rumble < MAXQ) {
				e->rumble[e->n_rumble][0] = data[3];
				e->rumble[e->n_rumble++][1] = data[4];
			}
		}
		pthread_mutex_unlock(&e->mu);
	}
	return NULL;
}

static int wr(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY), r;
	if (fd < 0)
		return -1;
	r = write(fd, s, strlen(s));
	close(fd);
	return r < 0 ? -1 : 0;
}

static struct emu *plug(int port, uint16_t vid, uint16_t pid, const char *product, int hid, int in, int out)
{
	struct emu *e = calloc(1, sizeof *e);
	int sv[2];
	char b[64];

	e->vid = vid, e->pid = pid, e->product = product, e->hid = hid;
	e->ep_in = in, e->ep_out = out, e->port = port;
	e->awake = !!hid;
	pthread_mutex_init(&e->mu, NULL);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
		exit(3);
	e->sock = sv[1];
	pthread_create(&e->thr, NULL, emu_main, e);
	snprintf(b, sizeof b, "%d %d %d %d", port, sv[0], (1 << 16) | (port + 2), 2);
	for (int i = 0; wr(VHCI_FILE("attach"), b); i++) {    /* a port takes a moment to become free */
		if (i == 30)
			perror("vhci attach"), exit(3);
		usleep(100000);
	}
	close(sv[0]);
	return e;
}

static void unplug(struct emu *e)
{
	char b[16];
	snprintf(b, sizeof b, "%d", e->port);
	wr(VHCI_FILE("detach"), b);
	pthread_join(e->thr, NULL);
	close(e->sock);
}

/* A sleeping adapter drops everything, as the real one does. */
static void report(struct emu *e, const uint8_t *d, int n)
{
	pthread_mutex_lock(&e->mu);
	if (e->awake && e->n_q < MAXQ) {
		memcpy(e->q[e->n_q], d, n);
		e->qlen[e->n_q++] = n;
		pump(e);
	}
	pthread_mutex_unlock(&e->mu);
}

/* ---------------------------------------------------------------- observing */

static void ms(int n) { usleep(n * 1000); }

static int64_t clock_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

#define WAIT(cond, tmo) ({ int64_t end_ = clock_ms() + (tmo); int r_; \
	while (!(r_ = !!(cond)) && clock_ms() < end_) ms(20); \
	ms(20); /* the other changes of the same report */ r_; })

/* The driver's virtual pads, oldest first. */
static int list_pads(char out[][32], int max)
{
	struct dirent **d;
	int n = scandir("/sys/class/input", &d, NULL, versionsort), i, c = 0;

	for (i = 0; i < n; i++) {
		char p[600], b[64] = "";
		int fd;
		if (!strncmp(d[i]->d_name, "event", 5)) {
			snprintf(p, sizeof p, "/sys/class/input/%s/device/phys", d[i]->d_name);
			if ((fd = open(p, O_RDONLY)) >= 0) {
				if (read(fd, b, sizeof b - 1) < 0) { }
				close(fd);
				if (strstr(b, "8bitdo-driver") && c < max)
					snprintf(out[c++], 32, "%.31s", d[i]->d_name);
			}
		}
		free(d[i]);
	}
	free(d);
	return c;
}

static int npads(void)
{
	char n[8][32];
	return list_pads(n, 8);
}

static int open_pad(int idx)
{
	char n[8][32], p[64];
	if (list_pads(n, 8) <= idx)
		return -1;
	snprintf(p, sizeof p, "/dev/input/%s", n[idx]);
	return open(p, O_RDWR | O_NONBLOCK);
}

static int key(int fd, int code)
{
	uint8_t k[KEY_MAX / 8 + 1] = { 0 };
	ioctl(fd, EVIOCGKEY(sizeof k), k);
	return k[code / 8] >> (code % 8) & 1;
}

static int ax(int fd, int code)
{
	struct input_absinfo a = { 0 };
	ioctl(fd, EVIOCGABS(code), &a);
	return a.value;
}

static int looks_like(int fd, const char *name, int product, int trigger_max)
{
	struct input_absinfo a = { 0 };
	struct input_id id = { 0 };
	char n[80] = "";

	ioctl(fd, EVIOCGNAME(sizeof n), n);
	ioctl(fd, EVIOCGID, &id);
	ioctl(fd, EVIOCGABS(ABS_RZ), &a);
	return !strcmp(n, name) && id.product == product && a.maximum == trigger_max;
}

/* Calls recorded by the stand-in luna-send (see run-vm.sh). */
static int luna_calls(const char *call)
{
	char b[1024] = "", *q = b;
	int fd = open("/tmp/luna", O_RDONLY), n = 0;

	if (fd < 0)
		return 0;
	if (read(fd, b, sizeof b - 1) < 0) { }
	close(fd);
	while ((q = strstr(q, call)))
		n++, q++;
	return n;
}

#define HOME_CALL "-n 1 luna://com.webos.applicationManager/launchDefaultApp " \
	"{\"category\":\"home\",\"params\":{\"activateType\":\"home\",\"launchType\":\"homeKey\"}}\n"
#define LG_HOME_CALL "-n 1 luna://com.webos.applicationManager/launch {\"id\":\"com.webos.app.home\"}\n"
#define home_calls() luna_calls(HOME_CALL)

static int file_has(const char *path, const char *text)
{
	char b[1024] = "";
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return 0;
	if (read(fd, b, sizeof b - 1) < 0) { }
	close(fd);
	return strstr(b, text) != NULL;
}

/* Start the driver with a space-separated option string. */
static pid_t start(const char *bin, const char *cmd, const char *opts)
{
	pid_t p = fork();
	if (!p) {
		char buf[256], *av[32] = { (char *)bin, (char *)cmd };
		int n = 2;
		snprintf(buf, sizeof buf, "%s", opts ? opts : "");
		for (char *t = strtok(buf, " "); t && n < 31; t = strtok(NULL, " "))
			av[n++] = t;
		execv(bin, av);
		_exit(127);
	}
	return p;
}

/* Output of one driver command. */
static const char *output(const char *bin, const char *args)
{
	static char b[2048];
	char cmd[256];
	FILE *f;

	snprintf(cmd, sizeof cmd, "%s %s", bin, args);
	memset(b, 0, sizeof b);
	if ((f = popen(cmd, "r"))) {
		fread(b, 1, sizeof b - 1, f);
		pclose(f);
	}
	return b;
}

static int driver_of(const char *want)
{
	char b[256] = "";
	int n = readlink("/sys/bus/usb/devices/1-1:1.0/driver", b, sizeof b - 1);
	return n > 0 && strstr(b, want) != NULL;
}

/* The TV's own remote control device. */
static int plug_rcu(void)
{
	struct uinput_setup s = { .name = "LGE RCU" };
	struct dirent **d;
	static int fd = -1;             /* stays plugged in, like the real one */
	int ev = -1, n, i;
	static const int keys[] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_ENTER, 412, KEY_VOLUMEUP, KEY_VOLUMEDOWN,
		KEY_MUTE, KEY_POWER };

	if (fd < 0) {
		fd = open("/dev/uinput", O_RDWR);
		ioctl(fd, UI_SET_EVBIT, EV_KEY);
		for (i = 0; i < 10; i++)
			ioctl(fd, UI_SET_KEYBIT, keys[i]);
		if (ioctl(fd, UI_DEV_SETUP, &s)) {      /* before Linux 4.5 */
			struct uinput_user_dev u = { .name = "LGE RCU" };
			if (write(fd, &u, sizeof u) < 0)
				return -1;
		}
		if (ioctl(fd, UI_DEV_CREATE))
			return -1;
	}
	ms(300);
	n = scandir("/sys/class/input", &d, NULL, versionsort);
	for (i = 0; i < n; i++) {
		char p[300];
		snprintf(p, sizeof p, "/sys/class/input/%.200s/device/name", d[i]->d_name);
		if (!strncmp(d[i]->d_name, "event", 5) && file_has(p, "LGE RCU")) {
			snprintf(p, sizeof p, "/dev/input/%.200s", d[i]->d_name);
			ev = open(p, O_RDONLY | O_NONBLOCK);
		}
		free(d[i]);
	}
	free(d);
	return ev;
}

static int count(int fd, int code, int value)
{
	struct input_event e;
	int n = 0;

	while (read(fd, &e, sizeof e) > 0)
		n += e.type == EV_KEY && e.code == code && e.value == value;
	return n;
}

static void tv_power(const char *state)
{
	FILE *f = fopen("/tmp/power", "a");

	fprintf(f, "{\"returnValue\":true,\"state\":\"%s\"}\n", state);
	fclose(f);
}

static void tell(const char *file, const char *line)
{
	FILE *f = fopen(file, "a");

	fprintf(f, "%s\n", line);
	fclose(f);
}

/* Volume buttons, and the TV following the controller. rcu is the TV's remote control device. */
static void test_tv(const char *bin)
{
	static const uint8_t none[20] = { 0, 20 }, home[20] = { 0, 20, 0, 4 }, lb[20] = { 0, 20, 0, 1 }, rb[20] = { 0, 20, 0, 2 },
		x[20] = { 0, 20, 0, 0x40 };
	int rcu = plug_rcu(), fd, st;
	char waker[128] = "", root[128] = "";
	struct emu *e;
	pid_t drv;

	remove("/tmp/luna");
	tv_power("Active Standby");
	drv = start(bin, "run", "--usb-wake --power-off --map lb:volup --map rb:mute --map x:voldown");
	/* a controller that is on already when the adapter shows up */
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(npads() == 1 && e->awake, 6000), "controller without a waiting adapter before it");
	ms(2500);
	CHECK(!count(rcu, KEY_POWER, 1), "does not turn the TV on");
	/* find the emulated adapter's hub */
	for (int i = 1; i < 9 && !root[0]; i++) {
		char p[128];
		snprintf(p, sizeof p, "/sys/bus/usb/devices/%d-4/idProduct", i);
		if (!file_has(p, "310b"))
			continue;
		snprintf(waker, sizeof waker, "/sys/bus/usb/devices/%d-4/power/wakeup", i);
		snprintf(root, sizeof root, "/sys/bus/usb/devices/usb%d/power/wakeup", i);
	}
	CHECK(file_has(root, "disabled"), "an adapter with a controller may not wake the TV");
	fd = open_pad(0);
	report(e, lb, 20);
	CHECK(WAIT(key(rcu, KEY_VOLUMEUP), 2000) && !key(fd, BTN_TL), "volume up");
	ms(900);
	CHECK(count(rcu, KEY_VOLUMEUP, 2) >= 3, "repeats while held");
	report(e, rb, 20);
	CHECK(WAIT(key(rcu, KEY_MUTE), 2000) && !key(rcu, KEY_VOLUMEUP), "mute");
	report(e, x, 20);
	CHECK(WAIT(key(rcu, KEY_VOLUMEDOWN), 2000) && !key(rcu, KEY_MUTE), "volume down");
	report(e, none, 20);
	CHECK(WAIT(!key(rcu, KEY_VOLUMEDOWN), 2000), "released");
	close(fd);

	/* going idle */
	tv_power("Active");
	ms(1500);
	unplug(e);
	e = plug(3, 0x2dc8, 0x301c, "IDLE", 1, 0x81, 0);
	ms(7000);
	CHECK(!luna_calls("powerOff"), "a controller that goes idle leaves the TV on");
	CHECK(file_has(waker, "enabled") && file_has(root, "enabled"), "the waiting adapter may wake the TV");
	struct emu *e2 = plug(1, 0x2dc8, 0x6013, "8BitDo Ultimate 2 Wireless Controller for PC", 4, 0x81, 0);
	char waker2[128];
	snprintf(waker2, sizeof waker2, "%s", waker);
	strstr(waker2, "-4/")[1] = '2';
	CHECK(WAIT(file_has(waker2, "enabled"), 5000) && file_has(waker, "enabled"), "and so may one that is not named IDLE");
	CHECK(!strstr(output(bin, "status"), "\"dinput\""), "which is not taken for a D-input controller");

	/* turned on while the TV is in standby */
	tv_power("Active Standby");
	ms(1500);
	count(rcu, 0, 0);
	unplug(e);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(luna_calls("power/powerOn") == 1, 6000) && !key(rcu, KEY_POWER), "turning a controller on turns the TV on");
	CHECK(WAIT(key(rcu, KEY_POWER), 6000), "if that does not help, with the power key");
	CHECK(WAIT(!key(rcu, KEY_POWER), 1000), "once");
	CHECK(file_has(root, "disabled") && file_has(waker2, "disabled"), "and no adapter may wake the TV now");
	unplug(e2);
	tv_power("Active");
	ms(1500);

	/* turned off by hand */
	report(e, home, 20);
	ms(2600);
	unplug(e);
	e = plug(3, 0x2dc8, 0x301c, "IDLE", 1, 0x81, 0);
	CHECK(WAIT(luna_calls("powerOff") == 1, 2000), "holding Home until the controller is off turns the TV off");
	tv_power("Active Standby");
	count(rcu, 0, 0);
	ms(5500);
	CHECK(!count(rcu, KEY_POWER, 1) && luna_calls("power/powerOn") == 1, "and nothing turns it on again");

	/* on again, and this time the TV does what it is told */
	unplug(e);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(luna_calls("power/powerOn") == 2, 6000), "turned on again with the controller");
	tv_power("Active");
	ms(5500);
	CHECK(!count(rcu, KEY_POWER, 1), "without the power key, which would turn it off");

	/* while the app explains how to turn the controller off */
	kill(drv, SIGUSR1);
	ms(200);
	close(fd);
	WAIT(npads() == 1, 3000);
	fd = open_pad(0);
	report(e, home, 20);
	ms(2600);
	CHECK(!key(fd, BTN_MODE), "Home does nothing else then");
	unplug(e);
	ms(2000);
	CHECK(luna_calls("powerOff") == 1, "and leaves the TV on");
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	WAIT(e->awake, 5000);
	ms(7000);

	/* Home and B: only the controller */
	close(fd);
	WAIT(npads() == 1, 3000);
	fd = open_pad(0);
	static const uint8_t home_b[20] = { 0, 20, 0, 0x24 }, only_b[20] = { 0, 20, 0, 0x20 };
	report(e, home, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 2000), "Home alone is passed on");
	report(e, home_b, 20);
	CHECK(WAIT(!key(fd, BTN_MODE), 2000) && !key(fd, BTN_B), "but not together with B");
	ms(2600);
	report(e, only_b, 20);
	ms(200);
	CHECK(!key(fd, BTN_B), "nor is a B that is let go later");
	unplug(e);
	ms(2000);
	CHECK(luna_calls("powerOff") == 1, "holding both leaves the TV on");
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	WAIT(e->awake, 5000);
	ms(3000);
	close(fd);
	WAIT(npads() == 1, 3000);
	fd = open_pad(0);
	report(e, only_b, 20);
	CHECK(WAIT(key(fd, BTN_B), 2000), "B works again");
	report(e, none, 20);
	ms(4500);

	/* an adapter that does not show that it waits, and a quick hand */
	report(e, home, 20);
	ms(2600);
	unplug(e);
	CHECK(WAIT(luna_calls("powerOff") == 2, 2000), "turned off by hand again");
	tv_power("Active Standby");
	ms(1500);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(luna_calls("power/powerOn") == 3, 3000), "and on after two seconds");
	tv_power("Active");
	ms(1500);
	ms(9500);                       /* no quick restart any more */
	/* the remote turns the TV off, and its USB port loses power for a moment */
	tv_power("Active Standby");
	unplug(e);
	ms(1500);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	ms(4500);
	CHECK(luna_calls("power/powerOn") == 3 && !count(rcu, KEY_POWER, 1), "a port that is switched off and on leaves the TV off");
	tv_power("Active");
	ms(1500);

	/* the Home screen, LG's and one's own */
	static const uint8_t p_a[20] = { 0, 20, 0, 0x10 };
	WAIT(npads() == 1, 3000);
	close(fd);
	fd = open_pad(0);
	tell("/tmp/front", "{\"subscribed\":true,\"appId\":\"com.example.game\",\"returnValue\":true,\"windowId\":\"\"}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "a controller in an app");
	tell("/tmp/front", "{\"appId\":\"com.webos.app.home\",\"returnValue\":true}");
	CHECK(WAIT(!key(fd, BTN_A), 5000) && !key(rcu, KEY_ENTER), "Home opens: the held A does nothing there");
	report(e, none, 20);
	ms(100);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 2000) && !key(fd, BTN_A), "A is OK on Home");
	report(e, none, 20);
	tell("/tmp/front", "{\"appId\":\"com.example.home\",\"returnValue\":true}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "any other app gets the controller");
	report(e, none, 20);
	tell("/tmp/home", "{\"settings\":{\"defaultApps\":{\"browser\":\"x\",\"home\":\"com.example.home\"}},\"returnValue\":true}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 2000) && !key(fd, BTN_A), "unless it is the chosen Home");
	report(e, none, 20);

	/* the TV was off, and its services do not remember the driver */
	tv_power("Active Standby");
	ms(1500);
	remove("/tmp/front");
	tell("/tmp/front", "{\"appId\":\"com.example.game\",\"returnValue\":true}");
	tv_power("Active");
	ms(4000);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "asks again after the TV was off");
	report(e, none, 20);
	ms(200);
	unplug(e);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);

	remove("/tmp/luna");
	drv = start(bin, "run", "--no-home-remote");
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(npads() == 1 && e->awake, 6000), "without the remote on Home");
	close(fd);
	fd = open_pad(0);
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "Home gets the controller");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unplug(e);
	close(rcu);
}

/* A controller that is turned off, and the TV with it, and right on again. */
static void test_restart(const char *bin)
{
	static const uint8_t none[20] = { 0, 20 }, home[20] = { 0, 20, 0, 4 };
	int rcu = plug_rcu(), st;
	struct emu *e;
	pid_t drv;

	remove("/tmp/luna");
	tv_power("Active");
	drv = start(bin, "run", "--power-on --power-off");
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	WAIT(e->awake && npads() == 1, 6000);
	report(e, none, 20);
	ms(1500);
	report(e, home, 20);
	ms(2600);
	unplug(e);
	CHECK(WAIT(luna_calls("powerOff") == 1, 2000), "the TV is turned off by hand");
	tv_power("Active Standby");
	ms(1300);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	CHECK(WAIT(luna_calls("power/powerOn") == 1, 3000), "and right on again");
	tv_power("Active");
	ms(1000);
	tv_power("Active Standby");
	CHECK(WAIT(luna_calls("power/powerOn") == 2, 5000), "once more if the TV only then finishes turning off");
	tv_power("Active");
	ms(5500);
	CHECK(!count(rcu, KEY_POWER, 1), "and the TV, on again, is not turned off");

	/* back before the TV even says that it turns off */
	report(e, home, 20);
	ms(2600);
	unplug(e);
	CHECK(WAIT(luna_calls("powerOff") == 2, 2000), "turned off again");
	ms(1300);
	e = plug(3, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	WAIT(e->awake, 5000);
	ms(1000);
	tv_power("Active Standby");
	CHECK(WAIT(luna_calls("power/powerOn") == 3, 3000), "a controller that is back before the TV is off turns it on, too");
	tv_power("Active");
	ms(5500);
	CHECK(!count(rcu, KEY_POWER, 1) && luna_calls("power/powerOn") == 3, "and it stays on");
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
}

/* An adapter in D-input mode that the kernel failed to set up. */
static void test_repair(const char *bin)
{
	struct emu *e = plug(1, 0x2dc8, 0x6012, "8BitDo Ultimate 2 Wireless", 3, 0x81, 0);
	pid_t drv;
	int st;

	ms(1500);
	CHECK(strstr(output(bin, "status"), "\"dinput\"") != NULL, "a D-input controller is seen without the driver");
	CHECK(!wr("/sys/bus/usb/drivers/usbhid/unbind", "1-2:1.0"), "the kernel gives it up");
	ms(300);
	CHECK(strstr(output(bin, "status"), "\"connecting\"") != NULL, "that is not the same as off");
	drv = start(bin, "run", NULL);
	CHECK(WAIT(npads() >= 1 && strstr(output(bin, "status"), "\"dinput\""), 12000), "the driver has it set up again");
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unplug(e);
	ms(500);
}

static void app_files(const char *id, const char *info, const char *name, const char *code, int size)
{
	char p[256];
	FILE *f;

	snprintf(p, sizeof p, "mkdir -p /media/developer/apps/usr/palm/applications/%s", id);
	system(p);
	snprintf(p, sizeof p, "/media/developer/apps/usr/palm/applications/%s/appinfo.json", id);
	f = fopen(p, "w");
	fputs(info, f);
	fclose(f);
	snprintf(p, sizeof p, "/media/developer/apps/usr/palm/applications/%s/%s", id, name);
	f = fopen(p, "w");
	fprintf(f, "%s%*s", code, size, "");
	fclose(f);
}

/* Apps are looked at to see whether they take a controller. */
static void test_apps(const char *bin)
{
	static const struct { const char *id, *info, *name, *code; int size, remote; const char *what; } apps[] = {
		{ "a.web", "{\"main\": \"index.html\", \"type\":\"web\"}", "index.html", "<script>onkeydown=1</script>", 70000, 1,
		  "the remote for a web app without support for controllers" },
		{ "a.webgame", "{\"main\":\"index.html\",\"type\":\"web\"}", "index.html", "navigator.getGamepads()", 70000, 0,
		  "the controller for one with it" },
		{ "a.native", "{\"type\":\"native\",\"main\":\"run\"}", "run", "\177ELF", 90000, 1, "the remote for a native app without" },
		{ "a.moonlight", "{\"type\":\"native\",\"main\":\"run\"}", "run", "\177ELF SDL_GameControllerOpen", 90000, 0,
		  "the controller for one with" },
		{ "a.cloud", "{\"type\":\"web\",\"main\":\"https://play.example.com/\"}", "x.js", "", 70000, 0, "left alone: a web site" },
		{ "a.link", "{\"type\":\"web\",\"main\":\"index.html\"}", "index.html", "<script>location='https://a.example'</script>", 0, 0,
		  "or a link to one" },
		{ "a.locked", "{\"type\":\"native\",\"main\":\"run\"}", "run", "scrambled", 90000, 0, "or a program that cannot be read" },
	};
	struct emu *e = plug(1, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless Controller", 0, 0x84, 0x05);
	uint8_t none[20] = { 0, 20 }, a[20] = { 0, 20, 0, 0x10 };
	char line[128];
	pid_t drv;
	unsigned i;
	int st, rcu = plug_rcu(), fd;

	for (i = 0; i < sizeof apps / sizeof *apps; i++)
		app_files(apps[i].id, apps[i].info, apps[i].name, apps[i].code, apps[i].size);
	drv = start(bin, "run", NULL);
	CHECK(WAIT(e->awake, 8000), "controller is up");
	report(e, none, 20);
	ms(1000);
	fd = open_pad(0);
	for (i = 0; i < sizeof apps / sizeof *apps; i++) {
		snprintf(line, sizeof line, "{\"appId\":\"%s\",\"returnValue\":true}", apps[i].id);
		tell("/tmp/front", line);
		ms(2000);
		report(e, a, 20);
		CHECK(WAIT(key(apps[i].remote ? rcu : fd, apps[i].remote ? KEY_ENTER : BTN_A), 3000) &&
		      !key(apps[i].remote ? fd : rcu, apps[i].remote ? BTN_A : KEY_ENTER), "%s", apps[i].what);
		report(e, none, 20);
		ms(300);
	}
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unplug(e);
	ms(500);
}

/* The driver's own app can not see a Switch controller. */
static void test_switch(const char *bin)
{
	static const uint8_t none[20] = { 0, 20 }, p_a[20] = { 0, 20, 0, 0x10 };
	int rcu = plug_rcu(), fd, st;
	struct emu *e;
	pid_t drv;

	setenv("OPTIONS_FILE", "/tmp/options", 1);
	tell("/tmp/front", "{\"appId\":\"com.nickcst.eightbitdo\",\"returnValue\":true}");
	drv = start(bin, "run", "--no-home-remote");
	e = plug(2, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x81, 0x02);
	WAIT(e->awake && npads() == 1, 6000);
	ms(1000);
	fd = open_pad(0);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "the app gets a controller that it can see");
	report(e, none, 20);
	ms(100);
	close(fd);
	tell("/tmp/options", "--pad switch --no-home-remote");
	kill(drv, SIGHUP);
	ms(1200);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 1000), "a Switch controller acts as the remote there, from the start");
	report(e, none, 20);
	CHECK(WAIT(!key(rcu, KEY_ENTER), 1000), "and lets go");
	ms(2500);
	fd = open_pad(0);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 1000) && !key(fd, BTN_A), "also once the new pad is there");
	report(e, none, 20);
	output(bin, "test x");
	ms(500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 1000) && !key(rcu, KEY_ENTER), "but not in the controller test");
	report(e, none, 20);
	ms(2500);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 1000) && !key(fd, BTN_A), "until that ends");
	report(e, none, 20);
	tell("/tmp/front", "{\"appId\":\"com.example.game\",\"returnValue\":true}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "and other apps get the controller");
	report(e, none, 20);
	int late = 0;
	for (int k = 0; k < 60; k++) {
		char b[2][96];
		snprintf(b[0], 96, "--pad switch --no-home-remote%s\n", k & 1 ? "" : " --remote-app com.example.game");
		FILE *o = fopen("/tmp/options", "w");
		fputs(b[0], o);
		fclose(o);
		usleep(k % 20 * 150);
		kill(drv, SIGHUP);
		ms(150);
		report(e, p_a, 20);
		late += !WAIT(key(k & 1 ? fd : rcu, k & 1 ? BTN_A : KEY_ENTER), 500);
		report(e, none, 20);
		ms(20);
	}
	CHECK(!late, "changed settings count at once (%d were late)", late);
	FILE *f = fopen("/tmp/options", "w");
	fputs("--pad switch --no-home-remote --remote-app com.example.other --remote-app com.example.game\n", f);
	fclose(f);
	kill(drv, SIGHUP);
	ms(1000);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 3000) && !key(fd, BTN_A), "unless the user wants the remote there");
	report(e, none, 20);
	f = fopen("/tmp/options", "w");
	fputs("--pad switch --no-home-remote --remote-all --pad-app com.example.game\n", f);
	fclose(f);
	kill(drv, SIGHUP);
	ms(1000);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 3000) && !key(rcu, KEY_ENTER), "or everywhere but there");
	report(e, none, 20);
	tell("/tmp/front", "{\"appId\":\"com.example.homecraft\",\"returnValue\":true}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 3000) && !key(fd, BTN_A), "such as in this app");
	report(e, none, 20);
	tell("/tmp/front", "{\"appId\":\"com.webos.app.home\",\"returnValue\":true}");
	ms(1500);
	report(e, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 3000) && !key(rcu, KEY_ENTER), "Home keeps its own setting");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unplug(e);
	unsetenv("OPTIONS_FILE");
}

/* What the driver remembers over a loss of power. */
static void test_history(const char *bin)
{
	pid_t drv;
	int st;

	mkdir("/tmp/opt", 0755);
	setenv("OPTIONS_FILE", "/tmp/opt/options", 1);
	tell("/tmp/opt/standby", "230");
	drv = start(bin, "run", NULL);
	CHECK(WAIT(file_has("/tmp/opt/history", "after 230 to 240 minutes"), 3000), "tells when the TV lost its power");
	tv_power("Active Standby");
	CHECK(WAIT(file_has("/tmp/opt/standby", "0"), 5000), "notes the time in standby");
	tv_power("Active");
	CHECK(WAIT(access("/tmp/opt/standby", F_OK), 5000), "until the TV is on again");
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unsetenv("OPTIONS_FILE");
}

/* Adapters are looked after while the TV is in standby. */
static void test_care(const char *bin)
{
	static const uint8_t none[20] = { 0, 20 };
	struct emu *e = plug(1, 0x2dc8, 0x301c, "IDLE", 1, 0x81, 0);
	int st, before;
	pid_t drv;

	mkdir("/tmp/care", 0755);
	setenv("OPTIONS_FILE", "/tmp/care/options", 1);
	setenv("CARE_SPEED", "100", 1);         /* hours pass in no time */
	tell("/tmp/care/options", "--power-on");
	tv_power("Active");
	drv = start(bin, "run", "--power-on");
	ms(4000);
	tv_power("Active Standby");
	CHECK(WAIT(file_has("/tmp/care/history", "USB 1-2: the waiting adapter answers"), 9000), "asks a waiting adapter");
	ms(7000);
	CHECK(!file_has("/tmp/care/history", "resetting"), "leaves it alone as long as it does");
	e->silent = 1;
	CHECK(WAIT(file_has("/tmp/care/history", "USB 1-2: the waiting adapter does not answer"), 6000) &&
	      WAIT(file_has("/tmp/care/history", "USB 1-2: resetting the adapter"), 8000), "resets one that does not");
	e->silent = 0;
	ms(1000);
	unplug(e);
	CHECK(WAIT(file_has("/tmp/care/history", "USB 1-2: the adapter is gone, TV is ActiveStandby"), 9000), "notices a missing one");
	CHECK(WAIT(file_has("/tmp/care/history", "turning its power on was accepted"), 3000), "turns its port's power on");
	ms(1000);
	before = luna_calls("power/powerOn");
	e = plug(1, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless Controller", 0, 0x84, 0x05);
	CHECK(WAIT(e->awake, 8000), "it comes back with a controller");
	report(e, none, 20);
	CHECK(WAIT(luna_calls("power/powerOn") > before, 6000), "which turns the TV on");
	CHECK(file_has("/tmp/care/history", "the adapter is back after"), "and that is noted");
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	unplug(e);
	unsetenv("OPTIONS_FILE");
	unsetenv("CARE_SPEED");
	tv_power("Active");
	ms(500);
}

/* What the luna-send stand-in reports about the on-screen keyboard. */
static void keyboard(const char *focus)
{
	FILE *f = fopen("/tmp/ime", "a");

	fprintf(f, "{\"currentWidget\":{\"focus\":%s},\"focusChanged\":true,\"subscribed\":true}\n", focus);
	fclose(f);
}

static int finish(void)
{
	printf("E2E %s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
	return !!failures;
}

/* e2e DRIVER [tv]: with "tv", only what concerns volume and power */
int main(int argc, char **argv)
{
	static const uint8_t press[20] = { 0, 20, 0x01 | 0x10, 0x10 | 0x01, 200, 7,
		0xff, 0x7f, 0xff, 0x7f, 0x00, 0x80, 0x00, 0x80 };
	static const uint8_t none[20] = { 0, 20 };
	struct emu *a, *b, *c, *d;
	int fd, fd2, st;
	pid_t drv;

	if (argc < 2)
		return 2;
	if (argc > 2) {
		if (!strcmp(argv[2], "restart")) {
			test_history(argv[1]);
			test_repair(argv[1]);
			test_switch(argv[1]);
			test_restart(argv[1]);
			return finish();
		}
		if (!strcmp(argv[2], "apps"))
			test_apps(argv[1]), test_care(argv[1]);
		else
			test_tv(argv[1]);
		return finish();
	}

	/* --- X-input, on an ID and endpoints other than the well-known ones; no xpad loaded */
	a = plug(0, 0x2dc8, 0x3106, "8BitDo Ultimate Wireless Controller", 0, 0x81, 0x02);
	b = plug(1, 0x2dc8, 0x3016, "8BitDo IDLE", 0, 0x84, 0x05);
	c = plug(2, 0x045e, 0x028e, "Controller", 0, 0x81, 0x01);
	ms(1500);
	report(a, press, 20);
	CHECK(!a->awake, "adapter is silent before the driver runs");
	drv = start(argv[1], "run", "--verbose --map x14.7:remote --map k13f:lb --map k132:x --map k135:y --map r10.0:l3 --map r10.1:r3");
	CHECK(WAIT(npads() == 1, 5000), "virtual pad appears for 2dc8:3106");
	CHECK(WAIT(a->awake, 3000), "adapter received the LED wake-up packet");
	CHECK(a->led == 2 && a->caps >= 2, "LED is player 1, capability requests sent");
	fd = open_pad(0);
	CHECK(looks_like(fd, "Microsoft Xbox Series S|X Controller", 0x0b12, 1023), "looks like an Xbox Series pad");
	static const uint8_t guide[20] = { 0, 20, 0, 0x04 }, guide_a[20] = { 0, 20, 0, 0x14 };
	report(a, guide, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 2000) && !home_calls(), "Xbox button reaches apps by default");
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000), "A pressed");
	CHECK(key(fd, BTN_START) && key(fd, BTN_TL) && !key(fd, BTN_B) && !key(fd, BTN_TR), "other buttons");
	CHECK(ax(fd, ABS_HAT0Y) == -1 && ax(fd, ABS_HAT0X) == 0, "d-pad up");
	CHECK(ax(fd, ABS_X) == 32767 && ax(fd, ABS_Y) == -32768, "left stick right/up");
	CHECK(ax(fd, ABS_RX) == -32768 && ax(fd, ABS_RY) == 32767, "right stick left/down");
	CHECK(ax(fd, ABS_Z) == 802 && ax(fd, ABS_RZ) == 28, "triggers");
	CHECK(!b->awake && !c->awake, "IDLE adapter and other vendors' pads left alone");

	/* --- on-screen keyboard: the controller becomes the TV remote */
	static const uint8_t p_a[20] = { 0, 20, 0, 0x10 }, p_right[20] = { 0, 20, 0x08 }, p_b[20] = { 0, 20, 0, 0x20 },
		p_stick[20] = { 0, 20, 0, 0, 0, 0, 0xff, 0x7f }, p_toggle[20] = { 0, 20, [14] = 0x80 };
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_A), 2000), "released");
	int rcu = plug_rcu();
	struct input_event ie;
	report(a, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "A opens a search field");
	keyboard("true");
	CHECK(WAIT(!key(fd, BTN_A), 5000) && !key(rcu, KEY_ENTER), "keyboard opens: the held A types nothing");
	report(a, none, 20);
	ms(100);
	report(a, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 2000) && !key(fd, BTN_A), "A is OK on the remote");
	while (read(rcu, &ie, sizeof ie) > 0) { }
	report(a, p_right, 20);
	CHECK(WAIT(key(rcu, KEY_RIGHT), 2000) && !key(rcu, KEY_ENTER) && !ax(fd, ABS_HAT0X), "D-pad is the arrows");
	ms(1000);
	int reps = 0;
	while (read(rcu, &ie, sizeof ie) > 0)
		reps += ie.type == EV_KEY && ie.code == KEY_RIGHT && ie.value == 2;
	CHECK(reps >= 3 && reps <= 8, "a held arrow repeats (%d)", reps);
	report(a, p_stick, 20);
	report(a, none, 20);
	CHECK(WAIT(!key(rcu, KEY_RIGHT), 2000), "arrow released");
	report(a, p_stick, 20);
	CHECK(WAIT(key(rcu, KEY_RIGHT), 2000) && !ax(fd, ABS_X), "so is the left stick");
	report(a, guide, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 2000) && !key(rcu, KEY_RIGHT), "Guide stays Guide");
	report(a, p_b, 20);
	CHECK(WAIT(key(rcu, 412), 2000), "B is Back");
	keyboard("false");
	CHECK(WAIT(!key(rcu, 412), 5000) && !key(fd, BTN_B), "keyboard closes: the held B does nothing in the app");
	report(a, none, 20);
	ms(100);
	report(a, p_b, 20);
	CHECK(WAIT(key(fd, BTN_B), 2000) && !key(rcu, 412), "then it is a controller again");
	report(a, p_toggle, 20);
	report(a, none, 20);
	ms(200);
	report(a, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 2000) && !key(fd, BTN_A), "an assigned button switches to the remote");
	report(a, p_toggle, 20);
	report(a, none, 20);
	ms(200);
	report(a, p_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(rcu, KEY_ENTER), "and back");
	report(a, none, 20);

	/* --- a keyboard that reads the controller itself, where the controller is the remote */
	struct sockaddr_un sa = { .sun_family = AF_UNIX, .sun_path = "/tmp/8bitdo-driver.keyboard" };
	static const uint8_t p_x[20] = { 0, 20, 0, 0x40, 255 };
	keyboard("true");
	ms(1500);
	report(a, p_a, 20);
	CHECK(WAIT(key(rcu, KEY_ENTER), 2000) && !key(fd, BTN_A), "OK opens it");
	int kb = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(!connect(kb, (struct sockaddr *)&sa, sizeof sa) && WAIT(!key(rcu, KEY_ENTER), 300) && !key(fd, BTN_A),
	      "it opens: at once OK is released, and the held A does nothing in it");
	report(a, none, 20);
	ms(50);
	report(a, p_x, 20);
	CHECK(WAIT(key(fd, BTN_X) && ax(fd, ABS_Z) == 1023, 1000), "it gets X and LT");
	report(a, p_toggle, 20);
	report(a, none, 20);
	ms(50);
	report(a, p_b, 20);
	CHECK(WAIT(key(fd, BTN_B), 1000) && !key(rcu, 412), "the button for the remote changes nothing in it");
	close(kb);
	CHECK(WAIT(!key(fd, BTN_B), 300) && !key(rcu, 412), "it closes: the held B does not also go back");
	report(a, none, 20);
	ms(50);
	report(a, p_b, 20);
	CHECK(WAIT(key(rcu, 412), 1000) && !key(fd, BTN_B), "then it is the remote again");
	report(a, none, 20);
	keyboard("false");
	ms(1000);
	close(rcu);

	/* --- controller test */
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000), "A pressed for the test");
	const char *out = output(argv[1], "test 0");
	CHECK(strstr(out, "{\"rumble\":true,\"buttons\":[100,0,0,0,100,0,78,2,0,100,0,0,100,0,0,0,0],\"axes\":[100,-100,-100,100]}"),
	      "test shows what is pressed: %s", out);
	char again[64];
	int64_t began = clock_ms();
	snprintf(again, sizeof again, "test %.8s", strstr(out, "key\":\"") ? strstr(out, "key\":\"") + 6 : "");
	output(argv[1], again);
	CHECK(clock_ms() - began >= 2500, "test waits while nothing changes");
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_A), 2000), "released after the test");
	a->n_rumble = 0;
	CHECK(waitpid(start(argv[1], "rumble", "100 0"), &st, 0) > 0 && !WEXITSTATUS(st) &&
	      WAIT(a->n_rumble >= 2, 1000) && a->rumble[0][0] == 0xff && !a->rumble[0][1] &&
	      !a->rumble[1][0], "rumble test runs one motor and stops");
	int rumbles = 0;
	for (int i = 0; i < 10; i++)
		rumbles += waitpid(start(argv[1], "rumble", "0 50"), &st, 0) > 0 && !WEXITSTATUS(st);
	CHECK(rumbles == 10, "rumble test keeps working (%d of 10)", rumbles);
	a->n_rumble = 0;

	/* --- rumble */
	struct ff_effect fx = { .type = FF_RUMBLE, .id = -1, .replay = { .length = 300 },
		.u.rumble = { .strong_magnitude = 0xc000, .weak_magnitude = 0x4000 } };
	struct input_event play = { .type = EV_FF, .value = 1 };
	CHECK(!ioctl(fd, EVIOCSFF, &fx), "rumble effect uploads");
	play.code = fx.id;
	CHECK(write(fd, &play, sizeof play) == sizeof play && WAIT(a->n_rumble >= 1, 1000) &&
	      a->rumble[0][0] == 0xc0 && a->rumble[0][1] == 0x40, "motors start");
	CHECK(WAIT(a->n_rumble >= 2, 2000) && !a->rumble[1][0] && !a->rumble[1][1], "motors stop by themselves");
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_A), 2000), "input still works after rumble");

	/* --- second player */
	unplug(b);
	b = plug(1, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless", 0, 0x84, 0x05);
	CHECK(WAIT(npads() == 2 && b->awake, 6000) && b->led == 3, "second adapter is player 2");
	fd2 = open_pad(1);
	report(b, press, 20);
	CHECK(WAIT(key(fd2, BTN_A), 2000) && !key(fd, BTN_A), "players are independent");

	/* --- unplug while holding buttons, plug back in */
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000), "A held");
	unplug(a);
	CHECK(WAIT(!key(fd, BTN_A), 3000) && ax(fd, ABS_X) == 0, "unplugging releases everything");
	CHECK(npads() == 2, "pad survives a short disconnect");
	a = plug(0, 0x2dc8, 0x3106, "8BitDo Ultimate Wireless Controller", 0, 0x81, 0x02);
	CHECK(WAIT(a->awake, 5000) && a->led == 2, "returning adapter is player 1 again");
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000), "same pad works after reconnecting");
	unplug(b);
	CHECK(WAIT(npads() == 1, 20000), "pad is removed once its adapter stays away");
	close(fd2);

	/* --- D-input (HID) adapter */
	d = plug(1, 0x2dc8, 0x3013, "8BitDo Ultimate Wireless Controller", 1, 0x81, 0);
	CHECK(WAIT(npads() == 2, 6000), "virtual pad appears for a D-input adapter");
	fd2 = open_pad(1);
	CHECK(ax(fd2, ABS_X) == 0 && ax(fd2, ABS_RY) == 0 && !ax(fd2, ABS_HAT0X), "neutral at rest");
	/* A, X, L1, start, home; hat right; sticks; R2 full, L2 partly */
	static const uint8_t hp[] = { 0x01 | 0x08, 0x08 | 0x10 | 0x80, 0x02, 255, 0, 0, 255, 255, 100 };
	static const uint8_t hn[] = { 0, 0, 0x08, 128, 128, 128, 128, 0, 0 };
	report(d, hp, sizeof hp);
	CHECK(WAIT(key(fd2, BTN_A), 2000), "A pressed");
	CHECK(key(fd2, BTN_X) && key(fd2, BTN_TL) && key(fd2, BTN_START) && key(fd2, BTN_MODE) &&
	      !key(fd2, BTN_B) && !key(fd2, BTN_Y), "other buttons");
	CHECK(ax(fd2, ABS_HAT0X) == 1, "d-pad right");
	CHECK(ax(fd2, ABS_X) == 32767 && ax(fd2, ABS_Y) == -32768, "left stick");
	CHECK(ax(fd2, ABS_RX) == -32768 && ax(fd2, ABS_RY) == 32767, "right stick");
	CHECK(ax(fd2, ABS_RZ) == 1023 && ax(fd2, ABS_Z) == 401, "triggers");
	CHECK(file_has("/tmp/8bitdo-driver.extra", "k13f"), "extra button reported for learning");
	report(d, hn, sizeof hn);
	CHECK(WAIT(!key(fd2, BTN_A), 2000) && !ax(fd2, ABS_X) && !ax(fd2, ABS_RX) && !ax(fd2, ABS_RY), "neutral again");
	close(fd2);

	/* --- probe */
	pid_t pr = start(argv[1], "probe", NULL);
	waitpid(pr, &st, 0);
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st), "probe reports a usable adapter");

	unplug(d);
	CHECK(WAIT(npads() == 1, 20000), "D-input pad is removed");

	/* --- D-input on an Ultimate 2C, whose adapter still calls itself IDLE */
	d = plug(1, 0x2dc8, 0x301c, "IDLE", 2, 0x81, 0);
	ms(2500);
	CHECK(npads() == 1 && strstr(output(argv[1], "status"), "\"idle\""), "idle HID adapter is left alone");
	static const uint8_t c_a[10] = { 1, 0x01, 0, 8, 127, 127, 127, 127 }, c_l4[10] = { 1, 0x04, 0, 8, 127, 127, 127, 127 },
		c_r4[10] = { 1, 0x20, 0, 8, 127, 127, 127, 127 }, c_home[10] = { 1, 0, 0x10, 8, 127, 127, 127, 127 },
		c_none[10] = { 1, 0, 0, 8, 127, 127, 127, 127 };
	report(d, c_a, 10);
	report(d, c_none, 10);
	CHECK(WAIT(npads() == 2, 5000), "a press brings it into use");
	CHECK(strstr(output(argv[1], "status"), "\"dinput\""), "and status says so");
	fd2 = open_pad(1);
	report(d, c_l4, 10);
	CHECK(WAIT(key(fd2, BTN_X), 2000) && !key(fd2, BTN_MODE), "L4 has its own assignment and is not Home");
	CHECK(file_has("/tmp/8bitdo-driver.extra", "k132"), "L4 reported for learning");
	report(d, c_r4, 10);
	CHECK(WAIT(key(fd2, BTN_Y), 2000) && !key(fd2, BTN_X), "R4 too");
	report(d, c_home, 10);
	CHECK(WAIT(key(fd2, BTN_MODE), 2000) && !key(fd2, BTN_Y), "Home is Home");
	report(d, c_none, 10);
	CHECK(WAIT(!key(fd2, BTN_MODE), 2000), "released");
	close(fd2);
	unplug(d);
	ms(500);

	/* --- the same player comes back with an Ultimate 2 Wireless in D-input mode */
	d = plug(1, 0x2dc8, 0x6012, "8BitDo Ultimate 2 Wireless", 3, 0x81, 0);
	uint8_t u[34] = { 1, 8, 127, 127, 127, 127 };
	ms(3000);
	CHECK(npads() == 2, "Ultimate 2 is in use");
	fd2 = open_pad(1);
	u[8] = 0x20;
	report(d, u, 34);
	CHECK(WAIT(key(fd2, BTN_Y), 2000), "left paddle");
	u[8] = 0x04;
	report(d, u, 34);
	CHECK(WAIT(key(fd2, BTN_X), 2000) && !key(fd2, BTN_Y), "right paddle");
	ms(300);
	u[8] = 0, u[10] = 1;
	report(d, u, 34);
	CHECK(WAIT(key(fd2, BTN_THUMBL), 2000) && !key(fd2, BTN_X), "L4, which the kernel does not know");
	CHECK(file_has("/tmp/8bitdo-driver.extra", "r10.0"), "and it is reported for learning");
	ms(300);
	u[10] = 2;
	report(d, u, 34);
	CHECK(WAIT(key(fd2, BTN_THUMBR), 2000) && !key(fd2, BTN_THUMBL), "R4");
	CHECK(file_has("/tmp/8bitdo-driver.extra", "r10.1"), "and it is reported for learning");
	u[10] = 0;
	report(d, u, 34);
	CHECK(WAIT(!key(fd2, BTN_THUMBR), 2000), "released");
	struct ff_effect fy = { .type = FF_RUMBLE, .id = -1, .replay = { .length = 300 },
		.u.rumble = { .strong_magnitude = 0xc000, .weak_magnitude = 0x4000 } };
	play.code = ioctl(fd2, EVIOCSFF, &fy) ? 0 : fy.id;
	CHECK(fy.id >= 0 && write(fd2, &play, sizeof play) == sizeof play && WAIT(d->n_rumble >= 2, 3000) &&
	      d->rumble[0][0] == 0xc0 && d->rumble[0][1] == 0x40 && !d->rumble[1][0] && !d->rumble[1][1],
	      "rumble in D-input mode starts and stops");
	close(fd2);
	unplug(d);

	/* --- clean shutdown */
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	CHECK(WIFEXITED(st) && !WEXITSTATUS(st) && !npads(), "clean exit removes the pads");
	close(fd);

	/* --- with the kernel's xpad driver competing, as on webOS 25 */
	if (system("/bin/busybox modprobe ff-memless; /bin/busybox modprobe xpad")) { }
	CHECK(WAIT(driver_of("xpad"), 5000), "xpad bound to the adapter");
	a->awake = 0;
	drv = start(argv[1], "run", "--x360");
	CHECK(WAIT(npads() == 1 && a->awake, 6000) && driver_of("usbfs"), "driver takes over from xpad");
	fd = open_pad(0);
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && ax(fd, ABS_Z) == 200, "input works");
	CHECK(looks_like(fd, "Microsoft X-Box 360 pad", 0x028e, 255), "--x360 looks like an Xbox 360 pad");
	report(a, none, 20);
	/* what the kernel does when the TV wakes up */
	wr("/sys/bus/usb/drivers/usbfs/unbind", "1-1:1.0");
	wr("/sys/bus/usb/drivers/xpad/bind", "1-1:1.0");
	CHECK(WAIT(driver_of("usbfs"), 8000), "takes the adapter back from xpad");
	ms(1500);
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 3000), "and it still works, as the same pad");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	CHECK(WAIT(driver_of("xpad"), 3000), "adapter is handed back to xpad on exit");

	/* --- other identities; button positions in SDL's table count the buttons present */
	static const uint8_t left[20] = { 0, 20, 0, 0x40, 255, 0, 0, 0x40, 0, 0x40 };   /* X, LT, stick */
	static const struct { const char *opt, *name; int product, tmax, west, x, y; } ids[] = {
		{ "--pad dualsense", "Sony Interactive Entertainment DualSense Wireless Controller", 0x0ce6, 255, BTN_WEST, 192, 63 },
		{ "--pad ds4", "Sony Interactive Entertainment Wireless Controller", 0x09cc, 255, BTN_WEST, 192, 63 },
		{ "--pad switch --rumble 50", "Nintendo Switch Pro Controller", 0x2009, 0, BTN_WEST, 16384, -16385 },
		{ "--pad series --swap-ab --deadzone 20", "Microsoft Xbox Series S|X Controller", 0x0b12, 1023, BTN_Y, 0, 0 },
	};
	for (int i = 0; i < 4; i++) {
		a->awake = 0;
		drv = start(argv[1], "run", ids[i].opt);
		CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with %s", ids[i].opt);
		fd = open_pad(0);
		CHECK(looks_like(fd, ids[i].name, ids[i].product, ids[i].tmax), "  identity");
		int rest = ax(fd, ABS_X);
		CHECK(rest == (ids[i].tmax == 255 ? 128 : 0), "  stick centred before any input (%d)", rest);
		report(a, left, 20);
		CHECK(WAIT(key(fd, ids[i].west), 2000), "  left face button");
		CHECK(WAIT(key(fd, BTN_TL2) == (i < 3) && ax(fd, ABS_Z) == ids[i].tmax, 2000), "  left trigger");
		if (i < 3)
			CHECK(strstr(output(argv[1], "test 0"), "\"buttons\":[0,0,100,0,0,0,100,"), "  controller test");
		if (i < 3)
			CHECK(ax(fd, ABS_X) == ids[i].x && ax(fd, ABS_Y) == ids[i].y, "  stick (%d, %d)",
			      ax(fd, ABS_X), ax(fd, ABS_Y));
		if (i == 2) {
			a->n_rumble = 0;
			ioctl(fd, EVIOCSFF, (fx.id = -1, &fx));
			play.code = fx.id;
			if (write(fd, &play, sizeof play) < 0) { }
			CHECK(WAIT(a->n_rumble >= 1, 1000) && a->rumble[0][0] == 0x60 && a->rumble[0][1] == 0x20,
			      "  rumble at half strength");
		}
		if (i == 3) {
			static const uint8_t inside[20] = { 0, 20, 0, 0x10, 0, 0, 0, 0x10, 0, 0x10 };
			static const uint8_t full[20] = { 0, 20, 0, 0x20, 0, 0, 0xff, 0x7f };
			report(a, inside, 20);
			CHECK(WAIT(key(fd, BTN_B), 2000) && !key(fd, BTN_A) && !ax(fd, ABS_X) && !ax(fd, ABS_Y),
			      "  A and B swapped, stick inside the dead zone is 0");
			report(a, full, 20);
			CHECK(WAIT(key(fd, BTN_A), 2000) && ax(fd, ABS_X) >= 32766, "  full deflection still reached");
		}
		report(a, none, 20);
		close(fd);
		kill(drv, SIGTERM);
		waitpid(drv, &st, 0);
	}
	CHECK(waitpid(start(argv[1], "check", "--pad nope"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--deadzone 99"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--guide app:x;reboot"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--guide app:com.x.y --deadzone 10"), &st, 0) > 0 && !WEXITSTATUS(st),
	      "check tells valid options from invalid ones");

	/* --- extra buttons (paddles) in spare bits of the report */
	a->awake = 0;
	drv = start(argv[1], "run", "--map x14.0:a --map x3.3:rt --map x15.7:left");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with --map");
	fd = open_pad(0);
	static const uint8_t pa[20] = { 0, 20, [14] = 0x01 }, pb[20] = { 0, 20, 0, 0x08, [15] = 0x80 };
	report(a, pa, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !ax(fd, ABS_RZ), "paddle acts as A");
	CHECK(file_has("/tmp/8bitdo-driver.extra", "x14.0 1"), "and is reported for learning");
	report(a, pb, 20);
	CHECK(WAIT(!key(fd, BTN_A), 2000) && ax(fd, ABS_RZ) == 1023 && ax(fd, ABS_HAT0X) == -1, "others act as RT and left");
	report(a, none, 20);
	CHECK(WAIT(!ax(fd, ABS_RZ), 2000) && !ax(fd, ABS_HAT0X), "released");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	CHECK(waitpid(start(argv[1], "check", "--map x2.0:a"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--map x14.0:zz"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--map k2c0:lb"), &st, 0) > 0 && !WEXITSTATUS(st), "check validates --map");

	/* --- remapping standard buttons */
	a->awake = 0;
	drv = start(argv[1], "run", "--map a:b --map b:a --map lt:rt --map rb:lt --map up:y --map start:none "
		    "--map x:guide --map guide:l3 --map rt:lb");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with standard buttons remapped");
	fd = open_pad(0);
	static const uint8_t r1[20] = { 0, 20, 0x11, 0x12, 100 };       /* up, start, A, RB, LT part way */
	static const uint8_t r2[20] = { 0, 20, 0x02, 0x64, 0, 10 };     /* down, B, X, guide, RT barely */
	report(a, r1, 20);
	CHECK(WAIT(key(fd, BTN_B), 2000) && !key(fd, BTN_A), "A acts as B");
	CHECK(ax(fd, ABS_RZ) == 401 && ax(fd, ABS_Z) == 1023, "LT acts as RT with its strength, RB as a full LT");
	CHECK(key(fd, BTN_Y) && !ax(fd, ABS_HAT0Y) && !key(fd, BTN_START) && !key(fd, BTN_TR), "up acts as Y, start does nothing");
	report(a, r2, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(fd, BTN_B) && !key(fd, BTN_Y), "B acts as A");
	CHECK(key(fd, BTN_MODE) && key(fd, BTN_THUMBL) && !key(fd, BTN_X), "X acts as guide, guide as left stick click");
	CHECK(ax(fd, ABS_HAT0Y) == 1 && !key(fd, BTN_TL) && !ax(fd, ABS_RZ), "down unchanged, RT barely pulled is not a press");
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_A), 2000) && !key(fd, BTN_MODE) && !ax(fd, ABS_HAT0Y), "released");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	CHECK(waitpid(start(argv[1], "check", "--map a:"), &st, 0) > 0 && WEXITSTATUS(st) == 2 &&
	      waitpid(start(argv[1], "check", "--map zz:a"), &st, 0) > 0 && WEXITSTATUS(st) == 2, "check rejects unknown buttons");

	/* --- Guide button opens an app, or nothing */
	static const uint8_t guide_press[20] = { 0, 20, 0, 0x04 };
	for (int i = 0; i < 2; i++) {
		a->awake = 0;
		drv = start(argv[1], "run", i ? "--guide off" : "--guide app:com.example.game");
		CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with --guide %s", i ? "off" : "app:");
		fd = open_pad(0);
		report(a, guide_press, 20);
		ms(50);
		report(a, none, 20);
		if (!i)
			CHECK(WAIT(luna_calls("/launch {\"id\":\"com.example.game\"}\n") == 1, 3000), "short press opens the app");
		ms(500);
		CHECK(!key(fd, BTN_MODE) && !home_calls() && luna_calls("example") == 1, "and nothing else");
		report(a, guide_press, 20);
		CHECK(WAIT(key(fd, BTN_MODE), 2000), "holding still reaches apps");
		report(a, none, 20);
		close(fd);
		kill(drv, SIGTERM);
		waitpid(drv, &st, 0);
	}

	/* --- separate actions for short and long presses */
	a->awake = 0;
	drv = start(argv[1], "run", "--guide button:y --guide-hold app:com.example.hold");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with --guide-hold app:");
	fd = open_pad(0);
	report(a, guide_press, 20);
	ms(50);
	CHECK(!key(fd, BTN_Y), "short press waits for the release");
	report(a, none, 20);
	CHECK(WAIT(key(fd, BTN_Y), 500) && WAIT(!key(fd, BTN_Y), 500), "then taps the button");
	CHECK(!luna_calls("example.hold"), "without the long press action");
	report(a, guide_press, 20);
	CHECK(WAIT(luna_calls("/launch {\"id\":\"com.example.hold\"}\n") == 1, 3000), "long press opens its app while held");
	ms(600);
	report(a, none, 20);
	ms(300);
	CHECK(luna_calls("example.hold") == 1 && !key(fd, BTN_Y) && !key(fd, BTN_MODE), "once, and without the short press action");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);

	a->awake = 0;
	drv = start(argv[1], "run", "--guide-hold button:rt");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with only --guide-hold");
	fd = open_pad(0);
	report(a, guide_press, 20);
	ms(50);
	report(a, none, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 500) && WAIT(!key(fd, BTN_MODE), 500), "short press still reaches the TV");
	report(a, guide_press, 20);
	CHECK(WAIT(ax(fd, ABS_RZ) == 1023, 2000) && !key(fd, BTN_MODE), "long press acts as RT");
	ms(1500);
	CHECK(ax(fd, ABS_RZ) == 1023, "as long as it is held");
	report(a, none, 20);
	CHECK(WAIT(!ax(fd, ABS_RZ), 500) && !key(fd, BTN_MODE), "then released");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);
	CHECK(waitpid(start(argv[1], "check", "--guide-hold button:zz"), &st, 0) > 0 && WEXITSTATUS(st) == 2, "check validates --guide-hold");

	/* --- Guide button opens Home */
	a->awake = 0;
	drv = start(argv[1], "run", "--guide home");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts with --guide home");
	fd = open_pad(0);
	report(a, guide, 20);
	report(a, guide_a, 20);
	CHECK(WAIT(key(fd, BTN_A), 1000) && !key(fd, BTN_MODE) && !home_calls(), "Xbox press is held back");
	report(a, none, 20);
	CHECK(WAIT(home_calls() == 1, 3000) && !key(fd, BTN_MODE), "short press opens Home, hidden from apps");
	report(a, guide, 20);
	ms(50);
	report(a, none, 20);
	CHECK(WAIT(home_calls() == 2, 3000), "second press opens Home again");
	ms(500);
	CHECK(!luna_calls(LG_HOME_CALL), "LG's Home is not forced when the TV has a default Home app");

	/* a hold, without any further reports from the adapter, let go before the app's 1 s */
	int64_t t0, t1;
	report(a, guide, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 2000), "holding the button reaches apps");
	t0 = clock_ms();
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_MODE), 4000), "and is released again");
	t1 = clock_ms();
	CHECK(t1 - t0 >= 1050, "long enough for apps to see a hold (%d ms)", (int)(t1 - t0));
	report(a, guide, 20);
	CHECK(WAIT(key(fd, BTN_MODE), 2000), "held again");
	ms(2000);
	CHECK(key(fd, BTN_MODE), "stays down as long as it is held");
	report(a, none, 20);
	CHECK(WAIT(!key(fd, BTN_MODE), 500), "then released at once");
	ms(500);
	CHECK(home_calls() == 2, "holding does not open Home");

	/* losing the adapter mid-press is not a press */
	report(a, guide, 20);
	ms(100);
	unplug(a);
	ms(1000);
	CHECK(home_calls() == 2 && !key(fd, BTN_MODE), "unplugging mid-press does not open Home");
	a = plug(0, 0x2dc8, 0x3106, "8BitDo Ultimate Wireless Controller", 0, 0x81, 0x02);
	CHECK(WAIT(a->awake, 6000), "adapter back");

	close(open("/tmp/luna-no-default", O_CREAT | O_WRONLY, 0600));
	report(a, guide, 20);
	ms(50);
	report(a, none, 20);
	CHECK(WAIT(luna_calls(LG_HOME_CALL) == 1, 3000), "falls back to LG's Home without a default");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);

	/* --- options changed while running */
	FILE *f;
#define OPTIONS(text) ((f = fopen("/tmp/options", "w")) && fputs(text, f) >= 0 && !fclose(f) && !kill(drv, SIGHUP))
	setenv("OPTIONS_FILE", "/tmp/options", 1);
	a->awake = 0;
	drv = start(argv[1], "run", "-v --map a:b");
	CHECK(WAIT(npads() == 1 && a->awake, 6000), "starts for a change of options");
	fd = open_pad(0);
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_B), 2000) && !key(fd, BTN_A), "A acts as B at first");
	report(a, none, 20);
	CHECK(OPTIONS("-v --map a:y --swap-ab\n"), "options changed");
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_Y) && !key(fd, BTN_B), 3000), "then as Y, on the same pad");
	CHECK(OPTIONS("-v --map a:x --swap-ab\n") && WAIT(key(fd, BTN_X) && !key(fd, BTN_Y), 3000), "also for a button that is held");
	report(a, none, 20);
	ms(100);
	close(fd);
	a->led = 99;
	report(a, press, 20);
	fd = open_pad(0);
	CHECK(WAIT(key(fd, BTN_X), 2000), "a button is held");
	CHECK(OPTIONS("-v --pad ds4\n"), "while the controller type changes");
	CHECK(WAIT(!key(fd, BTN_X), 250) && npads() == 1, "it is released before the old pad goes away");
	close(fd);
	CHECK(WAIT(npads() == 0, 1000), "which then does");
	CHECK(WAIT(npads() == 1, 4000) && a->led == 99, "the pad is replaced, the adapter stays attached");
	fd = open_pad(0);
	ms(900);
	CHECK(!key(fd, BTN_A), "the held button is not pressed on the new one");
	report(a, none, 20);
	ms(50);
	CHECK(looks_like(fd, "Sony Interactive Entertainment Wireless Controller", 0x09cc, 255), "as the new type");
	report(a, press, 20);
	CHECK(WAIT(key(fd, BTN_A), 2000) && !key(fd, BTN_Y), "without the old assignments");
	close(fd);
	kill(drv, SIGTERM);
	waitpid(drv, &st, 0);

	unsetenv("OPTIONS_FILE");
	return finish();
}
