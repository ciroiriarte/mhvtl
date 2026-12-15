/*
 * mhvtl-fabrics fc-prepare: what it takes to make FC ports target ports.
 *
 * For each port: fc_host -> SCSI host -> PCI function -> bound driver and
 * PCI ID, and the disks, dm maps, LVM volumes and mounts behind the SCSI
 * host. Then, per driver, the commands mhvtl-fabrics(1) FIBRE CHANNEL
 * describes: qla2xxx module options and the initrd rebuild, or the efct
 * udev rule and the commands that move a port from lpfc to efct. Print
 * mode only: nothing is executed or written.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "fabrics.h"

char fab_prep_root[512];

#define PATHLEN		1024
/* What one port's SCSI host has behind it, listed at most */
#define MAX_USES	64
#define USE_LEN		256

/* lpfc functions efct can take with driver_override: LPe31000/LPe32000 */
#define EFCT_OVERRIDE_ID	"10df:e300"

enum distro { DISTRO_UNKNOWN, DISTRO_DEBIAN, DISTRO_DRACUT };

struct prep_port {
	char	wwn[FAB_WWN_MAX];
	char	host[64];
	char	pci[64];		/* PCI address, 0000:04:00.0 */
	char	driver[64];
	char	id[16];			/* vendor:device, 10df:e300 */
	char	hostdir[PATH_MAX];	/* the SCSI host in /sys/devices */
};

struct uses {
	int	n;
	char	line[MAX_USES][USE_LEN];
};

static void set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(errbuf, errlen, fmt, ap);
	va_end(ap);
}

/* snprintf into a path buffer; a truncated path is never used */
static int mkpath(char *buf, const char *fmt, ...)
{
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(buf, PATHLEN, fmt, ap);
	va_end(ap);
	return n < 0 || n >= PATHLEN ? -1 : 0;
}

static int cmp_wwn(const void *a, const void *b)
{
	return strcmp(((const struct prep_port *)a)->wwn,
		      ((const struct prep_port *)b)->wwn);
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp((const char *)a, (const char *)b);
}

/* The last component of a link target */
static const char *base(const char *s)
{
	const char *slash = strrchr(s, '/');

	return slash ? slash + 1 : s;
}

/* A PCI sysfs ID file ("0x10df") without its 0x, into v */
static int pci_id_file(const char *dir, const char *name, char *v, size_t len)
{
	char	p[PATHLEN], buf[16];

	if (mkpath(p, "%s/%s", dir, name) || fab_read(p, buf, sizeof(buf)) ||
	    strncmp(buf, "0x", 2) || !buf[2])
		return -1;
	snprintf(v, len, "%.6s", buf + 2);
	return 0;
}

/* fc_host -> SCSI host -> PCI function -> driver and ID: 0, or -1 */
static int discover(struct prep_port *pp, char *errbuf, size_t errlen)
{
	char		 p[PATHLEN], l[PATHLEN], pcidir[PATH_MAX];
	char		 vendor[8], device[8];
	unsigned	 dom, bus, dev, fn;
	char		*slash;
	ssize_t		 n;

	if (fab_fc_host(pp->wwn, pp->host, sizeof(pp->host))) {
		set_err(errbuf, errlen, "%s: no FC host has this port name",
			pp->wwn);
		return -1;
	}
	/* fc_host/hostN/device is the SCSI host; its parent the PCI function */
	if (mkpath(p, "%s/class/fc_host/%s/device", sysfs_root, pp->host) ||
	    !realpath(p, pp->hostdir)) {
		set_err(errbuf, errlen, "%s: cannot resolve %s: %s", pp->wwn, p,
			strerror(errno));
		return -1;
	}
	snprintf(pcidir, sizeof(pcidir), "%s", pp->hostdir);
	slash = strrchr(pcidir, '/');
	if (slash)
		*slash = '\0';
	if (!slash || sscanf(base(pcidir), "%x:%x:%x.%x", &dom, &bus, &dev,
			     &fn) != 4) {
		set_err(errbuf, errlen, "%s: %s is not under a PCI function",
			pp->wwn, pp->hostdir);
		return -1;
	}
	snprintf(pp->pci, sizeof(pp->pci), "%.63s", base(pcidir));
	if (mkpath(p, "%s/driver", pcidir) ||
	    (n = readlink(p, l, sizeof(l) - 1)) < 0) {
		set_err(errbuf, errlen, "%s: cannot read the driver of PCI function %s: %s",
			pp->wwn, pp->pci, strerror(errno));
		return -1;
	}
	l[n] = '\0';
	snprintf(pp->driver, sizeof(pp->driver), "%.63s", base(l));
	if (pci_id_file(pcidir, "vendor", vendor, sizeof(vendor)) ||
	    pci_id_file(pcidir, "device", device, sizeof(device))) {
		set_err(errbuf, errlen, "%s: cannot read the PCI ID of %s",
			pp->wwn, pp->pci);
		return -1;
	}
	snprintf(pp->id, sizeof(pp->id), "%s:%s", vendor, device);
	return 0;
}

/* ---- what sits behind a SCSI host ---- */

static void use_add(struct uses *u, const char *fmt, ...)
{
	va_list ap;

	if (u->n >= MAX_USES)
		return;
	va_start(ap, fmt);
	vsnprintf(u->line[u->n++], USE_LEN, fmt, ap);
	va_end(ap);
}

/* /proc/self/mounts, read once */
static char *mounts;

static void use_mount(struct uses *u, const char *dev, const char *name)
{
	char	 want[USE_LEN], *line, *save = NULL, *copy;

	if (!mounts)
		return;
	snprintf(want, sizeof(want), "%s ", dev);
	copy = strdup(mounts);
	if (!copy)
		return;
	for (line = strtok_r(copy, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char *dir, *end;

		if (strncmp(line, want, strlen(want)))
			continue;
		dir = line + strlen(want);
		end = strchr(dir, ' ');
		if (end)
			*end = '\0';
		use_add(u, "%s mounted on %s", name, dir);
	}
	free(copy);
}

/* The holders of block device dir (named name): dm maps, LVM, md */
static void use_holders(struct uses *u, const char *dir, const char *name,
			int depth)
{
	char		 p[PATHLEN], dm[128], uuid[160], dev[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	if (depth > 4 || mkpath(p, "%s/holders", dir) || !(d = opendir(p)))
		return;
	while ((e = readdir(d))) {
		char hdir[PATHLEN];

		if (e->d_name[0] == '.' ||
		    mkpath(hdir, "%s/holders/%s", dir, e->d_name))
			continue;
		if (mkpath(p, "%s/dm/name", hdir) || fab_read(p, dm, sizeof(dm))) {
			use_add(u, "%s holds %s", e->d_name, name);
		} else {
			if (mkpath(p, "%s/dm/uuid", hdir) ||
			    fab_read(p, uuid, sizeof(uuid)))
				uuid[0] = '\0';
			if (!strncmp(uuid, "LVM-", 4))
				use_add(u, "%s is an LVM PV: volume %s (%s)",
					name, dm, e->d_name);
			else if (!strncmp(uuid, "mpath-", 6))
				use_add(u, "multipath map %s (%s) on %s", dm,
					e->d_name, name);
			else
				use_add(u, "dm map %s (%s) on %s", dm,
					e->d_name, name);
			snprintf(dev, sizeof(dev), "/dev/mapper/%.120s", dm);
			use_mount(u, dev, dm);
		}
		snprintf(dev, sizeof(dev), "/dev/%s", e->d_name);
		use_mount(u, dev, e->d_name);
		use_holders(u, hdir, e->d_name, depth + 1);
	}
	closedir(d);
}

/* A disk of the host: itself, its partitions, their holders and mounts */
static void use_disk(struct uses *u, const char *dir, const char *name)
{
	char		 p[PATHLEN], dev[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	use_add(u, "disk %s", name);
	snprintf(dev, sizeof(dev), "/dev/%s", name);
	use_mount(u, dev, name);
	use_holders(u, dir, name, 0);
	if (!(d = opendir(dir)))
		return;
	while ((e = readdir(d))) {
		char part[PATHLEN];

		if (strncmp(e->d_name, name, strlen(name)) ||
		    mkpath(part, "%s/%s", dir, e->d_name) ||
		    mkpath(p, "%s/partition", part) || access(p, F_OK))
			continue;
		snprintf(dev, sizeof(dev), "/dev/%s", e->d_name);
		use_mount(u, dev, e->d_name);
		use_holders(u, part, e->d_name, 0);
	}
	closedir(d);
}

/* tdir is a SCSI target: <lun>/block/<disk> for each of its LUNs */
static void use_target(struct uses *u, const char *tdir)
{
	char		 p[PATHLEN];
	DIR		*d, *b;
	struct dirent	*e, *f;

	if (!(d = opendir(tdir)))
		return;
	while ((e = readdir(d))) {
		if (!strchr(e->d_name, ':') ||
		    mkpath(p, "%s/%s/block", tdir, e->d_name) || !(b = opendir(p)))
			continue;
		while ((f = readdir(b))) {
			char disk[PATHLEN];

			if (f->d_name[0] == '.' ||
			    mkpath(disk, "%s/%s", p, f->d_name))
				continue;
			use_disk(u, disk, f->d_name);
		}
		closedir(b);
	}
	closedir(d);
}

/*
 * SCSI targets are hostN/targetH:C:T, or under hostN/rport-H:C-R for the
 * remote ports of an FC host
 */
static void use_host(struct uses *u, const char *hostdir)
{
	char		 p[PATHLEN];
	DIR		*d, *r;
	struct dirent	*e, *f;

	if (!(d = opendir(hostdir)))
		return;
	while ((e = readdir(d))) {
		if (!strncmp(e->d_name, "target", 6)) {
			if (!mkpath(p, "%s/%s", hostdir, e->d_name))
				use_target(u, p);
			continue;
		}
		if (strncmp(e->d_name, "rport-", 6) ||
		    mkpath(p, "%s/%s", hostdir, e->d_name) || !(r = opendir(p)))
			continue;
		while ((f = readdir(r))) {
			char t[PATHLEN];

			if (!strncmp(f->d_name, "target", 6) &&
			    !mkpath(t, "%s/%s", p, f->d_name))
				use_target(u, t);
		}
		closedir(r);
	}
	closedir(d);
	qsort(u->line, u->n, USE_LEN, cmp_str);
}

static char *read_all(const char *path)
{
	FILE	*fp = fopen(path, "re");
	char	*buf = NULL;
	size_t	 len = 0, n;
	char	 chunk[4096];

	if (!fp)
		return NULL;
	while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
		char *nb = realloc(buf, len + n + 1);

		if (!nb) {
			free(buf);
			fclose(fp);
			return NULL;
		}
		buf = nb;
		memcpy(buf + len, chunk, n);
		len += n;
		buf[len] = '\0';
	}
	fclose(fp);
	return buf;
}

/* ---- host facts ---- */

static void kernel_release(char *release, size_t len)
{
	struct utsname u;

	if (fab_kernel_release[0])
		snprintf(release, len, "%s", fab_kernel_release);
	else if (!uname(&u))
		snprintf(release, len, "%s", u.release);
	else
		snprintf(release, len, "unknown");
}

/* Whether release is at least major.minor */
static int kernel_at_least(const char *release, int major, int minor)
{
	int ma = 0, mi = 0;

	if (sscanf(release, "%d.%d", &ma, &mi) < 1)
		return 0;
	return ma > major || (ma == major && mi >= minor);
}

/* Whether word is one of the space-separated words of list */
static int has_word(const char *list, const char *word)
{
	size_t n = strlen(word);

	while (*list) {
		list += strspn(list, " ");
		if (!strncmp(list, word, n) && (list[n] == ' ' || !list[n]))
			return 1;
		list += strcspn(list, " ");
	}
	return 0;
}

/* A value of /etc/os-release, quotes removed: 0, or -1 */
static int os_value(const char *text, const char *key, char *v, size_t len)
{
	size_t		 n = strlen(key);
	const char	*line = text;

	while (line && *line) {
		if (!strncmp(line, key, n) && line[n] == '=') {
			const char *s = line + n + 1;
			size_t k = strcspn(s, "\n");

			if (k && (*s == '"' || *s == '\'')) {
				s++;
				k = k >= 2 ? k - 2 : 0;
			}
			snprintf(v, len, "%.*s", (int)k, s);
			return 0;
		}
		line = strchr(line, '\n');
		if (line)
			line++;
	}
	return -1;
}

/*
 * Debian, Ubuntu and Proxmox VE rebuild the initrd with update-initramfs;
 * RHEL and its rebuilds, Fedora and SUSE with dracut. *el9: RHEL 9 or a
 * rebuild, whose kernel builds no FC target module.
 */
static enum distro get_distro(char *name, size_t len, int *el9)
{
	static const char *const dracut[] = {
		"rhel", "fedora", "centos", "suse", "opensuse", "sles",
		"opensuse-tumbleweed", "opensuse-leap", "sle-micro",
	};
	char		 p[PATHLEN], ids[256] = "", v[128];
	char		*text;
	enum distro	 d = DISTRO_UNKNOWN;
	size_t		 i;

	*el9 = 0;
	snprintf(name, len, "unknown distribution");
	if (mkpath(p, "%s/etc/os-release", fab_prep_root) ||
	    !(text = read_all(p))) {
		if (mkpath(p, "%s/usr/lib/os-release", fab_prep_root) ||
		    !(text = read_all(p)))
			return d;
	}
	if (!os_value(text, "PRETTY_NAME", v, sizeof(v)) ||
	    !os_value(text, "ID", v, sizeof(v)))
		snprintf(name, len, "%s", v);
	if (!os_value(text, "ID", v, sizeof(v)))
		snprintf(ids, sizeof(ids), "%s", v);
	if (!os_value(text, "ID_LIKE", v, sizeof(v)))
		snprintf(ids + strlen(ids), sizeof(ids) - strlen(ids), " %s", v);
	if (has_word(ids, "debian") || has_word(ids, "ubuntu"))
		d = DISTRO_DEBIAN;
	for (i = 0; d == DISTRO_UNKNOWN && i < sizeof(dracut) / sizeof(dracut[0]); i++)
		if (has_word(ids, dracut[i]))
			d = DISTRO_DRACUT;
	if (has_word(ids, "rhel") && !os_value(text, "VERSION_ID", v, sizeof(v)) &&
	    atoi(v) == 9)
		*el9 = 1;
	free(text);
	return d;
}

/*
 * Where modprobe finds module name for release: its modules.dep path,
 * relative to /lib/modules/<release>. 0, 1 when not listed, -1 when
 * modules.dep can't be read.
 */
static int module_path(const char *release, const char *name, char *path,
		       size_t len)
{
	static const char *const dirs[] = { "lib/modules", "usr/lib/modules" };
	char	 p[PATHLEN], *text = NULL, *line, *save = NULL;
	size_t	 i, n = strlen(name);
	int	 ret = 1;

	for (i = 0; !text && i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (!mkpath(p, "%s/%s/%s/modules.dep", fab_prep_root, dirs[i],
			    release))
			text = read_all(p);
	if (!text)
		return -1;
	for (line = strtok_r(text, "\n", &save); line && ret;
	     line = strtok_r(NULL, "\n", &save)) {
		char		*colon = strchr(line, ':');
		const char	*b;

		if (!colon)
			continue;
		*colon = '\0';
		b = base(line);
		if (strncmp(b, name, n) || strncmp(b + n, ".ko", 3) ||
		    (b[n + 3] && b[n + 3] != '.'))
			continue;
		snprintf(path, len, "%s", line);
		ret = 0;
	}
	free(text);
	return ret;
}

static void print_initrd(FILE *out, enum distro d)
{
	if (d == DISTRO_DEBIAN) {
		fprintf(out, "    update-initramfs -u\n");
	} else if (d == DISTRO_DRACUT) {
		fprintf(out, "    dracut -f\n");
	} else {
		fprintf(out, "    # Debian, Ubuntu, Proxmox VE:\n"
			"    update-initramfs -u\n"
			"    # RHEL, Rocky, openSUSE:\n"
			"    dracut -f\n");
	}
}

static int is_listed(const char *wwn, const char (*listed)[FAB_WWN_MAX],
		     int n)
{
	int i;

	for (i = 0; i < n; i++)
		if (!strcmp(listed[i], wwn))
			return 1;
	return 0;
}

static void print_port(FILE *out, const struct prep_port *pp,
		       const char *state)
{
	struct uses	*u = calloc(1, sizeof(*u));
	int		 i;

	fprintf(out, "  %s %s %s %s %s: %s\n", pp->wwn, pp->host, pp->pci,
		pp->id, pp->driver, state);
	if (!u)
		return;
	use_host(u, pp->hostdir);
	for (i = 0; i < u->n; i++)
		fprintf(out, "    in use: %s\n", u->line[i]);
	free(u);
}

/* ---- qla2xxx ---- */

/*
 * Every qla2xxx port on this host: whether one isn't in listed, named in
 * sib. 0 none, 1 one or more, -1 with errbuf when a driver can't be read
 * (then the module-wide choice can't be made).
 */
static int unlisted_qla(const char (*listed)[FAB_WWN_MAX], int n_listed,
			char *sib, size_t len, char *errbuf, size_t errlen)
{
	char		 p[PATHLEN], v[64], wwn[FAB_WWN_MAX], l[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	ssize_t		 k;
	int		 ret = 0;

	sib[0] = '\0';
	if (mkpath(p, "%s/class/fc_host", sysfs_root) || !(d = opendir(p))) {
		set_err(errbuf, errlen, "cannot list %s/class/fc_host", sysfs_root);
		return -1;
	}
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		if (mkpath(p, "%s/class/fc_host/%s/port_name", sysfs_root,
			   e->d_name) || fab_read(p, v, sizeof(v)) ||
		    fab_fc_wwn(v, wwn) ||
		    mkpath(p, "%s/class/fc_host/%s/device/../driver",
			   sysfs_root, e->d_name) ||
		    (k = readlink(p, l, sizeof(l) - 1)) < 0) {
			set_err(errbuf, errlen, "%s: cannot read its port name and driver, so whether qlini_mode=disabled would turn it into a target is unknown",
				e->d_name);
			ret = -1;
			break;
		}
		l[k] = '\0';
		if (strcmp(base(l), "qla2xxx") || is_listed(wwn, listed, n_listed))
			continue;
		snprintf(sib + strlen(sib), len - strlen(sib), "%s%s (%s)",
			 ret ? ", " : "", wwn, e->d_name);
		ret = 1;
	}
	closedir(d);
	return ret;
}

static int prepare_qla(FILE *out, struct prep_port *pp, int n,
		       const char (*listed)[FAB_WWN_MAX], int n_listed,
		       enum distro dist, const char *release, char *errbuf,
		       size_t errlen)
{
	char	mode[32], hmode[32], p[PATHLEN], reason[512], sib[512];
	int	i, any = 0, need = 0, host_only = 1, unlisted;
	int	ready[FAB_MAX_FC_PORTS * 2];

	for (i = 0; i < n; i++)
		if (!strcmp(pp[i].driver, "qla2xxx"))
			any = 1;
	if (!any)
		return 0;
	if (fab_qla_param("qlini_mode", mode, sizeof(mode))) {
		set_err(errbuf, errlen, "cannot read the qla2xxx parameter qlini_mode");
		return -1;
	}
	fprintf(out, "qla2xxx (tcm_qla2xxx):\n");
	for (i = 0; i < n; i++) {
		char state[256];

		if (strcmp(pp[i].driver, "qla2xxx"))
			continue;
		ready[i] = fabric_qla2xxx.check_port(pp[i].wwn, reason,
						     sizeof(reason)) >= 0;
		hmode[0] = '\0';
		if (!mkpath(p, "%s/class/scsi_host/%s/qlini_mode", sysfs_root,
			    pp[i].host) && !access(p, F_OK) &&
		    fab_qla_host_mode(p, hmode, sizeof(hmode))) {
			set_err(errbuf, errlen, "%s: cannot read %s", pp[i].wwn, p);
			return -1;
		}
		if (hmode[0])
			snprintf(state, sizeof(state), "qlini_mode=%s, %s qlini_mode=%s, %s",
				 mode, pp[i].host, hmode, ready[i] ? "ready" :
				 "not a target");
		else
			snprintf(state, sizeof(state), "qlini_mode=%s, %s",
				 mode, ready[i] ? "ready" : "not a target");
		print_port(out, &pp[i], state);
		if (!ready[i]) {
			need = 1;
			if (strcmp(mode, "dual") || !hmode[0])
				host_only = 0;
		}
	}
	if (need && host_only) {
		/* Dual already: only the ports' own mode */
		fprintf(out, "  after each boot, before mhvtl-fabrics apply runs:\n");
		for (i = 0; i < n; i++)
			if (!strcmp(pp[i].driver, "qla2xxx") && !ready[i])
				fprintf(out, "    echo disabled > /sys/class/scsi_host/%s/qlini_mode\n",
					pp[i].host);
	} else if (need) {
		unlisted = unlisted_qla(listed, n_listed, sib, sizeof(sib),
					errbuf, errlen);
		if (unlisted < 0)
			return -1;
		fprintf(out, "  module options:\n");
		fprintf(out, "    echo 'options qla2xxx qlini_mode=%s' > /etc/modprobe.d/qla2xxx-target.conf\n",
			unlisted ? "dual" : "disabled");
		if (kernel_at_least(release, 6, 19))
			fprintf(out, "    echo 'options qla2xxx ql2xtgt_tape_enable=1' >> /etc/modprobe.d/qla2xxx-target.conf\n");
		fprintf(out, "  qla2xxx loads from the initrd: rebuild it and reboot:\n");
		print_initrd(out, dist);
		if (unlisted) {
			fprintf(out, "  dual, because %s must stay initiator (not in fabrics.conf FC or --port); after each boot, before mhvtl-fabrics apply runs:\n",
				sib);
			for (i = 0; i < n; i++)
				if (!strcmp(pp[i].driver, "qla2xxx") && !ready[i])
					fprintf(out, "    echo disabled > /sys/class/scsi_host/%s/qlini_mode\n",
						pp[i].host);
		}
	}
	/* Not built for this kernel: a note says so at the end */
	if (module_path(release, "tcm_qla2xxx", reason, sizeof(reason)) <= 0 &&
	    (mkpath(p, "%s/module/tcm_qla2xxx", sysfs_root) || access(p, F_OK)))
		fprintf(out, "  tcm_qla2xxx is not loaded; mhvtl-fabrics.service loads it, or now:\n"
			"    modprobe tcm_qla2xxx\n");
	return 0;
}

/* ---- efct ---- */

#define EFCT_RULES	"/etc/udev/rules.d/70-mhvtl-efct.rules"
#define INITRAMFS_MODULES	"/etc/initramfs-tools/modules"
#define DRACUT_CONF_D	"/etc/dracut.conf.d"

static int is_mover(const struct prep_port *pp)
{
	return !strcmp(pp->driver, "lpfc") && !strcmp(pp->id, EFCT_OVERRIDE_ID);
}

/* Whether a line of /etc/initramfs-tools/modules loads efct */
static int initramfs_has_efct(void)
{
	char	 p[PATHLEN], *text, *line, *save = NULL;
	int	 found = 0;

	if (mkpath(p, "%s" INITRAMFS_MODULES, fab_prep_root) ||
	    !(text = read_all(p)))
		return 0;
	for (line = strtok_r(text, "\n", &save); line && !found;
	     line = strtok_r(NULL, "\n", &save)) {
		line += strspn(line, " \t");
		found = !strncmp(line, "efct", 4) &&
			(!line[4] || line[4] == ' ' || line[4] == '\t');
	}
	free(text);
	return found;
}

/* Whether an add_drivers line of a dracut.conf.d/ *.conf names efct */
static int dracut_has_efct(void)
{
	char		 p[PATHLEN], *text, *line, *save, *c;
	DIR		*d;
	struct dirent	*e;
	int		 found = 0;
	size_t		 k;

	if (mkpath(p, "%s" DRACUT_CONF_D, fab_prep_root) || !(d = opendir(p)))
		return 0;
	while (!found && (e = readdir(d))) {
		k = strlen(e->d_name);
		if (k < 5 || strcmp(e->d_name + k - 5, ".conf") ||
		    mkpath(p, "%s" DRACUT_CONF_D "/%s", fab_prep_root,
			   e->d_name) || !(text = read_all(p)))
			continue;
		save = NULL;
		for (line = strtok_r(text, "\n", &save); line && !found;
		     line = strtok_r(NULL, "\n", &save)) {
			line += strspn(line, " \t");
			if (strncmp(line, "add_drivers", 11))
				continue;
			for (c = line + 11; *c; c++)
				if (strchr("+=\"'\t", *c))
					*c = ' ';
			found = has_word(line + 11, "efct");
		}
		free(text);
	}
	closedir(d);
	return found;
}

/* Whether the efct rules file has a rule for PCI function pci */
static int rule_has(const char *rules, const char *pci)
{
	char want[96];

	snprintf(want, sizeof(want), "KERNEL==\"%s\"", pci);
	return rules && strstr(rules, want);
}

static void prepare_efct(FILE *out, struct prep_port *pp, int n,
			 enum distro dist, const char *release)
{
	char	path[PATHLEN], warn[512], p[PATHLEN], *rules = NULL;
	int	i, any = 0, move = 0, rc, missing = 0, oot = 0;
	int	deb_need, dracut_need, mod_set;

	for (i = 0; i < n; i++) {
		if (!strcmp(pp[i].driver, "efct"))
			any = 1;
		else if (is_mover(&pp[i]))
			any = move = 1;
	}
	if (!any)
		return;
	fprintf(out, "efct (experimental):\n");
	for (i = 0; i < n; i++) {
		if (!strcmp(pp[i].driver, "efct"))
			print_port(out, &pp[i], "ready");
		else if (is_mover(&pp[i]))
			print_port(out, &pp[i], "not a target, move it to efct");
	}
	rc = module_path(release, "efct", path, sizeof(path));
	if (rc > 0)
		fprintf(out, "  efct is not built for kernel %s\n", release);
	oot = !rc && strncmp(path, "kernel/", 7);

	/*
	 * efct goes in the initrd modules for a moved port (lpfc is in the
	 * initrd, so the rule must be, and its kmod load needs efct there)
	 * and for an efct.ko outside kernel/: initramfs-tools adds
	 * kernel/drivers/scsi by path, so the initrd would hold only the
	 * in-tree copy. Steps already in the files are not printed again.
	 */
	deb_need = dist != DISTRO_DRACUT && !initramfs_has_efct();
	dracut_need = dist != DISTRO_DEBIAN && !dracut_has_efct();
	mod_set = dist == DISTRO_DEBIAN ? !deb_need :
		  dist == DISTRO_DRACUT ? !dracut_need :
		  !deb_need || !dracut_need;
	if (!move && !oot)
		deb_need = dracut_need = 0;
	if (oot)
		fprintf(out, "  efct for kernel %s is %s, outside kernel/: %s\n",
			release, path, mod_set ?
			"efct is in the initrd modules, so the initrd holds it" :
			"unless efct is in the initrd modules (below), the initrd loads the in-tree efct");

	if (move) {
		if (!mkpath(p, "%s" EFCT_RULES, fab_prep_root))
			rules = read_all(p);
		for (i = 0; i < n; i++)
			if (is_mover(&pp[i]) && !rule_has(rules, pp[i].pci))
				missing = 1;
		for (i = 0; i < n; i++)
			if (is_mover(&pp[i]) && rule_has(rules, pp[i].pci))
				fprintf(out, "  udev rule for %s: already in " EFCT_RULES "\n",
					pp[i].pci);
		if (missing)
			fprintf(out, "  a udev rule sets driver_override at every boot and loads efct:\n");
		for (i = 0; i < n; i++) {
			if (is_mover(&pp[i]) && !rule_has(rules, pp[i].pci))
				fprintf(out, "    echo 'ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"%s\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"' >> " EFCT_RULES "\n",
					pp[i].pci);
		}
		free(rules);
	}
	if ((move || oot) && mod_set)
		fprintf(out, "  efct: already in the initrd modules\n");
	if (missing || deb_need || dracut_need) {
		fprintf(out, missing ?
			"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n" :
			"  add efct to the initrd modules and rebuild it:\n");
		if (deb_need)
			fprintf(out, "%s    echo efct >> " INITRAMFS_MODULES "\n",
				dist == DISTRO_UNKNOWN ? "    # Debian, Ubuntu, Proxmox VE:\n" : "");
		if (dracut_need)
			fprintf(out, "%s    echo 'add_drivers+=\" efct \"' > " DRACUT_CONF_D "/mhvtl-efct.conf\n",
				dist == DISTRO_UNKNOWN ? "    # RHEL, Rocky, openSUSE:\n" : "");
		print_initrd(out, dist);
	}
	if (move) {
		fprintf(out, "  to move a port now, after stopping whatever uses it:\n");
		for (i = 0; i < n; i++) {
			if (!is_mover(&pp[i]))
				continue;
			fprintf(out, "    echo efct > /sys/bus/pci/devices/%s/driver_override\n"
				"    echo %s > /sys/bus/pci/drivers/lpfc/unbind\n"
				"    echo %s > /sys/bus/pci/drivers_probe\n",
				pp[i].pci, pp[i].pci, pp[i].pci);
		}
	}
	if (fabric_efct.status_warning &&
	    fabric_efct.status_warning(warn, sizeof(warn)))
		fprintf(out, "  warning: %s\n", warn);
}

/* ---- the command ---- */

int fab_fc_prepare(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
		   const char (*listed)[FAB_WWN_MAX], int n_listed,
		   char *errbuf, size_t errlen)
{
	struct prep_port	*pp;
	char			 name[128], release[128], p[PATHLEN];
	char			 path[PATHLEN], warn[512], *text = NULL;
	enum distro		 dist;
	int			 i, k, el9, ret = 0, qla = 0, other = 0;
	size_t			 len = 0;
	FILE			*buf;

	if (n > FAB_MAX_FC_PORTS * 2) {
		set_err(errbuf, errlen, "more than %d ports", FAB_MAX_FC_PORTS * 2);
		return -1;
	}
	pp = calloc(n ? n : 1, sizeof(*pp));
	if (!pp)
		return -1;
	for (i = 0; i < n; i++)
		snprintf(pp[i].wwn, sizeof(pp[i].wwn), "%s", ports[i]);
	qsort(pp, n, sizeof(*pp), cmp_wwn);
	for (i = k = 0; i < n; i++)
		if (!k || strcmp(pp[k - 1].wwn, pp[i].wwn))
			pp[k++] = pp[i];
	n = k;
	/* Complete discovery for every port before anything is printed */
	for (i = 0; i < n; i++) {
		if (discover(&pp[i], errbuf, errlen)) {
			free(pp);
			return 2;
		}
		if (!strcmp(pp[i].driver, "qla2xxx"))
			qla = 1;
		else if (strcmp(pp[i].driver, "efct") &&
			 (strcmp(pp[i].driver, "lpfc") ||
			  strcmp(pp[i].id, EFCT_OVERRIDE_ID)))
			other = 1;
	}

	/* Printed to memory first, so a refusal prints nothing */
	buf = open_memstream(&text, &len);
	if (!buf) {
		free(pp);
		return -1;
	}
	kernel_release(release, sizeof(release));
	dist = get_distro(name, sizeof(name), &el9);
	fprintf(buf, "kernel %s, %s: %s\n", release, name,
		dist == DISTRO_DEBIAN ? "initrd by update-initramfs" :
		dist == DISTRO_DRACUT ? "initrd by dracut" :
		"initrd tool unknown, both are shown");
	mounts = NULL;
	if (!mkpath(p, "%s/proc/self/mounts", fab_prep_root))
		mounts = read_all(p);

	if (prepare_qla(buf, pp, n, listed, n_listed, dist, release, errbuf,
			errlen))
		ret = 2;
	if (!ret)
		prepare_efct(buf, pp, n, dist, release);
	if (!ret && other) {
		fprintf(buf, "no FC target driver for:\n");
		for (i = 0; i < n; i++) {
			if (!strcmp(pp[i].driver, "qla2xxx") ||
			    !strcmp(pp[i].driver, "efct") || is_mover(&pp[i]))
				continue;
			print_port(buf, &pp[i], !strcmp(pp[i].driver, "lpfc") ?
				   "efct takes only LPe31000/LPe32000 (" EFCT_OVERRIDE_ID ") functions" :
				   "not a driver mhvtl-fabrics exports");
		}
	}
	if (!ret && qla) {
		if (fabric_qla2xxx.status_warning &&
		    fabric_qla2xxx.status_warning(warn, sizeof(warn)))
			fprintf(buf, "note: %s\n", warn);
		if (!kernel_at_least(release, 6, 19))
			fprintf(buf, "note: FC-Tape (ql2xtgt_tape_enable) needs Linux 6.19 or later\n");
		if (module_path(release, "tcm_qla2xxx", path, sizeof(path)) > 0) {
			fprintf(buf, "note: tcm_qla2xxx is not built for kernel %s\n",
				release);
			if (el9)
				fprintf(buf, "note: EL9 kernels build no FC target modules; build tcm_qla2xxx as a kmod from the matching kernel SRPM (CONFIG_TCM_QLA2XXX=m)\n");
		}
	}
	fclose(buf);
	free(mounts);
	mounts = NULL;
	if (!ret)
		fputs(text, out);
	free(text);
	free(pp);
	return ret;
}
