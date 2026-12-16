/*
 * kexec-init: PID 1 wrapper for the 602SO "Android 11 GSI loopback" kexec boot.
 *
 * Installed as /init in the custom ramdisk; the unmodified (or SELinux-patched)
 * stock Sony Oreo init is kept as /init.stock.
 *
 * Why a wrapper:  the stock init (Android 8.0) first-stage mounts the REAL
 * stock /system (DT fstab), loads the SELinux policy, then execv("/init") for
 * the second stage.  The second stage parses /init.rc, /system/etc/init and
 * /vendor/etc/init *before* any rc command can run, so a loopback /system
 * mounted from an rc file would be invisible to the rc parser.  This wrapper
 * therefore runs at the first->second stage hand-off (INIT_SECOND_STAGE set),
 * swaps /system for the GSI loop image, exposes the stock /system as
 * /stock_system (+ /vendor), and only then execs the stock init.
 *
 * Pass-through (no work done):
 *   - first invocation (INIT_SECOND_STAGE unset)  -> exec /init.stock
 *   - invoked as ueventd / watchdogd (via symlink) -> exec /init.stock
 *
 * Safety contract:
 *   - never opens any eMMC partition read-write except the (optionally
 *     dm-crypt wrapped) userdata partition holding the image files;
 *   - never opens/mounts boot, system, TA, modem, persist, ... read-write;
 *   - stock system is only ever mounted read-only or bind-mounted;
 *   - on any fatal error: log to /dev/kmsg (-> pstore) and reboot (normal
 *     RB_AUTOBOOT, i.e. back to stock Android).  It never formats anything.
 *
 * Config: /kexec-init.conf  (key=value lines, '#' comments)
 *   data_mode=dm|plain|sd|none     how to reach the partition holding rom_dir
 *   data_part=userdata             PARTNAME of the partition (dm/plain)
 *   data_dmtable=/kexec-userdata.dmtable   dm-crypt table line (dm mode)
 *   data_fstype=ext4
 *   sd_dev=mmcblk1p1               block device name under /sys/class/block (sd)
 *   rom_dir=kexec-rom              directory (relative to the stock data fs)
 *   system_img=system.img
 *   userdata_img=userdata.img      loop-backed /data for the GSI ('' = skip)
 *   stock_system_part=system       PARTNAME used if /system is not mounted yet
 *   vendor_bind=1                  bind stock /system/vendor onto /vendor
 *   on_fail=reboot|continue
 *   handoff=gsi|stock              gsi (default): exec /system/bin/init selinux_setup
 *                                  with /dev,/proc,/sys kept; stock: legacy /init.stock
 *   data_ro=0|1                    mount the data fs read-only (ext4: noload)
 *   sd_offset_fallback=0|1         whole-disk + MBR offset loop if sd_dev never appears
 *   deadman_sec=N                  child reboots to stock N s after start (0 = off)
 *   deadman_sysrq=1|0              dead-man uses sysrq 'b' before reboot() (0 for host tests)
 *   require_vendor=0|1             die if no vendor source is found (default 0)
 *   sd_wait_tries=200              200 x 200 ms = 40 s SD wait (host tests use less)
 *
 * Build: aarch64-linux-gnu-gcc -O2 -static -Wall -o kexec-init kexec-init.c
 * Env KEXEC_INIT_DRYRUN=1 prints the actions instead of performing them
 * (used for host-side validation only).
 */
/*
 * EW94 (2026-11-26) changes, summarised (see records/custom-rom/...lineage18-sd-kexec.md #57):
 *   - SD whole-disk diagnostics: when the whole disk (sd_dev minus "pN") is
 *     visible but the partition is not, read sector 0 (512 B), decode the MBR,
 *     try BLKRRPART, and record every stage with a monotonic timestamp.
 *   - optional fallback: if the partition never appears but sector 0 holds a
 *     valid MBR, mount the filesystem through a read-only loop device with the
 *     partition offset (sd_offset_fallback=1).
 *   - a compact history of all stages is kept in shared memory and emitted
 *     right after a deliberate "Unable to handle" freeze-arm line, so the
 *     boot_marker pmsg ring (frozen ~1050 B after the arm) keeps it for E12.
 *   - dead-man child (deadman_sec): reboots to stock if nothing else did.
 *   - handoff=gsi: keep /dev,/proc,/sys mounted, add the Android 11 first-stage
 *     nodes/mounts, overlay /vendor/etc/selinux from the ramdisk if present,
 *     drop CAP_SYS_BOOT from the bounding set (a fatal R init then exits ->
 *     kernel panic -> panic=5 normal restart, instead of "reboot bootloader"),
 *     and execv("/system/bin/init", "selinux_setup").
 *   - data_ro=1 mounts the SD filesystem read-only (noload).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/dm-ioctl.h>

#define CONF "/kexec-init.conf"
#define REAL_INIT "/init.stock"
#define GSI_INIT "/system/bin/init"
#define VENDOR_SE_OVERLAY "/kexec-vendor-selinux"
#ifndef CAP_SYS_BOOT
#define CAP_SYS_BOOT 22
#endif
#ifndef PR_CAPBSET_DROP
#define PR_CAPBSET_DROP 24
#endif

static int dryrun;
static int kmsg_fd = -1;

struct cfg {
	char data_mode[16];
	char data_part[64];
	char data_dmtable[128];
	char data_fstype[16];
	char sd_dev[64];
	char rom_dir[128];
	char system_img[64];
	char userdata_img[64];
	char stock_system_part[64];
	char on_fail[16];
	char handoff[16];
	int vendor_bind;
	int selinux_permissive;
	int data_ro;
	int sd_offset_fallback;
	int deadman_sec;
	int deadman_sysrq;
	int require_vendor;
	int sd_wait_tries;
};

/* ---- shared (MAP_SHARED) state, visible to the dead-man child ---- */
#define HIST_MAX 1600
struct shared {
	volatile int handed_off;   /* 1 once the freeze-arm/handoff summary was emitted */
	volatile int frozen_armed; /* 1 once we emitted an "Unable to handle" arm line */
	volatile int hlen;
	char hist[HIST_MAX];
};
static struct shared fallback_shared;
static struct shared *sh = &fallback_shared;
static long long t0_ms;

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void logk(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	n = snprintf(buf, sizeof(buf), "<6>kexec-init: ");
	va_start(ap, fmt);
	vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
	va_end(ap);
	strcat(buf, "\n");
	if (dryrun) {
		fputs(buf + 3, stderr);
		return;
	}
	if (kmsg_fd < 0) {
		const char *alt = getenv("KEXEC_INIT_KMSG"); /* host tests only */
		if (alt)
			kmsg_fd = open(alt, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
		else
			kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	}
	if (kmsg_fd >= 0)
		(void) !write(kmsg_fd, buf, strlen(buf));
}

/* Compact history token: "<ms-since-boot>:<text>;"  (ms from CLOCK_MONOTONIC) */
static void hist(const char *fmt, ...)
{
	char buf[200];
	va_list ap;
	int n, room;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	logk("H %lld:%s", now_ms(), buf);
	room = HIST_MAX - sh->hlen - 1;
	if (room <= 0)
		return;
	n = snprintf(sh->hist + sh->hlen, (size_t) room, "%lld:%s;", now_ms(), buf);
	if (n > 0)
		sh->hlen += (n < room) ? n : room - 1;
}

/* Emit the freeze-arm line followed by the history, in <=170-byte chunks.
 * boot_marker_log() arms on "Unable to handle" and freezes the 1280-byte ring
 * ~1050 bytes later, so everything emitted here (budget ~1000 B) survives. */
static void emit_summary(const char *kind, const char *msg, int pad_to_freeze)
{
	int off = 0, chunk = 0, emitted = 0;

	if (pad_to_freeze) {
		logk("Unable to handle kexec-init %s: %s", kind, msg);
		sh->frozen_armed = 1;
	} else {
		logk("kexec-init %s: %s", kind, msg);
	}
	emitted += 40 + (int) strlen(msg);
	while (off < sh->hlen && chunk < 12) {
		int len = sh->hlen - off;
		if (len > 170)
			len = 170;
		logk("KI%02d %.*s", chunk, len, sh->hist + off);
		emitted += len + 18;
		off += len;
		chunk++;
	}
	if (off < sh->hlen)
		logk("KI-TRUNC hlen=%d shown=%d", sh->hlen, off);
	while (pad_to_freeze && emitted < 1150) {
		logk("KI-PAD %s %s", kind, msg);
		emitted += 28 + (int) strlen(msg);
	}
}

/* Step trace: kmsg + append to <datamp>/<rom_dir>/stage1.log on the SD card
 * (path is set once the data fs is mounted rw; before that only kmsg). */
static char stage_log_path[320];

static void stage_log(const char *fmt, ...)
{
	char buf[400];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	logk("STAGE: %s", buf);
	if (!dryrun && stage_log_path[0]) {
		FILE *lf = fopen(stage_log_path, "a");
		if (lf) {
			fprintf(lf, "[stage] %s\n", buf);
			fflush(lf);
			fsync(fileno(lf));
			fclose(lf);
		}
	}
}

static int use_sysrq_reboot = 1;

static void trigger_warm_reboot(int use_sysrq)
{
	int fd;

	if (dryrun)
		return;
	if (use_sysrq) {
		fd = open("/proc/sys/kernel/sysrq", O_WRONLY | O_CLOEXEC);
		if (fd >= 0) {
			(void) !write(fd, "1", 1);
			close(fd);
		}
		fd = open("/proc/sysrq-trigger", O_WRONLY | O_CLOEXEC);
		if (fd >= 0) {
			(void) !write(fd, "b", 1);
			close(fd);
		}
	}
	reboot(RB_AUTOBOOT);
}

static void die(const char *fmt, ...)
{
	char buf[300];
	va_list ap;
	int saved = errno;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	{
		char blks[300] = "";
		size_t bl = 0;
		DIR *bd = opendir("/sys/class/block");
		if (bd) {
			struct dirent *be;
			while ((be = readdir(bd))) {
				if (be->d_name[0] == '.') continue;
				if (!strncmp(be->d_name, "ram", 3) || !strncmp(be->d_name, "loop", 4)) continue;
				bl += (size_t) snprintf(blks + bl, sizeof(blks) - bl, "%s ", be->d_name);
				if (bl >= sizeof(blks) - 20) break;
			}
			closedir(bd);
		}
		hist("FATAL e=%d blks=%s", saved, blks);
		emit_summary("FATAL", buf, 1);
	}
	if (dryrun)
		exit(3);
	sync();
	sleep(1);
	trigger_warm_reboot(use_sysrq_reboot);
	for (;;)
		sleep(60);
}

static void mkdir_p(const char *path)
{
	char tmp[256];
	size_t i;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (i = 1; tmp[i]; i++) {
		if (tmp[i] == '/') {
			tmp[i] = 0;
			if (!dryrun)
				mkdir(tmp, 0755);
			tmp[i] = '/';
		}
	}
	if (!dryrun)
		mkdir(tmp, 0755);
}

static int do_mount(const char *src, const char *tgt, const char *type,
		    unsigned long flags, const char *data)
{
	int r;

	logk("mount src=%s tgt=%s type=%s flags=0x%lx data=%s", src ? src : "-",
	     tgt, type ? type : "-", flags, data ? data : "-");
	if (dryrun)
		return 0;
	r = mount(src, tgt, type, flags, data);
	if (r)
		logk("mount %s -> %s failed: %s", src ? src : "-", tgt, strerror(errno));
	return r;
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = 0;
	return (int) n;
}

static void set_str(char *dst, size_t len, const char *v)
{
	snprintf(dst, len, "%s", v);
}

static void load_cfg(struct cfg *c)
{
	FILE *f;
	char line[512];
	const char *path = getenv("KEXEC_INIT_CONF") ? getenv("KEXEC_INIT_CONF") : CONF;

	memset(c, 0, sizeof(*c));
	set_str(c->data_mode, sizeof(c->data_mode), "dm");
	set_str(c->data_part, sizeof(c->data_part), "userdata");
	set_str(c->data_dmtable, sizeof(c->data_dmtable), "/kexec-userdata.dmtable");
	set_str(c->data_fstype, sizeof(c->data_fstype), "ext4");
	set_str(c->rom_dir, sizeof(c->rom_dir), "kexec-rom");
	set_str(c->system_img, sizeof(c->system_img), "system.img");
	set_str(c->userdata_img, sizeof(c->userdata_img), "userdata.img");
	set_str(c->stock_system_part, sizeof(c->stock_system_part), "system");
	set_str(c->on_fail, sizeof(c->on_fail), "reboot");
	set_str(c->handoff, sizeof(c->handoff), "gsi");
	c->vendor_bind = 1;
	c->selinux_permissive = 1;
	c->data_ro = 0;
	c->sd_offset_fallback = 0;
	c->deadman_sec = 0;
	c->deadman_sysrq = 1;
	c->require_vendor = 0;
	c->sd_wait_tries = 200;

	f = fopen(path, "r");
	if (!f) {
		logk("no %s, using defaults", path);
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		char *k = line, *v, *e;

		while (isspace((unsigned char) *k))
			k++;
		if (*k == '#' || *k == 0)
			continue;
		v = strchr(k, '=');
		if (!v)
			continue;
		*v++ = 0;
		e = v + strlen(v);
		while (e > v && isspace((unsigned char) e[-1]))
			*--e = 0;
		if (!strcmp(k, "data_mode")) set_str(c->data_mode, sizeof(c->data_mode), v);
		else if (!strcmp(k, "data_part")) set_str(c->data_part, sizeof(c->data_part), v);
		else if (!strcmp(k, "data_dmtable")) set_str(c->data_dmtable, sizeof(c->data_dmtable), v);
		else if (!strcmp(k, "data_fstype")) set_str(c->data_fstype, sizeof(c->data_fstype), v);
		else if (!strcmp(k, "sd_dev")) set_str(c->sd_dev, sizeof(c->sd_dev), v);
		else if (!strcmp(k, "rom_dir")) set_str(c->rom_dir, sizeof(c->rom_dir), v);
		else if (!strcmp(k, "system_img")) set_str(c->system_img, sizeof(c->system_img), v);
		else if (!strcmp(k, "userdata_img")) set_str(c->userdata_img, sizeof(c->userdata_img), v);
		else if (!strcmp(k, "stock_system_part")) set_str(c->stock_system_part, sizeof(c->stock_system_part), v);
		else if (!strcmp(k, "on_fail")) set_str(c->on_fail, sizeof(c->on_fail), v);
		else if (!strcmp(k, "vendor_bind")) c->vendor_bind = atoi(v);
		else if (!strcmp(k, "selinux_permissive")) c->selinux_permissive = atoi(v);
		else if (!strcmp(k, "handoff")) set_str(c->handoff, sizeof(c->handoff), v);
		else if (!strcmp(k, "data_ro")) c->data_ro = atoi(v);
		else if (!strcmp(k, "sd_offset_fallback")) c->sd_offset_fallback = atoi(v);
		else if (!strcmp(k, "deadman_sec")) c->deadman_sec = atoi(v);
		else if (!strcmp(k, "deadman_sysrq")) c->deadman_sysrq = atoi(v);
		else if (!strcmp(k, "require_vendor")) c->require_vendor = atoi(v);
		else if (!strcmp(k, "sd_wait_tries")) c->sd_wait_tries = atoi(v);
		else logk("ignoring unknown config key '%s'", k);
	}
	fclose(f);
}

/* Find /sys/class/block/<name> whose uevent has PARTNAME=<partname>.
 * Returns 0 and fills major/minor/name on success. */
static int find_partname(const char *partname, unsigned *maj, unsigned *min,
			 char *devname, size_t dlen)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	int found = -1;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char p[300], buf[1024], want[96];
		char *line, *save = NULL;
		int fd;
		ssize_t n;

		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "/sys/class/block/%s/uevent", e->d_name);
		fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = 0;
		snprintf(want, sizeof(want), "PARTNAME=%s", partname);
		for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			if (!strcmp(line, want)) {
				snprintf(p, sizeof(p), "/sys/class/block/%s/dev", e->d_name);
				if (read_file(p, buf, sizeof(buf)) > 0 &&
				    sscanf(buf, "%u:%u", maj, min) == 2) {
					snprintf(devname, dlen, "%s", e->d_name);
					found = 0;
				}
				break;
			}
		}
		if (!found)
			break;
	}
	closedir(d);
	return found;
}

static int dev_from_sysname(const char *name, unsigned *maj, unsigned *min)
{
	char p[300], buf[64];

	snprintf(p, sizeof(p), "/sys/class/block/%s/dev", name);
	if (read_file(p, buf, sizeof(buf)) <= 0)
		return -1;
	return sscanf(buf, "%u:%u", maj, min) == 2 ? 0 : -1;
}

static int make_blk_node(const char *path, unsigned maj, unsigned min)
{
	logk("mknod %s b %u:%u", path, maj, min);
	if (dryrun)
		return 0;
	unlink(path);
	return mknod(path, S_IFBLK | 0600, makedev(maj, min));
}

/* ---- dm-crypt (create a mapping from a captured table line) ---- */

static void dm_init(struct dm_ioctl *io, size_t sz, const char *name, unsigned flags)
{
	memset(io, 0, sz);
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = 0;
	io->version[2] = 0;
	io->data_size = sz;
	io->data_start = sizeof(struct dm_ioctl);
	io->flags = flags;
	if (name)
		snprintf(io->name, sizeof(io->name), "%s", name);
}

/* table line: "<start> <len> crypt <cipher> <key> <iv_off> <MAJ:MIN|/dev/path> <off> [n opts...]" */
static int dm_create_crypt(const char *name, const char *tablefile, unsigned *maj, unsigned *min)
{
	char line[1024], ttype[16], params[900];
	unsigned long long start, len;
	int ctl, n;
	size_t sz = 16384;
	struct dm_ioctl *io;
	struct dm_target_spec *spec;
	char *p;
	FILE *f;

	f = fopen(tablefile, "r");
	if (!f) {
		logk("cannot open dm table %s", tablefile);
		return -1;
	}
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	line[strcspn(line, "\r\n")] = 0;
	if (sscanf(line, "%llu %llu %15s %n", &start, &len, ttype, &n) < 3) {
		logk("bad dm table syntax");
		return -1;
	}
	snprintf(params, sizeof(params), "%s", line + n);
	logk("dm create %s: start=%llu len=%llu type=%s (params withheld)", name, start, len, ttype);
	if (dryrun)
		return 0;

	if (access("/dev/mapper/control", F_OK)) {
		char buf[64];
		unsigned a = 10, b = 236;

		mkdir("/dev/mapper", 0755);
		if (read_file("/sys/class/misc/device-mapper/dev", buf, sizeof(buf)) > 0)
			sscanf(buf, "%u:%u", &a, &b);
		mknod("/dev/mapper/control", S_IFCHR | 0600, makedev(a, b));
	}
	ctl = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) {
		logk("open /dev/mapper/control failed: %s", strerror(errno));
		return -1;
	}
	io = calloc(1, sz);
	if (!io)
		return -1;

	dm_init(io, sz, name, 0);
	if (ioctl(ctl, DM_DEV_CREATE, io)) {
		logk("DM_DEV_CREATE: %s", strerror(errno));
		goto fail;
	}
	*maj = major(io->dev);
	*min = minor(io->dev);

	dm_init(io, sz, name, 0);
	spec = (struct dm_target_spec *) ((char *) io + sizeof(*io));
	memset(spec, 0, sizeof(*spec));
	spec->sector_start = start;
	spec->length = len;
	snprintf(spec->target_type, sizeof(spec->target_type), "%s", ttype);
	p = (char *) (spec + 1);
	strcpy(p, params);
	p += strlen(params) + 1;
	p = (char *) (((uintptr_t) p + 7) & ~7UL);
	spec->next = (uint32_t) (p - (char *) spec);
	io->target_count = 1;
	io->data_size = (uint32_t) (p - (char *) io);
	if (ioctl(ctl, DM_TABLE_LOAD, io)) {
		logk("DM_TABLE_LOAD: %s", strerror(errno));
		goto fail;
	}
	dm_init(io, sz, name, 0);
	if (ioctl(ctl, DM_DEV_SUSPEND, io)) { /* no SUSPEND flag => resume/activate */
		logk("DM_DEV_SUSPEND(resume): %s", strerror(errno));
		goto fail;
	}
	*maj = major(io->dev);
	*min = minor(io->dev);
	free(io);
	close(ctl);
	memset(params, 0, sizeof(params));
	memset(line, 0, sizeof(line));
	return 0;
fail:
	free(io);
	close(ctl);
	return -1;
}

/* ---- loop device ---- */


/* ---- loop device (optionally with offset / size limit, used for the SD
 * whole-disk fallback) ---- */

/* The loop fd is returned through *hold (if non-NULL) and must stay open until
 * the mount holds its own reference: with LO_FLAGS_AUTOCLEAR the last close
 * clears the device (synchronously in 3.18 lo_release()), so closing it before
 * mount() makes the mount fail.  Found by the EW94 host test (intermittent EIO
 * on a 6.x host where the rundown is asynchronous). */
static int loop_attach_ex(const char *file, int ro, unsigned long long offset,
			  unsigned long long sizelimit, char *out, size_t olen, int *hold)
{
	int n, lfd, ffd;
	struct loop_info64 li;
	char path[64];

	logk("loop attach %s (%s) off=%llu lim=%llu", file, ro ? "ro" : "rw", offset, sizelimit);
	if (dryrun) {
		snprintf(out, olen, "/dev/block/loopN");
		return 0;
	}
	ffd = open(file, ro ? O_RDONLY : O_RDWR);
	if (ffd < 0) {
		logk("open %s: %s", file, strerror(errno));
		return -1;
	}
	mkdir("/dev/block", 0755);
	for (n = 0; n < 32; n++) {
		snprintf(path, sizeof(path), "/dev/block/loop%d", n);
		mknod(path, S_IFBLK | 0600, makedev(7, n));
		lfd = open(path, ro ? O_RDONLY : O_RDWR);
		if (lfd < 0)
			continue;
		if (ioctl(lfd, LOOP_SET_FD, ffd) == 0) {
			memset(&li, 0, sizeof(li));
			snprintf((char *) li.lo_file_name, sizeof(li.lo_file_name), "%s", file);
			if (ro)
				li.lo_flags |= LO_FLAGS_READ_ONLY;
			li.lo_flags |= LO_FLAGS_AUTOCLEAR;
			li.lo_offset = offset;
			li.lo_sizelimit = sizelimit;
			if (ioctl(lfd, LOOP_SET_STATUS64, &li) && (offset || sizelimit)) {
				logk("LOOP_SET_STATUS64 %s: %s", path, strerror(errno));
				ioctl(lfd, LOOP_CLR_FD, 0);
				close(lfd);
				close(ffd);
				return -1;
			}
			if (hold)
				*hold = lfd;
			else
				close(lfd);
			close(ffd);
			snprintf(out, olen, "%s", path);
			return 0;
		}
		close(lfd);
	}
	close(ffd);
	logk("no free loop device (CONFIG_BLK_DEV_LOOP missing?)");
	return -1;
}

static int loop_attach(const char *file, int ro, char *out, size_t olen, int *hold)
{
	return loop_attach_ex(file, ro, 0, 0, out, olen, hold);
}

static void release_hold(int *hold)
{
	if (*hold >= 0)
		close(*hold);
	*hold = -1;
}

/* ---- SD whole-disk diagnostics ---- */

struct mbr_info {
	int read_rc;      /* bytes read, or -1 */
	int read_errno;
	long long read_ms;
	unsigned sig;     /* bytes 510..511 as 0xHHLL (0xaa55 when valid, little-endian) */
	unsigned type1;
	unsigned long long start1, size1;
};

/* "mmcblk0p1" -> "mmcblk0"; "sda1" -> "sda"; returns 0 on success */
static int whole_disk_name(const char *part, char *out, size_t olen)
{
	size_t l = strlen(part);

	snprintf(out, olen, "%s", part);
	while (l > 0 && isdigit((unsigned char) out[l - 1]))
		l--;
	if (l == strlen(part) || l == 0)
		return -1;
	if (l > 1 && out[l - 1] == 'p' && isdigit((unsigned char) out[l - 2]))
		l--;
	out[l] = 0;
	return 0;
}

static void read_mbr(const char *node, struct mbr_info *m)
{
	unsigned char b[512];
	long long t = now_ms();
	int fd;
	ssize_t r;

	memset(m, 0, sizeof(*m));
	fd = open(node, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		m->read_rc = -1;
		m->read_errno = errno;
		m->read_ms = now_ms() - t;
		return;
	}
	r = pread(fd, b, sizeof(b), 0);
	m->read_errno = r < 0 ? errno : 0;
	m->read_ms = now_ms() - t;
	close(fd);
	m->read_rc = (int) r;
	if (r != 512)
		return;
	m->sig = (unsigned) b[510] | ((unsigned) b[511] << 8);
	m->type1 = b[0x1be + 4];
	m->start1 = (unsigned long long) b[0x1be + 8] | ((unsigned long long) b[0x1be + 9] << 8) |
		    ((unsigned long long) b[0x1be + 10] << 16) | ((unsigned long long) b[0x1be + 11] << 24);
	m->size1 = (unsigned long long) b[0x1be + 12] | ((unsigned long long) b[0x1be + 13] << 8) |
		   ((unsigned long long) b[0x1be + 14] << 16) | ((unsigned long long) b[0x1be + 15] << 24);
}

static int mbr_usable(const struct mbr_info *m)
{
	return m->read_rc == 512 && m->sig == 0xaa55 && m->type1 != 0 && m->type1 != 0xee &&
	       m->start1 > 0 && m->size1 > 0;
}

/* One diagnostic pass on the whole disk: sector-0 read + BLKRRPART. */
static void disk_diag(const char *disk, const char *node, int pass, struct mbr_info *m)
{
	char p[300], buf[64];
	int fd, rr, rre = 0;
	long long t;

	snprintf(p, sizeof(p), "/sys/class/block/%s/size", disk);
	if (read_file(p, buf, sizeof(buf)) <= 0)
		snprintf(buf, sizeof(buf), "?");
	hist("D%d %s sz=%s", pass, disk, buf);
	read_mbr(node, m);
	if (m->read_rc == 512)
		hist("R%d ok %lldms sig=%04x t=%02x s=%llu n=%llu", pass, m->read_ms, m->sig, m->type1,
		     m->start1, m->size1);
	else
		hist("R%d FAIL rc=%d e=%d %lldms", pass, m->read_rc, m->read_errno, m->read_ms);
	t = now_ms();
	fd = open(node, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		rr = -2;
		rre = errno;
	} else {
		rr = ioctl(fd, BLKRRPART, 0);
		if (rr)
			rre = errno;
		close(fd);
	}
	hist("RR%d rc=%d e=%d %lldms", pass, rr, rre, now_ms() - t);
}

/* ---- dead-man child: returns the device to stock if nothing else does ---- */

static void usb_diag_read(const char *path, char *buf, size_t len)
{
	if (read_file(path, buf, len) < 0)
		set_str(buf, len, "?");
}

static void log_usb_diag(void)
{
	char udc[64] = "none";
	char en[16], st[32], fn[64], vid[16], pid[16], ffs[32], md[32];
	DIR *d = opendir("/sys/class/udc");

	if (d) {
		struct dirent *de;

		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.')
				continue;
			set_str(udc, sizeof(udc), de->d_name);
			break;
		}
		closedir(d);
	} else {
		set_str(udc, sizeof(udc), "nodir");
	}
	usb_diag_read("/sys/class/android_usb/android0/enable", en, sizeof(en));
	usb_diag_read("/sys/class/android_usb/android0/state", st, sizeof(st));
	usb_diag_read("/sys/class/android_usb/android0/functions", fn, sizeof(fn));
	usb_diag_read("/sys/class/android_usb/android0/idVendor", vid, sizeof(vid));
	usb_diag_read("/sys/class/android_usb/android0/idProduct", pid, sizeof(pid));
	usb_diag_read("/sys/class/android_usb/android0/f_ffs/aliases", ffs, sizeof(ffs));
	usb_diag_read("/sys/bus/platform/devices/6a00000.ssusb/mode", md, sizeof(md));
	logk("USB-DIAG udc=%s en=%s st=%s fn=%s vid=%s pid=%s ffs=%s md=%s ep0=%d",
	     udc, en, st, fn, vid, pid, ffs, md, access("/dev/usb-ffs/adb/ep0", F_OK) == 0);
}

static void deadman_fire(int use_sysrq)
{
	if (!sh->frozen_armed) {
		hist("DEADMAN fire");
		log_usb_diag();
		emit_summary("DEADMAN", "timer expired before handoff/fatal", 1);
	} else {
		logk("DEADMAN fire after handoff (ring already armed)");
	}
	trigger_warm_reboot(use_sysrq);
	_exit(0);
}

static void start_deadman(int sec, int use_sysrq)
{
	pid_t pid;

	if (sec <= 0) {
		hist("DM off");
		return;
	}
	pid = fork();
	if (pid < 0) {
		hist("DM fork e=%d", errno);
		return;
	}
	if (pid > 0) {
		hist("DM pid=%d %ds sysrq=%d", (int) pid, sec, use_sysrq);
		return;
	}
	/* child */
	{
		long long deadline = t0_ms + (long long) sec * 1000;
		int i;

		setsid();
		for (i = 1; i < NSIG; i++)
			signal(i, SIG_IGN);
		signal(SIGALRM, SIG_DFL);
		while (now_ms() < deadline)
			usleep(500000);
		deadman_fire(use_sysrq);
	}
}

/* ---- Android 11 first-stage environment (subset of first_stage_init.cpp) ---- */

/* Create/truncate path with mode and write the whole string. 0 on success. */
static int write_text(const char *path, const char *text, mode_t mode)
{
	size_t len = strlen(text), off = 0;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);

	if (fd < 0)
		return -1;
	while (off < len) {
		ssize_t n = write(fd, text + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		off += (size_t) n;
	}
	if (fchmod(fd, mode)) {
		close(fd);
		return -1;
	}
	return close(fd);
}

/* Write a string to an existing sysfs attribute (no O_CREAT/O_TRUNC). 0 on success. */
static int write_sysfs(const char *path, const char *val)
{
	size_t len = strlen(val), off = 0;
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	while (off < len) {
		ssize_t n = write(fd, val + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		off += (size_t) n;
	}
	if (close(fd))
		return -1;
	return off == len ? 0 : -1;
}

static const char odm_build_prop[] =
	"ro.zygote=zygote64_32\n"
	"ro.vndk.version=26\n"
	"ro.adb.secure=0\n"
	"ro.debuggable=1\n"
	"sys.usb.configfs=0\n"
	"persist.sys.usb.config=mtp,adb\n"
	"ro.board.platform=msm8996\n"
	"ro.hardware.hwcomposer=msm8996\n"
	"ro.hardware.gralloc=msm8996\n"
	"ro.sf.lcd_density=420\n"
	"dalvik.vm.heapstartsize=16m\n"
	"dalvik.vm.heapgrowthlimit=256m\n"
	"dalvik.vm.heapsize=512m\n"
	"dalvik.vm.heaptargetutilization=0.75\n"
	"dalvik.vm.heapminfree=2m\n"
	"dalvik.vm.heapmaxfree=8m\n"
	"ro.config.low_ram=false\n"
	"ro.config.avoid_gfx_accel=true\n"
	"ro.radio.noril=1\n"
	"debug.sf.nobootanimation=1\n"
	"persist.vendor.audio.hifi.int_codec=true\n"
	"audio.offload.pcm.24bit.enable=true\n"
	"audio.offload.24bit.enable=true\n"
	"vendor.audio.offload.pcm.24bit.enable=true\n";

/*
 * Trial #70: live USB ADB on the Linux 3.18 android_usb gadget (0fce:51ed,
 * mtp,adb over functionfs). Read by init from /odm/etc/init.
 */
static const char usb_adb_rc[] =
	"# kexec-init USB ADB bringup for Sony 602SO Linux 3.18 android_usb gadget\n"
	"on fs\n"
	"    mkdir /dev/usb-ffs 0770 shell shell\n"
	"    mkdir /dev/usb-ffs/adb 0770 shell shell\n"
	"    mount functionfs adb /dev/usb-ffs/adb uid=2000,gid=2000\n"
	"    write /sys/class/android_usb/android0/f_ffs/aliases adb\n"
	"\n"
	"on post-fs\n"
	"    write /sys/class/android_usb/android0/enable 0\n"
	"    write /sys/class/android_usb/android0/iSerial ${ro.serialno}\n"
	"    write /sys/class/android_usb/android0/iManufacturer Sony\n"
	"    write /sys/class/android_usb/android0/iProduct 602SO\n"
	"    write /sys/class/android_usb/android0/idVendor 0fce\n"
	"    write /sys/class/android_usb/android0/idProduct 51ed\n"
	"    write /sys/class/android_usb/android0/bDeviceClass 0\n"
	"    write /sys/class/android_usb/android0/bDeviceSubClass 0\n"
	"    write /sys/class/android_usb/android0/bDeviceProtocol 0\n"
	"    write /sys/class/android_usb/android0/functions mtp,adb\n"
	"    write /sys/class/android_usb/android0/enable 1\n"
	"    write /sys/bus/platform/devices/6a00000.ssusb/mode peripheral\n"
	"    setprop sys.usb.config mtp,adb\n"
	"    setprop sys.usb.state mtp,adb\n"
	"    restart adbd_apex\n"
	"    start adbd\n"
	"\n"
	"on boot\n"
	"    chmod 0666 /dev/snd/controlC0\n"
	"    chmod 0666 /dev/snd/pcmC0D0p\n"
	"    chmod 0666 /dev/snd/pcmC0D15p\n"
	"    chmod 0666 /dev/snd/pcmC0D19p\n"
	"\n"
	"on property:sys.usb.ffs.ready=1\n"
	"    write /sys/class/android_usb/android0/enable 0\n"
	"    write /sys/class/android_usb/android0/idVendor 0fce\n"
	"    write /sys/class/android_usb/android0/idProduct 51ed\n"
	"    write /sys/class/android_usb/android0/functions mtp,adb\n"
	"    write /sys/class/android_usb/android0/enable 1\n"
	"    write /sys/bus/platform/devices/6a00000.ssusb/mode peripheral\n"
	"    setprop sys.usb.state mtp,adb\n";

/*
 * Vendor services that talk to QSEE/TrustZone/TrimArea; under kexec they can
 * trigger a silent SoC reset. Each path is shadowed by a 0444 stub. Binding the
 * stub onto /vendor/bin/qseecomd makes "service qseecomd" fail to exec without
 * touching init.target.rc.
 */
static const char masked_rc[] = "# masked by kexec-init (kexec QSEE/TA safety)\n";
static const char *const masked_paths[] = {
	/* Shadow HW QSEE HALs so gatekeeper@1.0 & keymaster@3.0 fall back cleanly to SoftGateKeeper / SoftKeymasterDevice */
	"/vendor/lib64/hw/gatekeeper.msm8996.so",
	"/vendor/lib64/hw/keystore.msm8996.so",
	"/vendor/lib/hw/gatekeeper.msm8996.so",
	"/vendor/lib/hw/keystore.msm8996.so",
	"/vendor/etc/init/vendor.qti.hardware.qteeconnector@1.0-service.rc",
	"/vendor/etc/init/init.secd.rc",
	"/vendor/etc/init/vendor.semc.hardware.secd@1.0-service.rc",
	"/vendor/etc/init/taimport.rc",
	"/vendor/etc/init/vendor.somc.hardware.miscta@1.0-service.rc",
	"/vendor/etc/init/android.hardware.drm@1.0-service.widevine.rc",
	"/vendor/etc/init/vendor.qti.esepowermanager@1.0-service.rc",
	"/vendor/bin/qseecomd",
	"/vendor/bin/pm-service",
	/* Silence non-essential crash-looping vendor daemons under kexec */
	"/vendor/etc/init/android.hardware.gatekeeper@1.0-service.rc",
	"/vendor/bin/adsprpcd",
	"/vendor/bin/ims_rtp_daemon",
	"/vendor/bin/iddd",
	"/vendor/bin/illumination_service",
	"/vendor/bin/mm-qcamera-daemon",
	"/vendor/bin/thermal-engine",
	"/vendor/etc/init/vendor.semc.hardware.isdbttuner@1.0-service.rc",
	"/vendor/etc/init/vendor.semc.hardware.digitaltv.fullseg@1.0-service.rc",
	"/vendor/etc/init/android.hardware.nfc@1.0-service.rc",
	"/vendor/etc/init/rild.rc",
	"/vendor/etc/init/init.taqmi.rc",
	/* Ultra-lean DAP / music player profile: strip camera, fingerprint, Miracast, unused vendor services (keep sensors@1.0 & gnss@1.0 required by SystemServer) */
	"/system/etc/init/cameraserver.rc",
	"/vendor/etc/init/android.hardware.biometrics.fingerprint@2.1-service.rc",
	"/vendor/etc/init/com.qualcomm.qti.wifidisplayhal@1.0-service.rc",
	"/vendor/etc/init/iddd.rc",
	"/vendor/etc/init/vendor.semc.system.idd@1.0-service.rc",
	"/vendor/etc/init/vendor.semc.system.idd.fallback@1.0-service.rc",
	"/vendor/etc/init/init.illumination_service.rc",
	"/vendor/etc/init/init.touchbacklightd.rc",
	"/vendor/etc/init/init.kernel_logging.rc",
	"/vendor/etc/init/post_dumper.rc",
	"/vendor/etc/init/ssr_dumper.rc",
	"/vendor/etc/init/startup-logger.rc",
	"/vendor/etc/init/lota.rc",
	"/vendor/etc/init/updatemiscta.rc",
	"/vendor/etc/init/mssconfig.rc",
	/* Prevent post_boot from enabling deep LPM CPU power collapse (sleep_disabled=N) & perfcl boost after boot_completed=1 */
	"/vendor/bin/init.qcom.post_boot.sh",
	/* Stop modem storage daemon crash-loop (no cellular needed) */
	"/vendor/bin/rmt_storage",
};

/* Masked only when /sys/class/graphics/fb0 is absent (avoid critical-service reboot). */
static const char *const masked_nofb_paths[] = {
	"/vendor/etc/init/android.hardware.graphics.composer@2.1-service.rc",
	"/system/etc/init/surfaceflinger.rc",
};

/* /vendor fstab.qcom lists UFS partitions absent under kexec (5 x 20s waits). */
static const char kexec_fstab[] =
	"# kexec-init minimal fstab (data already mounted as tmpfs)\n"
	"/dev/block/zram0 none swap defaults zramsize=536870912\n";

/*
 * Copy a file to dst with mode 0644. Returns 0 on success, -1 on error (errno set).
 */
static int copy_file_0644(const char *src, const char *dst)
{
	static char buf[65536];
	int in, out, ok = 1, saved_errno = 0;
	ssize_t n;

	in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (out < 0) {
		saved_errno = errno;
		close(in);
		errno = saved_errno;
		return -1;
	}
	while (ok && (n = read(in, buf, sizeof(buf))) != 0) {
		char *q = buf;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			saved_errno = errno;
			ok = 0;
			break;
		}
		while (n > 0) {
			ssize_t w = write(out, q, (size_t) n);

			if (w < 0) {
				if (errno == EINTR)
					continue;
				saved_errno = errno;
				ok = 0;
				break;
			}
			q += w;
			n -= w;
		}
	}
	close(in);
	if (close(out) != 0 && ok) {
		saved_errno = errno;
		ok = 0;
	}
	if (!ok) {
		errno = saved_errno;
		return -1;
	}
	chmod(dst, 0644);
	return 0;
}

/*
 * Stage the ramdisk's SwiftShader EGL/GLES libraries (under Adreno filenames)
 * plus their Android 11 graphics HIDL dependencies (in a11/) into /kexec-egl
 * tmpfs, and bind-mount /kexec-egl directly onto /vendor/lib64/egl.
 * The /kexec-egl tmpfs must NOT be MS_NOEXEC: the .so files must be
 * mmap(PROT_EXEC)-able. Ramdisk SwiftShader and a11 dep sources are unlinked
 * after copying to free rootfs RAM.
 */
static void overlay_swiftshader_egl(void)
{
	static const struct {
		const char *src;
		const char *dst;
	} libs[] = {
		{ "libEGL_swiftshader.so",       "libEGL_adreno.so" },
		{ "libGLESv1_CM_swiftshader.so", "libGLESv1_CM_adreno.so" },
		{ "libGLESv2_swiftshader.so",    "libGLESv2_adreno.so" },
	};
	static const char *const deps[] = {
		"android.hardware.graphics.mapp_a@4.0.so",
		"android.hardware.graphics.comm_a@1.0.so",
		"android.hardware.graphics.comm_a@1.1.so",
		"android.hardware.graphics.comm_a@1.2.so",
		"liba++.so",
		"libhidlbas1.so",
		"libbas1.so",
		"libutil1.so",
		"libcutil1.so",
		"libhardwar1.so",
		"libprocessgrou1.so",
		"libcgroupr1.so",
	};
	char src[160], dst[160], linkpath[160];
	size_t i;
	int deps_ok = 0, rc;

	/* Load out-of-tree Wi-Fi driver (wlan.ko / BCM4359) if present in ramdisk */
	if (access("/kexec-modules/wlan.ko", R_OK) == 0) {
		int mfd = open("/kexec-modules/wlan.ko", O_RDONLY | O_CLOEXEC);
		if (mfd >= 0) {
			logk("kexec: calling finit_module wlan.ko");
			long mrc = syscall(__NR_finit_module, mfd,
				"firmware_path=/system/etc/firmware/wlan/bcmdhd/fw_bcmdhd.bin", 0);
			int merr = mrc ? errno : 0;
			close(mfd);
			if (mrc == 0) {
				chmod("/sys/module/wlan/parameters/firmware_path", 0666);
				chmod("/sys/module/wlan/parameters/nvram_path", 0666);
			}
			logk("kexec: finit_module wlan.ko rc=%ld errno=%d wlan0=%d",
			     mrc, merr, access("/sys/class/net/wlan0", F_OK) == 0);
			hist("WIFI rc=%ld e=%d w0=%d",
			     mrc, merr, access("/sys/class/net/wlan0", F_OK) == 0);
		}
	}

	const char *sw_base = NULL;
	int from_ramdisk = 0;

	if (access("/stock_data/kexec-rom/swiftshader/libEGL_swiftshader.so", R_OK) == 0) {
		sw_base = "/stock_data/kexec-rom/swiftshader";
		from_ramdisk = 0;
	} else if (access("/kexec-swiftshader/lib64/egl/libEGL_swiftshader.so", R_OK) == 0) {
		sw_base = "/kexec-swiftshader/lib64/egl";
		from_ramdisk = 1;
	} else {
		logk("kexec: native Adreno 530 EGL mode (no SwiftShader found)");
		hist("EGL native");
		return;
	}
	mkdir("/kexec-egl", 0755);
	if (mount("tmpfs", "/kexec-egl", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=0")) {
		logk("kexec: egl tmpfs mount failed errno=%d", errno);
		return;
	}
	mkdir("/kexec-egl/a11", 0755);
	for (i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		snprintf(src, sizeof(src), "%s/%s", sw_base, libs[i].src);
		snprintf(dst, sizeof(dst), "/kexec-egl/%s", libs[i].dst);
		if (copy_file_0644(src, dst) != 0) {
			logk("kexec: egl copy %s -> %s failed errno=%d", src, dst, errno);
			continue;
		}
		snprintf(linkpath, sizeof(linkpath), "/kexec-egl/%s", libs[i].src);
		if (symlink(libs[i].dst, linkpath) != 0)
			logk("kexec: egl symlink %s -> %s failed errno=%d", linkpath, libs[i].dst, errno);
		if (from_ramdisk)
			unlink(src);
	}
	for (i = 0; i < sizeof(deps) / sizeof(deps[0]); i++) {
		snprintf(src, sizeof(src), "%s/a11/%s", sw_base, deps[i]);
		snprintf(dst, sizeof(dst), "/kexec-egl/a11/%s", deps[i]);
		if (copy_file_0644(src, dst) != 0) {
			logk("kexec: egl dep copy %s -> %s failed errno=%d", src, dst, errno);
			continue;
		}
		if (from_ramdisk)
			unlink(src);
		deps_ok++;
	}
	rc = mount("/kexec-egl", "/vendor/lib64/egl", NULL, MS_BIND, NULL);
	logk("kexec: egl dir bind /kexec-egl -> /vendor/lib64/egl rc=%d errno=%d a11_deps=%d/12 src=%s",
	     rc, rc ? errno : 0, deps_ok, from_ramdisk ? "rd" : "sd");
	hist("EGL dir=%d d=%d", rc, deps_ok);
}

static void prepare_gsi_env(void)
{
	struct stat st;
	int okm = 0;
	int masked_cnt = 0;
	size_t i;

	if (dryrun) {
		hist("G dryrun");
		return;
	}
	mkdir("/dev/pts", 0755);
	mkdir("/dev/socket", 0755);
	if (mount("devpts", "/dev/pts", "devpts", 0, NULL) == 0)
		okm |= 1;
	mkdir("/sys/fs/selinux", 0755);
	if (mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL) == 0)
		okm |= 2;
	else if (access("/sys/fs/selinux/policyvers", R_OK) == 0)
		okm |= 2; /* already mounted */
	unlink("/dev/kmsg");
	mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
	mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
	mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
	mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
	unlink("/dev/null");
	mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
	mkdir("/mnt", 0755);
	if (mount("tmpfs", "/mnt", "tmpfs", MS_NOEXEC | MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=1000") == 0)
		okm |= 4;
	mkdir("/mnt/vendor", 0755);
	mkdir("/mnt/product", 0755);
	mkdir("/mnt/androidwritable", 0755);
	mkdir("/apex", 0755);
	mkdir("/linkerconfig", 0755);
	mkdir("/metadata", 0755);
	mkdir("/odm", 0755);
	mkdir("/second_stage_resources", 0755);
	mkdir("/postinstall", 0755);
	if (lstat("/bin", &st))
		(void) !symlink("/system/bin", "/bin");
	mkdir("/debug_ramdisk", 0755);
	if (mount("tmpfs", "/debug_ramdisk", "tmpfs", MS_NOEXEC | MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=0") == 0)
		okm |= 8;
	/* A-only GSI: /system_ext and /product live inside the system image. */
	if (lstat("/system_ext", &st) && symlink("/system/system_ext", "/system_ext") == 0)
		okm |= 16;
	if (lstat("/product", &st) && symlink("/system/product", "/product") == 0)
		okm |= 32;
	/* Properties normally from /vendor/build.prop, consumed by SecondStageMain. */
	mkdir("/odm/etc", 0755);
	if (write_text("/odm/etc/build.prop", odm_build_prop, 0644) == 0)
		okm |= 64;
	mkdir("/odm/etc/init", 0755);
	if (write_text("/odm/etc/init/kexec-usb-adb.rc", usb_adb_rc, 0644) == 0)
		okm |= 256;
	/* Mount functionfs before init so adbd_apex finds ep0 already in early-fs. */
	mkdir("/dev/usb-ffs", 0770);
	mkdir("/dev/usb-ffs/adb", 0770);
	if (mount("adb", "/dev/usb-ffs/adb", "functionfs", 0, "uid=2000,gid=2000") == 0)
		okm |= 512;
	else
		logk("functionfs mount failed: %s", strerror(errno));
	if (access("/sys/class/android_usb/android0/f_ffs/aliases", F_OK) == 0 &&
	    write_sysfs("/sys/class/android_usb/android0/f_ffs/aliases", "adb\n") == 0)
		okm |= 1024;
	/* init.target.rc: "wait /dev/block/platform/soc/7464900.sdhci" (5s). */
	mkdir("/dev/block", 0755);
	mkdir("/dev/block/platform", 0755);
	mkdir("/dev/block/platform/soc", 0755);
	mkdir("/dev/block/platform/soc/7464900.sdhci", 0755);
	/* Shadow mount_all /vendor/etc/fstab.qcom with a swap-only table. */
	if (write_text("/debug_ramdisk/fstab.qcom", kexec_fstab, 0644) == 0 &&
	    access("/vendor/etc/fstab.qcom", F_OK) == 0 &&
	    mount("/debug_ramdisk/fstab.qcom", "/vendor/etc/fstab.qcom", NULL, MS_BIND, NULL) == 0) {
		okm |= 128;
		if (mount(NULL, "/vendor/etc/fstab.qcom", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL))
			logk("fstab.qcom ro remount failed: %s", strerror(errno));
	}
	/* Mask QSEE/TA vendor services (kexec safety). */
	if (write_text("/debug_ramdisk/masked.rc", masked_rc, 0444) == 0) {
		for (i = 0; i < sizeof(masked_paths) / sizeof(masked_paths[0]); i++) {
			const char *p = masked_paths[i];

			if (access(p, F_OK) != 0)
				continue;
			if (mount("/debug_ramdisk/masked.rc", p, NULL, MS_BIND, NULL)) {
				logk("mask %s failed: %s", p, strerror(errno));
				continue;
			}
			if (mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL))
				logk("mask %s ro remount failed: %s", p, strerror(errno));
			masked_cnt++;
		}
		/* No fb0: composer/surfaceflinger crash-loop -> init 4x critical reboot. */
		if (access("/sys/class/graphics/fb0", F_OK) != 0) {
			for (i = 0; i < sizeof(masked_nofb_paths) / sizeof(masked_nofb_paths[0]); i++) {
				const char *p = masked_nofb_paths[i];

				if (access(p, F_OK) != 0)
					continue;
				if (mount("/debug_ramdisk/masked.rc", p, NULL, MS_BIND, NULL)) {
					logk("mask %s failed: %s", p, strerror(errno));
					continue;
				}
				if (mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL))
					logk("mask %s ro remount failed: %s", p, strerror(errno));
				masked_cnt++;
			}
			logk("kexec: no fb0, masked graphics services");
		}
	}
	overlay_swiftshader_egl();
	hist("G m=%03x se=%d mk=%d", okm, access("/sys/fs/selinux/policyvers", R_OK) == 0, masked_cnt);
}

/* Overlay the ramdisk's vendor SELinux material onto /vendor/etc/selinux. */
static void overlay_vendor_selinux(void)
{
	struct stat st;
	char ver[32] = "";
	int r;

	if (stat(VENDOR_SE_OVERLAY, &st) || !S_ISDIR(st.st_mode)) {
		hist("VS none");
		return;
	}
	if (dryrun) {
		hist("VS dryrun");
		return;
	}
	if (stat("/vendor/etc/selinux", &st) || !S_ISDIR(st.st_mode)) {
		mkdir("/vendor/etc", 0755);
		mkdir("/vendor/etc/selinux", 0755);
	}
	r = mount(VENDOR_SE_OVERLAY, "/vendor/etc/selinux", NULL, MS_BIND, NULL);
	if (r) {
		hist("VS bind e=%d", errno);
		return;
	}
	mount(NULL, "/vendor/etc/selinux", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	read_file("/vendor/etc/selinux/plat_sepolicy_vers.txt", ver, sizeof(ver));
	hist("VS ok v=%s pv=%d vc=%d", ver,
	     access("/vendor/etc/selinux/plat_pub_versioned.cil", R_OK) == 0,
	     access("/vendor/etc/selinux/vendor_sepolicy.cil", R_OK) == 0);
}

static void handoff_gsi(void)
{
	char *args[] = { (char *) GSI_INIT, (char *) "selinux_setup", NULL };
	int capr;

	prepare_gsi_env();
	if (access(GSI_INIT, X_OK)) {
		die("%s not executable", GSI_INIT);
	}
	capr = dryrun ? 0 : prctl(PR_CAPBSET_DROP, CAP_SYS_BOOT, 0, 0, 0);
	hist("H exec %s caps=%d", GSI_INIT, capr == 0 ? 0 : errno);
	sh->handed_off = 1;
	emit_summary("HANDOFF", "exec " GSI_INIT " selinux_setup", 0);
	if (dryrun) {
		fprintf(stderr, "dryrun: would execv %s selinux_setup\n", GSI_INIT);
		exit(0);
	}
	if (kmsg_fd >= 0) {
		close(kmsg_fd);
		kmsg_fd = -1;
	}
	execv(GSI_INIT, args);
	sh->handed_off = 0;
	sh->frozen_armed = 0; /* the ring is armed anyway; die() re-emits */
	die("execv %s: %s", GSI_INIT, strerror(errno));
}

static int mounted_at(const char *mp)
{
	FILE *f = fopen("/proc/mounts", "r");
	char dev[256], dir[256], rest[256];
	int found = 0;

	if (!f)
		return 0;
	while (fscanf(f, "%255s %255s %255[^\n]\n", dev, dir, rest) == 3)
		if (!strcmp(dir, mp))
			found = 1;
	fclose(f);
	return found;
}

static void passthrough(char **argv)
{
	execv(REAL_INIT, argv);
	dryrun ? (void) fprintf(stderr, "exec %s failed\n", REAL_INIT)
	       : (void) 0;
	logk("exec %s failed: %s", REAL_INIT, strerror(errno));
	if (!dryrun) {
		sleep(5);
		reboot(RB_AUTOBOOT);
	}
	_exit(127);
}


/* Wait for the SD partition; on the way, diagnose the whole disk.
 * Fills dev/maj/min of the block device to mount and *offset_out/limit_out
 * (non-zero only for the whole-disk loop fallback, dev is then the disk). */
static int wait_sd(struct cfg *c, char *dev, size_t dlen, unsigned *maj, unsigned *min,
		   unsigned long long *offset_out, unsigned long long *limit_out)
{
	char disk[64] = "", node[96];
	struct mbr_info m;
	int tries, have_disk = 0, pass = 0, found = 0;
	long long disk_seen = 0;
	unsigned dmaj = 0, dmin = 0;

	*offset_out = *limit_out = 0;
	memset(&m, 0, sizeof(m));
	if (whole_disk_name(c->sd_dev, disk, sizeof(disk)))
		disk[0] = 0;
	snprintf(node, sizeof(node), "/dev/block/kexec-sdwhole");
	hist("W begin p=%s d=%s", c->sd_dev, disk[0] ? disk : "-");
	for (tries = 0; tries < c->sd_wait_tries && !found; tries++) {
		const char *cands[3] = { c->sd_dev, "mmcblk1p1", "mmcblk0p1" };
		int ci;

		for (ci = 0; ci < 3; ci++) {
			char upath[128], ubuf[512];
			if (!cands[ci][0]) continue;
			if (dev_from_sysname(cands[ci], maj, min) != 0) continue;
			snprintf(upath, sizeof(upath), "/sys/class/block/%s/uevent", cands[ci]);
			if (read_file(upath, ubuf, sizeof(ubuf)) > 0 && strstr(ubuf, "PARTNAME=") != NULL)
				continue; /* skip internal eMMC GPT partitions like TA */
			snprintf(dev, dlen, "%s", cands[ci]);
			found = 1;
			break;
		}
		if (found) {
			hist("P %s %u:%u try=%d", dev, *maj, *min, tries);
			break;
		}
		if (disk[0] && !have_disk && dev_from_sysname(disk, &dmaj, &dmin) == 0) {
			have_disk = 1;
			disk_seen = now_ms();
			make_blk_node(node, dmaj, dmin);
			disk_diag(disk, node, pass++, &m);
			continue; /* re-check the partition immediately after BLKRRPART */
		}
		/* second pass 10 s after the disk appeared: late vs. never */
		if (have_disk && pass == 1 && now_ms() - disk_seen >= 10000) {
			disk_diag(disk, node, pass++, &m);
			continue;
		}
		if (tries > 0 && tries % 25 == 0)
			logk("still waiting for sd_dev=%s (%dms) disk=%d", c->sd_dev, tries * 200, have_disk);
		usleep(200000);
	}
	if (found)
		return 0;
	hist("P none %dms disk=%d", tries * 200, have_disk);
	if (!have_disk)
		return -1;
	if (pass < 3)
		disk_diag(disk, node, pass++, &m);
	if (!c->sd_offset_fallback || !mbr_usable(&m))
		return -1;
	snprintf(dev, dlen, "%s", disk);
	*maj = dmaj;
	*min = dmin;
	*offset_out = m.start1 * 512ULL;
	*limit_out = m.size1 * 512ULL;
	hist("FB loop %s off=%llu", disk, m.start1);
	return 1;
}

int main(int argc, char **argv)
{
	struct cfg c;
	char *base, tmp[320], dev[256], loopdev[64], img[512], datamp[] = "/stock_data";
	unsigned maj = 0, min = 0;
	int fail_reboot;
	char sd_vendor[384];
	struct stat vst;
	int use_sd_vendor = 0, have_vendor = 0, gsi, hold = -1;

	(void) argc;
	dryrun = getenv("KEXEC_INIT_DRYRUN") != NULL;
	base = basename(argv[0]);
	if (!strcmp(base, "ueventd") || !strcmp(base, "watchdogd"))
		passthrough(argv);
	if (!dryrun && getenv("INIT_SECOND_STAGE")) {
		/* only reached on the legacy handoff=stock path */
		int sfd = open("/sys/fs/selinux/enforce", O_WRONLY | O_CLOEXEC);
		if (sfd >= 0) {
			(void) !write(sfd, "0", 1);
			close(sfd);
		}
		sync();
		passthrough(argv);
	}

	{
		void *p = mmap(NULL, sizeof(struct shared), PROT_READ | PROT_WRITE,
			       MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (p != MAP_FAILED) {
			sh = p;
			memset(sh, 0, sizeof(*sh));
		}
	}
	t0_ms = now_ms();

	/* First stage: proc/sys/dev are mounted here and, on the GSI path, kept. */
	if (!dryrun) {
		mkdir_p("/proc");
		mkdir_p("/sys");
		mkdir_p("/dev");
		mount("proc", "/proc", "proc", 0, NULL);
		mount("sysfs", "/sys", "sysfs", 0, NULL);
		mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
		mkdir_p("/dev/block");
		mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
		mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
	}

	umask(0);
	load_cfg(&c);
	use_sysrq_reboot = c.deadman_sysrq;
	gsi = !strcmp(c.handoff, "gsi");
	fail_reboot = strcmp(c.on_fail, "continue") != 0;
	hist("K ew97 m=%s p=%s ro=%d fb=%d ho=%s", c.data_mode, c.sd_dev, c.data_ro,
	     c.sd_offset_fallback, c.handoff);
	start_deadman(c.deadman_sec, c.deadman_sysrq);

	mkdir_p("/stock_system");
	mkdir_p(datamp);
	mkdir_p("/dev/block");

	/* 1. Data filesystem (SD card) */
	if (!strcmp(c.data_mode, "none")) {
		logk("data_mode=none: images expected directly under %s/%s", datamp, c.rom_dir);
	} else {
		const char *fstype = c.data_fstype;
		unsigned long long off = 0, lim = 0;
		unsigned long mflags = MS_NOSUID | MS_NODEV | MS_NOATIME | (c.data_ro ? MS_RDONLY : 0);
		const char *mdata = c.data_ro && !strcmp(fstype, "ext4") ? "noload" : NULL;
		int r;

		if (!strcmp(c.data_mode, "sd")) {
			r = wait_sd(&c, dev, sizeof(dev), &maj, &min, &off, &lim);
			if (r < 0)
				die("external sd_dev %s not usable after %dms", c.sd_dev, c.sd_wait_tries * 200);
		} else {
			if (find_partname(c.data_part, &maj, &min, dev, sizeof(dev)))
				die("PARTNAME=%s not found", c.data_part);
			if (!strcmp(c.data_mode, "dm")) {
				snprintf(tmp, sizeof(tmp), "/dev/block/kexec-raw-%.64s", dev);
				make_blk_node(tmp, maj, min);
				logk("dm backing device is %u:%u (table must match)", maj, min);
				if (dm_create_crypt("kexec-userdata", c.data_dmtable, &maj, &min))
					die("dm-crypt mapping for userdata failed");
			} else if (strcmp(c.data_mode, "plain")) {
				die("unknown data_mode '%s'", c.data_mode);
			}
		}
		snprintf(tmp, sizeof(tmp), "/dev/block/kexec-data");
		make_blk_node(tmp, maj, min);
		if (off || lim) {
			if (loop_attach_ex(tmp, 1, off, lim, loopdev, sizeof(loopdev), &hold))
				die("offset loop over %s failed", dev);
			snprintf(tmp, sizeof(tmp), "%s", loopdev);
			mflags |= MS_RDONLY;
			mdata = !strcmp(fstype, "ext4") ? "noload" : NULL;
		}
		if (do_mount(tmp, datamp, fstype, mflags, mdata)) {
			int e = errno;
			hist("M FAIL e=%d", e);
			errno = e;
			die("mount of data filesystem (%s on %s) failed; NOT formatting", fstype, dev);
		}
		release_hold(&hold);
		hist("M ok %s%s", (mflags & MS_RDONLY) ? "ro" : "rw", (off || lim) ? " loopfb" : "");
		if (!(mflags & MS_RDONLY))
			snprintf(stage_log_path, sizeof(stage_log_path), "%s/%s/stage1.log", datamp, c.rom_dir);
	}

	snprintf(sd_vendor, sizeof(sd_vendor), "%s/%s/vendor", datamp, c.rom_dir);
	stage_log("step1 done: data fs mounted at %s; sd vendor candidate=%s", datamp, sd_vendor);

	/* 2. Vendor source: already-mounted /system, the SD vendor directory, or
	 * stock PARTNAME=system (unavailable with the SD-only kernel). */
	if (mounted_at("/system")) {
		stage_log("step2: /system already mounted, bind to /stock_system");
		if (do_mount("/system", "/stock_system", NULL, MS_BIND | MS_REC, NULL))
			if (fail_reboot) die("bind stock /system failed");
		have_vendor = 1;
	} else if (!dryrun && stat(sd_vendor, &vst) == 0 && S_ISDIR(vst.st_mode)) {
		use_sd_vendor = 1;
		have_vendor = 1;
		stage_log("step2: SD vendor directory %s exists -> using it", sd_vendor);
	} else {
		int tries, found_sys = 0;
		stage_log("step2: no SD vendor dir; waiting up to 10s for PARTNAME=%s", c.stock_system_part);
		for (tries = 0; tries < 50; tries++) {
			if (find_partname(c.stock_system_part, &maj, &min, dev, sizeof(dev)) == 0) {
				found_sys = 1;
				break;
			}
			usleep(200000);
		}
		if (found_sys) {
			snprintf(tmp, sizeof(tmp), "/dev/block/kexec-%.64s", dev);
			make_blk_node(tmp, maj, min);
			if (do_mount(tmp, "/stock_system", "ext4",
				     MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOATIME, NULL) == 0)
				have_vendor = 1;
			else if (fail_reboot && c.require_vendor)
				die("read-only mount of stock system partition failed");
		} else if (fail_reboot && c.require_vendor) {
			die("cannot find stock system (not mounted, no PARTNAME=%s)", c.stock_system_part);
		}
	}
	if (!use_sd_vendor && have_vendor)
		do_mount(NULL, "/stock_system", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	hist("V %s", use_sd_vendor ? "sd" : have_vendor ? "stock" : "none");

	/* 3. GSI system.img (loop, read-only) over /system. */
	snprintf(img, sizeof(img), "%s/%s/%s", datamp, c.rom_dir, c.system_img);
	if (!dryrun && access(img, R_OK))
		die("missing %s", img);
	if (loop_attach(img, 1, loopdev, sizeof(loopdev), &hold))
		die("loop attach of %s failed", img);
	if (do_mount(loopdev, "/system", "ext4", MS_RDONLY | MS_NOATIME, "noload")) {
		hist("S FAIL e=%d", errno);
		die("mount of GSI system.img failed");
	}
	release_hold(&hold);
	hist("S ok %s init=%d", loopdev, dryrun ? -1 : access(GSI_INIT, X_OK) == 0);

	/* 4. /data for the GSI: loop userdata.img, or tmpfs if userdata_img is empty. */
	if (c.userdata_img[0]) {
		snprintf(img, sizeof(img), "%s/%s/%s", datamp, c.rom_dir, c.userdata_img);
		if (!dryrun && access(img, R_OK | W_OK))
			die("missing or unwritable %s", img);
		if (loop_attach(img, 0, loopdev, sizeof(loopdev), &hold))
			die("loop attach of %s failed", img);
		if (!dryrun && access("/system/bin/e2fsck", X_OK) == 0) {
			pid_t fp = fork();
			if (fp == 0) {
				char *ea[] = { "/system/bin/e2fsck", "-fy", loopdev, NULL };
				execv("/system/bin/e2fsck", ea);
				_exit(127);
			} else if (fp > 0) {
				int wst = 0;
				waitpid(fp, &wst, 0);
				logk("kexec: e2fsck %s exit=%d", loopdev,
				     WIFEXITED(wst) ? WEXITSTATUS(wst) : -1);
				hist("FSCK %d", WIFEXITED(wst) ? WEXITSTATUS(wst) : -1);
			}
		}
		if (do_mount(loopdev, "/data", "ext4", MS_NOSUID | MS_NODEV | MS_NOATIME, NULL))
			die("mount of GSI userdata.img failed; NOT formatting");
		release_hold(&hold);
		hist("DA img");
	} else {
		mkdir_p("/data");
		do_mount("tmpfs", "/data", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771,size=512m");
		hist("DA tmpfs");
	}

	/* 5. Vendor blobs onto /vendor (read-only bind), then the SELinux overlay. */
	if (c.vendor_bind && have_vendor) {
		const char *vsrc = use_sd_vendor ? sd_vendor : "/stock_system/vendor";

		mkdir_p("/vendor");
		if (do_mount(vsrc, "/vendor", NULL, MS_BIND | MS_REC, NULL)) {
			hist("VB FAIL e=%d", errno);
		} else {
			do_mount(NULL, "/vendor", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
			hist("VB ok");
		}
	} else {
		hist("VB skip");
	}
	if (gsi)
		overlay_vendor_selinux();

	if (gsi)
		handoff_gsi(); /* does not return */

	/* legacy path: stock Oreo init with the GSI mounted (kept for reference) */
	logk("hand-off to %s (first stage with GSI mounted)", REAL_INIT);
	if (!dryrun) {
		sync();
		stage_log("before passthrough(%s): umounting /dev /sys /proc", REAL_INIT);
		umount("/dev");
		umount("/sys");
		umount("/proc");
	}
	passthrough(argv);
	return 1;
}
