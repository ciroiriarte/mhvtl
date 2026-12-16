/*
 * mhvtl-fabrics fc-prepare: what it takes to make FC ports target ports.
 *
 * For each port: fc_host -> SCSI host -> PCI function -> bound driver and
 * PCI ID, and the disks, dm maps, LVM volumes and mounts behind the SCSI
 * host. Then, per driver, the commands mhvtl-fabrics(1) FIBRE CHANNEL
 * describes: qla2xxx module options and the initrd rebuild, or the efct
 * udev rule and the commands that move a port from lpfc to efct.
 *
 * Print mode executes and writes nothing. --apply writes the files print
 * mode shows and rebuilds the initrd in a transaction a manifest records,
 * so a crash at any point can be rolled back with --recover.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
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
	char	err[USE_LEN];		/* the first path that couldn't be read */
};

/* At most: modprobe.d, udev rule, initramfs-tools modules, dracut.conf.d */
#define PLAN_FILES	4

/*
 * What print mode tells the user to write: per file, the lines to write
 * (append 0) or to append, and whether the initrd must be rebuilt.
 * With apply set, what --apply can't do safely is refused: the first
 * reason in refuse.
 */
struct prep_plan {
	int		apply;
	int		n;
	struct {
		char	 path[128];	/* as printed: /etc/... */
		int	 append;
		char	*add;
	} f[PLAN_FILES];
	int		rebuild;
	enum distro	dist;
	char		release[128];
	char		refuse[512];
};

/* The plan the print functions fill; NULL while nothing records */
static struct prep_plan *plan;

static void set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(errbuf, errlen, fmt, ap);
	va_end(ap);
}

/* --apply refuses: the first reason is kept */
static void refuse(const char *fmt, ...)
{
	va_list ap;

	if (!plan || !plan->apply || plan->refuse[0])
		return;
	va_start(ap, fmt);
	vsnprintf(plan->refuse, sizeof(plan->refuse), fmt, ap);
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

/* A directory of the chain behind a SCSI host that can't be opened */
static void use_err(struct uses *u, const char *path)
{
	if (!u->err[0])
		snprintf(u->err, sizeof(u->err), "%s: %s", path, strerror(errno));
}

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

	if (depth > 4 || mkpath(p, "%s/holders", dir))
		return;
	if (!(d = opendir(p))) {
		if (errno != ENOENT)
			use_err(u, p);
		return;
	}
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
	if (!(d = opendir(dir))) {
		use_err(u, dir);
		return;
	}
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

	if (!(d = opendir(tdir))) {
		use_err(u, tdir);
		return;
	}
	while ((e = readdir(d))) {
		/* A LUN without block/ (a tape, a changer) holds no disk */
		if (!strchr(e->d_name, ':') ||
		    mkpath(p, "%s/%s/block", tdir, e->d_name))
			continue;
		if (!(b = opendir(p))) {
			if (errno != ENOENT)
				use_err(u, p);
			continue;
		}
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

	if (!(d = opendir(hostdir))) {
		use_err(u, hostdir);
		return;
	}
	while ((e = readdir(d))) {
		if (!strncmp(e->d_name, "target", 6)) {
			if (!mkpath(p, "%s/%s", hostdir, e->d_name))
				use_target(u, p);
			continue;
		}
		if (strncmp(e->d_name, "rport-", 6) ||
		    mkpath(p, "%s/%s", hostdir, e->d_name))
			continue;
		if (!(r = opendir(p))) {
			use_err(u, p);
			continue;
		}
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
	if (plan)
		plan->rebuild = 1;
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

/*
 * Print the shell line that writes (append 0) or appends line to path, and
 * record it for --apply, which writes the same bytes
 */
static void put_line(FILE *out, const char *path, int append,
		     const char *line)
{
	const char	*safe = "abcdefghijklmnopqrstuvwxyz0123456789_";
	int		 q = line[strspn(line, safe)] != '\0', i;
	char		*add;

	fprintf(out, "    echo %s%s%s %s %s\n", q ? "'" : "", line, q ? "'" : "",
		append ? ">>" : ">", path);
	if (!plan)
		return;
	for (i = 0; i < plan->n && strcmp(plan->f[i].path, path); i++)
		;
	if (i == PLAN_FILES) {
		refuse("more than %d files to write", PLAN_FILES);
		return;
	}
	if (i == plan->n) {
		snprintf(plan->f[i].path, sizeof(plan->f[i].path), "%s", path);
		plan->f[i].append = append;
		plan->n++;
	}
	if (asprintf(&add, "%s%s\n", plan->f[i].add ? plan->f[i].add : "",
		     line) < 0) {
		refuse("out of memory");
		return;
	}
	free(plan->f[i].add);
	plan->f[i].add = add;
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
	if (!u) {
		refuse("%s: out of memory", pp->wwn);
		return;
	}
	use_host(u, pp->hostdir);
	for (i = 0; i < u->n; i++)
		fprintf(out, "    in use: %s\n", u->line[i]);
	if (u->err[0]) {
		refuse("%s: cannot read %s, so what uses it is unknown",
		       pp->wwn, u->err);
	} else if (u->n) {
		char list[512] = "";

		for (i = 0; i < u->n; i++)
			snprintf(list + strlen(list), sizeof(list) - strlen(list),
				 "%s%s", i ? "; " : "", u->line[i]);
		refuse("%s: in use behind %s: %s", pp->wwn, pp->host, list);
	}
	free(u);
}

/* ---- qla2xxx ---- */

#define QLA_CONF	"/etc/modprobe.d/qla2xxx-target.conf"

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

/*
 * qlini_mode=disabled makes every qla2xxx port a target, also the listed
 * ones not in pp (fabrics.conf FC ports left out by --port): --apply
 * refuses when one can't be discovered or has something behind it
 */
static void check_siblings(const struct prep_port *pp, int n)
{
	char		 p[PATHLEN], v[64], l[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	struct prep_port q;
	struct uses	*u;
	ssize_t		 k;
	int		 i;

	if (!plan || !plan->apply)
		return;
	if (mkpath(p, "%s/class/fc_host", sysfs_root) || !(d = opendir(p))) {
		refuse("cannot list %s/class/fc_host", sysfs_root);
		return;
	}
	while ((e = readdir(d)) && !plan->refuse[0]) {
		if (e->d_name[0] == '.')
			continue;
		memset(&q, 0, sizeof(q));
		if (mkpath(p, "%s/class/fc_host/%s/port_name", sysfs_root,
			   e->d_name) || fab_read(p, v, sizeof(v)) ||
		    fab_fc_wwn(v, q.wwn) ||
		    mkpath(p, "%s/class/fc_host/%s/device/../driver",
			   sysfs_root, e->d_name) ||
		    (k = readlink(p, l, sizeof(l) - 1)) < 0) {
			refuse("%s: cannot read its port name and driver",
			       e->d_name);
			break;
		}
		l[k] = '\0';
		for (i = 0; i < n && strcmp(pp[i].wwn, q.wwn); i++)
			;
		if (strcmp(base(l), "qla2xxx") || i < n)
			continue;
		if (discover(&q, plan->refuse, sizeof(plan->refuse)))
			break;
		u = calloc(1, sizeof(*u));
		if (!u) {
			refuse("out of memory");
			break;
		}
		use_host(u, q.hostdir);
		if (u->err[0])
			refuse("%s: cannot read %s, so what uses it is unknown",
			       q.wwn, u->err);
		else if (u->n)
			refuse("%s (%s) would become a target too, and %s sits behind it",
			       q.wwn, q.host, u->line[0]);
		free(u);
	}
	closedir(d);
}

static int prepare_qla(FILE *out, struct prep_port *pp, int n,
		       const char (*listed)[FAB_WWN_MAX], int n_listed,
		       enum distro dist, const char *release, char *errbuf,
		       size_t errlen)
{
	char	mode[32], hmode[32], p[PATHLEN], reason[512], sib[512];
	int	rc;
	int	i, any = 0, need = 0, host_only = 1, unlisted, no_hmode = 0;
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
			if (!hmode[0])
				no_hmode = 1;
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
		/* Dual keeps sib initiator only if a port's own mode can differ */
		if (unlisted && no_hmode)
			refuse("qlini_mode would change for %s too, not in fabrics.conf FC or --port, and dual mode can't keep it initiator: this kernel has no per-host qlini_mode",
			       sib);
		else if (!unlisted)
			check_siblings(pp, n);
		fprintf(out, "  module options:\n");
		put_line(out, QLA_CONF, 0, unlisted ?
			 "options qla2xxx qlini_mode=dual" :
			 "options qla2xxx qlini_mode=disabled");
		if (kernel_at_least(release, 6, 19))
			put_line(out, QLA_CONF, 1,
				 "options qla2xxx ql2xtgt_tape_enable=1");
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
	rc = module_path(release, "tcm_qla2xxx", reason, sizeof(reason));
	if (need && !host_only && rc)
		refuse(rc < 0 ? "cannot read modules.dep of kernel %s" :
		       "tcm_qla2xxx is not built for kernel %s: the ports would be neither initiator nor target",
		       release);
	if (rc <= 0 &&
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
	/* driver_override=efct without efct leaves the function driverless */
	if (move && rc)
		refuse(rc < 0 ? "cannot read modules.dep of kernel %s" :
		       "efct is not built for kernel %s: the port would have no driver",
		       release);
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
			char rule[256];

			if (!is_mover(&pp[i]) || rule_has(rules, pp[i].pci))
				continue;
			snprintf(rule, sizeof(rule), "ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"%s\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"",
				 pp[i].pci);
			put_line(out, EFCT_RULES, 1, rule);
		}
		free(rules);
	}
	if ((move || oot) && mod_set)
		fprintf(out, "  efct: already in the initrd modules\n");
	if (missing || deb_need || dracut_need) {
		fprintf(out, missing ?
			"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n" :
			"  add efct to the initrd modules and rebuild it:\n");
		if (deb_need) {
			if (dist == DISTRO_UNKNOWN)
				fprintf(out, "    # Debian, Ubuntu, Proxmox VE:\n");
			put_line(out, INITRAMFS_MODULES, 1, "efct");
		}
		if (dracut_need) {
			if (dist == DISTRO_UNKNOWN)
				fprintf(out, "    # RHEL, Rocky, openSUSE:\n");
			put_line(out, DRACUT_CONF_D "/mhvtl-efct.conf", 0,
				 "add_drivers+=\" efct \"");
		}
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

/* ---- discovery and the steps ---- */

static void plan_free(struct prep_plan *pl)
{
	int i;

	for (i = 0; i < pl->n; i++) {
		free(pl->f[i].add);
		pl->f[i].add = NULL;
	}
}

/*
 * Discover ports[0..n) and print the steps into *textp (malloc'd), filling
 * pl. 0; 2 refused, the reason in errbuf, *textp NULL; -1 error.
 */
static int prep_text(const char (*ports)[FAB_WWN_MAX], int n,
		     const char (*listed)[FAB_WWN_MAX], int n_listed,
		     struct prep_plan *pl, char **textp, char *errbuf,
		     size_t errlen)
{
	struct prep_port	*pp;
	char			 name[128], p[PATHLEN];
	char			 path[PATHLEN], warn[512], *text = NULL;
	enum distro		 dist;
	int			 i, k, el9, ret = 0, qla = 0, other = 0;
	size_t			 len = 0;
	FILE			*buf;

	*textp = NULL;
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
	plan = pl;
	kernel_release(pl->release, sizeof(pl->release));
	dist = pl->dist = get_distro(name, sizeof(name), &el9);
	fprintf(buf, "kernel %s, %s: %s\n", pl->release, name,
		dist == DISTRO_DEBIAN ? "initrd by update-initramfs" :
		dist == DISTRO_DRACUT ? "initrd by dracut" :
		"initrd tool unknown, both are shown");
	mounts = NULL;
	if (!mkpath(p, "%s/proc/self/mounts", fab_prep_root))
		mounts = read_all(p);

	if (prepare_qla(buf, pp, n, listed, n_listed, dist, pl->release,
			errbuf, errlen))
		ret = 2;
	if (!ret)
		prepare_efct(buf, pp, n, dist, pl->release);
	if (!ret && other) {
		fprintf(buf, "no FC target driver for:\n");
		for (i = 0; i < n; i++) {
			if (!strcmp(pp[i].driver, "qla2xxx") ||
			    !strcmp(pp[i].driver, "efct") || is_mover(&pp[i]))
				continue;
			print_port(buf, &pp[i], !strcmp(pp[i].driver, "lpfc") ?
				   "efct takes only LPe31000/LPe32000 (" EFCT_OVERRIDE_ID ") functions" :
				   "not a driver mhvtl-fabrics exports");
			refuse("%s: no FC target driver takes it (driver %s, PCI ID %s)",
			       pp[i].wwn, pp[i].driver, pp[i].id);
		}
	}
	if (!ret && qla) {
		if (fabric_qla2xxx.status_warning &&
		    fabric_qla2xxx.status_warning(warn, sizeof(warn)))
			fprintf(buf, "note: %s\n", warn);
		if (!kernel_at_least(pl->release, 6, 19))
			fprintf(buf, "note: FC-Tape (ql2xtgt_tape_enable) needs Linux 6.19 or later\n");
		if (module_path(pl->release, "tcm_qla2xxx", path, sizeof(path)) > 0) {
			fprintf(buf, "note: tcm_qla2xxx is not built for kernel %s\n",
				pl->release);
			if (el9)
				fprintf(buf, "note: EL9 kernels build no FC target modules; build tcm_qla2xxx as a kmod from the matching kernel SRPM (CONFIG_TCM_QLA2XXX=m)\n");
		}
	}
	if (!ret && (pl->n || pl->rebuild) && dist == DISTRO_UNKNOWN)
		refuse("%s: which initrd tool rebuilds the initrd is unknown",
		       name);
	plan = NULL;
	fclose(buf);
	free(mounts);
	mounts = NULL;
	if (!ret && pl->refuse[0]) {
		set_err(errbuf, errlen, "%s", pl->refuse);
		ret = 2;
	}
	if (ret)
		free(text);
	else
		*textp = text;
	free(pp);
	return ret;
}

/* ---- the --apply transaction ---- */

/*
 * The manifest, one "key value" per line, written whole each time:
 *
 *	mhvtl-fc-prepare-txn 1
 *	id <transaction id>
 *	phase planned|backed-up|installing|rebuilt|done
 *	outcome installed|rolled-back	(phase done only)
 *	recovering <rollback steps done>
 *	initrd <path>
 *	initrd-backup <path>
 *	file <path>		then, for that file:
 *	existed 0|1
 *	mode <octal>
 *	owner <uid> <gid>
 *	selinux <context>|-
 *	backup <path>|-
 *	staged <path>
 *	new fnv1a64:<hex>	the checksum of the content --apply writes
 *	installed 0|1
 *	end
 *
 * Paths are as printed (/etc/...), under fab_prep_root. The checksum
 * tells whether a file holds what --apply wrote; it guards against
 * accidents, not attacks.
 */
#define TXN_DIR		"/var/lib/mhvtl"
#define TXN_PATH	TXN_DIR "/fc-prepare.txn"
#define TXN_LOCK	TXN_DIR "/fc-prepare.lock"
#define TXN_MAGIC	"mhvtl-fc-prepare-txn 1"
#define SUM_LEN		32

char fab_prep_kill_at[64];
char fab_prep_fail_at[128];
char fab_prep_initrd_cmd[512];
char fab_prep_txn_id[64];
void (*fab_prep_hook)(const char *point);

struct txn_file {
	char	 path[128];
	int	 existed, installed;
	unsigned mode, uid, gid;
	char	 selinux[256];		/* "" without one */
	char	 backup[PATHLEN];	/* "" when !existed */
	char	 staged[PATHLEN];
	char	 sum[SUM_LEN];
	char	*data;			/* the new content, while applying */
	size_t	 len;
};

struct txn {
	char		id[64];
	char		phase[16];
	char		outcome[16];
	int		recovering;
	char		initrd[PATHLEN];
	char		initrd_backup[PATHLEN];
	int		n;
	struct txn_file	f[PLAN_FILES];
};

/* path under fab_prep_root */
static int real(char *buf, const char *path)
{
	return mkpath(buf, "%s%s", fab_prep_root, path);
}

/*
 * A boundary of the transaction. Test hooks: fab_prep_hook sees it, and
 * fab_prep_kill_at names the one that dies with SIGKILL.
 */
static void point(const char *fmt, ...)
{
	char	name[64];
	va_list	ap;

	va_start(ap, fmt);
	vsnprintf(name, sizeof(name), fmt, ap);
	va_end(ap);
	if (fab_prep_hook)
		fab_prep_hook(name);
	if (fab_prep_kill_at[0] && !strcmp(fab_prep_kill_at, name)) {
		fflush(NULL);
		raise(SIGKILL);
	}
}

/* Test hook: whether the comma-separated fab_prep_fail_at names this */
static int fail_at(const char *fmt, ...)
{
	char		 name[64];
	const char	*s = fab_prep_fail_at;
	size_t		 k;
	va_list		 ap;

	va_start(ap, fmt);
	vsnprintf(name, sizeof(name), fmt, ap);
	va_end(ap);
	k = strlen(name);
	while (*s) {
		if (!strncmp(s, name, k) && (s[k] == ',' || !s[k])) {
			errno = EIO;
			return 1;
		}
		s += strcspn(s, ",");
		s += *s == ',';
	}
	return 0;
}

static void sum_buf(const char *data, size_t len, char *sum)
{
	unsigned long long	h = 0xcbf29ce484222325ULL;
	size_t			i;

	for (i = 0; i < len; i++) {
		h ^= (unsigned char)data[i];
		h *= 0x100000001b3ULL;
	}
	snprintf(sum, SUM_LEN, "fnv1a64:%016llx", h);
}

/* A whole file (real path), "" when empty: malloc'd, or NULL with errno */
static char *slurp(const char *path, size_t *lenp)
{
	char	*buf = NULL, *nb;
	size_t	 len = 0, cap = 0;
	ssize_t	 k;
	int	 fd = open(path, O_RDONLY | O_CLOEXEC), e;

	if (fd < 0)
		return NULL;
	for (;;) {
		if (len + 4096 + 1 > cap) {
			cap = cap ? cap * 2 : 8192;
			nb = realloc(buf, cap);
			if (!nb) {
				e = ENOMEM;
				goto fail;
			}
			buf = nb;
		}
		k = read(fd, buf + len, cap - len - 1);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			e = errno;
			goto fail;
		}
		if (!k)
			break;
		len += k;
	}
	close(fd);
	buf[len] = '\0';
	*lenp = len;
	return buf;
fail:
	free(buf);
	close(fd);
	errno = e;
	return NULL;
}

/* The checksum of a file (real path): 0, or -1 with errno */
static int sum_file(const char *path, char *sum)
{
	size_t	 len;
	char	*data = slurp(path, &len);

	if (!data)
		return -1;
	sum_buf(data, len, sum);
	free(data);
	return 0;
}

static int write_all(int fd, const char *data, size_t len)
{
	ssize_t k;

	while (len) {
		k = write(fd, data, len);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0)
			return -1;
		data += k;
		len -= k;
	}
	return 0;
}

/*
 * fsync the directory holding path (real), so a rename or unlink in it is
 * durable: fsync(2), "an explicit fsync() on a file descriptor for the
 * directory is also needed" (https://man7.org/linux/man-pages/man2/fsync.2.html)
 */
static int sync_dir(const char *path)
{
	char	 d[PATHLEN], *slash;
	int	 fd, r;

	snprintf(d, sizeof(d), "%s", path);
	slash = strrchr(d, '/');
	if (!slash)
		return -1;
	if (slash == d)
		slash[1] = '\0';
	else
		*slash = '\0';
	fd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	r = fsync(fd);
	close(fd);
	return r;
}

static int unlink_sync(const char *path)
{
	if (unlink(path))
		return errno == ENOENT ? 0 : -1;
	return sync_dir(path);
}

/* mode, owner and SELinux context of f on fd */
static int set_meta(int fd, const struct txn_file *f)
{
	struct stat st;

	if (fchmod(fd, f->mode) || fstat(fd, &st))
		return -1;
	if ((st.st_uid != f->uid || st.st_gid != f->gid) &&
	    fchown(fd, f->uid, f->gid))
		return -1;
	if (f->selinux[0] &&
	    fsetxattr(fd, "security.selinux", f->selinux,
		      strlen(f->selinux) + 1, 0))
		return -1;
	return 0;
}

/*
 * Write data to a new file dst (real path; excl: it must not exist), with
 * meta (or mode only), fsync it, then its directory. src instead of data:
 * a copy of that file.
 */
static int put_sync(const char *dst, const char *data, size_t len,
		    const char *src, const struct txn_file *meta,
		    unsigned mode, int excl)
{
	char	 chunk[65536];
	ssize_t	 k;
	int	 in = -1, out, e = 0;

	if (src && (in = open(src, O_RDONLY | O_CLOEXEC)) < 0)
		return -1;
	out = open(dst, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC |
		   (excl ? O_EXCL : O_TRUNC), 0600);
	if (out < 0) {
		e = errno;
		goto done;
	}
	if (!src && write_all(out, data, len))
		e = errno;
	while (src && !e && (k = read(in, chunk, sizeof(chunk))) != 0) {
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0 || write_all(out, chunk, k))
			e = errno;
	}
	if (!e && (meta ? set_meta(out, meta) : fchmod(out, mode)))
		e = errno;
	if (!e && fsync(out))
		e = errno;
	if (close(out) && !e)
		e = errno;
	if (!e && sync_dir(dst))
		e = errno;
done:
	if (in >= 0)
		close(in);
	errno = e;
	return e ? -1 : 0;
}

/* Read up to len bytes: the count, or -1 */
static ssize_t read_full(int fd, char *buf, size_t len)
{
	size_t	got = 0;
	ssize_t	k;

	while (got < len) {
		k = read(fd, buf + got, len - got);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0)
			return -1;
		if (!k)
			break;
		got += k;
	}
	return got;
}

/* 1 same bytes, 0 not, -1 one can't be read (errno). Streams: initrds are big. */
static int same_file(const char *a, const char *b)
{
	static char	ba[65536], bb[65536];
	ssize_t		ka, kb;
	int		fa, fb, r = -1, e = 0;

	fa = open(a, O_RDONLY | O_CLOEXEC);
	if (fa < 0)
		return -1;
	fb = open(b, O_RDONLY | O_CLOEXEC);
	if (fb < 0) {
		e = errno;
		close(fa);
		errno = e;
		return -1;
	}
	for (;;) {
		ka = read_full(fa, ba, sizeof(ba));
		kb = read_full(fb, bb, sizeof(bb));
		if (ka < 0 || kb < 0) {
			e = errno;
			break;
		}
		if (ka != kb || memcmp(ba, bb, ka)) {
			r = 0;
			break;
		}
		if (!ka) {
			r = 1;
			break;
		}
	}
	close(fa);
	close(fb);
	errno = e;
	return r;
}

static int txn_save(const struct txn *t, const char *label)
{
	char	 path[PATHLEN], tmp[PATHLEN], *text = NULL;
	size_t	 len = 0;
	FILE	*fp;
	int	 i, fd, r;

	if (real(path, TXN_PATH) || mkpath(tmp, "%s.tmp", path))
		return -1;
	fp = open_memstream(&text, &len);
	if (!fp)
		return -1;
	fprintf(fp, TXN_MAGIC "\nid %s\nphase %s\n", t->id, t->phase);
	if (t->outcome[0])
		fprintf(fp, "outcome %s\n", t->outcome);
	fprintf(fp, "recovering %d\ninitrd %s\ninitrd-backup %s\n",
		t->recovering, t->initrd, t->initrd_backup);
	for (i = 0; i < t->n; i++) {
		const struct txn_file *f = &t->f[i];

		fprintf(fp, "file %s\nexisted %d\nmode %04o\nowner %u %u\n"
			"selinux %s\nbackup %s\nstaged %s\nnew %s\ninstalled %d\n",
			f->path, f->existed, f->mode, f->uid, f->gid,
			f->selinux[0] ? f->selinux : "-",
			f->backup[0] ? f->backup : "-", f->staged, f->sum,
			f->installed);
	}
	fprintf(fp, "end\n");
	if (fclose(fp)) {
		free(text);
		return -1;
	}
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
		  0644);
	r = fd < 0 || write_all(fd, text, len) || fsync(fd);
	if (fd >= 0 && close(fd))
		r = 1;
	free(text);
	if (r)
		return -1;
	/* Killed here, the old manifest is whole and still the record */
	point("torn:%s", label);
	return rename(tmp, path) || sync_dir(path) ? -1 : 0;
}

static int valid_path(const char *s)
{
	return s[0] == '/' && !strstr(s, "/../") && strlen(s) < 128;
}

/* 0 read; 1 no manifest; -1 unreadable or not valid, why in errbuf */
static int txn_load(struct txn *t, char *errbuf, size_t errlen)
{
	char		 path[PATHLEN], *line = NULL, *v;
	size_t		 cap = 0;
	ssize_t		 k;
	FILE		*fp;
	struct txn_file	*f = NULL;
	int		 i, ln = 0, end = 0, bad = 0;
	struct stat	 st;

	memset(t, 0, sizeof(*t));
	if (real(path, TXN_PATH))
		return -1;
	fp = fopen(path, "re");
	if (!fp) {
		if (errno == ENOENT)
			return 1;
		set_err(errbuf, errlen, "cannot read %s: %s", path,
			strerror(errno));
		return -1;
	}
	/*
	 * --recover restores and deletes the files it names: only a manifest
	 * no one else could have written counts
	 */
	if (fstat(fileno(fp), &st) || !S_ISREG(st.st_mode) ||
	    (st.st_uid && st.st_uid != geteuid()) || (st.st_mode & 022)) {
		set_err(errbuf, errlen, "%s is not a regular file owned by root and writable only by it",
			path);
		fclose(fp);
		return -1;
	}
	while (!bad && (k = getline(&line, &cap, fp)) > 0) {
		if (line[k - 1] != '\n' || end) {
			bad = 1;
			break;
		}
		line[k - 1] = '\0';
		if (!ln++) {
			bad = strcmp(line, TXN_MAGIC);
			continue;
		}
		v = strchr(line, ' ');
		if (v)
			*v++ = '\0';
		if (!strcmp(line, "end") && !v) {
			end = 1;
			continue;
		}
		if (!v) {
			bad = 1;
		} else if (!strcmp(line, "id")) {
			snprintf(t->id, sizeof(t->id), "%s", v);
		} else if (!strcmp(line, "phase")) {
			snprintf(t->phase, sizeof(t->phase), "%s", v);
		} else if (!strcmp(line, "outcome")) {
			snprintf(t->outcome, sizeof(t->outcome), "%s", v);
		} else if (!strcmp(line, "recovering")) {
			bad = sscanf(v, "%d", &t->recovering) != 1;
		} else if (!strcmp(line, "initrd")) {
			bad = !valid_path(v);
			snprintf(t->initrd, sizeof(t->initrd), "%s", v);
		} else if (!strcmp(line, "initrd-backup")) {
			bad = !valid_path(v);
			snprintf(t->initrd_backup, sizeof(t->initrd_backup), "%s", v);
		} else if (!strcmp(line, "file")) {
			if (t->n == PLAN_FILES || !valid_path(v)) {
				bad = 1;
				break;
			}
			f = &t->f[t->n++];
			snprintf(f->path, sizeof(f->path), "%s", v);
		} else if (!f) {
			bad = 1;
		} else if (!strcmp(line, "existed")) {
			bad = sscanf(v, "%d", &f->existed) != 1;
		} else if (!strcmp(line, "mode")) {
			bad = sscanf(v, "%o", &f->mode) != 1;
		} else if (!strcmp(line, "owner")) {
			bad = sscanf(v, "%u %u", &f->uid, &f->gid) != 2;
		} else if (!strcmp(line, "selinux")) {
			snprintf(f->selinux, sizeof(f->selinux), "%s",
				 strcmp(v, "-") ? v : "");
		} else if (!strcmp(line, "backup")) {
			bad = strcmp(v, "-") && !valid_path(v);
			snprintf(f->backup, sizeof(f->backup), "%s",
				 strcmp(v, "-") ? v : "");
		} else if (!strcmp(line, "staged")) {
			bad = !valid_path(v);
			snprintf(f->staged, sizeof(f->staged), "%s", v);
		} else if (!strcmp(line, "new")) {
			snprintf(f->sum, sizeof(f->sum), "%s", v);
		} else if (!strcmp(line, "installed")) {
			bad = sscanf(v, "%d", &f->installed) != 1;
		} else {
			bad = 1;
		}
	}
	free(line);
	fclose(fp);
	if (!bad && (!end || !t->id[0] || !t->initrd[0] ||
		     !t->initrd_backup[0] ||
		     (strcmp(t->phase, "planned") &&
		      strcmp(t->phase, "backed-up") &&
		      strcmp(t->phase, "installing") &&
		      strcmp(t->phase, "rebuilt") && strcmp(t->phase, "done"))))
		bad = 1;
	for (i = 0; !bad && i < t->n; i++)
		bad = !t->f[i].staged[0] || !t->f[i].sum[0] ||
		      (t->f[i].existed && !t->f[i].backup[0]);
	if (bad) {
		set_err(errbuf, errlen, "%s is not a valid fc-prepare record (line %d)",
			path, ln);
		return -1;
	}
	return 0;
}

/* The lock all of --apply and --recover hold: an fd, -2 busy, -1 error */
static int txn_lock(char *errbuf, size_t errlen)
{
	char		p[PATHLEN];
	struct stat	st;
	int		fd;

	if (real(p, TXN_DIR) || (mkdir(p, 0755) && errno != EEXIST) ||
	    lstat(p, &st)) {
		set_err(errbuf, errlen, "cannot create %s: %s", p, strerror(errno));
		return -1;
	}
	if (!S_ISDIR(st.st_mode) || (st.st_uid && st.st_uid != geteuid()) ||
	    (st.st_mode & 022)) {
		set_err(errbuf, errlen, "%s is not a directory owned by root and writable only by it",
			p);
		return -1;
	}
	if (real(p, TXN_LOCK) ||
	    (fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644)) < 0) {
		set_err(errbuf, errlen, "cannot open %s: %s", p, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		set_err(errbuf, errlen, "another fc-prepare holds %s", p);
		close(fd);
		return -2;
	}
	return fd;
}

/* What a manual undo of t is: restore the backups, delete the new files */
static void print_undo(FILE *out, const struct txn *t)
{
	int i;

	for (i = 0; i < t->n; i++) {
		if (t->f[i].existed)
			fprintf(out, "    cp -p %s%s %s%s\n", fab_prep_root,
				t->f[i].backup, fab_prep_root, t->f[i].path);
		else
			fprintf(out, "    rm -f %s%s\n", fab_prep_root,
				t->f[i].path);
	}
	fprintf(out, "    cp -p %s%s %s%s\n", fab_prep_root, t->initrd_backup,
		fab_prep_root, t->initrd);
}

/*
 * Put backup back at path (real paths) with f's metadata: copied beside
 * it, then renamed over it. step names the fail_at test hook.
 */
static int restore(const char *backup, const char *path,
		   const struct txn_file *f, unsigned mode, const char *id,
		   const char *step)
{
	char tmp[PATHLEN];

	if (mkpath(tmp, "%s.mhvtl-restore.%s", path, id) ||
	    put_sync(tmp, NULL, 0, backup, f, mode, 0))
		return -1;
	if (fail_at("restore:%s", step) || rename(tmp, path)) {
		int e = errno;

		unlink(tmp);
		errno = e;
		return -1;
	}
	return sync_dir(path);
}

/* Roll back file f: 0, or -1 with the reason printed */
static int undo_file(FILE *out, const struct txn *t, int i)
{
	const struct txn_file	*f = &t->f[i];
	char			 p[PATHLEN], b[PATHLEN], s[PATHLEN];
	char			 sum[SUM_LEN], step[16];
	int			 r;

	if (real(p, f->path) || real(s, f->staged))
		return -1;
	if (f->existed) {
		if (real(b, f->backup))
			return -1;
		r = same_file(p, b);
		if (r < 0 && access(b, R_OK)) {
			fprintf(out, "  cannot read the backup %s: %s\n", b,
				strerror(errno));
			return -1;
		}
		snprintf(step, sizeof(step), "%d", i + 1);
		if (r != 1) {
			if (restore(b, p, f, f->mode, t->id, step)) {
				fprintf(out, "  cannot restore %s from %s: %s\n",
					p, b, strerror(errno));
				return -1;
			}
			fprintf(out, "  restored %s from %s\n", p, b);
		}
	} else if (!sum_file(p, sum)) {
		if (strcmp(sum, f->sum)) {
			fprintf(out, "  %s changed since fc-prepare wrote it; left in place\n",
				p);
			return -1;
		}
		if (unlink_sync(p)) {
			fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
			return -1;
		}
		fprintf(out, "  removed %s\n", p);
	} else if (errno != ENOENT) {
		fprintf(out, "  cannot read %s: %s\n", p, strerror(errno));
		return -1;
	}
	if (unlink_sync(s)) {
		fprintf(out, "  cannot remove %s: %s\n", s, strerror(errno));
		return -1;
	}
	return 0;
}

/* Put the previous initrd back: 0, or -1 with the reason printed */
static int undo_initrd(FILE *out, const struct txn *t)
{
	char		p[PATHLEN], b[PATHLEN];
	struct stat	st;
	int		r;

	if (real(p, t->initrd) || real(b, t->initrd_backup))
		return -1;
	if (stat(b, &st)) {
		fprintf(out, "  cannot read the previous initrd %s: %s\n", b,
			strerror(errno));
		return -1;
	}
	r = same_file(p, b);
	if (r == 1)
		return 0;
	if (restore(b, p, NULL, st.st_mode & 07777, t->id, "initrd")) {
		fprintf(out, "  cannot restore %s from %s: %s\n", p, b,
			strerror(errno));
		return -1;
	}
	fprintf(out, "  restored %s from %s\n", p, b);
	return 0;
}

/*
 * Roll back installing or rebuilt: each file, then the initrd. Step k is
 * recorded (recovering k) once steps 1..k are done, so an interrupted
 * rollback resumes, and redoing a step is harmless. 0 rolled back, -1
 * incomplete with the manual steps printed.
 */
static int txn_rollback(FILE *out, struct txn *t)
{
	char	m[PATHLEN];
	int	step, bad = 0;

	for (step = t->recovering + 1; step <= t->n + 1; step++) {
		if (step <= t->n ? undo_file(out, t, step - 1) :
		    undo_initrd(out, t)) {
			bad = 1;
			continue;
		}
		point("recovering:%d", step);
		if (bad)
			continue;
		t->recovering = step;
		if (txn_save(t, "recovering")) {
			fprintf(out, "  cannot update the manifest: %s\n",
				strerror(errno));
			bad = 1;
		}
	}
	if (!bad) {
		snprintf(t->phase, sizeof(t->phase), "done");
		snprintf(t->outcome, sizeof(t->outcome), "rolled-back");
		if (!txn_save(t, "done"))
			return 0;
	}
	real(m, TXN_PATH);
	fprintf(out, "rollback incomplete; by hand:\n");
	print_undo(out, t);
	fprintf(out, "    rm -f %s\n", m);
	return -1;
}

/*
 * Drop a transaction that installed nothing: its staged files, its
 * backups unless keep, the manifest last. 0, or -1 with why printed.
 */
static int txn_discard(FILE *out, const struct txn *t, int keep)
{
	char	p[PATHLEN];
	int	i, bad = 0;

	for (i = 0; i < t->n; i++) {
		if (!real(p, t->f[i].staged) && unlink_sync(p)) {
			fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
			bad = 1;
		}
		if (!t->f[i].existed || real(p, t->f[i].backup))
			continue;
		if (keep)
			fprintf(out, "  kept the backup %s\n", p);
		else if (unlink_sync(p)) {
			fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
			bad = 1;
		}
	}
	if (!real(p, t->initrd_backup)) {
		if (keep && !access(p, F_OK))
			fprintf(out, "  kept the backup %s\n", p);
		else if (!keep && unlink_sync(p)) {
			fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
			bad = 1;
		}
	}
	if (bad)
		return -1;
	if (real(p, TXN_PATH) || unlink_sync(p)) {
		fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
		return -1;
	}
	return 0;
}

/* The initrd of release as the distribution's tool names it, in path */
static int find_initrd(const struct prep_plan *pl, char *path, char *errbuf,
		       size_t errlen)
{
	char		 c[2][PATHLEN], p[PATHLEN];
	struct stat	 st;
	int		 i, nc, found = -1;

	if (pl->dist == DISTRO_DEBIAN) {
		/* update-initramfs(8): /boot/initrd.img-<version> */
		nc = 1;
		snprintf(c[0], PATHLEN, "/boot/initrd.img-%s", pl->release);
	} else {
		/* dracut(8): initramfs-<version>.img; SUSE: initrd-<version> */
		nc = 2;
		snprintf(c[0], PATHLEN, "/boot/initramfs-%s.img", pl->release);
		snprintf(c[1], PATHLEN, "/boot/initrd-%s", pl->release);
	}
	for (i = 0; i < nc; i++) {
		if (real(p, c[i]) || lstat(p, &st))
			continue;
		if (!S_ISREG(st.st_mode) || found >= 0) {
			set_err(errbuf, errlen, "%s%s: which initrd the tool rebuilds is unclear",
				fab_prep_root, c[i]);
			return -1;
		}
		found = i;
	}
	if (found < 0) {
		set_err(errbuf, errlen, "no initrd for kernel %s: %s%s%s",
			pl->release, c[0], nc > 1 ? " or " : "",
			nc > 1 ? c[1] : "");
		return -1;
	}
	snprintf(path, PATHLEN, "%s", c[found]);
	return 0;
}

/* The initrd tool of pl's distribution, by absolute path: 0, or -1 */
static int initrd_tool(const struct prep_plan *pl, char *tool, size_t len)
{
	static const char *const dirs[] = { "/usr/sbin", "/sbin", "/usr/bin", "/bin" };
	size_t i;

	if (fab_prep_initrd_cmd[0]) {
		snprintf(tool, len, "%s", fab_prep_initrd_cmd);
		return 0;
	}
	/* Never the real tool on a test root */
	if (fab_prep_root[0])
		return -1;
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(tool, len, "%s/%s", dirs[i],
			 pl->dist == DISTRO_DEBIAN ? "update-initramfs" : "dracut");
		if (!access(tool, X_OK))
			return 0;
	}
	return -1;
}

/*
 * Rebuild the initrd of the planned kernel: a fixed argv, run without a
 * shell. The kernel is named, so the image backed up is the one rebuilt
 * (update-initramfs -u alone takes the newest kernel).
 */
static int run_initrd(FILE *out, const struct prep_plan *pl,
		      const struct txn *t)
{
	char		 tool[PATHLEN], img[PATHLEN];
	const char	*name, *argv[6];
	pid_t		 pid;
	int		 status;

	if (real(img, t->initrd) || initrd_tool(pl, tool, sizeof(tool)))
		return -1;
	if (pl->dist == DISTRO_DEBIAN) {
		/* update-initramfs(8): -u -k <version> */
		name = "update-initramfs";
		argv[0] = name, argv[1] = "-u", argv[2] = "-k";
		argv[3] = pl->release, argv[4] = NULL;
	} else {
		/* dracut(8): dracut [OPTION...] [<image> [<kernel version>]] */
		name = "dracut";
		argv[0] = name, argv[1] = "-f", argv[2] = img;
		argv[3] = pl->release, argv[4] = NULL;
	}
	fprintf(out, "  running %s %s %s %s\n", tool, argv[1], argv[2], argv[3]);
	fflush(NULL);
	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		execv(tool, (char *const *)argv);
		_exit(127);
	}
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		fprintf(out, "  %s failed (%s %d)\n", name,
			WIFEXITED(status) ? "exit" : "signal",
			WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
		return -1;
	}
	return 0;
}

/* fsync a file (real path), then its directory */
static int sync_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC), r;

	if (fd < 0)
		return -1;
	r = fsync(fd);
	close(fd);
	return r || sync_dir(path) ? -1 : 0;
}

/*
 * What --apply writes, for revalidation: the printed steps and what each
 * target file holds now. malloc'd, or NULL.
 */
static char *fingerprint(const char *text, const struct prep_plan *pl)
{
	char	*fp = NULL, p[PATHLEN], sum[SUM_LEN];
	size_t	 len = 0;
	FILE	*m = open_memstream(&fp, &len);
	int	 i;

	if (!m)
		return NULL;
	fputs(text, m);
	for (i = 0; i < pl->n; i++) {
		if (real(p, pl->f[i].path))
			sum[0] = '\0';
		else if (sum_file(p, sum))
			snprintf(sum, sizeof(sum), "absent %d", errno);
		fprintf(m, "%s %s\n", pl->f[i].path, sum);
	}
	fclose(m);
	return fp;
}

/*
 * The files of pl as t records them, with the new content: a file whose
 * content would not change is left out. 0; 2 refused; -1 error.
 */
static int txn_plan(struct txn *t, const struct prep_plan *pl, char *errbuf,
		    size_t errlen)
{
	struct stat	 st;
	char		 p[PATHLEN], *old;
	size_t		 olen;
	ssize_t		 k;
	int		 i, nl;

	for (i = 0; i < pl->n; i++) {
		struct txn_file *f = &t->f[t->n];

		memset(f, 0, sizeof(*f));
		snprintf(f->path, sizeof(f->path), "%s", pl->f[i].path);
		if (real(p, f->path))
			return -1;
		old = NULL;
		olen = 0;
		if (!lstat(p, &st)) {
			if (!S_ISREG(st.st_mode)) {
				set_err(errbuf, errlen, "%s is not a regular file", p);
				return 2;
			}
			old = slurp(p, &olen);
			if (!old) {
				set_err(errbuf, errlen, "cannot read %s: %s", p,
					strerror(errno));
				return -1;
			}
			f->existed = 1;
			f->mode = st.st_mode & 07777;
			f->uid = st.st_uid;
			f->gid = st.st_gid;
			k = lgetxattr(p, "security.selinux", f->selinux,
				      sizeof(f->selinux) - 1);
			if (k < 0 && errno != ENODATA && errno != ENOTSUP) {
				set_err(errbuf, errlen, "cannot read the SELinux context of %s: %s",
					p, strerror(errno));
				free(old);
				return -1;
			}
			f->selinux[k < 0 ? 0 : k] = '\0';
			if (mkpath(f->backup, "%s.mhvtl-bak.%s", f->path,
				   t->id)) {
				free(old);
				return -1;
			}
		} else if (errno == ENOENT) {
			f->mode = 0644;
			f->uid = geteuid();
			f->gid = getegid();
		} else {
			set_err(errbuf, errlen, "cannot read %s: %s", p,
				strerror(errno));
			return -1;
		}
		/* echo >> after a last line without its newline: add one */
		nl = pl->f[i].append && olen && old[olen - 1] != '\n';
		if (asprintf(&f->data, "%s%s%s", pl->f[i].append && old ? old : "",
			     nl ? "\n" : "", pl->f[i].add) < 0) {
			free(old);
			return -1;
		}
		f->len = strlen(f->data);
		if (old && f->len == olen && !memcmp(old, f->data, olen)) {
			free(old);
			free(f->data);
			f->data = NULL;
			continue;
		}
		free(old);
		sum_buf(f->data, f->len, f->sum);
		if (mkpath(f->staged, "%s.mhvtl-new.%s", f->path, t->id))
			return -1;
		t->n++;
	}
	return 0;
}

/*
 * Run t: planned, backed-up, revalidated, installing, rebuilt, done.
 * Exit codes of mhvtl-fabrics fc-prepare --apply.
 */
static int txn_run(FILE *out, struct txn *t, const struct prep_plan *pl,
		   const char *fp1, const char (*ports)[FAB_WWN_MAX], int n,
		   const char (*listed)[FAB_WWN_MAX], int n_listed,
		   char *errbuf, size_t errlen)
{
	struct prep_plan	 pl2;
	struct stat		 st;
	char			 p[PATHLEN], q[PATHLEN], *text2 = NULL, *fp2;
	int			 i, k = 0, rc;

	snprintf(t->phase, sizeof(t->phase), "planned");
	if (txn_save(t, "planned")) {
		set_err(errbuf, errlen, "cannot write the manifest: %s",
			strerror(errno));
		/* Nothing else written: no manifest either */
		if (!real(p, TXN_PATH)) {
			unlink(p);
			strcat(p, ".tmp");
			unlink(p);
		}
		return 1;
	}
	point("planned");

	/* backed-up: the originals and the initrd, then the new files staged */
	for (i = 0; i <= t->n; i++) {
		if (i < t->n && !t->f[i].existed)
			continue;
		if (i < t->n ? real(p, t->f[i].path) || real(q, t->f[i].backup) :
		    real(p, t->initrd) || real(q, t->initrd_backup))
			goto discard;
		if (stat(p, &st) ||
		    put_sync(q, NULL, 0, p, NULL, st.st_mode & 07777, 1)) {
			set_err(errbuf, errlen, "cannot back up %s to %s: %s", p,
				q, strerror(errno));
			goto discard;
		}
		point("backup:%d", ++k);
	}
	for (i = 0; i < t->n; i++) {
		if (real(q, t->f[i].staged) ||
		    put_sync(q, t->f[i].data, t->f[i].len, NULL, &t->f[i], 0, 1)) {
			set_err(errbuf, errlen, "cannot write %s: %s", q,
				strerror(errno));
			goto discard;
		}
	}
	snprintf(t->phase, sizeof(t->phase), "backed-up");
	if (txn_save(t, "backed-up")) {
		set_err(errbuf, errlen, "cannot update the manifest: %s",
			strerror(errno));
		goto discard;
	}
	point("backed-up");

	/* The same ports, the same steps, the same files as when planned */
	memset(&pl2, 0, sizeof(pl2));
	pl2.apply = 1;
	rc = prep_text(ports, n, listed, n_listed, &pl2, &text2, errbuf, errlen);
	fp2 = rc ? NULL : fingerprint(text2, &pl2);
	free(text2);
	plan_free(&pl2);
	if (rc || !fp2 || strcmp(fp1, fp2)) {
		if (!rc)
			set_err(errbuf, errlen, "the ports or files changed while fc-prepare ran; run it again");
		free(fp2);
		fprintf(out, "changed since planned, nothing installed:\n");
		return txn_discard(out, t, 0) ? 6 : 2;
	}
	free(fp2);

	snprintf(t->phase, sizeof(t->phase), "installing");
	if (txn_save(t, "installing")) {
		set_err(errbuf, errlen, "cannot update the manifest: %s",
			strerror(errno));
		goto discard;
	}
	for (i = 0; i < t->n; i++) {
		if (real(p, t->f[i].path) || real(q, t->f[i].staged) ||
		    sync_dir(p))
			goto rollback;
		point("before-install:%d", i + 1);
		if (fail_at("rename:%d", i + 1) || rename(q, p)) {
			set_err(errbuf, errlen, "cannot rename %s to %s: %s", q,
				p, strerror(errno));
			goto rollback;
		}
		if (sync_dir(p))
			goto rollback;
		point("after-install:%d", i + 1);
		t->f[i].installed = 1;
		if (txn_save(t, "installed"))
			goto rollback;
		fprintf(out, "  %s %s%s\n", t->f[i].existed ? "changed" : "new",
			fab_prep_root, t->f[i].path);
	}

	point("before-rebuild");
	rc = run_initrd(out, pl, t);
	point("after-rebuild");
	if (rc || real(p, t->initrd) || sync_file(p)) {
		set_err(errbuf, errlen, "the initrd rebuild failed");
		goto rollback;
	}
	snprintf(t->phase, sizeof(t->phase), "rebuilt");
	if (txn_save(t, "rebuilt"))
		goto rollback;
	point("rebuilt");
	snprintf(t->phase, sizeof(t->phase), "done");
	snprintf(t->outcome, sizeof(t->outcome), "installed");
	if (txn_save(t, "done"))
		goto rollback;
	real(p, TXN_PATH);
	fprintf(out, "installed; reboot, or run the commands above that change the running system.\n"
		"record: %s; to undo:\n", p);
	print_undo(out, t);
	return 0;

rollback:
	if (!errbuf[0])
		set_err(errbuf, errlen, "%s", strerror(errno));
	fprintf(out, "rolling back: %s\n", errbuf);
	return txn_rollback(out, t) ? 6 : 5;
discard:
	return txn_discard(out, t, 0) ? 6 : 5;
}

/* print mode: say so when a transaction was left unfinished */
static void txn_warn(FILE *out)
{
	struct txn	*t = malloc(sizeof(*t));
	char		 p[PATHLEN], err[512];
	int		 rc;

	if (!t)
		return;
	real(p, TXN_PATH);
	rc = txn_load(t, err, sizeof(err));
	if (rc < 0)
		fprintf(out, "warning: %s\n", err);
	else if (!rc && strcmp(t->phase, "done"))
		fprintf(out, "warning: %s: an fc-prepare --apply stopped in phase %s; run mhvtl-fabrics fc-prepare --recover\n",
			p, t->phase);
	free(t);
}

/* ---- the command ---- */

int fab_fc_prepare(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
		   const char (*listed)[FAB_WWN_MAX], int n_listed,
		   char *errbuf, size_t errlen)
{
	struct prep_plan	pl;
	char			*text;
	int			ret;

	memset(&pl, 0, sizeof(pl));
	ret = prep_text(ports, n, listed, n_listed, &pl, &text, errbuf, errlen);
	plan_free(&pl);
	if (ret)
		return ret;
	txn_warn(out);
	fputs(text, out);
	free(text);
	return 0;
}

int fab_fc_prepare_apply(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
			 const char (*listed)[FAB_WWN_MAX], int n_listed,
			 char *errbuf, size_t errlen)
{
	struct prep_plan	 pl;
	struct txn		*t;
	struct statvfs		 vfs;
	struct stat		 st;
	char			 p[PATHLEN], q[PATHLEN], *text = NULL;
	char			*fp1 = NULL, old_id[64] = "";
	int			 i, lock, ret;
	time_t			 now = time(NULL);
	struct tm		 tm;

	errbuf[0] = '\0';
	memset(&pl, 0, sizeof(pl));
	pl.apply = 1;
	t = calloc(1, sizeof(*t));
	if (!t)
		return 1;
	lock = txn_lock(errbuf, errlen);
	if (lock < 0) {
		free(t);
		return lock == -2 ? 2 : 1;
	}
	ret = txn_load(t, errbuf, errlen);
	if (ret < 0 || (!ret && strcmp(t->phase, "done"))) {
		real(p, TXN_PATH);
		if (!ret)
			set_err(errbuf, errlen, "%s: an fc-prepare --apply stopped in phase %s; run mhvtl-fabrics fc-prepare --recover first",
				p, t->phase);
		ret = 2;
		goto out;
	}
	if (!ret)
		snprintf(old_id, sizeof(old_id), "%s", t->id);
	memset(t, 0, sizeof(*t));

	ret = prep_text(ports, n, listed, n_listed, &pl, &text, errbuf, errlen);
	if (ret) {
		ret = ret == 2 ? 2 : 1;
		goto out;
	}
	fputs(text, out);
	if (fab_prep_txn_id[0])
		snprintf(t->id, sizeof(t->id), "%s", fab_prep_txn_id);
	else if (gmtime_r(&now, &tm))
		snprintf(t->id, sizeof(t->id), "%04d%02d%02dT%02d%02d%02d.%ld",
			 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
			 tm.tm_hour, tm.tm_min, tm.tm_sec, (long)getpid());
	else
		snprintf(t->id, sizeof(t->id), "%lld.%ld", (long long)now,
			 (long)getpid());
	ret = txn_plan(t, &pl, errbuf, errlen);
	if (ret) {
		ret = ret == 2 ? 2 : 1;
		goto out;
	}
	if (!t->n && !pl.rebuild) {
		fprintf(out, "nothing to install\n");
		goto out;
	}

	/* Before any write: the initrd, its tool, room for both copies */
	if (find_initrd(&pl, t->initrd, errbuf, errlen)) {
		ret = 2;
		goto out;
	}
	if (mkpath(t->initrd_backup, "%s.mhvtl-bak.%s", t->initrd, t->id)) {
		ret = 1;
		goto out;
	}
	if (initrd_tool(&pl, p, sizeof(p))) {
		set_err(errbuf, errlen, fab_prep_root[0] ?
			"a test root without a test initrd command; not running the real one" :
			"no %s in /usr/sbin, /sbin, /usr/bin or /bin",
			pl.dist == DISTRO_DEBIAN ? "update-initramfs" : "dracut");
		ret = 1;
		goto out;
	}
	if (real(p, t->initrd) || stat(p, &st) || statvfs(p, &vfs)) {
		set_err(errbuf, errlen, "cannot read %s: %s", p, strerror(errno));
		ret = 1;
		goto out;
	}
	if ((unsigned long long)vfs.f_bavail * vfs.f_frsize <
	    2ULL * (unsigned long long)st.st_size) {
		set_err(errbuf, errlen, "%s: no room for a backup of %s and a new one",
			p, p);
		ret = 1;
		goto out;
	}
	fp1 = fingerprint(text, &pl);
	if (!fp1) {
		ret = 1;
		goto out;
	}
	/* A finished transaction stays as fc-prepare.txn.<id> */
	if (old_id[0] && (real(p, TXN_PATH) || mkpath(q, "%s.%s", p, old_id) ||
			  rename(p, q) || sync_dir(p))) {
		set_err(errbuf, errlen, "cannot keep the previous record %s: %s",
			p, strerror(errno));
		ret = 1;
		goto out;
	}
	fprintf(out, "fc-prepare --apply, transaction %s:\n", t->id);
	ret = txn_run(out, t, &pl, fp1, ports, n, listed, n_listed, errbuf,
		      errlen);
out:
	for (i = 0; i < PLAN_FILES; i++)
		free(t->f[i].data);
	free(fp1);
	free(text);
	free(t);
	plan_free(&pl);
	close(lock);
	return ret;
}

int fab_fc_prepare_recover(FILE *out, char *errbuf, size_t errlen)
{
	struct txn	*t;
	char		 p[PATHLEN];
	int		 lock, ret;

	errbuf[0] = '\0';
	t = calloc(1, sizeof(*t));
	if (!t)
		return 1;
	lock = txn_lock(errbuf, errlen);
	if (lock < 0) {
		free(t);
		return lock == -2 ? 2 : 1;
	}
	real(p, TXN_PATH);
	ret = txn_load(t, errbuf, errlen);
	if (ret) {
		if (ret > 0) {
			/* A manifest write torn before its rename */
			strcat(p, ".tmp");
			unlink(p);
			fprintf(out, "nothing to recover\n");
		}
		ret = ret > 0 ? 0 : 1;
	} else if (!strcmp(t->phase, "done")) {
		fprintf(out, "nothing to recover: %s records a finished transaction (%s)\n",
			p, t->outcome);
	} else {
		fprintf(out, "recovering transaction %s, phase %s:\n", t->id,
			t->phase);
		if (!strcmp(t->phase, "planned") || !strcmp(t->phase, "backed-up"))
			ret = txn_discard(out, t, !strcmp(t->phase, "backed-up"));
		else
			ret = txn_rollback(out, t);
		fprintf(out, ret ? "not recovered\n" : "recovered\n");
		ret = ret ? 6 : 0;
	}
	free(t);
	close(lock);
	return ret;
}
