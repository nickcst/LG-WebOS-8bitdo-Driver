/*
 * 8bitdo-driver - userspace driver for 8BitDo 2.4 GHz adapters on rooted LG webOS TVs.
 *
 * Why the TV needs it: in X-input mode the adapter looks like a wired Xbox 360 pad, but it
 * stays silent until the host sends the Xbox 360 "set LED" packet. LG's kernel either does
 * not know the adapter's USB ID or has an xpad driver built without LED support, so that
 * packet is never sent and no input ever arrives.
 *
 * What it does:
 *   X-input adapters  claimed through usbfs, woken up, and their reports translated here.
 *   D-input adapters  already decoded by the kernel's HID driver, but with a button and axis
 *                     layout apps do not expect; the event device is grabbed and remapped.
 * Both are republished through uinput as the controller chosen with --pad.
 *
 * Everything runs in one poll() loop; no kernel modules, no libraries.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/uinput.h>
#include <linux/usbdevice_fs.h>

#ifndef VERSION
#define VERSION "dev"
#endif

#define VENDOR_8BITDO 0x2dc8

#define MAX_PADS 4          /* the Xbox 360 protocol has four player LEDs */
#define MAX_EXTRA_IDS 16
#define N_IN 4              /* input transfers kept in flight */
#define MAX_EFFECTS 8

#define SCAN_MS 1000        /* fallback rescan; hotplug events normally come first */
#define GRACE_MS 15000      /* keep the virtual pad this long after its adapter vanishes */
#define OUT_TIMEOUT_MS 500
#define WAKE_FAST_MS 2000   /* repeat the wake-up this often at first ... */
#define WAKE_SLOW_MS 10000  /* ... then this often, until the first report */
#define WAKE_QUIET_MS 60000 /* and after this much silence once it has worked */
#define GUIDE_HOLD_MS 400     /* a longer press of the Guide button is a long press */
#define GUIDE_MIN_MS 1200    /* apps see a long press at least this long; they want 1 s for a "hold" */
#define GUIDE_TAP_MS 100     /* length of a button press made up for a short press */
#define TRIGGER_KEY_AT 32   /* of 255: when a trigger counts as a pressed button */
#define EXTRA_FILE "/tmp/8bitdo-driver.extra"
#define LOG_MAX (256 * 1024)

/* The kernel's struct input_event always uses two longs for the time. libc headers disagree
 * with that on 32-bit systems with 64-bit time_t (musl), so it is spelled out here. */
struct event {
	unsigned long sec, usec;
	uint16_t type, code;
	int32_t value;
};

#define BIT(a, n) ((a)[(n) / 8] >> ((n) % 8) & 1)

static int verbose, opt_dinput = 1, opt_all, opt_swap;
/* --guide and --guide-hold: what a short and a long press of the Guide button do */
struct guide {
	enum { GUIDE_PASS, GUIDE_HOME, GUIDE_APP, GUIDE_BUTTON, GUIDE_OFF } kind;
	char app[128];          /* app ID for GUIDE_APP */
	int button;             /* index in BUTTONS for GUIDE_BUTTON */
};
static struct guide opt_guide, opt_guide_hold;
static int opt_rumble = 100;    /* strength in percent, 0 = not offered to apps */
static int opt_keyboard = 1;    /* act as the TV remote while the on-screen keyboard is open */
static int opt_home_remote = 1; /* and while the Home screen is in front */
/* and in these apps; remote 0: not in this one, although it is in all others */
#define MAX_REMOTE_APPS 200
static struct { const char *id; int remote; } remote_apps[MAX_REMOTE_APPS];
static int n_remote_apps, opt_remote_all;
static int opt_remote_auto = 1; /* and in apps that take no controller */
static int opt_power_on, opt_power_off;        /* the TV follows the controller */
static int opt_usb_wake;        /* the adapter may end the TV's sleep */
static int opt_deadzone;        /* percent of the stick's travel */
static struct { unsigned vid, pid; } extra_ids[MAX_EXTRA_IDS];
static int n_extra_ids;
static volatile sig_atomic_t stopping, reloading, quiet;
#define QUIET_MS 10000
static int64_t quiet_until;     /* SIGUSR1: the app explains how to turn the controller off and on, so that
				 * its Home button does nothing else for a while */

/* ------------------------------------------------------------------ helpers */

static int64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

__attribute__((format(printf, 1, 2))) static void logmsg(const char *fmt, ...)
{
	struct stat st;
	char line[512], ts[32];
	time_t t = time(NULL);
	struct tm tm;
	va_list ap;

	/* Appending to a regular file (the boot hook does): never let it fill the TV's /tmp. */
	if (!fstat(2, &st) && S_ISREG(st.st_mode) && st.st_size > LOG_MAX && ftruncate(2, 0))
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	strftime(ts, sizeof ts, "%F %T", gmtime_r(&t, &tm));
	dprintf(2, "%s %s\n", ts, line);
}

/* A few lines that outlive a loss of power, next to the options file: /tmp does not. */
#define HISTORY_MAX 8192
static int beside_options(const char *name, char *path, size_t len)
{
	const char *o = getenv("OPTIONS_FILE"), *slash = o ? strrchr(o, '/') : NULL;

	return slash && snprintf(path, len, "%.*s/%s", (int)(slash - o), o, name) < (int)len;
}

__attribute__((format(printf, 1, 2))) static void history(const char *fmt, ...)
{
	char path[256], line[256], old[HISTORY_MAX], ts[32];
	time_t t = time(NULL);
	struct tm tm;
	struct stat st;
	va_list ap;
	int fd, n = 0;

	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	logmsg("%s", line);
	if (!beside_options("history", path, sizeof path) ||
	    (fd = open(path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644)) < 0)
		return;
	if (!fstat(fd, &st) && st.st_size > HISTORY_MAX) {      /* keep the newer half */
		n = pread(fd, old, sizeof old, st.st_size - HISTORY_MAX / 2);
		if (ftruncate(fd, 0) || (n > 0 && write(fd, old, n) < 0)) { }
	}
	strftime(ts, sizeof ts, "%F %T", gmtime_r(&t, &tm));
	dprintf(fd, "%s %s\n", ts, line);
	close(fd);
}

static const char *hex(const uint8_t *d, int n)
{
	static char out[3 * 32 + 1];
	int i;

	out[0] = 0;
	for (i = 0; i < n && i < 32; i++)
		sprintf(out + 3 * i, "%02x ", d[i]);
	return out;
}

/* Read a sysfs attribute, trimmed. Returns 0 on success. */
static int sysread(const char *dir, const char *name, char *buf, size_t len)
{
	char path[PATH_MAX];
	int fd, n;

	snprintf(path, sizeof path, "%s/%s", dir, name);
	buf[0] = 0;
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		n--;
	buf[n] = 0;
	return 0;
}

static long sysnum(const char *dir, const char *name, int base)
{
	char b[32];

	if (sysread(dir, name, b, sizeof b) || !b[0])
		return -1;
	return strtol(b, NULL, base);
}

/* Open a device node, creating a private one from its device number if /dev lacks it. */
static int open_node(const char *path, dev_t dev, const char *tag, int flags)
{
	char tmp[96];
	int fd = open(path, flags | O_CLOEXEC);

	if (fd >= 0 || errno != ENOENT || !dev)
		return fd;
	snprintf(tmp, sizeof tmp, "/dev/.8bitdo-%s-%d", tag, (int)getpid());
	unlink(tmp);
	if (mknod(tmp, S_IFCHR | 0600, dev))
		return -1;
	fd = open(tmp, flags | O_CLOEXEC);
	unlink(tmp);
	return fd;
}

static dev_t sysdev(const char *dir)
{
	unsigned ma, mi;
	char b[32];

	if (sysread(dir, "dev", b, sizeof b) || sscanf(b, "%u:%u", &ma, &mi) != 2)
		return 0;
	return makedev(ma, mi);
}

static int open_uinput(int flags)
{
	int fd = open("/dev/uinput", flags | O_CLOEXEC);

	if (fd < 0 && errno == ENOENT)
		fd = open("/dev/input/uinput", flags | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT)
		fd = open_node("/dev/uinput", sysdev("/sys/class/misc/uinput"), "uinput", flags);
	return fd;
}

/* ------------------------------------------------------------- finding adapters */

struct usbdev {
	char path[PATH_MAX];    /* sysfs directory */
	char port[32];          /* its name there, e.g. "1-1.2"; stable per USB socket */
	char product[96], maker[96];
	unsigned vid, pid;
	int bus, dev;
	/* X-input interface; ifnum is -1 when there is none */
	int ifnum;
	uint8_t ep_in, ep_out;
	int hid;                /* has an HID interface */
};

/* Take endpoints from the descriptors: they differ between 8BitDo models. */
static void parse_descriptors(struct usbdev *u)
{
	uint8_t d[4096];
	char path[PATH_MAX + 16];
	int fd, n, i, cur = -1;

	u->ifnum = -1;
	u->ep_in = u->ep_out = 0;
	snprintf(path, sizeof path, "%s/descriptors", u->path);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return;
	n = read(fd, d, sizeof d);
	close(fd);
	for (i = 0; i + 1 < n && d[i] >= 2 && i + d[i] <= n; i += d[i]) {
		if (d[i + 1] == 2 && i > 18)
			break;                  /* second configuration */
		if (d[i + 1] == 4 && d[i] >= 9) {
			cur = -1;
			if (d[i + 5] == 0x03)
				u->hid = 1;
			if (u->ifnum < 0 && d[i + 3] == 0 &&
			    d[i + 5] == 0xff && d[i + 6] == 0x5d && d[i + 7] == 0x01)
				cur = u->ifnum = d[i + 2];
		} else if (d[i + 1] == 5 && d[i] >= 7 && cur >= 0 && (d[i + 3] & 3) == 3) {
			if ((d[i + 2] & 0x80) && !u->ep_in)
				u->ep_in = d[i + 2];
			else if (!(d[i + 2] & 0x80) && !u->ep_out)
				u->ep_out = d[i + 2];
		}
	}
	if (!u->ep_in || !u->ep_out)
		u->ifnum = -1;
}

static int read_usbdev(const char *path, struct usbdev *u)
{
	long vid = sysnum(path, "idVendor", 16), pid = sysnum(path, "idProduct", 16);

	memset(u, 0, sizeof *u);
	if (vid < 0 || pid < 0)
		return -1;
	snprintf(u->path, sizeof u->path, "%s", path);
	snprintf(u->port, sizeof u->port, "%.31s", strrchr(path, '/') + 1);
	u->vid = vid;
	u->pid = pid;
	u->bus = sysnum(path, "busnum", 10);
	u->dev = sysnum(path, "devnum", 10);
	sysread(path, "product", u->product, sizeof u->product);
	sysread(path, "manufacturer", u->maker, sizeof u->maker);
	parse_descriptors(u);
	return 0;
}

static int is_ours(const struct usbdev *u)
{
	int i;

	if (u->vid == VENDOR_8BITDO || strcasestr(u->product, "8bitdo") ||
	    strcasestr(u->maker, "8bitdo"))
		return 1;
	for (i = 0; i < n_extra_ids; i++)
		if (extra_ids[i].vid == u->vid && extra_ids[i].pid == u->pid)
			return 1;
	return opt_all && u->ifnum >= 0;
}

static int is_idle(const struct usbdev *u)
{
	return strcasestr(u->product, "idle") != NULL;
}

/* Older 8BitDo controllers have Home on BTN_C in D-input mode. Newer ones have it on BTN_MODE,
 * and L4, R4 or a paddle on BTN_C. */
static int home_on_c(unsigned pid)
{
	static const uint16_t old[] = { 0x0651, 0x2865, 0x3820, 0x5006, 0x6000, 0x6001, 0x6002,
					0x6100, 0x6101, 0x6102, 0x9015 };
	int i;

	for (i = 0; i < (int)(sizeof old / sizeof *old); i++)
		if (old[i] == pid)
			return 1;
	return 0;
}

/* Controllers that report L4 and R4 in byte 10 of their D-input report. 2: with firmware that
 * sends reports of LONG_REPORT bytes, they also take a rumble command. */
#define LONG_REPORT 34
static int raw_support(unsigned pid)
{
	switch (pid) {
	case 0x6011: case 0x6012: case 0x2067:          /* Ultimate 2, Ultimate 3C+ */
		return 2;
	case 0x6003: case 0x6006: case 0x6009:          /* Pro 2, Pro 3 */
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ virtual pads */

/* Inputs of one controller. Sticks are -32768..32767 with down/right positive, triggers 0..255. */
enum { K_A, K_B, K_X, K_Y, K_TL, K_TR, K_SELECT, K_START, K_MODE, K_THUMBL, K_THUMBR,
       A_X, A_Y, A_RX, A_RY, A_Z, A_RZ, A_HX, A_HY, N_STATE };
#define N_KEYS A_X
static const uint16_t AXES[N_STATE - A_X] = {
	ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };

/* The controller that apps see. Each one has the name, IDs, buttons and axis ranges its own
 * Linux driver (xpad, hid-playstation, hid-nintendo) would give it, because apps look those
 * up in a table: SDL's lists the buttons by their position among all buttons present. */
struct identity {
	const char *id, *name;
	uint16_t vendor, product, version;
	uint16_t west, north;           /* codes of the left and top face buttons */
	int stick_min, stick_max, fuzz, flat;
	int trigger_max;                /* 0 = no analog triggers */
	int trigger_keys;               /* triggers are (also) buttons */
	uint16_t extra_key;             /* present on the real one, never pressed here */
};
static const struct identity IDENTITIES[] = {
	{ "series", "Microsoft Xbox Series S|X Controller", 0x045e, 0x0b12, 0x0509,
	  BTN_X, BTN_Y, -32768, 32767, 16, 128, 1023, 0, 0 },
	{ "360", "Microsoft X-Box 360 pad", 0x045e, 0x028e, 0x0114,
	  BTN_X, BTN_Y, -32768, 32767, 16, 128, 255, 0, 0 },
	{ "dualsense", "Sony Interactive Entertainment DualSense Wireless Controller", 0x054c, 0x0ce6, 0x8111,
	  BTN_WEST, BTN_NORTH, 0, 255, 0, 0, 255, 1, 0 },
	{ "ds4", "Sony Interactive Entertainment Wireless Controller", 0x054c, 0x09cc, 0x8111,
	  BTN_WEST, BTN_NORTH, 0, 255, 0, 0, 255, 1, 0 },
	{ "switch", "Nintendo Switch Pro Controller", 0x057e, 0x2009, 0x8111,
	  BTN_WEST, BTN_NORTH, -32767, 32767, 250, 500, 0, 1, BTN_Z },
};
#define N_IDENTITIES ((int)(sizeof IDENTITIES / sizeof *IDENTITIES))
static const struct identity *identity = IDENTITIES;

static uint16_t key_code(int k)
{
	static const uint16_t codes[N_KEYS] = { BTN_A, BTN_B, 0, 0, BTN_TL, BTN_TR, BTN_SELECT,
						BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
	return k == K_X ? identity->west : k == K_Y ? identity->north : codes[k];
}

/* Convert a stick or trigger value to the identity's range. */
static int axis_value(int a, int v)
{
	if (a >= A_HX)
		return v;
	if (a >= A_Z)
		return v * identity->trigger_max / 255;
	if (identity->stick_min == 0)
		return (v + 32768) >> 8;
	return v < identity->stick_min ? identity->stick_min : v;
}

/* --map: what a button does instead of its usual function. */
static const struct button { const char *name; int to, value; } BUTTONS[] = {
	{ "a", K_A, 1 }, { "b", K_B, 1 }, { "x", K_X, 1 }, { "y", K_Y, 1 },
	{ "lb", K_TL, 1 }, { "rb", K_TR, 1 }, { "lt", A_Z, 255 }, { "rt", A_RZ, 255 },
	{ "back", K_SELECT, 1 }, { "start", K_START, 1 }, { "guide", K_MODE, 1 },
	{ "l3", K_THUMBL, 1 }, { "r3", K_THUMBR, 1 }, { "up", A_HY, -1 }, { "down", A_HY, 1 },
	{ "left", A_HX, -1 }, { "right", A_HX, 1 },
};
#define N_BUTTONS ((int)(sizeof BUTTONS / sizeof *BUTTONS))

/* Buttons a standard pad does not have (L4, R4, paddles) are named by where they appear,
 * because that differs between models: "x14.0" is byte 14, bit 0 of an X-input report,
 * "k2c0" the kernel's key code 0x2c0 in D-input mode, and "r10.0" byte 10, bit 0 of a D-input
 * report, for buttons that the kernel does not know. */
#define MAX_MAPS 32
struct source {
	char kind;              /* 'x', 'k' or 'r', or 'b' for a standard button */
	uint16_t pos;           /* byte * 8 + bit, key code, or index in BUTTONS */
};
static struct { struct source from; int to; } maps[MAX_MAPS];     /* to: in BUTTONS, -1 for nothing, or TO_... */
#define TO_REMOTE (-2)          /* switch between controller and TV remote */
#define TO_KEY (-3)             /* and below: press REMOTE_KEYS[RC_VOLUP + TO_KEY - to] */
static int n_maps;
static uint32_t remapped;       /* bit per BUTTONS entry: it is the source of a map */
#define XINPUT_LEN 20
#define RAW_POS (10 * 8)        /* where L4 and R4 are in the reports of raw_support() models */
/* Bits of the X-input report without a defined meaning. */
#define SPARE_BIT(pos) ((pos) == 3 * 8 + 3 || ((pos) >= 14 * 8 && (pos) < XINPUT_LEN * 8))

struct effect {
	int used;
	uint8_t strong, weak;
	unsigned length;        /* ms, 0 = until stopped */
	int64_t ends;           /* 0 = not playing, -1 = until stopped */
};

enum { XF_IN, XF_OUT };
struct xfer {
	struct usbdevfs_urb urb;
	uint8_t buf[64];
	int kind, busy, cancelled;
	int64_t started;
};

struct pad {
	const struct identity *id;      /* what the virtual pad looks like */
	enum { SWAP_RELEASE = 1, SWAP_GONE, SWAP_SETTLE } swap;         /* it is being replaced; 0 = no */
	int64_t swap_at;        /* time for the next step */
	int player;
	int ufd;                /* uinput, -1 if this slot is empty */
	char port[32];
	int state[N_STATE], sent[N_STATE];
	int64_t expires;        /* when to remove an orphaned pad; 0 while attached */
	struct effect fx[MAX_EFFECTS];
	int rumble_ok;

	/* source: at most one of these is open */
	int usb;                /* usbfs fd */
	int evdev;              /* grabbed event device */

	/* X-input */
	int bus, dev, ifnum;
	uint8_t ep_in, ep_out;
	struct xfer in[N_IN], out;
	int step;               /* next wake-up step, or -1 when done */
	int tries, seen, dead;
	int64_t last_wake, last_report, in_retry;
	uint8_t motor[2];       /* last strong/weak sent */
	unsigned rumbled, rumble_failed;        /* packets, for the log */
	int guide_held;          /* Guide button is down, since guide_since */
	int guide_long;          /* and that was long enough for the long press action */
	int64_t guide_since;
	/* button that apps see because of it: since guide_sent (0 = none), for at least guide_min
	 * ms, and while the Guide button is down if guide_follow */
	int guide_button, guide_follow, guide_min;
	int64_t guide_sent;
	uint32_t mapped;        /* which entries of maps[] are pressed */
	uint8_t spare[XINPUT_LEN];      /* last report's spare bits */

	/* acting as the TV remote */
	int remote;             /* it is now */
	int remote_toggled;     /* the other way round than the TV's keyboard asks for */
	int toggle_held;
	unsigned remote_sent;   /* bit per REMOTE_KEYS entry that is pressed */
	unsigned remote_wait;   /* held since before the switch: ignored until released */
	uint8_t pad_wait[N_STATE];      /* the same for the other direction */
	int64_t remote_next;    /* when a held arrow repeats */

	/* the physical Guide button, which also turns the controller off */
	int home_down;
	int keep_tv, shortcut;          /* B was held together with Home; and some of it still is */
	int64_t home_since, home_let_go;

	/* D-input */
	struct input_absinfo abs[ABS_CNT];
	uint8_t has_abs[ABS_CNT];
	uint8_t held[KEY_CNT / 8 + 1];
	int dropped;            /* reload the full state at the next report */
	int c_is_home;          /* BTN_C is the Guide button */
	int raw;                /* the same device's hidraw node, or -1 */
	int raw_rumble;         /* the controller may take a rumble command there */
	int raw_long;           /* its reports are the long ones */
	uint8_t raw_bits, raw_mask;     /* L4 and R4 from there; which of them to use */
};

static struct pad pads[MAX_PADS];

/* Kernels before 4.5, as in webOS 5 and older, do not know UI_DEV_SETUP and UI_ABS_SETUP. They want
 * it all in one structure, and start every axis at 0, which need not be its centre. */
static int uinput_old(int fd, const struct uinput_setup *s, const struct input_absinfo *abs)
{
	struct uinput_user_dev d = { .id = s->id, .ff_effects_max = s->ff_effects_max };
	struct input_event ev[N_STATE - A_X + 1];
	int i, n = 0;

	memset(ev, 0, sizeof ev);
	memcpy(d.name, s->name, sizeof d.name);
	for (i = 0; i < N_STATE - A_X; i++) {
		d.absmin[AXES[i]] = abs[i].minimum;
		d.absmax[AXES[i]] = abs[i].maximum;
		d.absfuzz[AXES[i]] = abs[i].fuzz;
		d.absflat[AXES[i]] = abs[i].flat;
		if (!abs[i].value)
			continue;
		ev[n].type = EV_ABS;
		ev[n].code = AXES[i];
		ev[n++].value = abs[i].value;
	}
	if (write(fd, &d, sizeof d) != sizeof d || ioctl(fd, UI_DEV_CREATE))
		return -1;
	if (n && write(fd, ev, (n + 1) * sizeof *ev) < 0) { }
	return 0;
}

static int uinput_try(struct pad *p, int rumble)
{
	const struct identity *id = identity;
	struct uinput_setup s = { .id = { BUS_USB, id->vendor, id->product, id->version } };
	struct input_absinfo abs[N_STATE - A_X] = { { 0 } };
	int fd = open_uinput(O_RDWR | O_NONBLOCK), i, bad, old = 0;

	if (fd < 0)
		return -1;
	bad = ioctl(fd, UI_SET_EVBIT, EV_KEY) | ioctl(fd, UI_SET_EVBIT, EV_ABS);
	for (i = 0; i < N_KEYS; i++)
		bad |= ioctl(fd, UI_SET_KEYBIT, key_code(i));
	if (id->trigger_keys)
		bad |= ioctl(fd, UI_SET_KEYBIT, BTN_TL2) | ioctl(fd, UI_SET_KEYBIT, BTN_TR2);
	if (id->extra_key)
		bad |= ioctl(fd, UI_SET_KEYBIT, id->extra_key);
	for (i = A_X; i < N_STATE; i++) {
		struct uinput_abs_setup a = { .code = AXES[i - A_X] };
		if (i >= A_HX) {
			a.absinfo.minimum = -1;
			a.absinfo.maximum = 1;
		} else if (i >= A_Z) {
			if (!id->trigger_max)
				continue;
			a.absinfo.maximum = id->trigger_max;
		} else {
			a.absinfo.minimum = id->stick_min;
			a.absinfo.maximum = id->stick_max;
			a.absinfo.fuzz = id->fuzz;
			a.absinfo.flat = id->flat;
			a.absinfo.value = axis_value(i, 0);
		}
		bad |= ioctl(fd, UI_SET_ABSBIT, a.code);
		old |= ioctl(fd, UI_ABS_SETUP, &a);
		abs[i - A_X] = a.absinfo;
	}
	if (rumble) {
		bad |= ioctl(fd, UI_SET_EVBIT, EV_FF) | ioctl(fd, UI_SET_FFBIT, FF_RUMBLE);
		s.ff_effects_max = MAX_EFFECTS;
	}
	strcpy(s.name, identity->name);
	/* 64-bit kernels before 4.15 know only the number that this has for 64-bit programs */
	bad |= ioctl(fd, UI_SET_PHYS, "8bitdo-driver/input0") &&
	       ioctl(fd, _IOW(UINPUT_IOCTL_BASE, 108, uint64_t), "8bitdo-driver/input0");
	old = old || ioctl(fd, UI_DEV_SETUP, &s);
	if (bad || (old ? uinput_old(fd, &s, abs) : ioctl(fd, UI_DEV_CREATE))) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	p->ufd = fd;
	p->id = id;
	p->rumble_ok = rumble;
	return 0;
}

static int pad_create(struct pad *p, const char *port, int rumble)
{
	static int complained;

	if (uinput_try(p, rumble) && (!rumble || uinput_try(p, 0))) {
		if (!complained++)
			logmsg("cannot create a virtual pad: /dev/uinput: %s", strerror(errno));
		return -1;
	}
	complained = 0;
	memset(p->state, 0, sizeof p->state);
	memset(p->sent, 0, sizeof p->sent);
	memset(p->fx, 0, sizeof p->fx);
	snprintf(p->port, sizeof p->port, "%s", port);
	logmsg("player %d: virtual pad created%s", p->player, p->rumble_ok ? " (with rumble)" : "");
	return 0;
}

#define SWAP_RELEASE_MS 300
#define SWAP_GONE_MS 1500
#define SWAP_SETTLE_MS 500

static void pad_destroy(struct pad *p)
{
	if (p->ufd < 0)
		return;
	ioctl(p->ufd, UI_DEV_DESTROY);
	close(p->ufd);
	p->ufd = -1;
	p->port[0] = 0;
	p->expires = 0;
	logmsg("player %d: virtual pad removed", p->player);
}

static int find_button(const char *name, size_t len)
{
	int i;

	for (i = 0; i < N_BUTTONS; i++)
		if (strlen(BUTTONS[i].name) == len && !strncmp(BUTTONS[i].name, name, len))
			return i;
	return -1;
}

/* Open an app, or Home if app is "". The TV's answer goes to the log. */
static void open_app(const char *app)
{
	static const char script[] =
		"PATH=$PATH:/usr/bin:/usr/sbin:/bin\n"
		"sam=luna://com.webos.applicationManager\n"
		"if [ -n \"$1\" ]; then\n"
		"  echo \"App: $(luna-send -n 1 $sam/launch \"{\\\"id\\\":\\\"$1\\\"}\" 2>&1)\"; exit\n"
		"fi\n"
		"r=$(luna-send -n 1 $sam/launchDefaultApp '{\"category\":\"home\",\"params\":"
		"{\"activateType\":\"home\",\"launchType\":\"homeKey\"}}' 2>&1)\n"
		"echo \"Home: $r\"\n"
		"case $r in *returnValue*true*) ;; *)\n"
		"  echo \"LG Home: $(luna-send -n 1 $sam/launch '{\"id\":\"com.webos.app.home\"}' 2>&1)\" ;;\n"
		"esac\n";

	if (fork())
		return;
	signal(SIGCHLD, SIG_DFL);
	dup2(2, 1);
	execl("/bin/sh", "sh", "-c", script, "guide", app, (char *)NULL);
	logmsg("cannot run sh: %s", strerror(errno));
	_exit(127);
}

/* Call a TV service. The answer goes to the log. */
static void luna(const char *call, const char *args)
{
	if (fork())
		return;
	signal(SIGCHLD, SIG_DFL);
	dup2(2, 1);
	execl("/bin/sh", "sh", "-c", "PATH=$PATH:/usr/bin:/usr/sbin:/bin\n"
	      "echo \"$1: $(luna-send -n 1 \"luna://$1\" \"$2\" 2>&1)\"", "luna", call, args, (char *)NULL);
	_exit(127);
}

/* Remember the extra button pressed last, for the settings app's "press the button" step. */
static void note_extra(char kind, int pos)
{
	static unsigned count;
	static int64_t last;
	int64_t now = now_ms();
	char name[16];
	FILE *f;

	if (last && now - last < 200)   /* bits that flicker are not buttons */
		return;
	last = now;
	if (kind != 'k')
		snprintf(name, sizeof name, "%c%d.%d", kind, pos / 8, pos % 8);
	else
		snprintf(name, sizeof name, "k%x", pos);
	if ((f = fopen(EXTRA_FILE ".new", "w"))) {
		fprintf(f, "%s %u\n", name, ++count);
		fclose(f);
		rename(EXTRA_FILE ".new", EXTRA_FILE);
	}
	if (count <= 20)
		logmsg("extra button %s pressed", name);
}

/* How far a standard button is pressed: 0 to 255 for triggers, else 0 or 1. */
static int button_state(const struct pad *p, int b)
{
	int v = p->state[BUTTONS[b].to];

	return BUTTONS[b].to == A_HX || BUTTONS[b].to == A_HY ? v == BUTTONS[b].value : v;
}

/* Press button b in out[], with a trigger's own strength if it has one. */
static void press(int *out, int b, int strength)
{
	const struct button *t = &BUTTONS[b];
	int v = t->value;

	if (t->to == A_Z || t->to == A_RZ) {
		v = strength;
		if (v < out[t->to])
			v = out[t->to];
	}
	out[t->to] = v;
}

/* Apply the button assignments: what was pressed on the controller to what apps get. */
static void assign_buttons(const struct pad *p, int *out)
{
	int i, v;

	memset(out, 0, N_STATE * sizeof *out);
	for (i = A_X; i < A_Z; i++)
		out[i] = p->state[i];
	for (i = 0; i < N_BUTTONS; i++) {
		if (remapped >> i & 1 || !(v = button_state(p, i)))
			continue;
		press(out, opt_swap && i < 4 ? i ^ 1 : i, v);
	}
	for (i = 0; i < n_maps; i++) {
		int analog = 0;
		if (maps[i].from.kind == 'b') {
			v = button_state(p, maps[i].from.pos);
			analog = BUTTONS[maps[i].from.pos].value == 255;
			/* a trigger acts as a button only once it is clearly pulled */
			if (analog && maps[i].to >= 0 && BUTTONS[maps[i].to].value != 255 && v < TRIGGER_KEY_AT)
				v = 0;
		} else {
			v = p->mapped >> i & 1;
		}
		if (v && maps[i].to >= 0)
			press(out, maps[i].to, analog ? v : 255);
	}
}

static void guide_action(struct pad *p, const struct guide *g, int hold)
{
	const char *press = hold ? "long" : "short";

	switch (g->kind) {
	case GUIDE_HOME:
	case GUIDE_APP:
		logmsg("player %d: %s press of Guide, opening %s", p->player, press,
		       g->kind == GUIDE_APP ? g->app : "Home");
		open_app(g->kind == GUIDE_APP ? g->app : "");
		break;
	case GUIDE_PASS:
	case GUIDE_BUTTON:
		p->guide_button = g->kind == GUIDE_PASS ? find_button("guide", 5) : g->button;
		p->guide_sent = now_ms();
		p->guide_follow = hold;
		p->guide_min = hold && g->kind == GUIDE_PASS ? GUIDE_MIN_MS : GUIDE_TAP_MS;
		break;
	case GUIDE_OFF:
		break;
	}
}

/* Tell short and long presses of the Guide (Xbox) button apart. webOS answers the button by opening
 * the Xbox app, so apps and TV see nothing of it until it is clear which one it is. */
static void guide_update(struct pad *p, int *out)
{
	int64_t now = now_ms();
	int down = out[K_MODE];

	out[K_MODE] = 0;
	if (now < quiet_until || p->shortcut) {
		p->guide_held = down;
		p->guide_long = 1;      /* nor when it is released later */
		p->guide_follow = 0;
		p->guide_sent = 0;
		return;
	}
	if (down && !p->guide_held) {
		p->guide_since = now;
		p->guide_long = p->guide_follow = 0;
	}
	if (down && !p->guide_long && now - p->guide_since >= GUIDE_HOLD_MS) {
		p->guide_long = 1;
		guide_action(p, &opt_guide_hold, 1);
	}
	if (!down && p->guide_held && !p->guide_long)
		guide_action(p, &opt_guide, 0);
	p->guide_held = down;
	if (p->guide_sent && !(down && p->guide_follow) && now - p->guide_sent >= p->guide_min)
		p->guide_sent = 0;
	if (p->guide_sent)
		press(out, p->guide_button, 255);
}

/* Ignore a stick near its centre, and stretch the rest so that the full range remains. */
static void dead_zone(int *x, int *y)
{
	double len = __builtin_sqrt((double)*x * *x + (double)*y * *y);
	double dead = 32768.0 * opt_deadzone / 100, f;

	if (len <= dead) {
		*x = *y = 0;
		return;
	}
	f = (len - dead) / (32768.0 - dead) * 32768.0 / len;
#define CLAMP16(v) ((v) > 32767 ? 32767 : (v) < -32768 ? -32768 : (int)(v))
	*x = CLAMP16(*x * f);
	*y = CLAMP16(*y * f);
#undef CLAMP16
}

/* ---- TV remote. LG's on-screen keyboard ignores controllers, and its Home screen sometimes stops
 * answering them after an app was used, so while one of these is open the D-pad or
 * left stick, A and B act as the remote's arrows, OK and Back. They are written to the TV's own
 * remote control device: a new keyboard device could make the TV hide its on-screen one. */
enum { RC_UP, RC_DOWN, RC_LEFT, RC_RIGHT, RC_OK, RC_BACK, RC_VOLUP, RC_VOLDOWN, RC_MUTE, RC_POWER, N_REMOTE };
#define RC_ARROWS (1u << RC_UP | 1u << RC_DOWN | 1u << RC_LEFT | 1u << RC_RIGHT)
static const uint16_t REMOTE_KEYS[N_REMOTE] = { KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_ENTER, 412,
	KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_MUTE, KEY_POWER };
#define RC_REPEATS (RC_ARROWS | 1u << RC_VOLUP | 1u << RC_VOLDOWN)
/* The browser that runs TV apps leaves Nintendo controllers to code that only works with real ones, so
 * the driver's own app can not see a virtual one. While it is in front, they act as the remote, too,
 * except in its controller test. */
#define OWN_APP "com.nickcst.eightbitdo"
#define TEST_FILE "/tmp/8bitdo-driver.test"
static int readers;             /* keyboards that read the controller themselves and are open */
static int app_open, chosen_open, keyboard_open, home_open, remote_fd = -1, remote_repeats;

static int remote_open(void)
{
	static int64_t retry;
	struct dirent **ents;
	char dir[96], node[64], name[64];
	unsigned rep[2] = { 0, 0 };
	int n, i;

	if (remote_fd >= 0)
		return 1;
	if (now_ms() < retry)
		return 0;
	retry = now_ms() + 5000;
	n = scandir("/sys/class/input", &ents, NULL, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		if (remote_fd >= 0 || strncmp(ents[i]->d_name, "event", 5))
			continue;
		snprintf(dir, sizeof dir, "/sys/class/input/%.31s/device", ents[i]->d_name);
		if (sysread(dir, "name", name, sizeof name) || strcmp(name, "LGE RCU"))
			continue;
		snprintf(dir, sizeof dir, "/sys/class/input/%.31s", ents[i]->d_name);
		snprintf(node, sizeof node, "/dev/input/%.31s", ents[i]->d_name);
		remote_fd = open_node(node, sysdev(dir), "remote", O_WRONLY | O_NONBLOCK);
	}
	if (n >= 0)
		free(ents);
	if (remote_fd < 0) {
		logmsg("the TV's remote control device was not found");
		return 0;
	}
	/* does the kernel repeat its held keys? */
	remote_repeats = !ioctl(remote_fd, EVIOCGREP, rep) && rep[0];
	return 1;
}

static void remote_send(unsigned keys, int value)
{
	struct event ev[N_REMOTE + 1];
	int i, n = 0;

	memset(ev, 0, sizeof ev);
	for (i = 0; i < N_REMOTE; i++) {
		if (!(keys >> i & 1))
			continue;
		ev[n].type = EV_KEY;
		ev[n].code = REMOTE_KEYS[i];
		ev[n++].value = value;
	}
	if (!n++ || remote_fd < 0)
		return;
	if (write(remote_fd, ev, n * sizeof *ev) < 0) {
		logmsg("remote control device: %s", strerror(errno));
		close(remote_fd);
		remote_fd = -1;
	}
}

/* Which remote keys the controller's buttons stand for. */
static unsigned remote_keys(const struct pad *p, const int *out)
{
	int x = out[A_X], y = out[A_Y], ax = abs(x), ay = abs(y);
	unsigned keys = 0;

	if (ax > ay ? ax > (p->remote_sent & RC_ARROWS ? 12000 : 18000) :
		      ay > (p->remote_sent & RC_ARROWS ? 12000 : 18000)) {
		if (ax > ay)
			keys = 1u << (x < 0 ? RC_LEFT : RC_RIGHT);
		else
			keys = 1u << (y < 0 ? RC_UP : RC_DOWN);
	}
	if (out[A_HX])
		keys |= 1u << (out[A_HX] < 0 ? RC_LEFT : RC_RIGHT);
	if (out[A_HY])
		keys |= 1u << (out[A_HY] < 0 ? RC_UP : RC_DOWN);
	return keys | (out[K_A] ? 1u << RC_OK : 0) | (out[K_B] ? 1u << RC_BACK : 0);
}

/* Send out[] to the TV as remote keys, if that is wanted now, and take it away from the pad. A
 * button held during the switch does nothing more until it is released: the B that closes the
 * keyboard must not also go back in the app. */
static void remote_update(struct pad *p, int *out)
{
	int i, v, toggle = 0, on;
	unsigned keys, tv = 0;

	for (i = 0; i < n_maps; i++) {
		if (maps[i].to > TO_REMOTE)
			continue;
		v = p->mapped >> i & 1;
		if (maps[i].from.kind == 'b') {
			v = button_state(p, maps[i].from.pos);
			if (BUTTONS[maps[i].from.pos].value == 255)
				v = v >= TRIGGER_KEY_AT;
		}
		if (maps[i].to == TO_REMOTE)
			toggle |= v;
		else if (v)
			tv |= 1u << (RC_VOLUP + TO_KEY - maps[i].to);
	}
	if (toggle && !p->toggle_held && !readers)
		p->remote_toggled ^= 1;
	p->toggle_held = toggle;
	on = !readers && (keyboard_open || home_open || app_open || chosen_open) ^ p->remote_toggled;
	if (!on && !p->remote && !p->remote_sent) {
		keys = 0;
	} else {
		on = on && remote_open();
		keys = remote_keys(p, out);
	}
	if (on != p->remote) {
		logmsg("player %d: acts as %s", p->player, on ? "the TV remote" : "a controller");
		p->remote_wait = on ? keys : 0;
		for (i = 0; i < N_STATE; i++)
			p->pad_wait[i] = !on && out[i] && i != K_MODE && (i < A_X || i > A_RY);
		p->remote = on;
	}
	if (!on)
		keys = 0;
	p->remote_wait &= keys;
	keys &= ~p->remote_wait;
	if (tv && remote_open())
		keys |= tv;
	if (keys != p->remote_sent) {
		remote_send(p->remote_sent & ~keys, 0);
		remote_send(keys & ~p->remote_sent, 1);
		p->remote_sent = keys;
		p->remote_next = now_ms() + 400;
	}
	for (i = 0; i < N_STATE; i++) {
		if (!out[i])
			p->pad_wait[i] = 0;
		if (p->pad_wait[i] || (on && i != K_MODE))
			out[i] = 0;
	}
}

static void remote_repeat(struct pad *p, int64_t now)
{
	if (!(p->remote_sent & RC_REPEATS) || remote_repeats || now < p->remote_next)
		return;
	remote_send(p->remote_sent & RC_REPEATS, 2);
	p->remote_next = now + 110;
}

/* ---- TV power */
#define OFF_HOLD_MS 2000        /* 8BitDo controllers turn off when Home is held for 3 s */
#define OFF_LET_GO_MS 3000      /* and may still report its release before they do */
#define IDLE_MIN_MS 5000
static char tv_state[32];       /* as the TV calls it, without spaces; "" = unknown */
static int tv_changing;
static int64_t resumed_at;      /* when the TV last came out of sleep */
/* A controller that is back soon after the driver turned the TV off: a quick restart. The TV may still
 * finish turning off, before or after it was told to turn on, so keep at it for a while. */
#define RESTART_MS 10000        /* not longer: the remote may turn it off, too */
#define RESTART_TRIES 3
static int64_t turned_off_at, restart_until, restart_next;
static int restart_tries;
static int64_t power_on_at, power_on_until, power_on_check_at, power_off_at, power_check_at, power_release;        /* 0 = not due */

static int tv_standby(void)
{
	return strstr(tv_state, "Standby") || !strcmp(tv_state, "Suspend") || !strcmp(tv_state, "PowerOff");
}

static void power_key(void)
{
	if (!remote_open())
		return;
	remote_send(1u << RC_POWER, 1);
	power_release = now_ms() + 100;
}

/* Remember when adapters wait for a controller. With one that was waiting for a while, a controller
 * is really being turned on; otherwise the TV may just have switched the USB port off and on. */
static int idle_before(const char *port, int waiting)
{
	static struct { char port[32]; int64_t since, seen; } tab[8];
	static int next;
	int64_t now = now_ms();
	int i;

	for (i = 0; i < 8; i++)
		if (!strcmp(tab[i].port, port))
			break;
	if (!waiting)
		return i < 8 && now - tab[i].seen < 15000 && tab[i].seen - tab[i].since >= IDLE_MIN_MS;
	if (i == 8) {
		i = next++ % 8;
		snprintf(tab[i].port, sizeof tab[i].port, "%s", port);
		tab[i].seen = 0;
	}
	if (!tab[i].seen || now - tab[i].seen > 5000)
		tab[i].since = now;
	tab[i].seen = now;
	return 1;
}

/* Not every adapter shows that it waits, so remember, too, when a controller went away and how. One
 * that was turned off by hand and is back was turned on. Otherwise the TV may have switched the
 * port off and on on its way to standby, so it has to have been away for longer. */
#define BACK_BY_HAND_MS 1200
#define BACK_MS 10000
static int64_t went_away(const char *port, int by_hand)         /* by_hand < 0 asks: may it turn the TV on? */
{
	static struct { char port[32]; int64_t at; int by_hand; } tab[8];
	static int next;
	int i;

	for (i = 0; i < 8; i++)
		if (!strcmp(tab[i].port, port))
			break;
	if (by_hand < 0)
		return i < 8 && now_ms() - tab[i].at >= (tab[i].by_hand ? BACK_BY_HAND_MS : BACK_MS);
	if (i == 8) {
		i = next++ % 8;
		snprintf(tab[i].port, sizeof tab[i].port, "%s", port);
	}
	tab[i].at = now_ms();
	tab[i].by_hand = by_hand;
	return 1;
}

/* ---- Letting the adapter end the TV's sleep. When a controller is turned on, its adapter leaves the
 * bus and comes back as another device, so the USB ports above it have to be allowed to wake the
 * TV, too. The same happens when a controller goes to sleep, which must not turn the TV on. The driver
 * sleeps as well and can not tell the two apart then, so this is only ever allowed while the
 * adapters wait for a controller: the next thing to happen can only be one being turned on. */
#define MAX_WAKERS 12
static char wakers[MAX_WAKERS][256];    /* sysfs files that were "disabled" before */
static int n_wakers, short_sleeps;

static int wake_write(const char *file, const char *value)
{
	int fd = open(file, O_WRONLY | O_CLOEXEC), ok;

	if (fd < 0)
		return 0;
	ok = write(fd, value, strlen(value)) > 0;
	close(fd);
	return ok;
}

static void wake_forbid(void)
{
	if (n_wakers)
		logmsg("the adapter can not wake the TV any more");
	while (n_wakers)
		wake_write(wakers[--n_wakers], "disabled");
}

static void wake_allow(const char *port)
{
	char link[96], path[PATH_MAX], dir[256], value[16], *slash;
	int able = 0, was = n_wakers;

	snprintf(link, sizeof link, "/sys/bus/usb/devices/%.31s", port);
	if (!realpath(link, path))
		return;
	/* the adapter, the hubs it is plugged into, and the USB controller */
	while ((slash = strrchr(path, '/')) && !strncmp(path, "/sys/devices/", 13)) {
		if (snprintf(dir, sizeof dir - 8, "%s/power", path) < (int)sizeof dir - 8 &&
		    !sysread(dir, "wakeup", value, sizeof value)) {
			able |= !strcmp(value, "enabled");
			strcat(dir, "/wakeup");
			if (!strcmp(value, "disabled") && n_wakers < MAX_WAKERS && wake_write(dir, "enabled")) {
				strcpy(wakers[n_wakers++], dir);
				able = 1;
			}
		}
		*slash = 0;
	}
	if (n_wakers > was)
		logmsg("the adapter on USB %s may wake the TV", port);
	if (!able) {
		static int complained;
		if (!complained++)
			logmsg("this TV's USB ports can not wake it");
	}
}

/* Called with every scan, with the ports of the n adapters without a controller. */
static void wake_update(char (*ports)[32], int n)
{
	int i, used = 0;

	for (i = 0; i < MAX_PADS; i++)
		used |= pads[i].usb >= 0 || pads[i].evdev >= 0;
	if (!opt_usb_wake || !opt_power_on || !n || used || short_sleeps >= 3)
		wake_forbid();
	else
		for (i = 0; i < n; i++)
			wake_allow(ports[i]);
}

/* Publish whatever changed since the last call. */
static void pad_flush(struct pad *p)
{
	struct event ev[N_STATE + 3];   /* trigger buttons and EV_SYN come on top */
	int out[N_STATE], i, b, n = 0;
	const struct identity *next = identity;

	if (p->state[K_MODE] && !p->home_down) {
		p->home_down = 1;
		p->home_since = now_ms();
		p->keep_tv = 0;
	} else if (!p->state[K_MODE] && p->home_down) {
		p->home_down = 0;
		p->home_let_go = now_ms();
	}
	/* Home and B: turn off the controller alone. Neither button does anything else then. */
	if (opt_power_off && p->state[K_MODE] && p->state[K_B])
		p->keep_tv = p->shortcut = 1;
	else if (!p->state[K_MODE] && !p->state[K_B])
		p->shortcut = 0;
	b = p->state[K_B];
	if (p->shortcut)
		p->state[K_B] = 0;
	assign_buttons(p, out);
	p->state[K_B] = b;
	if (opt_guide.kind != GUIDE_PASS || opt_guide_hold.kind != GUIDE_PASS || p->guide_held || p->shortcut ||
	    now_ms() < quiet_until)
		guide_update(p, out);
	if (opt_deadzone) {
		dead_zone(&out[A_X], &out[A_Y]);
		dead_zone(&out[A_RX], &out[A_RY]);
	}
	remote_update(p, out);
	if (p->ufd < 0)
		return;
	if (p->swap)
		memset(out, 0, sizeof out);
	identity = p->id;               /* until it is replaced, the codes of the old one */
	memset(ev, 0, sizeof ev);
	for (i = 0; i < N_STATE; i++) {
		int trigger = i == A_Z || i == A_RZ;
		if (out[i] == p->sent[i])
			continue;
		if (trigger && identity->trigger_keys) {
			ev[n].type = EV_KEY;
			ev[n].code = i == A_Z ? BTN_TL2 : BTN_TR2;
			ev[n++].value = out[i] >= TRIGGER_KEY_AT;
		}
		if (trigger && !identity->trigger_max)
			continue;
		ev[n].type = i < A_X ? EV_KEY : EV_ABS;
		ev[n].code = i < A_X ? key_code(i) : AXES[i - A_X];
		ev[n++].value = i < A_X ? out[i] : axis_value(i, out[i]);
	}
	identity = next;
	if (!n)
		return;
	n++;                            /* the zeroed event is EV_SYN/SYN_REPORT */
	if (write(p->ufd, ev, n * sizeof *ev) == (ssize_t)(n * sizeof *ev))
		memcpy(p->sent, out, sizeof out);
	else
		logmsg("player %d: uinput write: %s", p->player, strerror(errno));
}

/* ------------------------------------------------------------------ X-input */

static int submit(struct pad *p, struct xfer *x, int type, int ep, int len)
{
	memset(&x->urb, 0, sizeof x->urb);
	x->urb.type = type;
	x->urb.endpoint = ep;
	x->urb.buffer = x->buf;
	x->urb.buffer_length = len;
	x->urb.usercontext = x;
	if (ioctl(p->usb, USBDEVFS_SUBMITURB, &x->urb)) {
		/* EBUSY: the TV slept or reset the port, and the kernel gave the adapter to xpad */
		if (errno == ENODEV || errno == ESHUTDOWN || errno == EBUSY)
			p->dead = 1;
		else
			logmsg("player %d: USB submit on endpoint %02x: %s", p->player, ep, strerror(errno));
		return -1;
	}
	x->busy = 1;
	x->cancelled = 0;
	x->started = now_ms();
	return 0;
}

static int submit_out(struct pad *p, const uint8_t *data, int len)
{
	memcpy(p->out.buf, data, len);
	return submit(p, &p->out, USBDEVFS_URB_TYPE_INTERRUPT, p->ep_out, len);
}

/* Wake-up: what a real Xbox 360 host sends. The LED packet is the one that matters; the
 * capability requests come first because some pads want to see them, and failures of any
 * step are ignored. Steps run one after another without blocking the loop. */
static void wake_step(struct pad *p)
{
	while (p->step >= 0 && !p->out.busy && !p->dead) {
		int step = p->step++;

		if (step < 2) {         /* vendor request 1 to the interface, then the device ID */
			uint8_t len = step ? 4 : 20;
			uint8_t setup[8] = { 0xc1, 1, 0, step ? 0 : 1, p->ifnum, 0, len, 0 };
			memcpy(p->out.buf, setup, 8);
			submit(p, &p->out, USBDEVFS_URB_TYPE_CONTROL, 0, 8 + len);
		} else if (step == 2) {
			uint8_t led[3] = { 1, 3, 1 + p->player };
			submit_out(p, led, 3);
		} else {
			p->step = -1;
		}
	}
}

static void wake(struct pad *p)
{
	p->last_wake = now_ms();
	p->tries++;
	p->step = 0;
	wake_step(p);
}

static void xinput_report(struct pad *p, const uint8_t *d, int n)
{
	int *s = p->state, i;
	static const struct { uint8_t byte, bit, key; } map[] = {
		{ 2, 4, K_START }, { 2, 5, K_SELECT }, { 2, 6, K_THUMBL }, { 2, 7, K_THUMBR },
		{ 3, 0, K_TL }, { 3, 1, K_TR }, { 3, 2, K_MODE },
		{ 3, 4, K_A }, { 3, 5, K_B }, { 3, 6, K_X }, { 3, 7, K_Y },
	};

	if (verbose)
		logmsg("player %d: report %s", p->player, hex(d, n));
	if (n < 14 || d[0] != 0x00)
		return;                 /* LED/rumble status messages */
	if (!p->seen) {
		p->seen = 1;
		logmsg("player %d: controller is sending input", p->player);
	}
	p->last_report = now_ms();
	for (i = 0; i < (int)(sizeof map / sizeof *map); i++)
		s[map[i].key] = d[map[i].byte] >> map[i].bit & 1;
	s[A_HX] = (d[2] >> 3 & 1) - (d[2] >> 2 & 1);
	s[A_HY] = (d[2] >> 1 & 1) - (d[2] & 1);
	s[A_Z] = d[4];
	s[A_RZ] = d[5];
#define LE16(o) ((int16_t)(d[o] | d[(o) + 1] << 8))
	s[A_X] = LE16(6);
	s[A_Y] = ~LE16(8);              /* Xbox: up is positive; Linux: down is */
	s[A_RX] = LE16(10);
	s[A_RY] = ~LE16(12);
#undef LE16
	if (n >= XINPUT_LEN) {
		int pos, changed = 0, pressed = -1;

		for (pos = 0; pos < XINPUT_LEN * 8; pos++) {
			if (!SPARE_BIT(pos) || BIT(d, pos) == BIT(p->spare, pos))
				continue;
			changed++;
			if (BIT(d, pos))
				pressed = pos;
		}
		if (changed == 1 && pressed >= 0)
			note_extra('x', pressed);
		memcpy(p->spare, d, XINPUT_LEN);
		p->mapped = 0;
		for (i = 0; i < n_maps; i++)
			if (maps[i].from.kind == 'x' && BIT(d, maps[i].from.pos))
				p->mapped |= 1u << i;
	}
	pad_flush(p);
}

static void submit_in(struct pad *p, struct xfer *x)
{
	submit(p, x, USBDEVFS_URB_TYPE_INTERRUPT, p->ep_in, 32);
}

static void xinput_reap(struct pad *p)
{
	struct usbdevfs_urb *u;

	while (!ioctl(p->usb, USBDEVFS_REAPURBNDELAY, &u)) {
		struct xfer *x = u->usercontext;

		x->busy = 0;
		if (u->status == -ENODEV || u->status == -ESHUTDOWN) {
			p->dead = 1;
			return;
		}
		if (x->kind == XF_OUT) {
			if (u->status && (verbose || (x->buf[1] == 8 && !p->rumble_failed++)))
				logmsg("player %d: %s failed: %s", p->player, x->buf[1] == 8 ? "rumble" :
				       "output step", strerror(-u->status));
			continue;
		}
		if (u->status == 0) {
			xinput_report(p, x->buf, u->actual_length);
			submit_in(p, x);
		} else {
			/* Halted or a bus error (also seen just before an unplug): back off. */
			if (u->status == -EPIPE) {
				unsigned ep = p->ep_in;
				ioctl(p->usb, USBDEVFS_CLEAR_HALT, &ep);
			}
			p->in_retry = now_ms() + 200;
		}
	}
	if (errno == ENODEV)
		p->dead = 1;
}

/* What the motors should do now: strong and weak, 0..255. */
static void motor_levels(struct pad *p, int64_t now, uint8_t *want)
{
	int i;

	want[0] = want[1] = 0;
	for (i = 0; i < MAX_EFFECTS; i++) {
		struct effect *f = &p->fx[i];
		if (f->ends > 0 && now >= f->ends)
			f->ends = 0;
		if (!f->ends)
			continue;
		if (f->strong > want[0])
			want[0] = f->strong;
		if (f->weak > want[1])
			want[1] = f->weak;
	}
	want[0] = want[0] * opt_rumble / 100;
	want[1] = want[1] * opt_rumble / 100;
}

static void xinput_motors(struct pad *p, int64_t now)
{
	uint8_t want[2];

	motor_levels(p, now, want);
	if (p->out.busy || p->step >= 0 || p->dead || !memcmp(want, p->motor, 2))
		return;
	uint8_t pkt[8] = { 0, 8, 0, want[0], want[1], 0, 0, 0 };
	if (!p->rumbled++)
		logmsg("player %d: first rumble, motors %d and %d", p->player, want[0], want[1]);
	if (!submit_out(p, pkt, sizeof pkt))
		memcpy(p->motor, want, 2);
}

static void xinput_timers(struct pad *p, int64_t now)
{
	int64_t wait, since;
	int i;

	if (p->out.busy && !p->out.cancelled && now - p->out.started > OUT_TIMEOUT_MS) {
		ioctl(p->usb, USBDEVFS_DISCARDURB, &p->out.urb);
		p->out.cancelled = 1;   /* it still has to be reaped */
	}
	if (p->in_retry && now >= p->in_retry) {
		p->in_retry = 0;
		for (i = 0; i < N_IN; i++)
			if (!p->in[i].busy)
				submit_in(p, &p->in[i]);
	}
	since = p->last_report > p->last_wake ? p->last_report : p->last_wake;
	wait = p->seen ? WAKE_QUIET_MS : p->tries < 5 ? WAKE_FAST_MS : WAKE_SLOW_MS;
	if (p->step < 0 && !p->out.busy && now - since >= wait) {
		if (!p->seen && p->tries == 5)
			logmsg("player %d: no input yet - is the controller on and paired? still trying",
			       p->player);
		wake(p);
	}
	wake_step(p);
	xinput_motors(p, now);
}

static int driver_ioctl(int fd, int ifnum, int code)
{
	struct usbdevfs_ioctl c = { .ifno = ifnum, .ioctl_code = code };
	return ioctl(fd, USBDEVFS_IOCTL, &c);
}

static int xinput_attach(struct pad *p, const struct usbdev *u)
{
	unsigned ifnum = u->ifnum;
	char node[64];
	int i;

	snprintf(node, sizeof node, "/dev/bus/usb/%03d/%03d", u->bus, u->dev);
	p->usb = open_node(node, sysdev(u->path), "usb", O_RDWR);
	if (p->usb < 0) {
		logmsg("%s: cannot open %s: %s", u->port, node, strerror(errno));
		return -1;
	}
	if (driver_ioctl(p->usb, ifnum, USBDEVFS_DISCONNECT) && errno != ENODATA)
		logmsg("%s: detaching the kernel driver: %s", u->port, strerror(errno));
	if (ioctl(p->usb, USBDEVFS_CLAIMINTERFACE, &ifnum)) {
		logmsg("%s: cannot claim interface %u: %s (another bridge running?)", u->port, ifnum,
		       strerror(errno));
		driver_ioctl(p->usb, ifnum, USBDEVFS_CONNECT);
		close(p->usb);
		p->usb = -1;
		return -1;
	}
	p->bus = u->bus;
	p->dev = u->dev;
	p->ifnum = u->ifnum;
	p->ep_in = u->ep_in;
	p->ep_out = u->ep_out;
	p->dead = p->seen = p->tries = 0;
	p->last_report = p->in_retry = 0;
	p->motor[0] = p->motor[1] = 0;
	memset(p->in, 0, sizeof p->in);
	memset(&p->out, 0, sizeof p->out);
	p->out.kind = XF_OUT;
	for (i = 0; i < N_IN; i++)
		submit_in(p, &p->in[i]);
	wake(p);
	return 0;
}

static void xinput_detach(struct pad *p)
{
	unsigned ifnum = p->ifnum;

	if (!p->dead && (p->motor[0] || p->motor[1])) {
		struct usbdevfs_bulktransfer b = { .ep = p->ep_out, .len = 8, .timeout = 200,
			.data = (uint8_t[8]){ 0, 8, 0, 0, 0, 0, 0, 0 } };
		ioctl(p->usb, USBDEVFS_BULK, &b);
	}
	ioctl(p->usb, USBDEVFS_RELEASEINTERFACE, &ifnum);       /* also cancels transfers */
	driver_ioctl(p->usb, ifnum, USBDEVFS_CONNECT);          /* give it back to xpad */
	close(p->usb);
	p->usb = -1;
}

/* ------------------------------------------------------------------ D-input */

static int scale(const struct pad *p, int code, int lo, int hi)
{
	const struct input_absinfo *a = &p->abs[code];
	int64_t v = a->value, span = (int64_t)a->maximum - a->minimum;

	if (span <= 0)
		return 0;
	v = v < a->minimum ? a->minimum : v > a->maximum ? a->maximum : v;
	return lo + ((v - a->minimum) * (hi - lo) + span / 2) / span;
}

/* A stick axis, making sure the rest position of an 8-bit axis (128) becomes exactly 0. */
static int stick(const struct pad *p, int code)
{
	const struct input_absinfo *a = &p->abs[code];

	if (!p->has_abs[code] || a->value == (int)(((int64_t)a->minimum + a->maximum + 1) / 2))
		return 0;
	return scale(p, code, -32768, 32767);
}

/* 8BitDo's D-input layout: right stick on Z/RZ, triggers on BRAKE/GAS (SDL's controller
 * database lists the same for every model). Buttons already use the expected codes, except
 * for home_on_c(). */
static void dinput_publish(struct pad *p)
{
	int rxy = p->has_abs[ABS_RX] && p->has_abs[ABS_RY], i;
	int lt = rxy ? ABS_Z : ABS_BRAKE, rt = rxy ? ABS_RZ : ABS_GAS;
	int *s = p->state;
	static const uint16_t src[N_KEYS] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT,
					      BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };

	for (i = 0; i < N_KEYS; i++)
		s[i] = BIT(p->held, src[i]);
	if (p->c_is_home)
		s[K_MODE] |= BIT(p->held, BTN_C);
	p->mapped = 0;
	for (i = 0; i < n_maps; i++)
		if ((maps[i].from.kind == 'k' && BIT(p->held, maps[i].from.pos) &&
		     !(maps[i].from.pos == BTN_C && p->c_is_home)) ||
		    (maps[i].from.kind == 'r' && p->raw_bits >> (maps[i].from.pos - RAW_POS) & 1))
			p->mapped |= 1u << i;
	s[A_X] = stick(p, ABS_X);
	s[A_Y] = stick(p, ABS_Y);
	s[A_RX] = stick(p, rxy ? ABS_RX : ABS_Z);
	s[A_RY] = stick(p, rxy ? ABS_RY : ABS_RZ);
	s[A_Z] = p->has_abs[lt] ? scale(p, lt, 0, 255) : BIT(p->held, BTN_TL2) * 255;
	s[A_RZ] = p->has_abs[rt] ? scale(p, rt, 0, 255) : BIT(p->held, BTN_TR2) * 255;
	s[A_HX] = p->has_abs[ABS_HAT0X] ? p->abs[ABS_HAT0X].value
		: BIT(p->held, BTN_DPAD_RIGHT) - BIT(p->held, BTN_DPAD_LEFT);
	s[A_HY] = p->has_abs[ABS_HAT0Y] ? p->abs[ABS_HAT0Y].value
		: BIT(p->held, BTN_DPAD_DOWN) - BIT(p->held, BTN_DPAD_UP);
	pad_flush(p);
}

/* Load the device's complete current state. */
static void dinput_sync(struct pad *p)
{
	int i;

	memset(p->held, 0, sizeof p->held);
	ioctl(p->evdev, EVIOCGKEY(sizeof p->held), p->held);
	for (i = 0; i < ABS_CNT; i++)
		if (p->has_abs[i])
			ioctl(p->evdev, EVIOCGABS(i), &p->abs[i]);
	dinput_publish(p);
}

/* Not one of the buttons dinput_publish() uses. */
static int is_extra_key(const struct pad *p, int code)
{
	return code == BTN_Z || (code == BTN_C && !p->c_is_home) || code < BTN_A || (code > BTN_THUMBR &&
		(code < BTN_DPAD_UP || code > BTN_DPAD_RIGHT));
}

static void dinput_read(struct pad *p)
{
	struct event ev[32];
	int n, i;

	while ((n = read(p->evdev, ev, sizeof ev)) > 0) {
		for (i = 0; i < n / (int)sizeof *ev; i++) {
			struct event *e = &ev[i];

			if (verbose && e->type != EV_SYN)
				logmsg("player %d: event type %d code %#x value %d", p->player,
				       e->type, e->code, e->value);
			if (e->type == EV_SYN && e->code == SYN_DROPPED) {
				p->dropped = 1;
			} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
				if (p->dropped)
					dinput_sync(p);
				else
					dinput_publish(p);
				p->dropped = 0;
			} else if (e->type == EV_KEY && e->code < KEY_CNT) {
				uint8_t m = 1 << (e->code % 8);
				if (e->value == 1 && is_extra_key(p, e->code))
					note_extra('k', e->code);
				if (e->value)
					p->held[e->code / 8] |= m;
				else
					p->held[e->code / 8] &= ~m;
			} else if (e->type == EV_ABS && e->code < ABS_CNT) {
				p->abs[e->code].value = e->value;
			}
		}
	}
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		p->dead = 1;
}

/* L4 and R4 of raw_support() models. Everything else comes from the event device. */
static void raw_read(struct pad *p)
{
	uint8_t d[64], bits;
	int n;

	while ((n = read(p->raw, d, sizeof d)) > 0) {
		if (n <= RAW_POS / 8 || (d[0] != 1 && d[0] != 3 && d[0] != 4))
			continue;
		p->raw_long |= n >= LONG_REPORT;
		bits = d[RAW_POS / 8] & p->raw_mask;
		if (bits == p->raw_bits)
			continue;
		if (bits & ~p->raw_bits)
			note_extra('r', RAW_POS + !(bits & ~p->raw_bits & 1));
		p->raw_bits = bits;
		dinput_publish(p);
	}
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
		close(p->raw);          /* the event device tells whether the adapter is gone */
		p->raw = -1;
	}
}

/* Rumble for raw_support() models. */
static void raw_motors(struct pad *p, int64_t now)
{
	uint8_t want[2];

	motor_levels(p, now, want);
	if (!p->raw_rumble || !p->raw_long || p->rumble_failed || !memcmp(want, p->motor, 2))
		return;
	uint8_t pkt[5] = { 5, want[0], want[1], 0, 0 };
	if (!p->rumbled++)
		logmsg("player %d: first rumble, motors %d and %d", p->player, want[0], want[1]);
	memcpy(p->motor, want, 2);
	if (write(p->raw, pkt, sizeof pkt) != sizeof pkt) {
		logmsg("player %d: rumble: %s", p->player, strerror(errno));
		p->rumble_failed = 1;   /* a failing write can take seconds */
	}
}

/* Open the hidraw node that belongs to an event device; -1 if there is none. */
static int open_hidraw(const char *evname)
{
	char dir[128], sys[PATH_MAX], node[64];
	struct dirent **ents;
	int n, i, fd = -1;

	snprintf(dir, sizeof dir, "/sys/class/input/%.31s/device/device/hidraw", evname);
	n = scandir(dir, &ents, NULL, alphasort);
	for (i = 0; i < n; free(ents[i++])) {
		if (fd >= 0 || strncmp(ents[i]->d_name, "hidraw", 6))
			continue;
		snprintf(sys, sizeof sys, "%s/%.31s", dir, ents[i]->d_name);
		snprintf(node, sizeof node, "/dev/%.31s", ents[i]->d_name);
		fd = open_node(node, sysdev(sys), "hidraw", O_RDWR | O_NONBLOCK);
	}
	if (n >= 0)
		free(ents);
	return fd;
}

/* Does this event device have the buttons and sticks of a gamepad? Asks sysfs: opening the device and
 * closing it again makes the kernel start and stop reading the adapter, which can upset it while a
 * controller connects. */
static int looks_like_gamepad(const char *evname)
{
	static const struct { const char *file; int bits[2]; } want[] = {
		{ "key", { BTN_GAMEPAD, BTN_GAMEPAD } }, { "abs", { ABS_X, ABS_Y } } };
	char dir[96], b[512], *w;
	int i, j, k, n;

	snprintf(dir, sizeof dir, "/sys/class/input/%.31s/device/capabilities", evname);
	for (i = 0; i < 2; i++) {
		unsigned long word[64] = { 0 };         /* the highest comes first */
		if (sysread(dir, want[i].file, b, sizeof b))
			return 0;
		for (n = 0, w = strtok(b, " \n"); w && n < 64; w = strtok(NULL, " \n"))
			word[n++] = strtoul(w, NULL, 16);
		for (j = 0; j < 2; j++) {
			k = n - 1 - want[i].bits[j] / (int)(8 * sizeof *word);
			if (k < 0 || !(word[k] >> want[i].bits[j] % (8 * sizeof *word) & 1))
				return 0;
		}
	}
	return 1;
}

/* Is this event device a gamepad? Opens it; returns the fd or -1. */
static int open_gamepad(const char *evname)
{
	uint8_t keys[KEY_CNT / 8 + 1] = { 0 }, abs[ABS_CNT / 8 + 1] = { 0 };
	char node[64], sys[96];
	int fd;

	if (!looks_like_gamepad(evname))
		return -1;
	snprintf(node, sizeof node, "/dev/input/%.31s", evname);
	snprintf(sys, sizeof sys, "/sys/class/input/%.31s", evname);
	if ((fd = open_node(node, sysdev(sys), "event", O_RDWR | O_NONBLOCK)) < 0)
		return -1;
	ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
	if (BIT(keys, BTN_GAMEPAD) && BIT(abs, ABS_X) && BIT(abs, ABS_Y))
		return fd;
	close(fd);
	return -1;
}

static int dinput_attach(struct pad *p, int fd, const char *evname, unsigned pid)
{
	uint8_t abs[ABS_CNT / 8 + 1] = { 0 }, keys[KEY_CNT / 8 + 1] = { 0 };
	int i, known = 0;

	if (ioctl(fd, EVIOCGRAB, 1)) {
		static int complained;
		if (!complained++)
			logmsg("%s: cannot grab: %s", evname, strerror(errno));
		return -1;
	}
	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
	for (i = 0; i < ABS_CNT; i++)
		p->has_abs[i] = BIT(abs, i);
	p->evdev = fd;
	p->dead = 0;
	memset(p->held, 0, sizeof p->held);
	p->c_is_home = home_on_c(pid);
	p->raw_long = p->raw_bits = 0;
	p->rumbled = p->rumble_failed = 0;
	memset(p->motor, 0, sizeof p->motor);
	if (raw_support(pid) && (p->raw = open_hidraw(evname)) < 0)
		logmsg("player %d: no hidraw device: L4, R4 and rumble may be missing", p->player);
	p->raw_rumble = p->raw >= 0 && raw_support(pid) == 2;
	/* where the kernel knows L4 and R4 as buttons, they come from there */
	ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
	for (i = BTN_TRIGGER_HAPPY; i < KEY_CNT; i++)
		known |= BIT(keys, i);
	p->raw_mask = known ? 0 : 3;
	/* Until the adapter's first report the kernel says 0 for every axis, which for a stick
	 * means pushed to the corner. Start neutral and load the real state with that report. */
	for (i = 0; i < ABS_CNT; i++) {
		if (!p->has_abs[i])
			continue;
		ioctl(fd, EVIOCGABS(i), &p->abs[i]);
		p->abs[i].value = i == ABS_X || i == ABS_Y || i == ABS_Z || i == ABS_RX ||
				  i == ABS_RY || i == ABS_RZ
			? (int)(((int64_t)p->abs[i].minimum + p->abs[i].maximum + 1) / 2) : 0;
	}
	if (p->has_abs[ABS_RX] && p->has_abs[ABS_RY]) {         /* Z and RZ are triggers then */
		p->abs[ABS_Z].value = p->abs[ABS_Z].minimum;
		p->abs[ABS_RZ].value = p->abs[ABS_RZ].minimum;
	}
	p->dropped = 1;
	dinput_publish(p);
	return 0;
}

/* ------------------------------------------------------------------ rumble requests */

/* Fetch or answer an effect upload. Until 2019 (5.1) 64-bit kernels knew these requests only by their
 * 64-bit number, even from a 32-bit program, whose smaller struct they expect nevertheless. */
static int ff_upload_ioctl(int fd, unsigned long req, struct uinput_ff_upload *up)
{
	enum { SIZE_64 = 104 };
	int ret = ioctl(fd, req, up);

	if (ret && errno == EINVAL && sizeof *up != SIZE_64)
		ret = ioctl(fd, (req & ~(0x3fffUL << 16)) | (unsigned long)SIZE_64 << 16, up);
	return ret;
}

static void pad_requests(struct pad *p)
{
	struct event ev;

	while (read(p->ufd, &ev, sizeof ev) == sizeof ev) {
		if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
			struct uinput_ff_upload up = { .request_id = ev.value };
			if (ff_upload_ioctl(p->ufd, UI_BEGIN_FF_UPLOAD, &up)) {
				logmsg("player %d: rumble request: %s", p->player, strerror(errno));
				continue;
			}
			up.retval = -EINVAL;
			if (up.effect.type == FF_RUMBLE && up.effect.id >= 0 && up.effect.id < MAX_EFFECTS) {
				struct effect *f = &p->fx[up.effect.id];
				f->strong = up.effect.u.rumble.strong_magnitude >> 8;
				f->weak = up.effect.u.rumble.weak_magnitude >> 8;
				f->length = up.effect.replay.length;
				f->used = 1;
				up.retval = 0;
			}
			ff_upload_ioctl(p->ufd, UI_END_FF_UPLOAD, &up);
		} else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
			struct uinput_ff_erase er = { .request_id = ev.value };
			if (ioctl(p->ufd, UI_BEGIN_FF_ERASE, &er))
				continue;
			if (er.effect_id < MAX_EFFECTS)
				memset(&p->fx[er.effect_id], 0, sizeof *p->fx);
			er.retval = 0;
			ioctl(p->ufd, UI_END_FF_ERASE, &er);
		} else if (ev.type == EV_FF && ev.code < MAX_EFFECTS && p->fx[ev.code].used) {
			struct effect *f = &p->fx[ev.code];
			if (ev.value <= 0)
				f->ends = 0;
			else
				f->ends = f->length ? now_ms() + (int64_t)f->length * ev.value : -1;
		}
	}
}

/* ------------------------------------------------------------------ hotplug */

static struct pad *slot_for(const char *port)
{
	struct pad *p, *spare = NULL;

	for (p = pads; p < pads + MAX_PADS; p++)
		if (p->ufd >= 0 && p->expires && !strcmp(p->port, port))
			return p;       /* the adapter came back: same pad, same player */
	for (p = pads; p < pads + MAX_PADS; p++)
		if (p->ufd < 0 && p->usb < 0 && p->evdev < 0)
			return p;
	for (p = pads; p < pads + MAX_PADS; p++)
		if (p->expires && (!spare || p->expires < spare->expires))
			spare = p;
	if (spare)
		pad_destroy(spare);
	return spare;
}

static int port_active(const char *port)
{
	struct pad *p;

	for (p = pads; p < pads + MAX_PADS; p++)
		if ((p->usb >= 0 || p->evdev >= 0) && !strcmp(p->port, port))
			return 1;
	return 0;
}

/* The USB ports in use by the running driver, for its "status" and "probe" commands. */
#define PORTS_FILE "/tmp/8bitdo-driver.ports"

static void ports_note(void)
{
	FILE *f = fopen(PORTS_FILE ".new", "w");
	struct pad *p;

	if (!f)
		return;
	for (p = pads; p < pads + MAX_PADS; p++)
		if (p->usb >= 0 || p->evdev >= 0)
			fprintf(f, "%s\n", p->port);
	if (!fclose(f))
		rename(PORTS_FILE ".new", PORTS_FILE);
}

static int in_use(const struct usbdev *u)
{
	FILE *f = fopen(PORTS_FILE, "r");
	char line[40];
	int found = 0;

	while (f && !found && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		found = !strcmp(line, u->port);
	}
	if (f)
		fclose(f);
	return found;
}

static void detach(struct pad *p)
{
	if (p->usb < 0 && p->evdev < 0)
		return;
	int64_t now = now_ms(), end = p->home_down ? now : p->home_let_go;
	int by_hand = p->home_since && end - p->home_since >= OFF_HOLD_MS && now - end <= OFF_LET_GO_MS;
	logmsg("player %d: adapter disconnected%s", p->player, by_hand ? ", controller turned off by hand" : "");
	went_away(p->port, by_hand);
	if (by_hand && opt_power_off && now < quiet_until)
		logmsg("the TV is left on, as the app asked");
	else if (by_hand && opt_power_off && p->keep_tv)
		logmsg("the TV is left on, as B was held, too");
	else if (by_hand && opt_power_off && !stopping)
		power_off_at = now + 400;       /* unless it comes right back */
	p->home_down = 0;
	p->home_since = 0;
	if (p->usb >= 0)
		xinput_detach(p);
	if (p->evdev >= 0)
		close(p->evdev);
	if (p->raw >= 0) {
		static const uint8_t off[5] = { 5 };
		if ((p->motor[0] || p->motor[1]) && !p->dead && !p->rumble_failed &&
		    write(p->raw, off, sizeof off) < 0) { }
		close(p->raw);
	}
	p->evdev = p->raw = -1;
	ports_note();
	p->raw_bits = p->raw_rumble = 0;
	memset(p->state, 0, sizeof p->state);
	p->mapped = 0;
	memset(p->spare, 0, sizeof p->spare);
	p->guide_held = p->guide_sent = 0;      /* not a press: no action */
	pad_flush(p);                   /* release everything */
	if (p->swap && p->swap != SWAP_SETTLE)
		pad_destroy(p);
	p->swap = 0;
	p->expires = now_ms() + GRACE_MS;
}

/* Attach u to a slot, through usbfs or, if evfd >= 0, through its event device. */
static void attach(const struct usbdev *u, int evfd, const char *evname)
{
	struct pad *p = slot_for(u->port);
	int fresh, err, rumble = opt_rumble && (evfd < 0 || raw_support(u->pid) == 2);

	if (!p) {
		if (evfd >= 0)
			close(evfd);
		return;
	}
	/* The pad has to exist before the kernel's own one goes away, so that apps which look
	 * at gamepads only while one is present never see an empty list. It offers rumble unless
	 * it is for a D-input adapter without a known rumble command. */
	if (p->ufd >= 0 && rumble && !p->rumble_ok)
		pad_destroy(p);         /* the controller came back in a mode with rumble */
	fresh = p->ufd < 0;
	if (fresh && pad_create(p, u->port, rumble)) {
		if (evfd >= 0)
			close(evfd);
		return;
	}
	err = evfd >= 0 ? dinput_attach(p, evfd, evname, u->pid) : xinput_attach(p, u);
	if (err) {
		if (evfd >= 0)
			close(evfd);
		if (fresh)
			pad_destroy(p);
		return;
	}
	ports_note();
	p->expires = 0;
	p->home_down = 0;
	p->home_since = 0;
	power_off_at = 0;
	power_check_at = 0;     /* the TV may be on again by then, and is meant to be */
	if (opt_power_on && (idle_before(u->port, 0) || went_away(u->port, -1))) {
		power_on_at = now_ms() + (resumed_at && now_ms() - resumed_at < 15000 ? 0 : 300);
		power_on_until = now_ms() + 15000;
	} else if (tv_standby()) {
		logmsg("the TV is left off: %s", opt_power_on ? "the controller was hardly gone" :
		       "turning it on is not enabled");
	}
	logmsg("player %d: %04x:%04x \"%s\" on USB %s, %s", p->player, u->vid, u->pid, u->product,
	       u->port, evfd >= 0 ? "D-input mode" : "X-input mode");
}

/* Find the USB device an event device belongs to, if it is driven by HID. */
static int event_usbdev(const char *evname, struct usbdev *u)
{
	char link[96], path[PATH_MAX], *slash;
	int hid = 0;
	long cls;

	snprintf(link, sizeof link, "/sys/class/input/%.31s", evname);
	if (!realpath(link, path))
		return -1;
	while ((slash = strrchr(path, '/')) && slash > path + 4) {
		*slash = 0;
		if ((cls = sysnum(path, "bInterfaceClass", 16)) >= 0)
			hid = cls == 3;
		else if (sysnum(path, "idVendor", 16) >= 0)
			return hid ? read_usbdev(path, u) : -1;
	}
	return -1;
}

static int is_usb_dir(const struct dirent *e)
{
	return e->d_name[0] != '.' && !strchr(e->d_name, ':') && strncmp(e->d_name, "usb", 3);
}

static int is_event(const struct dirent *e)
{
	return !strncmp(e->d_name, "event", 5);
}

/* Failed attachments are retried, but not on every scan, to keep the log readable. */
static int64_t retry_after(const struct usbdev *u, int set)
{
	static struct { int bus, dev; int64_t until; } tab[8];
	static int next;
	int i;

	for (i = 0; i < 8; i++)
		if (tab[i].bus == u->bus && tab[i].dev == u->dev)
			break;
	if (set) {
		if (i == 8)
			i = next++ % 8;
		tab[i].bus = u->bus;
		tab[i].dev = u->dev;
		tab[i].until = now_ms() + 10000;
	}
	return i < 8 ? tab[i].until : 0;
}

/* An adapter named "IDLE" normally has no controller. But some may keep that name in D-input mode,
 * so watch what the kernel makes of it: once a button is pressed, it is in use. */
static int idle_in_use(const struct usbdev *u, const char *evname)
{
	static struct { int bus, dev, fd, used; } tab[MAX_PADS];
	static int next;
	struct event ev[32];
	int i, j, n, fd;

	for (i = 0; i < MAX_PADS; i++) {
		struct { uint16_t id[4]; } id;
		if (tab[i].bus != u->bus || tab[i].dev != u->dev)
			continue;
		if (!ioctl(tab[i].fd, EVIOCGID, &id))
			break;
		close(tab[i].fd);       /* another adapter got the same number, after a sleep of the TV */
		tab[i].bus = tab[i].dev = 0;
	}
	if (i == MAX_PADS) {
		if ((fd = open_gamepad(evname)) < 0)
			return 0;
		i = next++ % MAX_PADS;
		if (tab[i].bus)
			close(tab[i].fd);
		tab[i].bus = u->bus;
		tab[i].dev = u->dev;
		tab[i].fd = fd;
		tab[i].used = 0;
	}
	if (tab[i].used)
		return 1;
	while ((n = read(tab[i].fd, ev, sizeof ev)) > 0)
		for (j = 0; j < n / (int)sizeof *ev; j++)
			tab[i].used |= (ev[j].type == EV_KEY && ev[j].value == 1) ||
				       (ev[j].type == EV_SYN && ev[j].code == SYN_DROPPED);
	return tab[i].used;
}

static int has_gamepad(const struct usbdev *u)
{
	struct dirent **ents;
	struct usbdev e;
	int n = scandir("/sys/class/input", &ents, is_event, versionsort), i, found = 0;

	for (i = 0; i < n; free(ents[i++]))
		found = found || (!event_usbdev(ents[i]->d_name, &e) && e.bus == u->bus && e.dev == u->dev &&
				  looks_like_gamepad(ents[i]->d_name));
	if (n >= 0)
		free(ents);
	return found;
}

/* What an adapter is up to. "idle": no controller is connected to it. Some are named "IDLE" then, others
 * turn into a HID device that is no gamepad (2dc8:6013). "connecting": it has a controller, but the
 * kernel has not made a gamepad of it. */
static const char *adapter_state(const struct usbdev *u)
{
	if (is_idle(u))
		return in_use(u) ? "dinput" : "idle";
	if (u->ifnum >= 0)
		return "xinput";
	if (!u->hid)
		return "unsupported";
	return has_gamepad(u) ? "dinput" : raw_support(u->pid) ? "connecting" : "idle";
}

static int is_waiting(const struct usbdev *u)
{
	return !strcmp(adapter_state(u), "idle");
}

/* Log what becomes of the adapters. */
static void adapter_log(const struct usbdev *u)
{
	static struct { char port[32]; int pid; const char *state; } tab[8];
	static int next;
	const char *state = adapter_state(u);
	int i;

	for (i = 0; i < 8; i++)
		if (!strcmp(tab[i].port, u->port))
			break;
	if (i < 8 && tab[i].pid == (int)u->pid && !strcmp(tab[i].state, state))
		return;
	if (i == 8)
		i = next++ % 8;
	snprintf(tab[i].port, sizeof tab[i].port, "%s", u->port);
	tab[i].pid = u->pid;
	tab[i].state = state;
	if (tv_standby())
		history("adapter on USB %s: %04x:%04x, %s", u->port, u->vid, u->pid, state);
	else
		logmsg("adapter on USB %s: %04x:%04x, %s", u->port, u->vid, u->pid, state);
}

/* The kernel can fail to set up an adapter's HID interface when it is busy with its controller. Then
 * nothing would ever come of it, so have it try again. */
#define REPAIR_AFTER_MS 2500
#define REPAIR_TRIES 5
static void repair(const struct usbdev *u)
{
	static struct { int bus, dev, tries; int64_t next; } tab[8];
	static int next;
	char path[PATH_MAX], node[64];
	int64_t now = now_ms();
	int i, n, fd, bound, done = 0;

	if (u->ifnum >= 0 || !u->hid || is_idle(u) || has_gamepad(u))
		return;
	for (i = 0; i < 8; i++)
		if (tab[i].bus == u->bus && tab[i].dev == u->dev)
			break;
	if (i == 8) {
		i = next++ % 8;
		tab[i].bus = u->bus;
		tab[i].dev = u->dev;
		tab[i].tries = 0;
		tab[i].next = now + REPAIR_AFTER_MS;
	}
	if (tab[i].tries >= REPAIR_TRIES || now < tab[i].next)
		return;
	snprintf(node, sizeof node, "/dev/bus/usb/%03d/%03d", u->bus, u->dev);
	if ((fd = open_node(node, sysdev(u->path), "usb", O_RDWR)) < 0)
		return;
	for (n = 0; n < 8; n++) {
		snprintf(path, sizeof path, "%.3000s/%s:1.%d", u->path, u->port, n);
		if (sysnum(path, "bInterfaceClass", 16) != 3)
			continue;
		strcat(path, "/driver");
		bound = !access(path, F_OK);
		if (bound && !raw_support(u->pid))
			continue;               /* as it should be without a controller */
		if (bound)
			driver_ioctl(fd, n, USBDEVFS_DISCONNECT);
		driver_ioctl(fd, n, USBDEVFS_CONNECT);
		done = 1;
	}
	close(fd);
	tab[i].next = now + REPAIR_AFTER_MS;
	tab[i].tries++;
	if (done)
		logmsg("adapter on USB %s: set up again by the kernel, %s", u->port,
		       has_gamepad(u) ? "now it is a gamepad" : "still no gamepad");
}

/* Replace a virtual pad by one that looks different. The TV loses what it has not read yet when a pad
 * goes away, and then takes a button for held forever. So release everything first, leave a gap in
 * which the TV can notice, and start the new pad with nothing pressed. */
static void swap_step(struct pad *p, int64_t now)
{
	char port[sizeof p->port];
	int state[N_STATE], i;

	if (now < p->swap_at)
		return;
	switch (p->swap) {
	case SWAP_RELEASE:
		strcpy(port, p->port);
		pad_destroy(p);
		strcpy(p->port, port);
		p->swap = SWAP_GONE;
		p->swap_at = now + SWAP_GONE_MS;
		break;
	case SWAP_GONE:
		strcpy(port, p->port);
		memcpy(state, p->state, sizeof state);
		p->swap = SWAP_SETTLE;
		p->swap_at = now + SWAP_SETTLE_MS;
		if (pad_create(p, port, (p->usb >= 0 || p->raw_rumble) && opt_rumble))
			p->dead = 1;    /* attach it again */
		memcpy(p->state, state, sizeof state);
		break;
	case SWAP_SETTLE:
		p->swap = 0;
		for (i = 0; i < N_STATE; i++)   /* what is held now counts once it is released */
			p->pad_wait[i] = i < A_X || i > A_RY;
		pad_flush(p);
		break;
	}
}

/* ---- Keeping the adapters alive while the TV is in standby. Some TVs leave them without power, or an
 * adapter stops noticing its controller, after hours of it. The history tells which. */
#define CARE_GONE_MS 5000       /* shorter: a controller was turned on or off */
#define CARE_POWER_MS 60000     /* turn the port's power on this often while an adapter is missing */
#define CARE_CHECK_MS 300000    /* see whether a waiting adapter answers, and reset it if not */
static struct care {
	char port[32];
	int seen, reported, tries, silent, checked;
	int64_t gone, next;
} cares[8];

static int usb_control(int fd, int type, int req, int value, int index, void *data, int len)
{
	struct usbdevfs_ctrltransfer c = { .bRequestType = type, .bRequest = req, .wValue = value, .wIndex = index,
		.wLength = len, .timeout = 1000, .data = data };
	return ioctl(fd, USBDEVFS_CONTROL, &c);
}

static int usb_open(const char *name)
{
	char dir[96], node[64];

	snprintf(dir, sizeof dir, "/sys/bus/usb/devices/%.31s", name);
	snprintf(node, sizeof node, "/dev/bus/usb/%03ld/%03ld", sysnum(dir, "busnum", 10), sysnum(dir, "devnum", 10));
	return open_node(node, sysdev(dir), "care", O_RDWR);
}

/* Turn on the power of the hub port that an adapter was on. */
static void care_power(struct care *c)
{
	char hub[32], *end;
	uint8_t st[4] = { 0 };
	int fd, port, ok, got;

	snprintf(hub, sizeof hub, "%s", c->port);
	if (!(end = strrchr(hub, '.')) && !(end = strchr(hub, '-')))
		return;
	port = atoi(end + 1);
	if (*end == '-')
		snprintf(hub, sizeof hub, "usb%d", atoi(c->port));
	else
		*end = 0;
	if ((fd = usb_open(hub)) < 0) {
		if (!c->tries++)
			history("USB %s: its hub is gone, too", c->port);
		return;
	}
	got = usb_control(fd, 0xa3, 0, 0, port, st, 4) == 4;    /* get port status */
	ok = usb_control(fd, 0x23, 3, 8, port, NULL, 0) >= 0;   /* set port power */
	close(fd);
	if (!c->tries++)
		history("USB %s: port status %02x%02x%s, turning its power on %s", c->port, st[1], st[0],
			got ? "" : " (unknown)", ok ? "was accepted" : "failed");
}

/* Do not let the kernel suspend the adapter or the hubs it is on. */
static void care_awake(const char *port)
{
	char link[96], path[PATH_MAX], file[PATH_MAX + 16], value[16], *slash;

	snprintf(link, sizeof link, "/sys/bus/usb/devices/%.31s", port);
	if (!realpath(link, path))
		return;
	while ((slash = strrchr(path, '/')) && !strncmp(path, "/sys/devices/", 13)) {
		snprintf(file, sizeof file, "%s/power/control", path);
		if (!sysread(path, "power/control", value, sizeof value) && !strcmp(value, "auto"))
			wake_write(file, "on");
		*slash = 0;
	}
}

static void care_check(struct care *c)
{
	uint8_t st[2];
	int fd = usb_open(c->port), ok;

	if (fd < 0)
		return;
	ok = usb_control(fd, 0x80, 0, 0, 0, st, 2) == 2;        /* get device status */
	if (ok != !c->silent || !c->checked)
		history("USB %s: the waiting adapter %s", c->port, ok ? "answers" : "does not answer");
	c->checked = 1;
	c->silent = !ok;
	if (!ok)
		history("USB %s: resetting the adapter: %s", c->port,
			ioctl(fd, USBDEVFS_RESET, NULL) ? strerror(errno) : "done");
	close(fd);
}

/* Called with every scan: ports of all adapters, and of those without a controller. */
static void care(char (*ports)[32], int n, char (*waiting)[32], int n_waiting)
{
	static int speed;
	static int was_standby;
	int standby = tv_standby() && !tv_changing, i, j;
	int64_t now = now_ms();

	if (!speed) {
		const char *e = getenv("CARE_SPEED");   /* for tests */
		speed = e && atoi(e) > 0 ? atoi(e) : 1;
	}
	for (i = 0; i < n; i++) {
		for (j = 0; j < 8 && strcmp(cares[j].port, ports[i]); j++)
			;
		if (j == 8)
			for (j = 0; j < 7 && cares[j].port[0]; j++)
				;
		if (strcmp(cares[j].port, ports[i])) {
			memset(&cares[j], 0, sizeof cares[j]);
			strcpy(cares[j].port, ports[i]);
		}
		cares[j].seen = 1;
	}
	for (j = 0; j < 8; j++) {
		struct care *c = &cares[j];

		if (!c->port[0])
			continue;
		if (standby && !was_standby) {
			c->next = now + CARE_CHECK_MS / speed;
			c->tries = c->checked = c->silent = 0;
			care_awake(c->port);
		}
		if (c->seen) {
			if (c->reported) {
				history("USB %s: the adapter is back after %d s", c->port, (int)((now - c->gone) / 1000));
				care_awake(c->port);
				c->next = now + CARE_CHECK_MS / speed;
			}
			c->seen = c->reported = c->tries = 0;
			c->gone = 0;
			for (i = 0; i < n_waiting && strcmp(waiting[i], c->port); i++)
				;
			if (standby && i < n_waiting && now >= c->next) {
				c->next = now + CARE_CHECK_MS / speed;
				care_check(c);
			}
			continue;
		}
		if (!c->gone)
			c->gone = now;
		if (now - c->gone < CARE_GONE_MS)
			continue;
		if (!c->reported) {
			c->reported = 1;
			c->next = now;
			history("USB %s: the adapter is gone, TV is %s", c->port, tv_state[0] ? tv_state : "in an unknown state");
		}
		if (standby && now >= c->next) {
			c->next = now + CARE_POWER_MS / speed;
			care_power(c);
		}
	}
	was_standby = standby;
}

static void scan(void)
{
	struct dirent **ents;
	struct usbdev u;
	char path[PATH_MAX];
	int n, i, fd, n_waiting = 0, n_ports = 0;
	char waiting[8][32], ports[8][32];

	n = scandir("/sys/bus/usb/devices", &ents, is_usb_dir, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		snprintf(path, sizeof path, "/sys/bus/usb/devices/%s", ents[i]->d_name);
		if (!read_usbdev(path, &u) && is_ours(&u)) {
			adapter_log(&u);
			if (n_ports < 8)
				snprintf(ports[n_ports++], sizeof ports[0], "%s", u.port);
			if (opt_dinput && !port_active(u.port))
				repair(&u);
		}
		if (!read_usbdev(path, &u) && is_ours(&u) && !port_active(u.port) && is_waiting(&u)) {
			idle_before(u.port, 1);
			if (n_waiting < 8)
				snprintf(waiting[n_waiting++], sizeof waiting[0], "%s", u.port);
		}
		if (read_usbdev(path, &u) || u.ifnum < 0 || !is_ours(&u) || is_idle(&u) ||
		    port_active(u.port) || retry_after(&u, 0) > now_ms())
			continue;
		attach(&u, -1, NULL);
		if (!port_active(u.port))
			retry_after(&u, 1);
	}
	if (n >= 0)
		free(ents);
	wake_update(waiting, n_waiting);
	care(ports, n_ports, waiting, n_waiting);
	if (!opt_dinput)
		return;
	n = scandir("/sys/class/input", &ents, is_event, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		if (event_usbdev(ents[i]->d_name, &u) || u.ifnum >= 0 || !is_ours(&u) ||
		    port_active(u.port) || retry_after(&u, 0) > now_ms() ||
		    (is_idle(&u) && !idle_in_use(&u, ents[i]->d_name)))
			continue;
		if ((fd = open_gamepad(ents[i]->d_name)) < 0)
			continue;
		attach(&u, fd, ents[i]->d_name);
		if (!port_active(u.port))
			retry_after(&u, 1);
	}
	if (n >= 0)
		free(ents);
}

static int open_uevents(void)
{
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);

	if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/* ------------------------------------------------------------------ main loop */

/* Wakes poll() up, also when the signal came just before it. */
static int wake_pipe[2] = { -1, -1 };

static void on_signal(int sig)
{
	int e = errno;

	if (sig == SIGHUP)
		reloading = 1;
	else if (sig == SIGUSR1)
		quiet = 1;
	else
		stopping = 1;
	if (write(wake_pipe[1], "", 1) < 0) {
		/* full: it wakes up anyway */
	}
	errno = e;
}

static void reload(void);

/* ------------------------------------------------------------------ what the TV reports */

/* state is keyboard_open or home_open */
static void set_open(int *state, int open, const char *what)
{
	int i;

	if (open == *state)
		return;
	*state = open;
	logmsg("the TV's %s is %s", what, open ? "open" : "closed");
	for (i = 0; i < MAX_PADS; i++) {
		pads[i].remote_toggled = 0;
		if (pads[i].ufd >= 0)
			pad_flush(&pads[i]);
	}
}

/* "currentWidget":{"focus":true or false,...}, or NULL when there are no reports any more */
static int keyboard_line(const char *s)
{
	const char *f = s ? strstr(s, "\"focus\":") : NULL;

	if (s && !f)
		return 0;
	set_open(&keyboard_open, f && !strncmp(f + 8, "true", 4), "keyboard");
	return 1;
}

/* A keyboard that reads the controller itself, such as TV Keyboard, connects to this while it is open.
 * The TV's own reports would come up to 30 s late, and a connection ends with the program, too. */
#define KEYBOARD_SOCKET "/tmp/8bitdo-driver.keyboard"
#define MAX_READERS 4
static int reader_listen = -1, reader_fds[MAX_READERS];

static void readers_start(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = KEYBOARD_SOCKET };
	int i;

	for (i = 0; i < MAX_READERS; i++)
		reader_fds[i] = -1;
	unlink(KEYBOARD_SOCKET);
	reader_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (reader_listen < 0 || bind(reader_listen, (struct sockaddr *)&a, sizeof a) || listen(reader_listen, 4)) {
		logmsg("keyboards cannot ask for the controller: %s", strerror(errno));
		if (reader_listen >= 0)
			close(reader_listen);
		reader_listen = -1;
	}
}

static void readers_update(void)
{
	char junk[64];
	int i, n = 0, fd, r;

	for (i = 0; i < MAX_READERS; i++) {
		if (reader_fds[i] < 0)
			continue;
		while ((r = read(reader_fds[i], junk, sizeof junk)) > 0)
			;
		if (!r || (errno != EAGAIN && errno != EINTR)) {
			close(reader_fds[i]);
			reader_fds[i] = -1;
		}
	}
	while (reader_listen >= 0 && (fd = accept4(reader_listen, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
		for (i = 0; i < MAX_READERS && reader_fds[i] >= 0; i++)
			;
		if (i < MAX_READERS)
			reader_fds[i] = fd;
		else
			close(fd);
	}
	for (i = 0; i < MAX_READERS; i++)
		n += reader_fds[i] >= 0;
	if (!n != !readers)
		logmsg("a keyboard that reads the controller is %s", n ? "open" : "closed");
	readers = n;
	for (i = 0; i < MAX_PADS; i++)
		if (pads[i].ufd >= 0)
			pad_flush(&pads[i]);
}

static char front_app[128], home_app[128];      /* home_app: the one chosen instead of LG's */

/* test_input() marks when it runs, with a time in the future while it waits. */
static int test_running(void)
{
	struct stat st;
	struct timespec t;
	int64_t age;

	if (stat(TEST_FILE, &st))
		return 0;
	clock_gettime(CLOCK_REALTIME, &t);
	age = (t.tv_sec - st.st_mtim.tv_sec) * 1000LL + (t.tv_nsec - st.st_mtim.tv_nsec) / 1000000;
	return age < 1500 && age > -5000;
}

/* ---- Does an app take a controller? Its files tell: whatever reads one has to name it. */
enum { APP_UNKNOWN, APP_PAD, APP_REMOTE };
static const char *const APP_DIRS[] = { "/media/developer/apps/usr/palm/applications",
	"/media/cryptofs/apps/usr/palm/applications", "/usr/palm/applications", "/mnt/otncabi/usr/palm/applications",
	"/mnt/otycabi/usr/palm/applications", "/media/system/apps/usr/palm/applications" };
static struct look {
	char app[128];
	time_t changed;         /* its appinfo.json */
	int verdict;
} looks[64];
static int n_looks, look_fd = -1, look_slot;

/* What the scan of an app's files has come across. */
static int saw_pad, saw_unreadable;
static long long code_size;
static int native_app;

static int ends_with(const char *s, const char *end)
{
	size_t n = strlen(s), m = strlen(end);
	return n >= m && !strcasecmp(s + n - m, end);
}

static int look_file(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	static const char *const NATIVE[] = { "gamepad", "gamecontroller", "joystick", "/dev/input", "libsdl", "sdl_init",
		"libinput", NULL };
	static const char *const WEB[] = { "getgamepads", "gamepadconnected", NULL };
	static char b[65536 + 32];
	const char *const *w, *name = path + ftw->base;
	int fd, n, i, keep = 0;

	if (type != FTW_F)
		return 0;
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
		saw_unreadable = 1;
		return 0;
	}
	if ((ends_with(name, ".js") || ends_with(name, ".html") || ends_with(name, ".htm")) &&
	    strncasecmp(name, "webOSTV", 7))
		code_size += st->st_size;
	while ((n = read(fd, b + keep, 65536)) > 0) {
		n += keep;
		for (i = keep; i < n; i++)
			if (b[i] >= 'A' && b[i] <= 'Z')
				b[i] += 'a' - 'A';
		for (w = native_app ? NATIVE : WEB; *w; w++)
			if (memmem(b, n, *w, strlen(*w))) {
				saw_pad = 1;
				close(fd);
				return 1;
			}
		keep = n < 31 ? n : 31;         /* a word may be cut in two */
		memmove(b, b + n - keep, keep);
	}
	if (n < 0)
		saw_unreadable = 1;
	close(fd);
	return 0;
}

static int json_string(const char *json, const char *key, char *out, size_t len)
{
	char k[32];
	const char *s;
	size_t n = 0;

	snprintf(k, sizeof k, "\"%s\"", key);
	if (!(s = strstr(json, k)))
		return 0;
	s += strlen(k);
	s += strspn(s, " \t\r\n:");
	if (*s++ != '"')
		return 0;
	for (; *s && *s != '"' && n < len - 1; s++)
		if (*s != '\\')
			out[n++] = *s;
	out[n] = 0;
	return 1;
}

static int read_all(const char *path, char *b, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC), n = 0, r;

	if (fd < 0)
		return 0;
	while ((size_t)n < len - 1 && (r = read(fd, b + n, len - 1 - n)) > 0)
		n += r;
	close(fd);
	b[n] = 0;
	return 1;
}

static int look_at_app(const char *dir, const char **why)
{
	static char b[65536];
	char path[PATH_MAX], main[512], type[32] = "";

	snprintf(path, sizeof path, "%s/appinfo.json", dir);
	if (!read_all(path, b, sizeof b) || !json_string(b, "main", main, sizeof main)) {
		*why = "its description cannot be read";
		return APP_UNKNOWN;
	}
	json_string(b, "type", type, sizeof type);
	native_app = !strncmp(type, "native", 6);
	*why = "it comes from the internet";
	if (strstr(main, "://"))
		return APP_UNKNOWN;
	snprintf(path, sizeof path, "%s/%s", dir, main);
	if (!read_all(path, b, sizeof b)) {
		*why = "its files cannot be read";
		return APP_UNKNOWN;
	}
	if (native_app && memcmp(b, "\177ELF", 4) && memcmp(b, "#!", 2)) {
		*why = "its program is not readable";   /* encrypted */
		return APP_UNKNOWN;
	}
	if (!native_app && (strcasestr(b, "src=\"http") || strcasestr(b, "src='http") || strcasestr(b, "src=\"//") ||
			    strcasestr(b, "url=http")))
		return APP_UNKNOWN;
	nftw(dir, look_file, 16, FTW_PHYS);
	if (saw_pad) {
		*why = "it has support for one";
		return APP_PAD;
	}
	if (!native_app && code_size < 20000)   /* hardly more than a link to a web site */
		return APP_UNKNOWN;
	if (saw_unreadable) {
		*why = "some of its files cannot be read";
		return APP_UNKNOWN;
	}
	*why = "it has no support for one";
	return APP_REMOTE;
}

static int find_app(const char *app, char *dir, size_t len, time_t *changed)
{
	char path[PATH_MAX];
	struct stat st;
	size_t i;

	if (app[0] == '.' || strchr(app, '/'))
		return 0;
	for (i = 0; i < sizeof APP_DIRS / sizeof *APP_DIRS; i++) {
		snprintf(dir, len, "%s/%s", APP_DIRS[i], app);
		snprintf(path, sizeof path, "%.3000s/appinfo.json", dir);
		if (!stat(path, &st)) {
			*changed = st.st_mtime;
			return 1;
		}
	}
	return 0;
}

/* What is known about the app in front. Looking at its files takes a moment, so a child does it. */
static int app_verdict(const char *app)
{
	static const char *const WHAT[] = { "cannot tell whether it takes a controller", "takes a controller",
		"takes no controller" };
	char dir[256];
	const char *why;
	time_t changed;
	int i, p[2];
	pid_t pid;

	if (!find_app(app, dir, sizeof dir, &changed))
		return APP_UNKNOWN;
	for (i = 0; i < n_looks && strcmp(looks[i].app, app); i++)
		;
	if (i < n_looks && looks[i].changed == changed)
		return looks[i].verdict;
	if (look_fd >= 0)
		return APP_UNKNOWN;             /* when the other one is done */
	if (i == 64)
		i = n_looks = 0;
	if (pipe(p))
		return APP_UNKNOWN;
	if ((pid = fork()) < 0) {
		close(p[0]);
		close(p[1]);
		return APP_UNKNOWN;
	}
	if (!pid) {
		char c;
		close(p[0]);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		alarm(30);
		nice(10);
		c = look_at_app(dir, &why);
		logmsg("%s: %s, %s", app, WHAT[(int)c], why);
		if (write(p[1], &c, 1) != 1)
			_exit(1);
		_exit(0);
	}
	close(p[1]);
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	look_fd = p[0];
	look_slot = i;
	if (i == n_looks)
		n_looks++;
	snprintf(looks[i].app, sizeof looks[i].app, "%s", app);
	looks[i].changed = changed;
	looks[i].verdict = APP_UNKNOWN;
	return APP_UNKNOWN;
}

static void home_update(void);

static void look_read(void)
{
	char c;
	int n = read(look_fd, &c, 1);

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	close(look_fd);
	look_fd = -1;
	if (n == 1)
		looks[look_slot].verdict = c;
	home_update();
}

/* Does the user want the remote in the app in front? Home and the driver's own app have rules of their own. */
static int wants_remote(void)
{
	int i;

	if (!front_app[0] || !strcmp(front_app, OWN_APP) || !strcmp(front_app, home_app) ||
	    !strcmp(front_app, "com.webos.app.home"))
		return 0;
	for (i = 0; i < n_remote_apps; i++)
		if (!strcmp(remote_apps[i].id, front_app))
			return remote_apps[i].remote;
	return opt_remote_all || (opt_remote_auto && app_verdict(front_app) == APP_REMOTE);
}

static void home_update(void)
{
	set_open(&chosen_open, wants_remote(), "app that gets the remote");
	set_open(&home_open, opt_home_remote && front_app[0] && (!strcmp(front_app, home_app) ||
		 !strcmp(front_app, "com.webos.app.home")), "Home screen");
	set_open(&app_open, identity->vendor == 0x057e && !strcmp(front_app, OWN_APP) && !test_running(),
		 "app for this driver");
}

/* "appId":"the app in front" */
static int front_line(const char *s)
{
	const char *f = s ? strstr(s, "\"appId\":\"") : NULL;

	char was[sizeof front_app];
	int i;

	strcpy(was, front_app);
	front_app[0] = 0;
	if (f)
		sscanf(f + 9, "%127[^\"]", front_app);
	for (i = 0; i < MAX_PADS && strcmp(was, front_app); i++)
		pads[i].remote_toggled = 0;     /* that was for the other app */
	home_update();
	return !s || f;
}

/* "defaultApps":{"home":"the app that is Home",...} */
static int home_line(const char *s)
{
	const char *f = s ? strstr(s, "\"defaultApps\":") : NULL;

	if (f && (f = strstr(f, "\"home\":\"")))
		sscanf(f + 8, "%127[^\"]", home_app);
	home_update();
	return 1;
}

/* "state":"Active", "Active Standby", "Suspend", "Screen Off", ...; with "processing" on the way
 * from one to another. Spaces are gone already. */
static int watch_again;         /* the TV was off: its services may have forgotten the driver */

static int power_line(const char *s)
{
	const char *f = s ? strstr(s, "\"state\":\"") : NULL;
	char was[sizeof tv_state];

	if (s && !f)
		return 0;
	strcpy(was, tv_state);
	tv_state[0] = 0;
	tv_changing = f && strstr(s, "\"processing\":");
	if (f)
		sscanf(f + 9, "%31[^\"]", tv_state);
	if (!strcmp(tv_state, "Active"))
		power_on_check_at = 0;          /* it is on, whatever comes next */
	if (strcmp(was, tv_state) && tv_state[0]) {
		if (strcmp(tv_state, "ScreenSaver") && strcmp(was, "ScreenSaver"))
			history("the TV's power state is %s", tv_state);
		else
			logmsg("the TV's power state is %s", tv_state);
		if (was[0] && !strcmp(tv_state, "Active"))
			watch_again = 1;
	}
	return 1;
}

static struct watch {
	const char *call, *args;
	int (*line)(const char *s);
	int fd;
	pid_t pid;
	int64_t retry;
	size_t len;
	int complained, tries;
	char buf[4096];
} watches[] = {
	{ .call = "com.webos.service.ime/registerRemoteKeyboard", .args = "{\"subscribe\":true}",
	  .line = keyboard_line, .fd = -1 },
	{ .call = "com.webos.applicationManager/getForegroundAppInfo", .args = "{\"subscribe\":true}",
	  .line = front_line, .fd = -1 },
	{ .call = "com.webos.settingsservice/getSystemSettings",
	  .args = "{\"category\":\"general\",\"keys\":[\"defaultApps\"],\"subscribe\":true}",
	  .line = home_line, .fd = -1 },
	{ .call = "com.webos.service.tvpower/power/getPowerState", .args = "{\"subscribe\":true}",
	  .line = power_line, .fd = -1 },
};
#define N_WATCHES 4

static int watch_wanted(const struct watch *w)
{
	if (w->line == keyboard_line)
		return opt_keyboard;
	if (w->line == power_line)
		return 1;
	if (w->line == front_line && (identity->vendor == 0x057e || n_remote_apps || opt_remote_all || opt_remote_auto))
		return 1;
	return opt_home_remote || opt_remote_all || opt_remote_auto;      /* which app is Home */
}

static void watch_stop(struct watch *w)
{
	if (w->fd < 0)
		return;
	close(w->fd);
	kill(w->pid, SIGTERM);
	w->fd = -1;
	w->len = 0;
	w->line(NULL);
}

/* A terminal instead of a pipe, so that luna-send does not hold back its output, and so that it
 * ends together with the driver. */
static void watch_start(struct watch *w)
{
	w->retry = now_ms() + (w->tries++ < 30 ? 3000 : 30000);        /* often while the TV starts */
	w->pid = forkpty(&w->fd, NULL, NULL, NULL);
	if (w->pid < 0) {
		if (!w->complained++)
			logmsg("cannot watch the TV's state: %s", strerror(errno));
		w->fd = -1;
		return;
	}
	if (!w->pid) {
		signal(SIGCHLD, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		execl("/bin/sh", "sh", "-c", "PATH=$PATH:/usr/bin:/usr/sbin:/bin\n"
		      "exec luna-send -i \"luna://$1\" \"$2\"", "watch", w->call, w->args, (char *)NULL);
		_exit(127);
	}
	fcntl(w->fd, F_SETFD, FD_CLOEXEC);
	fcntl(w->fd, F_SETFL, O_NONBLOCK);
}

/* Each message is one line. */
static void watch_read(struct watch *w)
{
	char b[512];
	int n, i;

	while ((n = read(w->fd, b, sizeof b)) > 0) {
		for (i = 0; i < n; i++) {
			if (b[i] != '\n') {
				if (b[i] != ' ' && b[i] != '\r' && b[i] != '\\' && w->len < sizeof w->buf - 1)
					w->buf[w->len++] = b[i];
				continue;
			}
			w->buf[w->len] = 0;
			w->len = 0;
			if (w->line(w->buf))
				continue;
			if (w->complained++ < 5)
				logmsg("%s: %.200s", w->call, w->buf);
			if (strstr(w->buf, "\"returnValue\":false")) {
				watch_stop(w);  /* the service went away; ask again later */
				return;
			}
		}
	}
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	watch_stop(w);
}

/* After the TV was off. */
static void watch_renew(void)
{
	int i;

	for (i = 0; i < N_WATCHES; i++) {
		if (watches[i].line == power_line && !strcmp(tv_state, "Active"))
			continue;       /* it just told */
		watch_stop(&watches[i]);
		watches[i].retry = now_ms() + 1000;
	}
}

/* ------------------------------------------------------------------ TV power */

/* Called all the time. Steps scheduled by attach() and detach() are due after a moment, so that a
 * change that is already under way, by the remote for example, is not turned around. */
static void power_timers(int64_t now)
{
	struct timespec t;
	static int64_t asleep = -1;
	int64_t gap;

	/* the clocks differ by the time the whole TV was suspended */
	clock_gettime(CLOCK_BOOTTIME, &t);
	gap = t.tv_sec * 1000LL + t.tv_nsec / 1000000 - now_ms();
	if (asleep >= 0 && gap - asleep > 2000) {
		int slept = (gap - asleep) / 1000;
		char irq[16] = "unknown";
		sysread("/sys/power", "pm_wakeup_irq", irq, sizeof irq);
		history("the TV was suspended for %d s, the adapter %s wake it, woken by interrupt %s", slept,
		       n_wakers ? "could" : "could not", irq);
		luna("com.webos.service.tvpower/power/getPowerOnReason", "{}");
		resumed_at = now;
		watch_again = 1;
		/* what is left of the adapters' connections may be dead without saying so */
		for (int i = 0; i < MAX_PADS; i++) {
			if (pads[i].usb < 0 && pads[i].evdev < 0)
				continue;
			pads[i].home_down = 0;
			pads[i].home_since = 0;
			pads[i].dead = 1;
		}
		if (power_on_at)
			power_on_at = now;      /* before it goes back to sleep */
		if (n_wakers && slept < 10 && ++short_sleeps == 3)
			logmsg("the TV does not stay asleep while the adapter may wake it");
	}
	asleep = gap;

	if (power_release && now >= power_release) {
		power_release = 0;
		remote_send(1u << RC_POWER, 0);
	}
	if (power_on_at && now >= power_on_at) {
		power_on_at = 0;
		history("controller turned on, TV is %s%s", tv_state[0] ? tv_state : "in an unknown state",
		       tv_changing ? " (changing)" : "");
		if (turned_off_at && now - turned_off_at < 2 * RESTART_MS) {
			restart_until = now + RESTART_MS;
			restart_tries = RESTART_TRIES;
			restart_next = now;
		} else if (tv_changing && now < power_on_until) {
			power_on_at = now + 1000;       /* on its way to standby, or on already? */
		} else if (!strcmp(tv_state, "ScreenOff")) {
			luna("com.webos.service.tvpower/power/turnOnScreen", "{}");
		} else if (tv_standby() || !tv_state[0]) {
			/* unlike the power key, this can not turn it off */
			luna("com.webos.service.tvpower/power/powerOn", "{\"reason\":\"remoteKey\"}");
			power_on_check_at = now + 3000;
		}
	}
	if (restart_until && now >= restart_until)
		restart_until = 0;
	if (restart_until && restart_tries && now >= restart_next && tv_standby() && !tv_changing) {
		history("quick restart: turning the TV on, %s", tv_state);
		luna("com.webos.service.tvpower/power/powerOn", "{\"reason\":\"remoteKey\"}");
		restart_tries--;
		restart_next = now + 3000;
		restart_until = now + RESTART_MS;
	}
	if (power_on_check_at && now >= power_on_check_at) {
		power_on_check_at = 0;
		if (tv_standby() && !tv_changing) {
			logmsg("the TV is still in standby, trying the remote's power key");
			power_key();
		}
	}
	if (power_off_at && now >= power_off_at) {
		int i, used = 0;
		power_off_at = 0;
		for (i = 0; i < MAX_PADS; i++)
			used |= pads[i].usb >= 0 || pads[i].evdev >= 0;
		if (used || tv_standby()) {
			logmsg("the TV is left on: %s", used ? "a controller is in use" : "it is off already");
		} else {
			logmsg("controller turned off by hand, turning the TV off");
			turned_off_at = now;
			restart_until = 0;
			luna("com.webos.service.tvpower/power/powerOff", "{\"reason\":\"remoteKey\"}");
			power_check_at = now + 5000;
		}
	}
	if (power_check_at && now >= power_check_at) {
		power_check_at = 0;
		if (!strcmp(tv_state, "Active") && !tv_changing) {
			logmsg("the TV is still on, trying the remote's power key");
			power_key();
		}
	}
}

/* While the TV is in standby, note now and then for how long, to know afterwards when it lost power. */
#define STANDBY_NOTE_MS 600000
static void standby_note(int64_t now)
{
	static int64_t since, next;
	char path[256];
	int fd;

	if (!tv_standby()) {
		if (since && beside_options("standby", path, sizeof path))
			unlink(path);
		since = 0;
		return;
	}
	if (!since)
		since = now, next = now;
	if (now < next || !beside_options("standby", path, sizeof path))
		return;
	next = now + STANDBY_NOTE_MS;
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0)
		return;
	dprintf(fd, "%d\n", (int)((now - since) / 60000));
	close(fd);
}

static void note_start(void)
{
	char path[256], b[16] = "";
	struct timespec t;
	int fd;

	clock_gettime(CLOCK_BOOTTIME, &t);
	history("8bitdo-driver %s started, %ld s after the TV", VERSION, (long)t.tv_sec);
	if (!beside_options("standby", path, sizeof path) || (fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return;
	if (read(fd, b, sizeof b - 1) < 0) { }
	close(fd);
	unlink(path);
	if (t.tv_sec < 600)
		history("the TV had lost its power or restarted after %d to %d minutes of standby", atoi(b),
			atoi(b) + STANDBY_NOTE_MS / 60000);
}

static int run(void)
{
	int lock, uev, i;
	int64_t next_scan = 0;
	char junk[4096];

	lock = open("/tmp/8bitdo-driver.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	/* "status" holds the lock for a moment, and an old driver may still be on its way out */
	for (i = 0; lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) && i < 20; i++)
		usleep(100000);
	if (i == 20) {
		logmsg("already running");
		return 1;
	}
	for (i = 0; i < MAX_PADS; i++) {
		pads[i].player = i + 1;
		pads[i].ufd = pads[i].usb = pads[i].evdev = pads[i].raw = -1;
	ports_note();
	}
	if (!pipe(wake_pipe))
		for (i = 0; i < 2; i++) {
			fcntl(wake_pipe[i], F_SETFD, FD_CLOEXEC);
			fcntl(wake_pipe[i], F_SETFL, O_NONBLOCK);
		}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGUSR1, on_signal);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);       /* reap open_app() children automatically */
	uev = open_uevents();
	readers_start();
	note_start();

	while (!stopping) {
		struct pollfd pfd[3 + MAX_READERS + N_WATCHES + 3 * MAX_PADS];
		int64_t now = now_ms();
		int timeout = SCAN_MS, n;

		if (reloading) {
			reloading = 0;
			reload();
			next_scan = 0;
		}
		if (quiet) {
			quiet = 0;
			quiet_until = now + QUIET_MS;
		}
		if (now >= next_scan) {
			scan();
			next_scan = now_ms() + SCAN_MS;
		}
		for (i = 0; i < N_WATCHES; i++) {
			struct watch *w = &watches[i];
			if (!watch_wanted(w))
				watch_stop(w);
			else if (w->fd < 0 && now >= w->retry)
				watch_start(w);
			pfd[1 + 3 * MAX_PADS + i] = (struct pollfd){ .fd = w->fd, .events = POLLIN };
		}
		if (look_fd >= 0) {
			look_read();
			timeout = timeout < 100 ? timeout : 100;
		}
		power_timers(now);
		standby_note(now);
		if (identity->vendor == 0x057e && !strcmp(front_app, OWN_APP)) {
			home_update();          /* the controller test begins or ends */
			timeout = timeout < 100 ? timeout : 100;
		}
		if (power_off_at)
			timeout = 50;
		if (watch_again) {
			watch_again = 0;
			watch_renew();
			next_scan = 0;
			timeout = 200;
		}
		if (power_release)
			timeout = 50;
		pfd[0] = (struct pollfd){ .fd = uev, .events = POLLIN };
		for (i = 0; i < MAX_PADS; i++) {
			struct pad *p = &pads[i];
			now = now_ms();
			if (p->usb >= 0)
				xinput_timers(p, now);
			else if (p->raw >= 0 && !p->dead)
				raw_motors(p, now);
			if (p->dead)
				detach(p), p->dead = 0;
			if (p->swap) {
				swap_step(p, now);
				timeout = timeout < 50 ? timeout : 50;
			}
			if (p->ufd >= 0 && p->expires && now >= p->expires)
				pad_destroy(p);
			if (p->remote_sent & RC_REPEATS) {
				remote_repeat(p, now);
				timeout = timeout < 20 ? timeout : 20;
			}
			if (p->guide_held || p->guide_sent) {
				pad_flush(p);
				timeout = timeout < 20 ? timeout : 20;
			}
			/* usbfs signals finished transfers with POLLOUT, a lost device with POLLHUP */
			pfd[1 + 3 * i] = (struct pollfd){ .fd = p->usb >= 0 ? p->usb : p->evdev,
							  .events = p->usb >= 0 ? POLLOUT : POLLIN };
			pfd[2 + 3 * i] = (struct pollfd){ .fd = p->ufd, .events = POLLIN };
			pfd[3 + 3 * i] = (struct pollfd){ .fd = p->raw, .events = POLLIN };
			if (p->usb >= 0 && (p->out.busy || p->in_retry))
				timeout = timeout < 100 ? timeout : 100;
			if (p->usb >= 0 || p->raw >= 0) {
				int j;
				for (j = 0; j < MAX_EFFECTS; j++)
					if (p->fx[j].ends > 0)
						timeout = timeout < 10 ? timeout : 10;
			}
		}
		pfd[1 + N_WATCHES + 3 * MAX_PADS] = (struct pollfd){ .fd = wake_pipe[0], .events = POLLIN };
		pfd[2 + N_WATCHES + 3 * MAX_PADS] = (struct pollfd){ .fd = reader_listen, .events = POLLIN };
		for (i = 0; i < MAX_READERS; i++)
			pfd[3 + N_WATCHES + 3 * MAX_PADS + i] = (struct pollfd){ .fd = reader_fds[i], .events = POLLIN };
		n = poll(pfd, 3 + MAX_READERS + N_WATCHES + 3 * MAX_PADS, timeout);
		while (read(wake_pipe[0], junk, sizeof junk) > 0)
			;
		if (n <= 0)
			continue;
		if (pfd[0].revents) {
			while (recv(uev, junk, sizeof junk, 0) > 0)
				;
			next_scan = 0;
		}
		for (i = 0; i <= MAX_READERS; i++)
			if (pfd[2 + N_WATCHES + 3 * MAX_PADS + i].revents) {
				readers_update();
				break;
			}
		for (i = 0; i < N_WATCHES; i++)
			if (pfd[1 + 3 * MAX_PADS + i].revents)
				watch_read(&watches[i]);
		for (i = 0; i < MAX_PADS; i++) {
			struct pad *p = &pads[i];
			if (pfd[1 + 3 * i].revents) {
				if (p->usb >= 0) {
					xinput_reap(p);
					if (pfd[1 + 3 * i].revents & (POLLHUP | POLLERR | POLLNVAL))
						p->dead = 1;
				} else if (p->evdev >= 0) {
					dinput_read(p);
				}
			}
			if (pfd[3 + 3 * i].revents && p->raw >= 0)
				raw_read(p);
			if (pfd[2 + 3 * i].revents & POLLIN)
				pad_requests(p);
		}
	}
	wake_forbid();
	if (reader_listen >= 0)
		unlink(KEYBOARD_SOCKET);
	for (i = 0; i < N_WATCHES; i++)
		watch_stop(&watches[i]);
	for (i = 0; i < MAX_PADS; i++) {
		detach(&pads[i]);
		pad_destroy(&pads[i]);
	}
	logmsg("stopped");
	return 0;
}

/* ------------------------------------------------------------------ probe */

static void probe_interfaces(const struct usbdev *u)
{
	char pat[PATH_MAX], drv[PATH_MAX], c[8], s[8], pr[8];
	struct dirent **ents;
	ssize_t len;
	int n, i;

	n = scandir(u->path, &ents, NULL, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		if (!strchr(ents[i]->d_name, ':'))
			continue;
		snprintf(pat, sizeof pat, "%.2000s/%s", u->path, ents[i]->d_name);
		if (sysread(pat, "bInterfaceClass", c, sizeof c))
			continue;
		sysread(pat, "bInterfaceSubClass", s, sizeof s);
		sysread(pat, "bInterfaceProtocol", pr, sizeof pr);
		strncat(pat, "/driver", sizeof pat - strlen(pat) - 1);
		len = readlink(pat, drv, sizeof drv - 1);
		drv[len > 0 ? len : 0] = 0;
		printf("      interface %s class %s/%s/%s driver %s\n", ents[i]->d_name, c, s, pr,
		       len > 0 ? strrchr(drv, '/') + 1 : "(none)");
	}
	if (n >= 0)
		free(ents);
}

static int probe(void)
{
	struct dirent **ents;
	struct utsname un;
	struct usbdev u;
	char path[PATH_MAX], b[256];
	int n, i, fd, found = 0, usable = 0;

	uname(&un);
	printf("8bitdo-driver %s (%d-bit)\nkernel   %s %s\n", VERSION, (int)sizeof(void *) * 8,
	       un.release, un.machine);
	printf("user     uid %d%s\n", (int)getuid(), getuid() ? "  <-- must be root" : "");
	fd = open_uinput(O_RDWR | O_NONBLOCK);
	printf("uinput   %s\n", fd >= 0 ? "ok" : strerror(errno));
	if (fd >= 0)
		close(fd);
	printf("usbfs    /dev/bus/usb %s\n", access("/dev/bus/usb", F_OK) ? "missing (will use mknod)" : "ok");
	printf("xpad     %s\n", access("/sys/bus/usb/drivers/xpad", F_OK) ? "not in this kernel" : "present");
	fd = open("/tmp/8bitdo-driver.lock", O_RDWR | O_CLOEXEC);
	printf("driver   %s\n", fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) ? "running" : "not running");
	if (fd >= 0)
		close(fd);

	printf("\nUSB devices:\n");
	n = scandir("/sys/bus/usb/devices", &ents, is_usb_dir, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		const char *verdict;
		snprintf(path, sizeof path, "/sys/bus/usb/devices/%s", ents[i]->d_name);
		if (read_usbdev(path, &u))
			continue;
		if (is_ours(&u)) {
			found = 1;
			if (is_idle(&u) && in_use(&u))
				verdict = "8BitDo adapter in HID (D-input) mode: in use by the driver", usable = 1;
			else if (is_idle(&u))
				verdict = "8BitDo adapter, IDLE: no controller connected to it";
			else if (u.ifnum >= 0)
				verdict = "8BitDo adapter in X-input mode: supported", usable = 1;
			else if (u.hid)
				verdict = "8BitDo adapter in HID (D-input) mode: supported if listed as a gamepad below",
				usable = 1;
			else
				verdict = "8BitDo adapter in an unsupported mode: switch the controller to X-input";
		} else if (u.ifnum >= 0) {
			verdict = "Xbox 360-type pad from another vendor: ignored unless --id is given";
		} else {
			verdict = "ignored";
		}
		printf("  %-8s %04x:%04x \"%s\" \"%s\"\n      -> %s\n", u.port, u.vid, u.pid, u.maker,
		       u.product, verdict);
		if (u.ifnum >= 0)
			printf("      endpoints in %02x out %02x\n", u.ep_in, u.ep_out);
		probe_interfaces(&u);
	}
	if (n >= 0)
		free(ents);

	printf("\nGamepads the TV's apps can see:\n");
	n = scandir("/sys/class/input", &ents, is_event, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		if ((fd = open_gamepad(ents[i]->d_name)) < 0)
			continue;
		close(fd);
		snprintf(path, sizeof path, "/sys/class/input/%s/device", ents[i]->d_name);
		sysread(path, "name", b, sizeof b);
		printf("  %s \"%s\"", ents[i]->d_name, b);
		sysread(path, "phys", b, sizeof b);
		printf(" %s%s\n", b, strstr(b, "8bitdo-driver") ? "  <-- created by this driver" : "");
	}
	if (n >= 0)
		free(ents);

	printf("\nResult: %s\n",
	       !found ? "no 8BitDo adapter found on USB" :
	       usable ? "a usable adapter is plugged in" : "adapter found, but not usable in its current state");
	return !usable;
}

/* A JSON string; USB product names can contain anything. */
static void json_str(const char *s)
{
	putchar('"');
	for (; *s; s++)
		if ((unsigned char)*s >= 0x20 && (unsigned char)*s < 0x7f && *s != '"' && *s != '\\')
			putchar(*s);
	putchar('"');
}

/* What the settings app shows, as one line of JSON. */
static int status(void)
{
	struct dirent **ents;
	struct usbdev u;
	char path[PATH_MAX];
	int fd, n, i, count = 0;

	fd = open("/tmp/8bitdo-driver.lock", O_RDWR | O_CLOEXEC);
	printf("{\"version\":\"%s\",\"running\":%s,\"adapters\":[", VERSION,
	       fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) ? "true" : "false");
	if (fd >= 0)
		close(fd);
	n = scandir("/sys/bus/usb/devices", &ents, is_usb_dir, versionsort);
	for (i = 0; i < n; free(ents[i++])) {
		snprintf(path, sizeof path, "/sys/bus/usb/devices/%s", ents[i]->d_name);
		if (read_usbdev(path, &u) || !is_ours(&u))
			continue;
		printf("%s{\"port\":", count++ ? "," : "");
		json_str(u.port);
		printf(",\"id\":\"%04x:%04x\",\"product\":", u.vid, u.pid);
		json_str(u.product);
		printf(",\"state\":\"%s\"}", adapter_state(&u));
	}
	if (n >= 0)
		free(ents);
	/* the extra button pressed last, and a count that tells a new press from an old one */
	char extra[16] = "";
	unsigned presses = 0;
	FILE *f = fopen(EXTRA_FILE, "r");
	if (f) {
		if (fscanf(f, "%15s %u", extra, &presses) != 2)
			extra[0] = 0;
		fclose(f);
	}
	printf("],\"extra\":");
	json_str(extra);
	printf(",\"extraCount\":%u}\n", presses);
	return 0;
}

/* ------------------------------------------------------------------ controller test */

/* Open the virtual pads of the running driver. */
static int open_pads(int *fds, int max)
{
	struct dirent **ents;
	char path[PATH_MAX], phys[64];
	int n = scandir("/sys/class/input", &ents, is_event, versionsort), i, fd, count = 0;

	for (i = 0; i < n; free(ents[i++])) {
		if (count == max)
			continue;
		snprintf(path, sizeof path, "/sys/class/input/%s", ents[i]->d_name);
		dev_t dev = sysdev(path);
		snprintf(path, sizeof path, "/dev/input/%s", ents[i]->d_name);
		fd = open_node(path, dev, ents[i]->d_name, O_RDWR | O_NONBLOCK);
		if (fd < 0)
			continue;
		memset(phys, 0, sizeof phys);
		if (ioctl(fd, EVIOCGPHYS(sizeof phys - 1), phys) < 0 || strcmp(phys, "8bitdo-driver/input0"))
			close(fd);
		else
			fds[count++] = fd;
	}
	if (n >= 0)
		free(ents);
	return count;
}

static int has_rumble(int fd)
{
	uint8_t ff[FF_CNT / 8 + 1] = { 0 };

	return ioctl(fd, EVIOCGBIT(EV_FF, sizeof ff), ff) >= 0 && BIT(ff, FF_RUMBLE);
}

/* An axis in percent: -100..100 for sticks and D-pad, 0..100 for triggers. */
static int percent(int fd, int a)
{
	struct input_absinfo i;
	double mid, half;

	if (ioctl(fd, EVIOCGABS(AXES[a - A_X]), &i) || i.maximum <= i.minimum)
		return 0;
	if (a == A_Z || a == A_RZ)
		return i.value * 100 / i.maximum;
	mid = (i.maximum + (double)i.minimum + 1) / 2;       /* 0..255 rests at 128 */
	half = i.value > mid ? i.maximum - mid : mid - i.minimum;
	return a >= A_HX ? i.value * 100 : (int)((i.value - mid) * 100 / half);
}

/* Steps of 5, so that a stick's noise does not count as a change. */
static int steady(int v)
{
	return (v + (v < 0 ? -2 : 2)) / 5 * 5;
}

/* What apps get from one pad, with buttons in the order of the web's Gamepad API. */
static int describe_pad(int fd, char *b, size_t len)
{
	static const int order[] = { K_A, K_B, K_X, K_Y, K_TL, K_TR, A_Z, A_RZ, K_SELECT, K_START,
				     K_THUMBL, K_THUMBR, -1, -2, -3, -4, K_MODE };
	uint8_t keys[KEY_CNT / 8 + 1] = { 0 };
	struct input_id id = { 0 };
	int i, v, n;

	ioctl(fd, EVIOCGID, &id);
	for (i = 0; i < N_IDENTITIES; i++)
		if (IDENTITIES[i].product == id.product)
			identity = &IDENTITIES[i];
	ioctl(fd, EVIOCGKEY(sizeof keys), keys);
	n = snprintf(b, len, "{\"rumble\":%s,\"buttons\":[", has_rumble(fd) ? "true" : "false");
	for (i = 0; i < (int)(sizeof order / sizeof *order); i++) {
		int k = order[i];
		if (k < 0)
			v = percent(fd, k >= -2 ? A_HY : A_HX) == (k % 2 ? -100 : 100) ? 100 : 0;
		else if (k < A_X)
			v = BIT(keys, key_code(k)) * 100;
		else if (identity->trigger_max)
			v = percent(fd, k);
		else
			v = BIT(keys, k == A_Z ? BTN_TL2 : BTN_TR2) * 100;
		n += snprintf(b + n, len - n, "%s%d", i ? "," : "", v);
	}
	return n + snprintf(b + n, len - n, "],\"axes\":[%d,%d,%d,%d]}", steady(percent(fd, A_X)), steady(percent(fd, A_Y)),
			    steady(percent(fd, A_RX)), steady(percent(fd, A_RY)));
}

static void test_mark(int ms)
{
	struct timespec t[2];
	int fd = open(TEST_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);

	if (fd < 0)
		return;
	clock_gettime(CLOCK_REALTIME, &t[0]);
	t[0].tv_sec += ms / 1000;
	t[1] = t[0];
	futimens(fd, t);
	close(fd);
}

/* Print the state of the pads as JSON as soon as it is not the one with this key, or after a few
 * seconds. Called over and over, that shows input live. */
static int test_input(const char *key)
{
	int fds[MAX_PADS], count = open_pads(fds, MAX_PADS), i, n;
	int64_t end = now_ms() + 3000;
	char b[4096], now[16];

	test_mark(3000);
	for (;;) {
		uint32_t hash = 2166136261u;

		for (i = n = 0; i < count; i++) {
			if (i)
				b[n++] = ',';
			n += describe_pad(fds[i], b + n, sizeof b - n);
		}
		b[n] = 0;
		for (i = 0; i < n; i++)
			hash = (hash ^ (uint8_t)b[i]) * 16777619u;
		snprintf(now, sizeof now, "%08x", hash);
		if (strcmp(now, key) || now_ms() >= end)
			break;
		usleep(10000);
	}
	test_mark(0);
	printf("{\"key\":\"%s\",\"pads\":[%s]}\n", now, b);
	return 0;
}

/* Let every pad rumble, the way an app does. */
static int test_rumble(int strong, int weak)
{
	struct ff_effect fx = { .type = FF_RUMBLE, .replay = { .length = 600 },
		.u.rumble = { .strong_magnitude = strong * 65535 / 100, .weak_magnitude = weak * 65535 / 100 } };
	int fds[MAX_PADS], ids[MAX_PADS], count = open_pads(fds, MAX_PADS), i, played = 0;

	for (i = 0; i < count; i++) {
		struct input_event play = { .type = EV_FF, .value = 1 };

		ids[i] = fx.id = -1;
		if (!has_rumble(fds[i])) {
			fputs("rumble is not available\n", stderr);
			continue;
		}
		if (ioctl(fds[i], EVIOCSFF, &fx)) {
			fprintf(stderr, "rumble effect: %s\n", strerror(errno));
			continue;
		}
		ids[i] = fx.id;
		play.code = fx.id;
		played += write(fds[i], &play, sizeof play) == sizeof play;
	}
	if (!played) {
		if (!count)
			fputs("no controller connected\n", stderr);
		return 1;
	}
	usleep(650000);
	for (i = 0; i < count; i++)     /* uinput pads do not free them when they are closed */
		if (ids[i] >= 0)
			ioctl(fds[i], EVIOCRMFF, ids[i]);
	return 0;
}

static void usage(void)
{
	fputs("usage: 8bitdo-driver [run|probe|status|check|test|rumble] [options]\n"
	      "  run               run the driver in the foreground (default)\n"
	      "  probe             show what the TV sees, change nothing\n"
	      "  status            the same in brief, as JSON\n"
	      "  check             only check that the options are valid\n"
	      "  test KEY          print what apps get from the controllers, as JSON, once it is not the\n"
	      "                    state with this key any more\n"
	      "  rumble STRONG WEAK   let the controllers rumble (0-100 for each motor)\n"
	      "  --pad TYPE        controller to appear as: series (default), 360, dualsense, ds4, switch\n"
	      "  --swap-ab         swap A with B and X with Y, except buttons set with --map\n"
	      "  --deadzone N      ignore the inner N percent of the sticks (0-50)\n"
	      "  --rumble N        rumble strength in percent (0-100, 0 = off)\n"
	      "  -v, --verbose     log every input report\n"
	      "  --id VID:PID      also handle this USB device (hex; repeatable)\n"
	      "  --all             handle Xbox 360-type pads of every vendor\n"
	      "  --x360            same as --pad 360\n"
	      "  --guide ACTION    what a short press of the Guide (Xbox) button does. pass (default):\n"
	      "                    nothing special, home: open the TV's Home screen, app:ID: open that\n"
	      "                    app, button:NAME: act as that button (see --map), off: nothing\n"
	      "  --guide-hold ACTION  the same for a long press; pass sends it to the app in use\n"
	      "  --map FROM:TO     make button FROM act as TO; repeatable. Buttons: a b x y lb rb lt rt back\n"
	      "                    start guide l3 r3 up down left right. TO can also be none, or remote: switch\n"
	      "                    between controller and TV remote, or volup, voldown, mute. For an extra\n"
	      "                    button (L4, R4, paddle), FROM is the name the log shows when it is\n"
	      "                    pressed, e.g. x14.0, k132 or r10.0\n"
	      "  --home-button     same as --guide home\n"
	      "  --no-rumble       same as --rumble 0\n"
	      "  --power-on        turning a controller on turns the TV on, if its standby allows that\n"
	      "  --usb-wake        the same, and let the adapter wake a TV that is fully asleep\n"
	      "  --power-off       turning the controller off by holding Home turns the TV off\n"
	      "                    (holding Home and B leaves it on)\n"
	      "  --no-keyboard     do not act as the TV remote while the on-screen keyboard is open\n"
	      "  --no-home-remote  nor while the Home screen is open\n"
	      "  --no-remote-auto  nor in apps whose files show no support for controllers\n"
	      "  --remote-app ID   act as the TV remote in this app, too; repeatable\n"
	      "  --remote-all      act as the TV remote in every app\n"
	      "  --pad-app ID      except in this one; repeatable\n"
	      "  --no-dinput       leave adapters in D-input mode alone\n"
	      "  --version\n", stderr);
}

/* Parse a whole number in min..max. */
static int number(const char *s, int min, int max, int *out)
{
	char *end;
	long v = strtol(s, &end, 10);

	if (end == s || *end || v < min || v > max)
		return 0;
	*out = v;
	return 1;
}

static int set_identity(const char *id)
{
	int i;

	for (i = 0; i < N_IDENTITIES; i++)
		if (!strcmp(IDENTITIES[i].id, id)) {
			identity = &IDENTITIES[i];
			return 1;
		}
	return 0;
}

static int add_map(const char *s)
{
	const char *to = strchr(s, ':');
	unsigned byte, bit, code;
	int b, len = 0;
	struct source from;

	if (n_maps == MAX_MAPS || !to)
		return 0;
	if ((b = find_button(s, to - s)) >= 0)
		from = (struct source){ 'b', b };
	else if (sscanf(s, "x%2u.%1u%n", &byte, &bit, &len) == 2 && s + len == to && bit < 8 &&
		 SPARE_BIT(byte * 8 + bit))
		from = (struct source){ 'x', byte * 8 + bit };
	else if (sscanf(s, "r%2u.%1u%n", &byte, &bit, &len) == 2 && s + len == to &&
		 byte == RAW_POS / 8 && bit < 2)
		from = (struct source){ 'r', byte * 8 + bit };
	else if (sscanf(s, "k%3x%n", &code, &len) == 1 && s + len == to && code < KEY_CNT)
		from = (struct source){ 'k', code };
	else
		return 0;
	to++;
	maps[n_maps].to = find_button(to, strlen(to));
	if (!strcmp(to, "remote"))
		maps[n_maps].to = TO_REMOTE;
	else if (!strcmp(to, "volup"))
		maps[n_maps].to = TO_KEY;
	else if (!strcmp(to, "voldown"))
		maps[n_maps].to = TO_KEY - 1;
	else if (!strcmp(to, "mute"))
		maps[n_maps].to = TO_KEY - 2;
	else if (maps[n_maps].to < 0 && strcmp(to, "none"))
		return 0;
	maps[n_maps++].from = from;
	if (from.kind == 'b')
		remapped |= 1u << from.pos;
	return 1;
}

static int set_guide(struct guide *g, const char *s)
{
	if (!strcmp(s, "pass"))
		g->kind = GUIDE_PASS;
	else if (!strcmp(s, "home"))
		g->kind = GUIDE_HOME;
	else if (!strcmp(s, "off"))
		g->kind = GUIDE_OFF;
	else if (!strncmp(s, "button:", 7) && (g->button = find_button(s + 7, strlen(s + 7))) >= 0)
		g->kind = GUIDE_BUTTON;
	else if (!strncmp(s, "app:", 4) && s[4] && strlen(s + 4) < sizeof g->app &&
		 strspn(s + 4, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") == strlen(s + 4)) {
		g->kind = GUIDE_APP;
		strcpy(g->app, s + 4);
	} else
		return 0;
	return 1;
}

/* Set the options from scratch. Returns 0 if one is wrong. */
static int parse_options(int argc, char **argv)
{
	int i;

	verbose = opt_all = opt_swap = opt_deadzone = n_extra_ids = n_maps = 0;
	remapped = 0;
	opt_dinput = opt_keyboard = opt_home_remote = 1;
	n_remote_apps = opt_remote_all = 0;
	opt_remote_auto = 1;
	opt_power_on = opt_power_off = opt_usb_wake = 0;
	opt_rumble = 100;
	opt_guide.kind = opt_guide_hold.kind = GUIDE_PASS;
	identity = IDENTITIES;
	for (i = 0; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--pad") && i + 1 < argc && set_identity(argv[i + 1])) {
			i++;
		} else if (!strcmp(a, "--deadzone") && i + 1 < argc && number(argv[i + 1], 0, 50, &opt_deadzone)) {
			i++;
		} else if (!strcmp(a, "--rumble") && i + 1 < argc && number(argv[i + 1], 0, 100, &opt_rumble)) {
			i++;
		} else if (!strcmp(a, "--swap-ab")) {
			opt_swap = 1;
		} else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) {
			verbose = 1;
		} else if (!strcmp(a, "--all")) {
			opt_all = 1;
		} else if (!strcmp(a, "--home-button")) {
			opt_guide.kind = GUIDE_HOME;
		} else if (!strcmp(a, "--map") && i + 1 < argc && add_map(argv[i + 1])) {
			i++;
		} else if (!strcmp(a, "--guide") && i + 1 < argc && set_guide(&opt_guide, argv[i + 1])) {
			i++;
		} else if (!strcmp(a, "--guide-hold") && i + 1 < argc && set_guide(&opt_guide_hold, argv[i + 1])) {
			i++;
		} else if (!strcmp(a, "--x360")) {
			set_identity("360");
		} else if (!strcmp(a, "--no-rumble")) {
			opt_rumble = 0;
		} else if (!strcmp(a, "--no-dinput")) {
			opt_dinput = 0;
		} else if (!strcmp(a, "--power-on")) {
			opt_power_on = 1;
		} else if (!strcmp(a, "--usb-wake")) {
			opt_power_on = opt_usb_wake = 1;
		} else if (!strcmp(a, "--power-off")) {
			opt_power_off = 1;
		} else if (!strcmp(a, "--no-keyboard")) {
			opt_keyboard = 0;
		} else if (!strcmp(a, "--no-home-remote")) {
			opt_home_remote = 0;
		} else if (!strcmp(a, "--remote-all")) {
			opt_remote_all = 1;
		} else if (!strcmp(a, "--no-remote-auto")) {
			opt_remote_auto = 0;
		} else if ((!strcmp(a, "--remote-app") || !strcmp(a, "--pad-app")) && i + 1 < argc &&
			   n_remote_apps < MAX_REMOTE_APPS) {
			remote_apps[n_remote_apps].id = argv[++i];
			remote_apps[n_remote_apps++].remote = a[2] == 'r';
		} else if (!strcmp(a, "--id") && i + 1 < argc && n_extra_ids < MAX_EXTRA_IDS &&
			   sscanf(argv[i + 1], "%4x:%4x", &extra_ids[n_extra_ids].vid,
				  &extra_ids[n_extra_ids].pid) == 2) {
			n_extra_ids++;
			i++;
		} else {
			return 0;
		}
	}
	return 1;
}

/* SIGHUP: read the options again from the file named by $OPTIONS_FILE, without letting go of the
 * adapters. The virtual pads are only replaced if they have to look different. */
static void reload(void)
{
	static char buf[32768];         /* option values are not copied */
	const char *file = getenv("OPTIONS_FILE");
	int rumble = opt_rumble, fd = file ? open(file, O_RDONLY | O_CLOEXEC) : -1, argc = 0, i;
	char *argv[600], *t;
	ssize_t n;

	if (fd < 0)
		return;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	buf[n > 0 ? n : 0] = 0;
	for (t = strtok(buf, " \t\r\n"); t && argc < 600; t = strtok(NULL, " \t\r\n"))
		argv[argc++] = t;
	if (!parse_options(argc, argv))
		logmsg("invalid options in %s", file);
	for (i = 0; i < MAX_PADS; i++) {
		struct pad *p = &pads[i];

		p->mapped = 0;
		if (p->ufd < 0)         /* also one that is just being replaced */
			continue;
		if (p->swap != SWAP_RELEASE && identity == p->id && !opt_rumble == !rumble) {
			pad_flush(p);   /* what is held now gets its new meaning */
			continue;
		}
		if (p->expires) {       /* its controller is off */
			pad_destroy(p);
			continue;
		}
		p->swap = SWAP_RELEASE;
		p->swap_at = now_ms() + SWAP_RELEASE_MS;
		pad_flush(p);
	}
	logmsg("options changed");
	home_update();
}

int main(int argc, char **argv)
{
	const char *cmd = "run";
	int strong, weak;

	if (argc == 3 && !strcmp(argv[1], "test"))
		return test_input(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "rumble") && number(argv[2], 0, 100, &strong) &&
	    number(argv[3], 0, 100, &weak))
		return test_rumble(strong, weak);
	if (argc == 2 && !strcmp(argv[1], "--version")) {
		puts(VERSION);
		return 0;
	}
	if (argc > 1 && argv[1][0] != '-') {
		cmd = argv[1];
		argc--;
		argv++;
	}
	if (!parse_options(argc - 1, argv + 1)) {
		usage();
		return 2;
	}
	if (!strcmp(cmd, "run"))
		return run();
	if (!strcmp(cmd, "probe"))
		return probe();
	if (!strcmp(cmd, "status"))
		return status();
	if (!strcmp(cmd, "check"))
		return 0;
	usage();
	return 2;
}
