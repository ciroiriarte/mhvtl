/*
 * mhvtl-fabrics fc-prepare: what it takes to make FC ports target ports.
 *
 * For each port: fc_host -> SCSI host -> PCI function -> bound driver and
 * PCI ID, and the disks, dm maps, LVM volumes and mounts behind the SCSI
 * host. Then, per driver, the commands mhvtl-fabrics(1) FIBRE CHANNEL
 * describes: qla2xxx module options and the initrd rebuild, or the efct
 * udev rule and the commands that move a port from lpfc to efct.
 *
 * Print mode executes and writes nothing. The steps are also recorded in
 * a struct prep_plan, which --apply (usr/fabrics_prep_txn.c) installs.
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
#include "fabrics_prep.h"

char fab_prep_root[512];

/* What one port's SCSI host has behind it, listed at most */
#define MAX_USES	64
#define USE_LEN		256

/* lpfc functions efct can take with driver_override: LPe31000/LPe32000 */
#define EFCT_OVERRIDE_ID	"10df:e300"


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
	int	rports;			/* remote ports seen */
};


void prep_set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(errbuf, errlen, fmt, ap);
	va_end(ap);
}

/* --apply refuses: the first reason is kept */
static void refuse(struct prep_plan *pl, const char *fmt, ...)
{
	va_list ap;

	if (!pl || !pl->apply || pl->refuse[0])
		return;
	va_start(ap, fmt);
	vsnprintf(pl->refuse, sizeof(pl->refuse), fmt, ap);
	va_end(ap);
}

/* snprintf into a path buffer; a truncated path is never used */
int prep_mkpath(char *buf, const char *fmt, ...)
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

	if (prep_mkpath(p, "%s/%s", dir, name) || fab_read(p, buf, sizeof(buf)) ||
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
		prep_set_err(errbuf, errlen, "%s: no FC host has this port name",
			pp->wwn);
		return -1;
	}
	/* fc_host/hostN/device is the SCSI host; its parent the PCI function */
	if (prep_mkpath(p, "%s/class/fc_host/%s/device", sysfs_root, pp->host) ||
	    !realpath(p, pp->hostdir)) {
		prep_set_err(errbuf, errlen, "%s: cannot resolve %s: %s", pp->wwn, p,
			strerror(errno));
		return -1;
	}
	snprintf(pcidir, sizeof(pcidir), "%s", pp->hostdir);
	slash = strrchr(pcidir, '/');
	if (slash)
		*slash = '\0';
	if (!slash || sscanf(base(pcidir), "%x:%x:%x.%x", &dom, &bus, &dev,
			     &fn) != 4) {
		prep_set_err(errbuf, errlen, "%s: %s is not under a PCI function",
			pp->wwn, pp->hostdir);
		return -1;
	}
	snprintf(pp->pci, sizeof(pp->pci), "%.63s", base(pcidir));
	if (prep_mkpath(p, "%s/driver", pcidir) ||
	    (n = readlink(p, l, sizeof(l) - 1)) < 0) {
		prep_set_err(errbuf, errlen, "%s: cannot read the driver of PCI function %s: %s",
			pp->wwn, pp->pci, strerror(errno));
		return -1;
	}
	l[n] = '\0';
	snprintf(pp->driver, sizeof(pp->driver), "%.63s", base(l));
	if (pci_id_file(pcidir, "vendor", vendor, sizeof(vendor)) ||
	    pci_id_file(pcidir, "device", device, sizeof(device))) {
		prep_set_err(errbuf, errlen, "%s: cannot read the PCI ID of %s",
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
		snprintf(u->err, sizeof(u->err), "%.200s: %s", path, strerror(errno));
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

	if (depth > 4 || prep_mkpath(p, "%s/holders", dir))
		return;
	if (!(d = opendir(p))) {
		if (errno != ENOENT)
			use_err(u, p);
		return;
	}
	while ((e = readdir(d))) {
		char hdir[PATHLEN];

		if (e->d_name[0] == '.' ||
		    prep_mkpath(hdir, "%s/holders/%s", dir, e->d_name))
			continue;
		if (prep_mkpath(p, "%s/dm/name", hdir) || fab_read(p, dm, sizeof(dm))) {
			use_add(u, "%s holds %s", e->d_name, name);
		} else {
			if (prep_mkpath(p, "%s/dm/uuid", hdir) ||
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
		    prep_mkpath(part, "%s/%s", dir, e->d_name) ||
		    prep_mkpath(p, "%s/partition", part) || access(p, F_OK))
			continue;
		snprintf(dev, sizeof(dev), "/dev/%s", e->d_name);
		use_mount(u, dev, e->d_name);
		use_holders(u, part, e->d_name, 0);
	}
	closedir(d);
}

/*
 * The name in dir (a LUN's scsi_tape/ or scsi_changer/) that is prefix and
 * digits, st0 not nst0a: 0, or -1
 */
static int class_name(const char *dir, const char *prefix, char *name,
		      size_t len)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	size_t		 k = strlen(prefix);
	int		 ret = -1;

	while (d && ret && (e = readdir(d))) {
		if (strncmp(e->d_name, prefix, k) || !e->d_name[k] ||
		    e->d_name[k + strspn(e->d_name + k, "0123456789")])
			continue;
		snprintf(name, len, "%.63s", e->d_name);
		ret = 0;
	}
	if (d)
		closedir(d);
	return ret;
}

/* A LUN of target tdir without a block device: a tape, a changer, ... */
static void use_lun(struct uses *u, const char *tdir, const char *lun)
{
	char p[PATHLEN], name[64];

	if (!prep_mkpath(p, "%s/%s/scsi_tape", tdir, lun) &&
	    !class_name(p, "st", name, sizeof(name)))
		use_add(u, "SCSI device %s (tape %s)", lun, name);
	else if (!prep_mkpath(p, "%s/%s/scsi_changer", tdir, lun) &&
		 !class_name(p, "sch", name, sizeof(name)))
		use_add(u, "SCSI device %s (changer %s)", lun, name);
	else
		use_add(u, "SCSI device %s", lun);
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
		if (!strchr(e->d_name, ':') ||
		    prep_mkpath(p, "%s/%s/block", tdir, e->d_name))
			continue;
		/* Any other LUN, a tape or a changer, is in use too */
		if (!(b = opendir(p))) {
			if (errno != ENOENT)
				use_err(u, p);
			else
				use_lun(u, tdir, e->d_name);
			continue;
		}
		while ((f = readdir(b))) {
			char disk[PATHLEN];

			if (f->d_name[0] == '.' ||
			    prep_mkpath(disk, "%s/%s", p, f->d_name))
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
			if (!prep_mkpath(p, "%s/%s", hostdir, e->d_name))
				use_target(u, p);
			continue;
		}
		if (strncmp(e->d_name, "rport-", 6) ||
		    prep_mkpath(p, "%s/%s", hostdir, e->d_name))
			continue;
		u->rports++;
		if (!(r = opendir(p))) {
			use_err(u, p);
			continue;
		}
		while ((f = readdir(r))) {
			char t[PATHLEN];

			if (!strncmp(f->d_name, "target", 6) &&
			    !prep_mkpath(t, "%s/%s", p, f->d_name))
				use_target(u, t);
		}
		closedir(r);
	}
	closedir(d);
}

/*
 * FC-NVMe controllers this port is the host side of: /sys/class/nvme/X
 * with transport "fc" and address "...,host_traddr=nn-0x...:pn-0x<wwpn>"
 * (nvme-fc, nvme_fc_get_address()), and their namespaces
 */
static void use_nvme(struct uses *u, const char *wwn)
{
	char		 p[PATHLEN], v[256], want[32], hex[17], *h;
	DIR		*d, *c;
	struct dirent	*e, *f;
	int		 i, k = 0;

	for (i = 0; wwn[i] && k < 16; i++)
		if (wwn[i] != ':')
			hex[k++] = wwn[i];
	hex[k] = '\0';
	snprintf(want, sizeof(want), "pn-0x%s", hex);
	if (prep_mkpath(p, "%s/class/nvme", sysfs_root))
		return;
	if (!(d = opendir(p))) {
		if (errno != ENOENT)
			use_err(u, p);
		return;
	}
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.' ||
		    prep_mkpath(p, "%s/class/nvme/%s/transport", sysfs_root,
				e->d_name))
			continue;
		if (fab_read(p, v, sizeof(v))) {
			use_err(u, p);
			continue;
		}
		if (strcmp(v, "fc") ||
		    prep_mkpath(p, "%s/class/nvme/%s/address", sysfs_root,
				e->d_name))
			continue;
		if (fab_read(p, v, sizeof(v))) {
			use_err(u, p);
			continue;
		}
		h = strstr(v, "host_traddr=");
		if (!h || !strstr(h, want))
			continue;
		use_add(u, "NVMe controller %s", e->d_name);
		/* nvme0n1, or nvme0c0n1 under native multipath */
		if (prep_mkpath(p, "%s/class/nvme/%s", sysfs_root, e->d_name) ||
		    !(c = opendir(p))) {
			use_err(u, p);
			continue;
		}
		while ((f = readdir(c))) {
			char ns[PATHLEN];

			if (strncmp(f->d_name, e->d_name, strlen(e->d_name)) ||
			    !strchr(f->d_name + strlen(e->d_name), 'n') ||
			    prep_mkpath(ns, "%s/%s", p, f->d_name))
				continue;
			use_disk(u, ns, f->d_name);
		}
		closedir(c);
	}
	closedir(d);
}

/* What uses port pp: SCSI devices behind its host, FC-NVMe, sorted */
static void use_port(struct uses *u, const struct prep_port *pp)
{
	use_host(u, pp->hostdir);
	use_nvme(u, pp->wwn);
	qsort(u->line, u->n, USE_LEN, cmp_str);
}

/* The uses of u as one "; "-separated line */
static void use_list(const struct uses *u, char *list, size_t len)
{
	int i;

	list[0] = '\0';
	for (i = 0; i < u->n; i++)
		snprintf(list + strlen(list), len - strlen(list), "%s%s",
			 i ? "; " : "", u->line[i]);
}

/* The first file read_all() found but couldn't read: prep_text() refuses */
static char read_failed[PATHLEN];

static void read_error(const char *path)
{
	if (!read_failed[0])
		snprintf(read_failed, sizeof(read_failed), "%s", path);
}

/*
 * The file, malloc'd and NUL-terminated. NULL: empty, missing, or, with
 * read_failed set, it can't be read to its end
 */
static char *read_all(const char *path)
{
	FILE	*fp = fopen(path, "re");
	char	*buf = NULL;
	size_t	 len = 0, n;
	char	 chunk[4096];

	if (!fp) {
		if (errno != ENOENT)
			read_error(path);
		return NULL;
	}
	while ((n = fread(chunk, 1, sizeof(chunk), fp)) > 0) {
		char *nb = realloc(buf, len + n + 1);

		if (!nb) {
			free(buf);
			fclose(fp);
			read_error(path);
			return NULL;
		}
		buf = nb;
		memcpy(buf + len, chunk, n);
		len += n;
		buf[len] = '\0';
	}
	if (ferror(fp)) {
		free(buf);
		fclose(fp);
		read_error(path);
		return NULL;
	}
	fclose(fp);
	return buf;
}

/* opendir() and readdir() with the same rule: missing is fine */
static DIR *open_dir(const char *path)
{
	DIR *d = opendir(path);

	if (!d && errno != ENOENT)
		read_error(path);
	return d;
}

static struct dirent *next_entry(DIR *d, const char *path)
{
	struct dirent *e;

	errno = 0;
	e = readdir(d);
	if (!e && errno)
		read_error(path);
	return e;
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
 * RHEL and its rebuilds, Fedora and SUSE with dracut. *el: 8, 9 or 10 on
 * that RHEL or a rebuild, whose kernel builds no FC target module; else 0.
 */
static enum distro get_distro(char *name, size_t len, int *el)
{
	static const char *const dracut[] = {
		"rhel", "fedora", "centos", "suse", "opensuse", "sles",
		"opensuse-tumbleweed", "opensuse-leap", "sle-micro",
	};
	char		 p[PATHLEN], ids[256] = "", v[128];
	char		*text;
	enum distro	 d = DISTRO_UNKNOWN;
	size_t		 i;

	*el = 0;
	snprintf(name, len, "unknown distribution");
	if (prep_mkpath(p, "%s/etc/os-release", fab_prep_root) ||
	    !(text = read_all(p))) {
		if (prep_mkpath(p, "%s/usr/lib/os-release", fab_prep_root) ||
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
	    atoi(v) >= 8 && atoi(v) <= 10)
		*el = atoi(v);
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
		if (!prep_mkpath(p, "%s/%s/%s/modules.dep", fab_prep_root, dirs[i],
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

static void print_initrd(struct prep_plan *pl, FILE *out, enum distro d)
{
	if (pl)
		pl->rebuild = 1;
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
static void put_line(struct prep_plan *pl, FILE *out, const char *path, int append,
		     const char *line)
{
	const char	*safe = "abcdefghijklmnopqrstuvwxyz0123456789_";
	int		 q = line[strspn(line, safe)] != '\0', i;
	char		*add;

	fprintf(out, "    echo %s%s%s %s %s\n", q ? "'" : "", line, q ? "'" : "",
		append ? ">>" : ">", path);
	if (!pl)
		return;
	for (i = 0; i < pl->n && strcmp(pl->f[i].path, path); i++)
		;
	if (i == PLAN_FILES) {
		refuse(pl, "more than %d files to write", PLAN_FILES);
		return;
	}
	if (i == pl->n) {
		snprintf(pl->f[i].path, sizeof(pl->f[i].path), "%s", path);
		pl->f[i].append = append;
		pl->n++;
	}
	if (asprintf(&add, "%s%s\n", pl->f[i].add ? pl->f[i].add : "",
		     line) < 0) {
		refuse(pl, "out of memory");
		return;
	}
	free(pl->f[i].add);
	pl->f[i].add = add;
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

/*
 * Whether what sits behind pp is known: 1 unknown, 0 known, -1 the state
 * can't be read; why says which. A port whose link is not Online, or
 * that sees no remote port, may have devices behind it that are gone
 * from sysfs for now: the FC transport removes a remote port and its
 * SCSI devices once dev_loss_tmo expires
 * (https://docs.kernel.org/scsi/scsi_fc_transport.html), and they come
 * back with the link.
 */
static int port_unknown(const struct prep_port *pp, const struct uses *u,
			char *why, size_t len)
{
	char p[PATHLEN], v[64];

	if (prep_mkpath(p, "%s/class/fc_host/%s/port_state", sysfs_root,
			pp->host) || fab_read(p, v, sizeof(v))) {
		snprintf(why, len, "cannot read %.200s", p);
		return -1;
	}
	if (strcmp(v, "Online")) {
		snprintf(why, len, "port_state %s", v);
		return 1;
	}
	if (!u->rports) {
		snprintf(why, len, "no remote ports");
		return 1;
	}
	return 0;
}

static int acked(const struct prep_plan *pl, const char *wwn)
{
	return pl && is_listed(wwn, pl->ack, pl->n_ack);
}

/*
 * The port, what is in use behind it, and a note when that is unknown.
 * changes: the plan changes the port's role, so --apply refuses when
 * something is in use behind it, when discovery is incomplete, and when
 * its use is unknown and --ack-dedicated doesn't name it. target: the
 * port is a target now. A target port has no remote ports and often no
 * link, so whether its use is known says nothing: no note. A target
 * port that changes is a qla2xxx one going from module-wide disabled to
 * dual mode: an initiator at each boot until mhvtl-fabrics enables its
 * target, so it logs in to what it sees on the fabric; --apply asks for
 * --ack-dedicated once, as for a port that becomes a target.
 */
static void print_port(struct prep_plan *pl, FILE *out, const struct prep_port *pp,
		       const char *state, int changes, int target)
{
	struct uses	*u = calloc(1, sizeof(*u));
	char		 why[256];
	int		 i, unknown = 0;

	fprintf(out, "  %s %s %s %s %s: %s\n", pp->wwn, pp->host, pp->pci,
		pp->id, pp->driver, state);
	if (!u) {
		refuse(pl, "%s: out of memory", pp->wwn);
		return;
	}
	use_port(u, pp);
	for (i = 0; i < u->n; i++)
		fprintf(out, "    in use: %s\n", u->line[i]);
	if (!target)
		unknown = port_unknown(pp, u, why, sizeof(why));
	if (unknown)
		fprintf(out, "    note: %s: what sits behind it is unknown\n", why);
	if (changes && target)
		fprintf(out, "    note: with qla2xxx in dual mode it is an initiator at each boot until mhvtl-fabrics enables its target\n");
	if (u->err[0]) {
		refuse(pl, "%s: cannot read %s, so what uses it is unknown",
		       pp->wwn, u->err);
	} else if (u->n) {
		char list[512];

		use_list(u, list, sizeof(list));
		refuse(pl, "%s: in use behind %s: %s", pp->wwn, pp->host, list);
	} else if (changes && target && !acked(pl, pp->wwn)) {
		refuse(pl, "%s (%s, PCI %s) is a target now, and with qla2xxx in dual mode it is an initiator at each boot until mhvtl-fabrics enables its target; --ack-dedicated %s accepts that",
		       pp->wwn, pp->host, pp->pci, pp->wwn);
	} else if (changes && target && pl && pl->apply) {
		fprintf(out, "    --ack-dedicated: %s (%s, PCI %s): an initiator at each boot until its target is enabled; accepted\n",
			pp->wwn, pp->host, pp->pci);
	} else if (changes && unknown < 0) {
		refuse(pl, "%s: %s, so what uses it is unknown", pp->wwn, why);
	} else if (changes && unknown && !acked(pl, pp->wwn)) {
		refuse(pl, "%s (%s, PCI %s): %s, so what sits behind it is unknown; --ack-dedicated %s accepts it as dedicated to the target",
		       pp->wwn, pp->host, pp->pci, why, pp->wwn);
	} else if (changes && unknown && pl && pl->apply) {
		fprintf(out, "    --ack-dedicated: %s (%s, PCI %s): %s; accepted as dedicated\n",
			pp->wwn, pp->host, pp->pci, why);
	}
	free(u);
}

/* ---- qla2xxx ---- */

/*
 * Whether qla2xxx can set a port's own mode (per-host qlini_mode): 1 yes,
 * 0 no, -1 unknown, why in why. The attribute came with 0645cb8350cd
 * ("scsi: qla2xxx: Add mode control for each physical port", Linux 4.20,
 * https://git.kernel.org/torvalds/c/0645cb8350cd) and is visible only
 * while the module runs in dual mode (qla_host_attr_is_visible(),
 * https://github.com/torvalds/linux/blob/master/drivers/scsi/qla2xxx/qla_attr.c),
 * so its absence proves nothing in another mode. In dual mode, a host
 * without it is a kernel without it; otherwise the version decides.
 */
static int qla_host_mode_cap(const char *mode, const char *nohost,
			     const char *release, char *why, size_t len)
{
	if (!strcmp(mode, "dual")) {
		if (!nohost[0])
			return 1;
		snprintf(why, len, "qla2xxx runs in dual mode and %s has no qlini_mode of its own: this kernel has no per-host qlini_mode",
			 nohost);
		return 0;
	}
	if (kernel_at_least(release, 4, 20))
		return 1;
	snprintf(why, len, "whether kernel %s has a per-host qlini_mode is unknown: it came in Linux 4.20 and shows only while qla2xxx runs in dual mode, which it doesn't (qlini_mode=%s)",
		 release, mode);
	return -1;
}


/*
 * One line of fc-target-ports, len bytes of line (no newline needed):
 * the first word, after leading blanks, is the WWPN; a blank line or a #
 * comment has none. fc-target-mode reads the file with this too, so
 * fc-prepare sees the ports it would switch. 1 and wwn set, 0 none, -1
 * not a WWPN.
 */
int prep_ports_line(const char *line, size_t len, char *wwn)
{
	char	 w[128];
	size_t	 k;

	while (len && (*line == ' ' || *line == '\t')) {
		line++;
		len--;
	}
	for (k = 0; k < len && !strchr(" \t\r\n", line[k]); k++)
		;
	if (!k || line[0] == '#')
		return 0;
	snprintf(w, sizeof(w), "%.*s", (int)(k < sizeof(w) - 1 ? k : sizeof(w) - 1),
		 line);
	return k < sizeof(w) && !fab_fc_wwn(w, wwn) ? 1 : -1;
}

/* Whether the WWPN list text (fc-target-ports) names wwn */
static int in_ports_file(const char *text, const char *wwn)
{
	char		 w[FAB_WWN_MAX];
	const char	*l, *nl;

	for (l = text; l && *l; l = nl ? nl + 1 : NULL) {
		nl = strchr(l, '\n');
		if (prep_ports_line(l, nl ? (size_t)(nl - l) : strlen(l), w) == 1 &&
		    !strcmp(w, wwn))
			return 1;
	}
	return 0;
}

/*
 * Whether LIO has a target on the qla2xxx port wwn, enabled or not: its
 * tcm_qla2xxx directory in configfs. None without the module. With the
 * module but no readable configfs tree it is unknown and counts as one.
 */
static int qla_has_target(const char *wwn)
{
	char p[PATHLEN];

	if (prep_mkpath(p, "%s/module/tcm_qla2xxx", sysfs_root))
		return 1;
	if (access(p, F_OK))
		return errno != ENOENT;
	if (access(cfs_root, R_OK | X_OK) ||
	    prep_mkpath(p, "%s/qla2xxx/%s", cfs_root, wwn))
		return 1;
	return !access(p, F_OK) || errno != ENOENT;
}

/*
 * The qla2xxx ports not in pp keep, or get, the initiator role: dual mode
 * with their own qlini_mode left as it is. --apply refuses when one can't
 * be discovered, or is a target now (module-wide disabled, its own
 * qlini_mode disabled, or in fc-target-ports), which it would stop being.
 * Module-wide disabled puts every port in target mode, also one nobody
 * made a target: without a target in configfs, not in fc-target-ports and
 * not in the FC record of fabrics.conf there is nothing to stop using, so
 * it counts as a port whose use is unknown. The FC record matters when
 * mhvtl-fabrics or tcm_qla2xxx isn't up: configfs has no target then.
 * In exclusive mode a port with a target in configfs or in the FC record
 * is one too: enabling its target switches the port, which dual doesn't.
 * When the module changes to dual (dual_change), what is behind them, or
 * that it is unknown, refuses too, unless --ack-in-use-dual accepts it;
 * that never covers incomplete discovery. An fc_host whose port name or
 * driver can't be read is an error in print mode too: -1, else 0.
 */
static int check_siblings(struct prep_plan *pl, FILE *out,
			  const struct prep_port *pp, int n, const char *mode,
			  const char *cur_ports, char *errbuf, size_t errlen)
{
	char		 p[PATHLEN], v[64], l[PATHLEN], list[512], why[256];
	char		 reason[512];
	DIR		*d;
	struct dirent	*e;
	struct prep_port q;
	struct uses	*u;
	ssize_t		 k;
	int		 i, idle, target, unknown, ret = 0;
	int		 dual_change = strcmp(mode, "dual") != 0;
	int		 all_target = !strcmp(mode, "disabled");
	int		 exclusive = !strcmp(mode, "exclusive");

	if (prep_mkpath(p, "%s/class/fc_host", sysfs_root) || !(d = opendir(p))) {
		prep_set_err(errbuf, errlen, "cannot list %s/class/fc_host", sysfs_root);
		return -1;
	}
	while (!pl->refuse[0]) {
		errno = 0;
		e = readdir(d);
		if (!e && errno) {
			prep_set_err(errbuf, errlen, "cannot list %s/class/fc_host",
				     sysfs_root);
			ret = -1;
		}
		if (!e)
			break;
		if (e->d_name[0] == '.')
			continue;
		memset(&q, 0, sizeof(q));
		if (prep_mkpath(p, "%s/class/fc_host/%s/port_name", sysfs_root,
			   e->d_name) || fab_read(p, v, sizeof(v)) ||
		    fab_fc_wwn(v, q.wwn) ||
		    prep_mkpath(p, "%s/class/fc_host/%s/device/../driver",
			   sysfs_root, e->d_name) ||
		    (k = readlink(p, l, sizeof(l) - 1)) < 0) {
			prep_set_err(errbuf, errlen, "%s: cannot read its port name and driver, so whether it is a qla2xxx target now is unknown",
				     e->d_name);
			ret = -1;
			break;
		}
		l[k] = '\0';
		for (i = 0; i < n && strcmp(pp[i].wwn, q.wwn); i++)
			;
		if (strcmp(base(l), "qla2xxx") || i < n || !pl->apply)
			continue;
		if (discover(&q, pl->refuse, sizeof(pl->refuse)))
			break;
		target = in_ports_file(cur_ports, q.wwn) ||
			 ((all_target || exclusive) &&
			  is_listed(q.wwn, pl->listed, pl->n_listed)) ||
			 (exclusive && qla_has_target(q.wwn));
		idle = 0;
		if (!target &&
		    fabric_qla2xxx.check_port(q.wwn, reason, sizeof(reason)) >= 0) {
			idle = all_target && !qla_has_target(q.wwn);
			target = !idle;
		}
		if (target) {
			refuse(pl, "%s (%s, PCI %s) is a target now and would become an initiator: name it with --port too, or stop using it as a target first",
			       q.wwn, q.host, q.pci);
			break;
		}
		if (!dual_change)
			continue;
		u = calloc(1, sizeof(*u));
		if (!u) {
			refuse(pl, "out of memory");
			break;
		}
		use_port(u, &q);
		use_list(u, list, sizeof(list));
		unknown = port_unknown(&q, u, why, sizeof(why));
		if (idle && unknown >= 0) {
			snprintf(why, sizeof(why), "in target mode without a target");
			unknown = 1;
		}
		if (u->err[0])
			refuse(pl, "%s: cannot read %s, so what uses it is unknown",
			       q.wwn, u->err);
		else if (unknown < 0)
			refuse(pl, "%s: %s, so what uses it is unknown", q.wwn, why);
		else if (u->n && !pl->ack_dual)
			refuse(pl, "%s (%s, PCI %s) would change to dual mode, and %s sits behind it; --ack-in-use-dual accepts that",
			       q.wwn, q.host, q.pci, list);
		else if (unknown && !pl->ack_dual)
			refuse(pl, "%s (%s, PCI %s) would change to dual mode: %s, so what sits behind it is unknown; --ack-in-use-dual accepts that",
			       q.wwn, q.host, q.pci, why);
		else if (u->n)
			fprintf(out, "  --ack-in-use-dual: %s (%s, PCI %s) changes to dual mode with %s behind it\n",
				q.wwn, q.host, q.pci, list);
		else if (unknown)
			fprintf(out, "  --ack-in-use-dual: %s (%s, PCI %s) changes to dual mode: %s, so what sits behind it is unknown\n",
				q.wwn, q.host, q.pci, why);
		free(u);
	}
	closedir(d);
	return ret;
}

/*
 * A WWPN of fc-target-ports (cur_ports) that is not in pp and that no
 * fc_host has now: an HBA whose probe failed, a dead PCI function, or
 * one taken out for a while. check_siblings() never sees it, and the
 * new file would leave it out, so it would come back an initiator.
 * Whether it is still meant to be a target is unknown: print mode warns,
 * --apply refuses, as for a target port that is present but not named.
 * Bringing it back and naming it, or deleting its line, settles it.
 * Likewise a port of the FC record under module-wide disabled or exclusive
 * (target_mode): it was a target while it was there.
 */
static void check_absent_listed(struct prep_plan *pl, FILE *out,
				const struct prep_port *pp, int n,
				const char *cur_ports, int target_mode)
{
	char		 w[FAB_WWN_MAX], host[64];
	const char	*l, *nl;
	int		 i;

	for (l = cur_ports; l && *l; l = nl ? nl + 1 : NULL) {
		nl = strchr(l, '\n');
		if (prep_ports_line(l, nl ? (size_t)(nl - l) : strlen(l), w) != 1)
			continue;
		for (i = 0; i < n && strcmp(pp[i].wwn, w); i++)
			;
		if (i < n || !fab_fc_host(w, host, sizeof(host)))
			continue;
		fprintf(out, "  warning: %s is in " FAB_FC_TARGET_PORTS ", but no FC host has it now; the file below leaves it out, so it would be an initiator when it is back\n",
			w);
		refuse(pl, "%s is in " FAB_FC_TARGET_PORTS ", but no FC host has it now, so whether it is still a target port is unknown: bring it back and name it with --port too, or delete its line to let it be an initiator",
		       w);
	}
	for (i = 0; target_mode && i < pl->n_listed; i++) {
		int k;

		for (k = 0; k < n && strcmp(pp[k].wwn, pl->listed[i]); k++)
			;
		if (k < n || !fab_fc_host(pl->listed[i], host, sizeof(host)))
			continue;
		fprintf(out, "  warning: %s is in the FC record, but no FC host has it now; " FAB_FC_TARGET_PORTS " below leaves it out, so it would be an initiator when it is back\n",
			pl->listed[i]);
		refuse(pl, "%s is in the FC record of fabrics.conf, but no FC host has it now: bring it back and name it with --port too, or take it out of the FC record to let it be an initiator",
		       pl->listed[i]);
	}
}

/*
 * Whether the value of qla2xxx option key in the words of a modprobe.d
 * "options qla2xxx ..." line or the kernel command line (prefix
 * "qla2xxx.") differs from want: the conflicting word in bad
 */
static int option_conflict(char *words, const char *prefix, const char *key,
			   const char *want, char *bad, size_t len)
{
	char	*w, *save = NULL;
	size_t	 kp = strlen(prefix), kk = strlen(key);

	for (w = strtok_r(words, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
		if (strncmp(w, prefix, kp) || strncmp(w + kp, key, kk) ||
		    w[kp + kk] != '=' || !strcmp(w + kp + kk + 1, want))
			continue;
		snprintf(bad, len, "%s", w);
		return 1;
	}
	return 0;
}

/*
 * Other settings of qlini_mode (and ql2xtgt_tape_enable when it is set):
 * modprobe passes the options of every *.conf in these directories, and
 * the module takes the last value, so a differing one elsewhere could win
 * (modprobe.d(5),
 * https://man7.org/linux/man-pages/man5/modprobe.d.5.html); the kernel
 * command line sets qla2xxx.<option> for a built-in or initrd-loaded
 * module too. --apply refuses, naming them; print mode warns.
 */
static void check_qla_options(struct prep_plan *pl, FILE *out,
			      const char *mode, int tape)
{
	static const char *const dirs[] = {
		"/etc/modprobe.d", "/run/modprobe.d", "/usr/local/lib/modprobe.d",
		"/usr/lib/modprobe.d", "/lib/modprobe.d",
	};
	static const char *const keys[] = { "qlini_mode", "ql2xtgt_tape_enable" };
	char		 p[PATHLEN], bad[128], *text, *line, *save;
	DIR		*d;
	struct dirent	*e;
	size_t		 i, k, ln;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		if (prep_mkpath(p, "%s%s", fab_prep_root, dirs[i]) ||
		    !(d = open_dir(p)))
			continue;
		while ((e = next_entry(d, dirs[i]))) {
			k = strlen(e->d_name);
			if (k < 5 || strcmp(e->d_name + k - 5, ".conf") ||
			    prep_mkpath(p, "%s/%s", dirs[i], e->d_name) ||
			    !strcmp(p, QLA_CONF) ||
			    prep_mkpath(p, "%s%s/%s", fab_prep_root, dirs[i],
					e->d_name) || !(text = read_all(p)))
				continue;
			save = NULL;
			for (line = strtok_r(text, "\n", &save), ln = 1; line;
			     line = strtok_r(NULL, "\n", &save), ln++) {
				line += strspn(line, " \t");
				if (strncmp(line, "options", 7) ||
				    !strchr(" \t", line[7]))
					continue;
				line += 7 + strspn(line + 7, " \t");
				if (strncmp(line, "qla2xxx", 7) ||
				    !strchr(" \t", line[7]))
					continue;
				for (k = 0; k < (tape ? 2u : 1u); k++) {
					char words[1024];

					snprintf(words, sizeof(words), "%s", line + 7);
					if (!option_conflict(words, "", keys[k],
							     k ? "1" : mode, bad,
							     sizeof(bad)))
						continue;
					fprintf(out, "  warning: %s/%s sets %s; it conflicts with the line below\n",
						dirs[i], e->d_name, bad);
					refuse(pl, "%s/%s line %zu sets %s, which conflicts with %s",
					       dirs[i], e->d_name, ln, bad, QLA_CONF);
				}
			}
			free(text);
		}
		closedir(d);
	}
	if (prep_mkpath(p, "%s/proc/cmdline", fab_prep_root) ||
	    !(text = read_all(p)))
		return;
	text[strcspn(text, "\n")] = '\0';
	for (k = 0; k < (tape ? 2u : 1u); k++) {
		char words[4096];

		snprintf(words, sizeof(words), "%s", text);
		if (!option_conflict(words, "qla2xxx.", keys[k], k ? "1" : mode,
				     bad, sizeof(bad)))
			continue;
		fprintf(out, "  warning: the kernel command line sets %s\n", bad);
		refuse(pl, "the kernel command line sets %s, which conflicts with %s",
		       bad, QLA_CONF);
	}
	free(text);
}

/*
 * Make path hold content, whole lines: "already set" when it does, else
 * pre (a command, or NULL) and the lines that write it, recorded for
 * --apply. 1 when it changes.
 */
static int put_content(struct prep_plan *pl, FILE *out, const char *path,
		       const char *content, const char *pre)
{
	char	 p[PATHLEN], *cur = NULL, *copy, *line, *save = NULL;
	int	 first = 1;

	if (!prep_mkpath(p, "%s%s", fab_prep_root, path))
		cur = read_all(p);
	if (cur && !strcmp(cur, content)) {
		fprintf(out, "    %s: already set\n", path);
		free(cur);
		return 0;
	}
	free(cur);
	if (pre)
		fprintf(out, "    %s\n", pre);
	copy = strdup(content);
	if (!copy) {
		refuse(pl, "out of memory");
		return 1;
	}
	for (line = strtok_r(copy, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save), first = 0)
		put_line(pl, out, path, !first, line);
	free(copy);
	return 1;
}

/* Whether the distribution installed the unit fc-target-mode runs from */
static int tmode_unit_installed(void)
{
	static const char *const dirs[] = {
		"/usr/lib/systemd/system", "/lib/systemd/system",
	};
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (!prep_mkpath(p, "%s%s/" TMODE_UNIT, fab_prep_root, dirs[i]) &&
		    !access(p, F_OK))
			return 1;
	return 0;
}

/*
 * qla2xxx: the module always runs in dual mode, so ports fc-prepare doesn't
 * list stay initiators, also qla2xxx HBAs added later; the listed ones go
 * in FAB_FC_TARGET_PORTS, which mhvtl-fc-target-mode.service reads at each
 * boot to set their own qlini_mode to disabled, by WWPN. That needs a
 * per-host qlini_mode (qla_host_mode_cap()), known to exist: there is no
 * module-wide disabled fallback.
 */
static int prepare_qla(struct prep_plan *pl, FILE *out, struct prep_port *pp, int n,
		       enum distro dist, const char *release, char *errbuf,
		       size_t errlen)
{
	char	 mode[32], hmode[32], p[PATHLEN], reason[512], nohost[64] = "";
	char	 conf[160], *ports = NULL, *cur_ports = NULL;
	size_t	 plen = 0;
	FILE	*pf;
	int	 rc, i, any = 0, need = 0, changed, tape;
	int	 ready[FAB_MAX_FC_PORTS * 2];

	for (i = 0; i < n; i++)
		if (!strcmp(pp[i].driver, "qla2xxx"))
			any = 1;
	if (!any)
		return 0;
	if (fab_qla_param("qlini_mode", mode, sizeof(mode))) {
		prep_set_err(errbuf, errlen, "cannot read the qla2xxx parameter qlini_mode");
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
		if (!prep_mkpath(p, "%s/class/scsi_host/%s/qlini_mode", sysfs_root,
			    pp[i].host) && !access(p, F_OK) &&
		    fab_qla_host_mode(p, hmode, sizeof(hmode))) {
			prep_set_err(errbuf, errlen, "%s: cannot read %s", pp[i].wwn, p);
			return -1;
		}
		if (hmode[0])
			snprintf(state, sizeof(state), "qlini_mode=%s, %s qlini_mode=%s, %s",
				 mode, pp[i].host, hmode, ready[i] ? "ready" :
				 "not a target");
		else
			snprintf(state, sizeof(state), "qlini_mode=%s, %s",
				 mode, ready[i] ? "ready" : "not a target");
		if (!hmode[0] && !nohost[0])
			snprintf(nohost, sizeof(nohost), "%s", pp[i].host);
		print_port(pl, out, &pp[i], state,
			   !ready[i] || strcmp(mode, "dual") != 0, ready[i]);
		need |= !ready[i];
	}
	if (qla_host_mode_cap(mode, nohost, release, reason, sizeof(reason)) <= 0) {
		fprintf(out, "  note: %s\n", reason);
		refuse(pl, "%s; fc-prepare makes qla2xxx target ports with dual mode and their own qlini_mode",
		       reason);
	}
	if (!prep_mkpath(p, "%s%s", fab_prep_root, FAB_FC_TARGET_PORTS))
		cur_ports = read_all(p);
	else
		read_error(FAB_FC_TARGET_PORTS);
	if (read_failed[0])
		refuse(pl, "cannot read %s", read_failed);
	rc = check_siblings(pl, out, pp, n, mode, cur_ports,
			    errbuf, errlen);
	if (!rc)
		check_absent_listed(pl, out, pp, n, cur_ports,
				    !strcmp(mode, "disabled") ||
				    !strcmp(mode, "exclusive"));
	free(cur_ports);
	if (rc)
		return -1;
	tape = kernel_at_least(release, 6, 19);
	check_qla_options(pl, out, "dual", tape);

	snprintf(conf, sizeof(conf), "options qla2xxx qlini_mode=dual\n%s",
		 tape ? "options qla2xxx ql2xtgt_tape_enable=1\n" : "");
	pf = open_memstream(&ports, &plen);
	if (!pf) {
		prep_set_err(errbuf, errlen, "out of memory");
		return -1;
	}
	fprintf(pf, "# Written by mhvtl-fabrics fc-prepare --apply: qla2xxx target ports\n");
	for (i = 0; i < n; i++)
		if (!strcmp(pp[i].driver, "qla2xxx"))
			fprintf(pf, "%s\n", pp[i].wwn);
	fclose(pf);

	fprintf(out, "  module options: dual mode, so other qla2xxx ports stay initiators:\n");
	changed = put_content(pl, out, QLA_CONF, conf, NULL);
	fprintf(out, "  the ports mhvtl-fc-target-mode.service makes targets at each boot:\n");
	put_content(pl, out, FAB_FC_TARGET_PORTS, ports, NULL);
	free(ports);
	fprintf(out, "  start it at boot:\n");
	put_content(pl, out, TMODE_DROPIN, "[Unit]\nWants=" TMODE_UNIT "\n",
		    "mkdir -p " TMODE_DROPIN_D);
	if (pl && pl->apply && !tmode_unit_installed())
		refuse(pl, TMODE_UNIT " is not installed (it comes with mhvtl-fabrics)");
	/* Also when only the initrd lacks the options: the module isn't dual */
	changed |= strcmp(mode, "dual") != 0;
	if (changed) {
		fprintf(out, "  qla2xxx loads from the initrd: rebuild it:\n");
		print_initrd(pl, out, dist);
	}
	if (changed)
		fprintf(out, "  then reboot: qla2xxx loads in dual mode with these options, and mhvtl-fc-target-mode.service turns initiator mode off on the ports listed\n");
	else if (need)
		fprintf(out, "  then reboot, or now (each port it changes resets):\n"
			"    mhvtl-fabrics fc-target-mode\n");
	/* Not built for this kernel: a note says so at the end */
	rc = module_path(release, "tcm_qla2xxx", reason, sizeof(reason));
	if ((need || changed) && rc)
		refuse(pl, rc < 0 ? "cannot read modules.dep of kernel %s" :
		       "tcm_qla2xxx is not built for kernel %s: the ports would be neither initiator nor target",
		       release);
	if (rc <= 0 &&
	    (prep_mkpath(p, "%s/module/tcm_qla2xxx", sysfs_root) || access(p, F_OK)))
		fprintf(out, "  tcm_qla2xxx is not loaded; mhvtl-fabrics.service loads it, or now:\n"
			"    modprobe tcm_qla2xxx\n");
	return 0;
}

/* ---- efct ---- */


static int is_mover(const struct prep_port *pp)
{
	return !strcmp(pp->driver, "lpfc") && !strcmp(pp->id, EFCT_OVERRIDE_ID);
}

/* Whether a line of /etc/initramfs-tools/modules loads efct */
static int initramfs_has_efct(void)
{
	char	 p[PATHLEN], *text, *line, *save = NULL;
	int	 found = 0;

	if (prep_mkpath(p, "%s" INITRAMFS_MODULES, fab_prep_root) ||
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

	if (prep_mkpath(p, "%s" DRACUT_CONF_D, fab_prep_root) || !(d = open_dir(p)))
		return 0;
	while (!found && (e = next_entry(d, DRACUT_CONF_D))) {
		k = strlen(e->d_name);
		if (k < 5 || strcmp(e->d_name + k - 5, ".conf") ||
		    prep_mkpath(p, "%s" DRACUT_CONF_D "/%s", fab_prep_root,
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
/* Whether a line of rules, not a comment, matches function pci */
static int rule_has(const char *rules, const char *pci)
{
	char		 want[96];
	const char	*l, *hit;

	snprintf(want, sizeof(want), "KERNEL==\"%s\"", pci);
	for (l = rules; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
		hit = strstr(l, want);
		if (!hit)
			return 0;
		l = hit;
		while (l > rules && l[-1] != '\n')
			l--;
		if (l[strspn(l, " \t")] != '#')
			return 1;
		l = hit;
	}
	return 0;
}

static void prepare_efct(struct prep_plan *pl, FILE *out, struct prep_port *pp, int n,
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
			print_port(pl, out, &pp[i], "ready", 0, 1);
		else if (is_mover(&pp[i]))
			print_port(pl, out, &pp[i], "not a target, move it to efct", 1, 0);
	}
	rc = module_path(release, "efct", path, sizeof(path));
	if (rc > 0)
		fprintf(out, "  efct is not built for kernel %s\n", release);
	/* driver_override=efct without efct leaves the function driverless */
	if (move && rc)
		refuse(pl, rc < 0 ? "cannot read modules.dep of kernel %s" :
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
		if (!prep_mkpath(p, "%s" EFCT_RULES, fab_prep_root))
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
			put_line(pl, out, EFCT_RULES, 1, rule);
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
			put_line(pl, out, INITRAMFS_MODULES, 1, "efct");
		}
		if (dracut_need) {
			if (dist == DISTRO_UNKNOWN)
				fprintf(out, "    # RHEL, Rocky, openSUSE:\n");
			put_line(pl, out, DRACUT_EFCT_CONF, 0,
				 "add_drivers+=\" efct \"");
		}
		print_initrd(pl, out, dist);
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

void prep_plan_free(struct prep_plan *pl)
{
	int i;

	for (i = 0; i < pl->n; i++) {
		free(pl->f[i].add);
		pl->f[i].add = NULL;
	}
}

/*
 * --apply rebuilds the initrd of the running kernel only. A newer
 * installed kernel (a /lib/modules/<release> with modules.dep) is what
 * the next boot most likely starts, with an initrd that lacks the
 * change: refuse, so the user reboots into it first.
 */
static void check_newer_kernel(struct prep_plan *pl)
{
	static const char *const dirs[] = { "/lib/modules", "/usr/lib/modules" };
	char		 p[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	size_t		 i;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		if (prep_mkpath(p, "%s%s", fab_prep_root, dirs[i]) ||
		    !(d = open_dir(p)))
			continue;
		while ((e = next_entry(d, dirs[i]))) {
			if (e->d_name[0] == '.' ||
			    strverscmp(e->d_name, pl->release) <= 0 ||
			    prep_mkpath(p, "%s%s/%s/modules.dep", fab_prep_root,
					dirs[i], e->d_name) || access(p, F_OK))
				continue;
			refuse(pl, "kernel %s is installed and newer than the running %s, and --apply rebuilds only the running kernel's initrd: boot %s, then run fc-prepare again",
			       e->d_name, pl->release, e->d_name);
			break;
		}
		closedir(d);
	}
}

int prep_text(const char (*ports)[FAB_WWN_MAX], int n,
		     const char (*listed)[FAB_WWN_MAX], int n_listed,
		     struct prep_plan *pl, char **textp, char *errbuf,
		     size_t errlen)
{
	struct prep_port	*pp;
	char			 name[128], p[PATHLEN];
	char			 path[PATHLEN], warn[512], *text = NULL;
	enum distro		 dist;
	int			 i, k, el, ret = 0, qla = 0, other = 0;
	size_t			 len = 0;
	FILE			*buf;

	*textp = NULL;
	if (n > FAB_MAX_FC_PORTS * 2) {
		prep_set_err(errbuf, errlen, "more than %d ports", FAB_MAX_FC_PORTS * 2);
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
	read_failed[0] = '\0';
	kernel_release(pl->release, sizeof(pl->release));
	dist = pl->dist = get_distro(name, sizeof(name), &el);
	fprintf(buf, "kernel %s, %s: %s\n", pl->release, name,
		dist == DISTRO_DEBIAN ? "initrd by update-initramfs" :
		dist == DISTRO_DRACUT ? "initrd by dracut" :
		"initrd tool unknown, both are shown");
	mounts = NULL;
	if (!prep_mkpath(p, "%s/proc/self/mounts", fab_prep_root))
		mounts = read_all(p);

	pl->listed = listed;
	pl->n_listed = n_listed;
	if (prepare_qla(pl, buf, pp, n, dist, pl->release, errbuf, errlen))
		ret = 2;
	if (!ret)
		prepare_efct(pl, buf, pp, n, dist, pl->release);
	if (!ret && other) {
		fprintf(buf, "no FC target driver for:\n");
		for (i = 0; i < n; i++) {
			if (!strcmp(pp[i].driver, "qla2xxx") ||
			    !strcmp(pp[i].driver, "efct") || is_mover(&pp[i]))
				continue;
			print_port(pl, buf, &pp[i], !strcmp(pp[i].driver, "lpfc") ?
				   "efct takes only LPe31000/LPe32000 (" EFCT_OVERRIDE_ID ") functions" :
				   "not a driver mhvtl-fabrics exports", 0, 0);
			refuse(pl, "%s: no FC target driver takes it (driver %s, PCI ID %s)",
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
			if (el)
				fprintf(buf, "note: EL%d kernels build no FC target modules; build tcm_qla2xxx as a kmod from the matching kernel SRPM (CONFIG_TCM_QLA2XXX=m)\n",
					el);
		}
	}
	if (!ret && pl->rebuild && pl->apply)
		check_newer_kernel(pl);
	if (!ret && read_failed[0])
		refuse(pl, "cannot read %s", read_failed);
	if (!ret && (pl->n || pl->rebuild) && dist == DISTRO_UNKNOWN)
		refuse(pl, "%s: which initrd tool rebuilds the initrd is unknown",
		       name);
	fclose(buf);
	free(mounts);
	mounts = NULL;
	if (!ret && pl->refuse[0]) {
		prep_set_err(errbuf, errlen, "%s", pl->refuse);
		ret = 2;
	}
	if (ret)
		free(text);
	else
		*textp = text;
	free(pp);
	return ret;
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
	prep_plan_free(&pl);
	if (ret)
		return ret;
	prep_txn_warn(out);
	fputs(text, out);
	free(text);
	return 0;
}
