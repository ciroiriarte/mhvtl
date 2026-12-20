/*
 * LIO configfs engine for mhvtl-fabrics: apply, remove and status, shared by
 * every fabric. See include/fabrics.h and docs on the configfs layout in the
 * kernel's drivers/target/target_core_fabric_configfs.c.
 *
 * For each target this builds:
 *
 *   <fabric>/<wwn>/tpgt_1/
 *     lun/lun_<N>/<backstore>        -> core/user_0/<backstore>
 *     acls/<initiator>/lun_<N>/lun   -> tpgt_1/lun/lun_<N>
 *     np/<portal>                       (iSCSI)
 *     enable = 1                        (last)
 *
 * An explicit node ACL gets no mapped LUNs from the kernel (only dynamic,
 * demo mode ACLs do, in core_tpg_check_initiator_node_acl()), so they are
 * created here.
 *
 * apply is idempotent: it creates what is missing and removes LUNs, ACLs and
 * portals the configuration no longer lists, so a running session to an
 * unchanged LUN is not dropped. Targets are tracked in a state file, so a
 * target whose record was deleted from fabrics.conf is still removed.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "fabrics.h"

char cfs_root[512] = "/sys/kernel/config/target";
int cfs_fake;
FILE *cfs_fake_log;
int fab_wait_seconds = -1;
int fab_force;
char fab_state_path[512] = "/run/mhvtl/fabrics.state";
char sysfs_root[512] = "/sys";
char fab_debugfs_root[512] = "/sys/kernel/debug";
char fab_kernel_release[64];
char fab_firmware_root[512] = "/lib/firmware";
int fab_link_wait = FAB_LINK_WAIT;
const struct fabric_ops *fab_fc_fabrics[FAB_MAX_FC_FABRICS + 1] = {
	&fabric_qla2xxx,
	&fabric_efct,
};
int fab_fence_timeout = FAB_FENCE_TIMEOUT;
char fab_force_clear_wwn[FAB_WWN_MAX];
char fab_force_clear_acl[FAB_NAME_MAX];

#define TPG	"tpgt_1"
#define PATHLEN	1024

static void set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!errbuf || !errlen)
		return;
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
	if (n < 0 || n >= PATHLEN) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

/* ---- configfs primitives ---- */

/* p relative to cfs_root, when it is under it */
static const char *fake_rel(const char *p)
{
	size_t n = strlen(cfs_root);

	return !strncmp(p, cfs_root, n) && p[n] == '/' ? p + n + 1 : p;
}

/* With cfs_fake, append one configfs change to cfs_fake_log, in order */
static void fake_log(const char *op, const char *path, const char *arg)
{
	if (!cfs_fake_log)
		return;
	fprintf(cfs_fake_log, "%s %s%s%s\n", op, fake_rel(path),
		arg ? " " : "", arg ? fake_rel(arg) : "");
}

/*
 * configfs creates a group's default subdirectories itself; a plain test
 * directory does not, so there the parents of path are created as needed.
 */
static int fake_parents(const char *path)
{
	char	tmp[PATHLEN], *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + strlen(cfs_root) + 1; (p = strchr(p, '/')); p++) {
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	return 0;
}

static int cfs_write(const char *path, const char *val)
{
	int	fd, e;
	ssize_t	r;

	/* attrib/, param/ and auth/ are default groups in configfs */
	if (cfs_fake) {
		if (fake_parents(path))
			return -1;
		fake_log("write", path, val);
	}
	fd = open(path, cfs_fake ? O_WRONLY | O_CREAT | O_TRUNC : O_WRONLY, 0644);
	if (fd < 0)
		return -1;
	r = write(fd, val, strlen(val));
	e = errno;
	close(fd);
	if (r < 0) {
		errno = e;
		return -1;
	}
	return 0;
}

static int cfs_read(const char *path, char *buf, size_t len)
{
	int	fd;
	ssize_t	r;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	r = read(fd, buf, len - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = '\0';
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' '))
		buf[--r] = '\0';
	return 0;
}

int fab_read(const char *path, char *buf, size_t len)
{
	return cfs_read(path, buf, len);
}

static int is_dir(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Fails with EEXIST when path is there: success means this call made it */
static int cfs_mkdir_new(const char *path)
{
	if (cfs_fake) {
		if (fake_parents(path))
			return -1;
		if (!is_dir(path))
			fake_log("mkdir", path, NULL);
	}
	return mkdir(path, 0755);
}

static int cfs_mkdir(const char *path)
{
	return cfs_mkdir_new(path) && errno != EEXIST ? -1 : 0;
}

/*
 * Remove a configfs group. configfs drops attribute files and default groups
 * by itself and refuses while a symlink is still inside; the fake tree does
 * the same, so tests catch teardown done in the wrong order.
 */
static int fake_clear(const char *path)
{
	DIR		*d = opendir(path);
	struct dirent	*e;
	int		 ret = 0;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char		p[PATHLEN];
		struct stat	st;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (mkpath(p, "%s/%s", path, e->d_name) || lstat(p, &st)) {
			ret = -1;
			continue;
		}
		if (S_ISLNK(st.st_mode)) {
			errno = EBUSY;
			ret = -1;
		} else if (S_ISDIR(st.st_mode)) {
			if (fake_clear(p) || rmdir(p))
				ret = -1;
		} else {
			unlink(p);
		}
	}
	closedir(d);
	return ret;
}

static int cfs_rmdir(const char *path)
{
	if (!is_dir(path))
		return 0;
	if (cfs_fake) {
		fake_log("rmdir", path, NULL);
		if (fake_clear(path))
			return -1;
	}
	return rmdir(path) < 0 && errno != ENOENT ? -1 : 0;
}

/* Remove every symlink directly inside dir */
static void unlink_links(const char *dir)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char		p[PATHLEN];
		struct stat	st;

		if (!mkpath(p, "%s/%s", dir, e->d_name) && !lstat(p, &st) &&
		    S_ISLNK(st.st_mode)) {
			if (cfs_fake)
				fake_log("unlink", p, NULL);
			unlink(p);
		}
	}
	closedir(d);
}

/*
 * Point dir/name at target, replacing any other link in dir. Returns 0 when
 * the link was already right.
 */
static int ensure_link(const char *dir, const char *name, const char *target,
		       const char *want_base)
{
	DIR		*d;
	struct dirent	*e;
	char		 p[PATHLEN], l[PATHLEN];
	int		 ok = 0;

	d = opendir(dir);
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		struct stat	st;
		ssize_t		n;
		const char	*base;

		if (mkpath(p, "%s/%s", dir, e->d_name) || lstat(p, &st) ||
		    !S_ISLNK(st.st_mode))
			continue;
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0)
			continue;
		l[n] = '\0';
		base = strrchr(l, '/');
		base = base ? base + 1 : l;
		if (!ok && !strcmp(base, want_base)) {
			ok = 1;
		} else {
			if (cfs_fake)
				fake_log("unlink", p, NULL);
			unlink(p);
		}
	}
	closedir(d);
	if (ok)
		return 0;
	if (mkpath(p, "%s/%s", dir, name))
		return -1;
	if (cfs_fake)
		fake_log("symlink", p, target);
	return symlink(target, p);
}

/* Whether dir holds a symlink whose target's last component is not want_base */
static int links_elsewhere(const char *dir, const char *want_base)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	int		 other = 0;

	if (!d)
		return 0;
	while ((e = readdir(d))) {
		char		 p[PATHLEN], l[PATHLEN];
		const char	*base;
		ssize_t		 n;

		if (mkpath(p, "%s/%s", dir, e->d_name))
			continue;
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0)
			continue;
		l[n] = '\0';
		base = strrchr(l, '/');
		base = base ? base + 1 : l;
		if (strcmp(base, want_base))
			other = 1;
	}
	closedir(d);
	return other;
}

static int parse_lun_dir(const char *name, unsigned *lun)
{
	char *end;
	unsigned long n;

	if (strncmp(name, "lun_", 4) || !name[4])
		return -1;
	n = strtoul(name + 4, &end, 10);
	if (*end || n > UINT_MAX)
		return -1;
	*lun = (unsigned)n;
	return 0;
}

/* Whether TPG LUN lun is in plan ctx */
static int plan_has_lun(const void *ctx, unsigned lun)
{
	const struct fab_tpg_plan *pl = ctx;
	int i;

	for (i = 0; i < pl->n_luns; i++)
		if (pl->luns[i].lun == lun)
			return 1;
	return 0;
}

/* Whether mapped LUN lun is in ACL plan ctx */
static int acl_has_lun(const void *ctx, unsigned lun)
{
	const struct fab_acl_plan *a = ctx;
	int i;

	for (i = 0; i < a->n_maps; i++)
		if (a->maps[i].mapped_lun == lun)
			return 1;
	return 0;
}

/*
 * Remove the lun_<N> groups in dir (a TPG lun/ or an ACL) that keep(ctx, N)
 * doesn't want; all of them when keep is NULL
 */
static void prune_luns(const char *dir, int (*keep)(const void *, unsigned),
		       const void *ctx)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	unsigned	 lun;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char p[PATHLEN];

		if (parse_lun_dir(e->d_name, &lun) || (keep && keep(ctx, lun)))
			continue;
		if (mkpath(p, "%s/%s", dir, e->d_name))
			continue;
		unlink_links(p);
		cfs_rmdir(p);
	}
	closedir(d);
}

static void remove_acl(const char *acl)
{
	prune_luns(acl, NULL, NULL);
	cfs_rmdir(acl);
}

/* ---- backstores ---- */

static int backstore_ready(const char *bs)
{
	char p[PATHLEN], v[16];

	if (mkpath(p, "%s/core/user_0/%s/enable", cfs_root, bs) ||
	    cfs_read(p, v, sizeof(v)))
		return 0;
	return !strcmp(v, "1");
}

static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/*
 * The handler creates a backstore when its daemon registers, about 2 s per
 * device on the phase 1 VMs. Wait for all of them so a target never goes live
 * with drives missing; by default 3 s per LUN, at least 60 s.
 */
static int wait_backstores(const struct fab_tpgs *tpgs, char *errbuf,
			   size_t errlen)
{
	time_t	deadline;
	int	i, j, wait = fab_wait_seconds, n = 0;

	if (wait < 0) {
		for (i = 0; i < tpgs->n; i++)
			n += tpgs->plan[i]->n_luns;
		wait = 3 * n > 60 ? 3 * n : 60;
	}
	deadline = now() + wait;

	for (;;) {
		const char *missing = NULL;

		for (i = 0; i < tpgs->n && !missing; i++)
			for (j = 0; j < tpgs->plan[i]->n_luns; j++)
				if (!backstore_ready(tpgs->plan[i]->luns[j].backstore)) {
					missing = tpgs->plan[i]->luns[j].backstore;
					break;
				}
		if (!missing)
			return 0;
		if (now() >= deadline) {
			set_err(errbuf, errlen,
				"backstore core/user_0/%s is not enabled after %d s; is mhvtl_tcmu_handler running and the device's daemon started?",
				missing, wait);
			return -1;
		}
		usleep(500000);
	}
}

/* ---- state file ---- */

/* "<fabric> <wwn>": a fabric name, a blank and a name */
#define STATE_LINE	(32 + FAB_NAME_MAX)
#define MARKER		"in progress: "
#define STATE_MAX	(FAB_MAX_TARGETS * 2)

struct owned {
	int	n;
	char	wwn[STATE_MAX][FAB_NAME_MAX];
	int	fw;	/* this tool loaded the nftables table */
	/*
	 * Fence markers of every fabric, "in progress: <tpg> <acl> <step>",
	 * <tpg> relative to the configfs root and <acl> "-" for a TPG step.
	 * Written before a fence step and dropped once it returns, so one
	 * found at the start of a run is a step that never returned.
	 */
	int	n_marker;
	char	marker[STATE_MAX][STATE_LINE];
	/* Lines of other fabrics, written back verbatim and in order */
	int	n_other;
	char	other[STATE_MAX][STATE_LINE];
};

static int conf_has_wwn(const struct fab_conf *conf, const char *wwn)
{
	int i;

	for (i = 0; i < conf->n_targets; i++)
		if (!strcmp(conf->targets[i].wwn, wwn))
			return 1;
	return 0;
}

/* The plans of one fabric, in plan order */
struct run {
	const struct fabric_ops	*ops;
	int			 n;
	struct fab_tpg_plan	**plan;
	struct owned		 o;
};

static int run_has_wwn(const struct run *r, const char *wwn)
{
	int i;

	for (i = 0; i < r->n; i++)
		if (!strcmp(r->plan[i]->wwn_dir, wwn))
			return 1;
	return 0;
}

/* The state and lock files live in /run/mhvtl; never follow a symlink there */
static FILE *open_nofollow(const char *path, int flags, const char *mode)
{
	int	 fd = open(path, flags | O_NOFOLLOW | O_CLOEXEC, 0600);
	FILE	*fp;

	if (fd < 0)
		return NULL;
	fp = fdopen(fd, mode);
	if (!fp)
		close(fd);
	return fp;
}

static int is_owned(const struct owned *o, const char *wwn)
{
	int i;

	for (i = 0; i < o->n; i++)
		if (!strcmp(o->wwn[i], wwn))
			return 1;
	return 0;
}

/*
 * The targets of ops this tool owns. Lines of other fabrics are kept as
 * they are, so applying or removing one fabric never forgets another's
 * targets. The nftables table filters iSCSI portals, so its line belongs
 * to iSCSI. No file is an empty state; -1 with errno set when there is one
 * that can't be read to its end or has more targets of ops, or lines of
 * other fabrics, than fit: rewriting it would lose them.
 */
static int state_read(const struct fabric_ops *ops, struct owned *o)
{
	FILE	*fp = open_nofollow(fab_state_path, O_RDONLY, "r");
	char	*line = NULL, fabric[32], wwn[FAB_NAME_MAX];
	size_t	 size = 0;
	ssize_t	 len;
	int	 e = 0;

	o->n = o->fw = o->n_other = o->n_marker = 0;
	if (!fp)
		return errno == ENOENT ? 0 : -1;
	while ((len = getline(&line, &size, fp)) >= 0) {
		if (len && line[len - 1] == '\n')
			line[--len] = '\0';
		/* Longer than "<fabric> <name>" can be: no fabric's line */
		if (len >= STATE_LINE ||
		    sscanf(line, "%31s %223s", fabric, wwn) != 2)
			continue;
		if (!strncmp(line, MARKER, strlen(MARKER))) {
			if (o->n_marker < STATE_MAX)
				strcpy(o->marker[o->n_marker++], line);
			else
				e = EOVERFLOW;
		} else if (!strcmp(fabric, ops->name)) {
			if (!ops->valid_wwn(wwn) || is_owned(o, wwn))
				continue;
			if (o->n < STATE_MAX)
				strcpy(o->wwn[o->n++], wwn);
			else
				e = EOVERFLOW;
		} else if (ops == &fabric_iscsi && !strcmp(fabric, "nft") &&
			   !strcmp(wwn, FAB_NFT_TABLE)) {
			o->fw = 1;
		} else if (o->n_other < STATE_MAX) {
			snprintf(o->other[o->n_other++], STATE_LINE, "%s", line);
		} else {
			e = EOVERFLOW;
		}
	}
	if (!e && !feof(fp))
		e = errno ? errno : EIO;
	free(line);
	fclose(fp);
	errno = e;
	return e ? -1 : 0;
}

/* state_read() for a caller that changes something: failing is an error */
static int state_load(const struct fabric_ops *ops, struct owned *o,
		      char *errbuf, size_t errlen)
{
	if (!state_read(ops, o))
		return 0;
	set_err(errbuf, errlen, "cannot read %s: %s", fab_state_path,
		strerror(errno));
	return -1;
}

static int target_exists(const struct fabric_ops *ops, const char *wwn)
{
	char p[PATHLEN];

	return !mkpath(p, "%s/%s/%s", cfs_root, ops->name, wwn) && is_dir(p);
}

/*
 * Record the planned targets of r this tool owns (all of them when
 * ops->own_existing), plus any owned target that is still in configfs
 * although it should be gone, so a later remove retries it, whether the
 * nftables table may be loaded, and the other fabrics' lines. Fails rather
 * than write more targets than state_read() takes.
 */
static int state_write(const struct run *r, const struct owned *old, int fw)
{
	const struct fabric_ops *ops = r->ops;
	char	 tmp[PATHLEN];
	FILE	*fp;
	int	 i, n = 0;

	if (mkpath(tmp, "%s.tmp", fab_state_path))
		return -1;
	unlink(tmp);
	fp = open_nofollow(tmp, O_WRONLY | O_CREAT | O_EXCL, "w");
	if (!fp)
		return -1;
	/* First, so state_read() sees it whatever the number of targets */
	if (fw)
		fprintf(fp, "nft %s\n", FAB_NFT_TABLE);
	for (i = 0; old && i < old->n_marker; i++)
		fprintf(fp, "%s\n", old->marker[i]);
	for (i = 0; old && i < old->n_other; i++)
		fprintf(fp, "%s\n", old->other[i]);
	for (i = 0; i < r->n; i++)
		if (ops->own_existing ||
		    (old && is_owned(old, r->plan[i]->wwn_dir))) {
			fprintf(fp, "%s %s\n", ops->name, r->plan[i]->wwn_dir);
			n++;
		}
	for (i = 0; old && i < old->n; i++)
		if (!run_has_wwn(r, old->wwn[i]) &&
		    target_exists(ops, old->wwn[i])) {
			fprintf(fp, "%s %s\n", ops->name, old->wwn[i]);
			n++;
		}
	if (fclose(fp))
		return -1;
	if (n > STATE_MAX) {
		unlink(tmp);
		errno = EOVERFLOW;
		return -1;
	}
	return rename(tmp, fab_state_path);
}

/* ---- fence ---- */

/* tpg (a path under cfs_root) as fence markers name it */
static const char *tpg_rel(const char *tpg)
{
	size_t n = strlen(cfs_root);

	return !strncmp(tpg, cfs_root, n) && tpg[n] == '/' ? tpg + n + 1 : tpg;
}

/* The index of the marker of tpg and acl ("-": the TPG), or -1 */
static int marker_find(const struct owned *o, const char *tpg, const char *acl)
{
	char	want[STATE_LINE];
	int	i;

	snprintf(want, sizeof(want), MARKER "%s %s ", tpg_rel(tpg), acl);
	for (i = 0; i < o->n_marker; i++)
		if (!strncmp(o->marker[i], want, strlen(want)))
			return i;
	return -1;
}

/* The step of marker i: what follows "<tpg> <acl> " */
static const char *marker_step(const struct owned *o, int i)
{
	const char *p = o->marker[i] + strlen(MARKER);

	p = strchr(p, ' ');
	p = p ? strchr(p + 1, ' ') : NULL;
	return p ? p + 1 : "";
}

static void marker_drop(struct owned *o, int i)
{
	memmove(o->marker[i], o->marker[i + 1],
		(size_t)(o->n_marker - i - 1) * sizeof(o->marker[0]));
	o->n_marker--;
}

/*
 * Record that a fence step on tpg and acl starts, before it is issued; -1
 * when the state can't be written, then the step must not run. FC only:
 * the state carries no nftables line for these fabrics.
 */
static int marker_set(struct run *r, const char *tpg, const char *acl,
		      const char *step)
{
	struct owned *o = &r->o;

	if (o->n_marker == STATE_MAX) {
		errno = EOVERFLOW;
		return -1;
	}
	snprintf(o->marker[o->n_marker++], STATE_LINE, MARKER "%s %s %s",
		 tpg_rel(tpg), acl, step);
	if (!state_write(r, o, 0))
		return 0;
	o->n_marker--;
	return -1;
}

/* The step returned: drop its marker (the last one set) */
static void marker_clear(struct run *r)
{
	r->o.n_marker--;
	state_write(r, &r->o, 0);
}

static double ms_since(const struct timespec *t0)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec - t0->tv_sec) * 1e3 + (t.tv_nsec - t0->tv_nsec) / 1e6;
}

int fab_fence_unmap(const char *tpg, const char *acl, const unsigned *mapped,
		    int n)
{
	char	p[PATHLEN];
	int	i, ret = 0;

	for (i = 0; i < n; i++) {
		if (mkpath(p, "%s/acls/%s/lun_%u", tpg, acl, mapped[i])) {
			ret = -1;
			continue;
		}
		unlink_links(p);
		if (cfs_rmdir(p))
			ret = -1;
	}
	return ret;
}

/*
 * Fence mapped LUN m of acl: the unlink, between its marker, with its
 * duration logged (expected well under a second, fc-transport.md section 4)
 */
static int fence_unmap(struct run *r, const char *tpg, const char *acl,
		       unsigned m)
{
	struct timespec	t0;
	char		step[32];
	int		rc;

	snprintf(step, sizeof(step), "unmap:lun_%u", m);
	if (marker_set(r, tpg, acl, step))
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = r->ops->fence(tpg, acl, &m, 1);
	fprintf(stderr, "fence: %s %s lun_%u unmapped in %.1f ms\n",
		tpg_rel(tpg), acl, m, ms_since(&t0));
	marker_clear(r);
	return rc;
}

/*
 * Fence every mapped LUN of acl that keep (NULL: none) doesn't map. -1 on
 * failure, with errno.
 */
static int fence_acl_luns(struct run *r, const char *tpg, const char *acl,
			  const struct fab_acl_plan *keep)
{
	char		 p[PATHLEN];
	unsigned	 luns[FAB_MAX_TPG_LUNS], m;
	DIR		*d;
	struct dirent	*e;
	int		 i, n = 0;

	if (mkpath(p, "%s/acls/%s", tpg, acl) || !(d = opendir(p)))
		return 0;
	while ((e = readdir(d)) && n < FAB_MAX_TPG_LUNS)
		if (!parse_lun_dir(e->d_name, &m) &&
		    !(keep && acl_has_lun(keep, m)))
			luns[n++] = m;
	closedir(d);
	for (i = 0; i < n; i++)
		if (fence_unmap(r, tpg, acl, luns[i]))
			return -1;
	return 0;
}

/*
 * Wait until no session of acl is seen, at most until deadline: 1 if so.
 * A session the fabric can't tell about counts as up at once: waiting
 * doesn't make it known (efct never can).
 */
static int session_gone(const struct fabric_ops *ops, const char *tpg,
			const char *acl, time_t deadline)
{
	const struct timespec tick = { 0, 100 * 1000 * 1000 };
	int s;

	for (;;) {
		s = ops->session_present ? ops->session_present(tpg, acl) : 0;
		if (!s)
			return 1;
		if (s < 0 || now() >= deadline)
			return 0;
		nanosleep(&tick, NULL);
	}
}

/* Remove the empty ACL acl, between its marker; -1 on failure */
static int rmdir_acl(struct run *r, const char *tpg, const char *acl)
{
	char	p[PATHLEN];
	int	rc;

	if (mkpath(p, "%s/acls/%s", tpg, acl) || marker_set(r, tpg, acl, "rmdir"))
		return -1;
	rc = cfs_rmdir(p);
	marker_clear(r);
	return rc;
}

/*
 * An ACL the plan dropped: fence its mapped LUNs, then remove it once no
 * session is seen. Removing it with a session up would block every later
 * access to acls/ until the session ends (fc-transport.md section 4), so
 * an ACL whose session outlives the fence timeout stays, empty: it logs in
 * with no LUNs, as an unknown initiator does. A later apply retries.
 */
static int fence_acl(struct run *r, const char *tpg, const char *acl)
{
	if (marker_find(&r->o, tpg, acl) >= 0)	/* fence_stuck */
		return 0;
	if (fence_acl_luns(r, tpg, acl, NULL))
		return -1;
	if (!session_gone(r->ops, tpg, acl, now() + fab_fence_timeout))
		return 0;
	return rmdir_acl(r, tpg, acl);
}

/* ---- remove ---- */

/* Why remove kept an FC target */
#define KEPT_SESSION	1	/* ACLs of initiators still logged in */
#define KEPT_STUCK	2	/* a fence step that never returned */

/*
 * FC: unmap every ACL, unlink every TPG LUN, so the backstores are free
 * whatever the sessions do; then end the sessions where the fabric can
 * (enable=0), remove the ACLs no session holds, and the TPG once empty.
 * 0 when the target is gone, else why it was kept: KEPT_*.
 */
static int remove_fc_target(struct run *r, const char *tgt, const char *tpg)
{
	const struct fabric_ops	*ops = r->ops;
	char			 p[PATHLEN], acl[256];
	DIR			*d;
	struct dirent		*e;
	unsigned		 lun;
	time_t			 deadline;
	int			 kept = 0, disable;

	if (marker_find(&r->o, tpg, "-") >= 0)
		return KEPT_STUCK;
	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d)))
			if (e->d_name[0] != '.' &&
			    marker_find(&r->o, tpg, e->d_name) < 0)
				fence_acl_luns(r, tpg, e->d_name, NULL);
		closedir(d);
	}
	if (!mkpath(p, "%s/lun", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char ld[PATHLEN], step[32];

			if (parse_lun_dir(e->d_name, &lun) ||
			    mkpath(ld, "%s/%s", p, e->d_name))
				continue;
			snprintf(step, sizeof(step), "unlink:lun_%u", lun);
			if (marker_set(r, tpg, "-", step))
				continue;
			unlink_links(ld);
			cfs_rmdir(ld);
			marker_clear(r);
		}
		closedir(d);
	}
	disable = ops->disable_on_remove && ops->disable_on_remove();
	if (disable && !mkpath(p, "%s/enable", tpg) && is_dir(tpg) &&
	    !marker_set(r, tpg, "-", "disable")) {
		cfs_write(p, "0");
		marker_clear(r);
	}
	/* Sessions end only after enable=0; otherwise don't wait for them */
	deadline = now() + (disable ? fab_fence_timeout : 0);
	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char ap[PATHLEN];

			if (e->d_name[0] == '.' ||
			    mkpath(ap, "%s/%s", p, e->d_name) || !is_dir(ap))
				continue;
			snprintf(acl, sizeof(acl), "%s", e->d_name);
			if (marker_find(&r->o, tpg, acl) >= 0)
				kept |= KEPT_STUCK;
			else if (!session_gone(ops, tpg, acl, deadline) ||
				 rmdir_acl(r, tpg, acl))
				kept |= KEPT_SESSION;
		}
		closedir(d);
	}
	if (kept)
		return kept;
	cfs_rmdir(tpg);
	cfs_rmdir(tgt);
	return 0;
}

/* Whether path is known not to exist; any other lstat() error is no proof */
static int is_gone(const char *path)
{
	struct stat	st;

	return lstat(path, &st) && (errno == ENOENT || errno == ENOTDIR);
}

/*
 * Whether a fence step that never returned is done after all: the object
 * it removes is gone (or the TPG reads disabled)
 */
static int marker_done(const char *tpg, const char *acl, const char *step)
{
	char		p[PATHLEN], v[16];
	unsigned	lun;

	if (!strcmp(step, "rmdir"))
		return !mkpath(p, "%s/acls/%s", tpg, acl) && is_gone(p);
	if (sscanf(step, "unmap:lun_%u", &lun) == 1)
		return !mkpath(p, "%s/acls/%s/lun_%u", tpg, acl, lun) &&
		       is_gone(p);
	if (sscanf(step, "unlink:lun_%u", &lun) == 1)
		return !mkpath(p, "%s/lun/lun_%u", tpg, lun) && is_gone(p);
	if (!strcmp(step, "disable"))
		return is_gone(tpg) ||
		       (!mkpath(p, "%s/enable", tpg) &&
			!cfs_read(p, v, sizeof(v)) && !strcmp(v, "0"));
	return 0;
}

/*
 * The fence markers of r's fabric left by an earlier run: drop those whose
 * step is done after all, or that --force-clear names; the rest stay, and
 * their ACL (or TPG, for acl "-") is left alone as fence_stuck
 */
static int recheck_markers(struct run *r, char *errbuf, size_t errlen)
{
	struct owned	*o = &r->o;
	size_t		 flen = strlen(r->ops->name);
	int		 i, changed = 0;

	for (i = 0; i < o->n_marker; i++) {
		char	tpg_r[STATE_LINE], acl[STATE_LINE], tpg[PATHLEN];
		char	want[64];
		const char *step = marker_step(o, i);

		if (sscanf(o->marker[i] + strlen(MARKER), "%255s %255s", tpg_r,
			   acl) != 2 || strncmp(tpg_r, r->ops->name, flen) ||
		    tpg_r[flen] != '/' ||
		    mkpath(tpg, "%s/%s", cfs_root, tpg_r))
			continue;
		snprintf(want, sizeof(want), "/%s/", fab_force_clear_wwn);
		if ((fab_force_clear_wwn[0] && strstr(tpg_r, want) &&
		     !strcmp(acl, fab_force_clear_acl)) ||
		    marker_done(tpg, acl, step)) {
			marker_drop(o, i--);
			changed = 1;
		}
	}
	if (changed && state_write(r, o, 0)) {
		set_err(errbuf, errlen, "cannot write %s: %s", fab_state_path,
			strerror(errno));
		return -1;
	}
	return 0;
}

/* The first fence marker of r's fabric, "<tpg> <acl> <step>", or NULL */
static const char *fabric_marker(const struct run *r)
{
	size_t	flen = strlen(r->ops->name);
	int	i;

	for (i = 0; i < r->o.n_marker; i++) {
		const char *m = r->o.marker[i] + strlen(MARKER);

		if (!strncmp(m, r->ops->name, flen) && m[flen] == '/')
			return m;
	}
	return NULL;
}

/* 0, or KEPT_* when an FC target was kept */
static int remove_target(struct run *r, const char *wwn)
{
	const struct fabric_ops	*ops = r->ops;
	char			 tgt[PATHLEN], tpg[PATHLEN], p[PATHLEN];
	DIR			*d;
	struct dirent		*e;

	if (mkpath(tgt, "%s/%s/%s", cfs_root, ops->name, wwn) ||
	    mkpath(tpg, "%s/" TPG, tgt) || !is_dir(tgt))
		return 0;
	if (ops->fence)
		return remove_fc_target(r, tgt, tpg);

	/* Disable first so initiators see the target go away, not I/O errors */
	if (!mkpath(p, "%s/enable", tpg) && is_dir(tpg))
		cfs_write(p, "0");

	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char acl[PATHLEN];

			if (e->d_name[0] == '.' ||
			    mkpath(acl, "%s/acls/%s", tpg, e->d_name) ||
			    !is_dir(acl))
				continue;
			remove_acl(acl);
		}
		closedir(d);
	}
	if (!mkpath(p, "%s/lun", tpg))
		prune_luns(p, NULL, NULL);
	if (!mkpath(p, "%s/np", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char np[PATHLEN];

			if (e->d_name[0] == '.' ||
			    mkpath(np, "%s/np/%s", tpg, e->d_name))
				continue;
			cfs_rmdir(np);
		}
		closedir(d);
	}
	cfs_rmdir(tpg);
	cfs_rmdir(tgt);
	return 0;
}

int fab_remove(const struct fabric_ops *ops, const struct fab_conf *conf,
	       char *errbuf, size_t errlen)
{
	struct run	*r = calloc(1, sizeof(*r));
	struct owned	*o;
	int		 i, ret = 0, kept = 0;
	char		 left[STATE_MAX];

	if (!r) {
		set_err(errbuf, errlen, "out of memory");
		return -1;
	}
	r->ops = ops;
	o = &r->o;
	if (state_load(ops, o, errbuf, errlen)) {
		ret = -1;
		goto out;
	}
	/* An earlier run may have ended between a step and its marker */
	if (ops->fence && recheck_markers(r, errbuf, errlen)) {
		ret = -1;
		goto out;
	}
	memset(left, 0, sizeof(left));
	for (i = 0; i < o->n; i++)
		left[i] = (char)remove_target(r, o->wwn[i]);
	/* A configured target not in the state is this tool's only when
	 * the fabric's names are (ops->own_existing) */
	for (i = 0; ops->own_existing && i < conf->n_targets; i++)
		remove_target(r, conf->targets[i].wwn);

	for (i = 0; i < o->n; i++) {
		kept |= left[i];
		if (!left[i] && target_exists(ops, o->wwn[i]))
			ret = -1;
	}
	for (i = 0; ops->own_existing && i < conf->n_targets; i++)
		if (target_exists(ops, conf->targets[i].wwn))
			ret = -1;
	/* A target left behind keeps its line and the nftables table */
	if (ret) {
		set_err(errbuf, errlen, "targets left behind");
		goto out;
	}
	if (o->fw && fab_firewall_remove(errbuf, errlen)) {
		ret = -1;
		goto out;
	}
	/* Kept targets keep their lines: the next remove or apply retries */
	if (kept || o->n_other || o->n_marker) {
		if (state_write(r, o, 0)) {
			set_err(errbuf, errlen, "cannot write %s: %s",
				fab_state_path, strerror(errno));
			ret = -1;
			goto out;
		}
		if (kept) {
			const char *stuck = fabric_marker(r);

			set_err(errbuf, errlen, "%s: %s%s%s%s", ops->name,
				kept & KEPT_SESSION ?
				"kept the empty ACLs of initiators still logged in; their backstores are unlinked" : "",
				kept == (KEPT_SESSION | KEPT_STUCK) ? "; " : "",
				kept & KEPT_STUCK ?
				"kept a target whose fence step never returned: " : "",
				kept & KEPT_STUCK && stuck ? stuck : "");
			ret = 1;
		}
		goto out;
	}
	unlink(fab_state_path);
out:
	free(r);
	return ret;
}

/* ---- persistent reservations ---- */

/*
 * A problem check_pr() found: with fab_force a warning, else added to
 * errbuf ("; "-separated) and *bad set
 */
static void pr_fail(char *errbuf, size_t errlen, int *bad, const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(errbuf);

	va_start(ap, fmt);
	if (fab_force) {
		fputs("warning: ", stderr);
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	} else {
		if (n && n + 2 < errlen) {
			strcpy(errbuf + n, "; ");
			n += 2;
		}
		if (n + 1 < errlen)
			vsnprintf(errbuf + n, errlen - n, fmt, ap);
		*bad = 1;
	}
	va_end(ap);
}

/*
 * The backstore the TPG LUN group lundir links to: its configfs path and
 * name. 0 when found, 1 when lundir links nowhere, -1 with errno.
 */
static int lun_backstore(const char *lundir, char *path, char *name,
			 size_t namelen)
{
	DIR		*d = opendir(lundir);
	struct dirent	*e;
	int		 r = 1, err = 0;

	if (!d)
		return -1;
	while (r == 1 && (errno = 0, (e = readdir(d)))) {
		char	 p[PATHLEN], l[PATHLEN];
		char	*base;
		ssize_t	 n;

		if (mkpath(p, "%s/%s", lundir, e->d_name)) {
			err = errno;
			continue;
		}
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0) {
			if (errno != EINVAL)	/* EINVAL: not a link */
				err = errno;
			continue;
		}
		l[n] = '\0';
		/* configfs links are relative to the group holding them */
		if (l[0] == '/' ? mkpath(path, "%s", l) :
				  mkpath(path, "%s/%s", lundir, l)) {
			err = errno;
			continue;
		}
		base = strrchr(l, '/');
		snprintf(name, namelen, "%s", base ? base + 1 : l);
		r = 0;
	}
	if (r == 1 && errno)	/* readdir() failed */
		err = errno;
	closedir(d);
	if (r && err) {
		errno = err;
		return -1;
	}
	return r;
}

/* Whether dir holds a symlink whose target's last component is want_base */
static int links_to_base(const char *dir, const char *want_base)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	int		 found = 0;

	if (!d)
		return 0;
	while (!found && (e = readdir(d))) {
		char		 p[PATHLEN], l[PATHLEN];
		const char	*base;
		ssize_t		 n;

		if (mkpath(p, "%s/%s", dir, e->d_name))
			continue;
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0)
			continue;
		l[n] = '\0';
		base = strrchr(l, '/');
		base = base ? base + 1 : l;
		found = !strcmp(base, want_base);
	}
	closedir(d);
	return found;
}

static const struct fab_acl_plan *find_acl(const struct fab_tpg_plan *pl,
					   const char *name)
{
	int i;

	for (i = 0; pl && i < pl->n_acls; i++)
		if (!strcmp(pl->acls[i].name, name))
			return &pl->acls[i];
	return NULL;
}

static int has_map(const struct fab_acl_plan *a, unsigned mapped,
		   unsigned tpg_lun)
{
	int i;

	for (i = 0; a && i < a->n_maps; i++)
		if (a->maps[i].mapped_lun == mapped &&
		    a->maps[i].tpg_lun == tpg_lun)
			return 1;
	return 0;
}

/*
 * The mapped LUNs of ACL acl in tpg that link TPG LUN lun: their numbers in
 * mapped[0..max), found by the link, not the name. -1 with errno.
 */
static int acl_maps(const char *tpg, const char *acl, unsigned lun,
		    unsigned *mapped, int max)
{
	char		 p[PATHLEN], want[32];
	DIR		*d;
	struct dirent	*e;
	unsigned	 m;
	int		 n = 0;

	snprintf(want, sizeof(want), "lun_%u", lun);
	if (mkpath(p, "%s/acls/%s", tpg, acl) || !(d = opendir(p)))
		return -1;
	while (n < max && (e = readdir(d))) {
		char ml[PATHLEN];

		if (!parse_lun_dir(e->d_name, &m) &&
		    !mkpath(ml, "%s/%s", p, e->d_name) && links_to_base(ml, want))
			mapped[n++] = m;
	}
	closedir(d);
	return n;
}

/*
 * Whether an ACL of keep maps TPG LUN lun under a number planned lacks for
 * it, so apply unlinks that mapping although the LUN stays (a changed
 * LUN base or Initiator devices line). Unreadable ACLs count as yes.
 */
static int drops_mapping(const char *tpg, unsigned lun,
			 const struct fab_tpg_plan *planned,
			 const struct fab_tpg_plan *keep)
{
	unsigned	mapped[FAB_MAX_TPG_LUNS];
	int		i, k, n;

	for (i = 0; i < keep->n_acls; i++) {
		n = acl_maps(tpg, keep->acls[i].name, lun, mapped,
			     FAB_MAX_TPG_LUNS);
		if (n < 0 && errno != ENOENT)
			return 1;
		for (k = 0; k < n; k++)
			if (!has_map(find_acl(planned, keep->acls[i].name),
				     mapped[k], lun))
				return 1;
	}
	return 0;
}

/*
 * Check TPG LUN <lun> of tpg (target wwn): apply removes or relinks it
 * (moves), or unlinks mappings to it. Removing a mapped LUN, directly or by
 * unlinking the TPG LUN, frees every registration of that node ACL on the
 * device, and the reservation if it holds one:
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_device.c#L448
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_pr.c#L1343-L1380
 * They can't be written back while the backstore is exported
 * (https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_configfs.c#L2080-L2083),
 * and after a LUN change a handler restart doesn't restore them either: the
 * APTPL records name the old mapped and TPG LUNs, which must both match
 * (https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_pr.c#L950-L954).
 *
 * Counted: lines of this fabric naming an initiator whose ACL maps the LUN,
 * under a mapping apply removes, and that keep, the plan of the same TPG
 * (or of the target it was) in the new configuration, still lists.
 * Linux v6.12 prints one line per registration, up to 383 characters,
 * "<fabric> Node: <initiator>[,i,0x<ISID>] Key: ...", and silently stops
 * when the page (4096 bytes) is full:
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_configfs.c#L1935-L1974
 */
static void check_lun(const struct fabric_ops *ops, const char *wwn,
		      const char *tpg, unsigned lun, int moves,
		      const struct fab_tpg_plan *planned,
		      const struct fab_tpg_plan *keep, char *errbuf,
		      size_t errlen, int *bad)
{
	char		 p[PATHLEN], path[PATHLEN], bs[PATHLEN], buf[4096];
	char		 regs[4096] = "", *line, *save;
	size_t		 flen = strlen(ops->name);
	unsigned	 mapped[FAB_MAX_TPG_LUNS];
	int		 r, k, n;

	if (!moves && !drops_mapping(tpg, lun, planned, keep))
		return;
	if (mkpath(p, "%s/lun/lun_%u", tpg, lun) ||
	    (r = lun_backstore(p, path, bs, sizeof(bs))) < 0) {
		pr_fail(errbuf, errlen, bad,
			"%s LUN %u: cannot find its backstore: %s", wwn, lun,
			strerror(errno));
		return;
	}
	if (r)
		return;
	if (mkpath(p, "%s/pr/res_pr_registered_i_pts", path) ||
	    cfs_read(p, buf, sizeof(buf))) {
		/* ENOENT: a kernel without the file */
		if (errno != ENOENT)
			pr_fail(errbuf, errlen, bad,
				"%s LUN %u: cannot read the persistent reservation registrations of backstore %s: %s",
				wwn, lun, bs, strerror(errno));
		return;
	}
	if (strlen(buf) + 384 >= 4096) {
		pr_fail(errbuf, errlen, bad,
			"%s LUN %u: the persistent reservation registrations of backstore %s may be incomplete (the kernel lists at most a page)",
			wwn, lun, bs);
		return;
	}

	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char	 iqn[FAB_NAME_MAX];
		char	*node = strstr(line, " Node: ");
		size_t	 len;

		if (!node || (size_t)(node - line) != flen ||
		    strncasecmp(line, ops->name, flen))
			continue;
		node += strlen(" Node: ");
		len = strcspn(node, ", ");
		if (!len || len >= sizeof(iqn))
			continue;
		memcpy(iqn, node, len);
		iqn[len] = '\0';
		if (!find_acl(keep, iqn))
			continue;
		n = acl_maps(tpg, iqn, lun, mapped, FAB_MAX_TPG_LUNS);
		if (n < 0) {
			if (errno != ENOENT)	/* ENOENT: no ACL */
				pr_fail(errbuf, errlen, bad,
					"%s LUN %u: cannot check the ACL of %s: %s",
					wwn, lun, iqn, strerror(errno));
			continue;
		}
		for (k = 0; k < n; k++)
			if (moves ||
			    !has_map(find_acl(planned, iqn), mapped[k], lun))
				break;
		if (k < n && strlen(regs) + strlen(line) + 2 < sizeof(regs)) {
			strcat(regs, " ");
			strcat(regs, line);
		}
	}
	if (regs[0])
		pr_fail(errbuf, errlen, bad, fab_force ?
			"%s LUN %u: dropping these persistent reservation registrations on backstore %s:%s" :
			"%s LUN %u would drop the persistent reservation registrations on backstore %s of:%s",
			wwn, lun, bs, regs);
}

/* Whether planned links TPG LUN lun to a backstore other than lundir's */
static int lun_moves(const struct fab_tpg_plan *planned, const char *lundir,
		     unsigned lun)
{
	char	bs[PATHLEN], path[PATHLEN];
	int	i;

	for (i = 0; planned && i < planned->n_luns; i++)
		if (planned->luns[i].lun == lun &&
		    !lun_backstore(lundir, path, bs, sizeof(bs)) &&
		    !strcmp(bs, planned->luns[i].backstore))
			return 0;
	return 1;
}

/*
 * List on out each mapping of an initiator keep still lists that apply
 * removes: its mapped LUN goes or is renumbered, or its TPG LUN moves
 */
static void list_mapping_changes(FILE *out, const char *wwn, const char *tpg,
				 const struct fab_tpg_plan *planned,
				 const struct fab_tpg_plan *keep)
{
	int i;

	for (i = 0; i < keep->n_acls; i++) {
		const char	*name = keep->acls[i].name;
		char		 p[PATHLEN];
		DIR		*d;
		struct dirent	*e;
		unsigned	 m, t;

		if (mkpath(p, "%s/acls/%s", tpg, name) || !(d = opendir(p)))
			continue;
		while ((e = readdir(d))) {
			char		 ml[PATHLEN], ld[PATHLEN], l[PATHLEN];
			const char	*base;
			struct dirent	*f;
			DIR		*md;

			if (parse_lun_dir(e->d_name, &m) ||
			    mkpath(ml, "%s/%s", p, e->d_name) ||
			    !(md = opendir(ml)))
				continue;
			while ((f = readdir(md))) {
				char	 lp[PATHLEN];
				ssize_t	 n;

				if (mkpath(lp, "%s/%s", ml, f->d_name) ||
				    (n = readlink(lp, l, sizeof(l) - 1)) < 0)
					continue;
				l[n] = '\0';
				base = strrchr(l, '/');
				base = base ? base + 1 : l;
				if (parse_lun_dir(base, &t) ||
				    mkpath(ld, "%s/lun/%s", tpg, base))
					continue;
				if (lun_moves(planned, ld, t) ||
				    !has_map(find_acl(planned, name), m, t))
					fprintf(out, "%s: initiator %s loses mapped LUN %u (TPG LUN %u)\n",
						wwn, name, m, t);
			}
			closedir(md);
		}
		closedir(d);
	}
}

/*
 * Check every lun_<N> of the TPG of wwn that apply removes, relinks or
 * unmaps. planned: the TPG's new plan (NULL: the TPG goes); keep: the plan
 * of the same target in the new configuration (NULL: none, nothing to
 * protect). With events, also list the mapping changes there.
 */
static void check_tpg(const struct fabric_ops *ops, const char *wwn,
		      const struct fab_tpg_plan *planned,
		      const struct fab_tpg_plan *keep, char *errbuf,
		      size_t errlen, int *bad, FILE *events)
{
	char		 tpg[PATHLEN], p[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	unsigned	 lun;

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, wwn) ||
	    mkpath(p, "%s/lun", tpg) || !(d = opendir(p))) {
		/* ENOENT: no such target yet */
		if (errno != ENOENT)
			pr_fail(errbuf, errlen, bad, "%s: cannot list LUNs: %s",
				wwn, strerror(errno));
		return;
	}
	while (keep && (errno = 0, (e = readdir(d)))) {
		char ld[PATHLEN];

		if (parse_lun_dir(e->d_name, &lun) ||
		    mkpath(ld, "%s/%s", p, e->d_name))
			continue;
		check_lun(ops, wwn, tpg, lun, lun_moves(planned, ld, lun),
			  planned, keep, errbuf, errlen, bad);
	}
	if (keep && errno)	/* readdir() failed */
		pr_fail(errbuf, errlen, bad, "%s: cannot list LUNs: %s", wwn,
			strerror(errno));
	closedir(d);
	if (keep && events)
		list_mapping_changes(events, wwn, tpg, planned, keep);
}

/*
 * The planned TPG that maps a backstore the TPG tpg links to, so a renamed
 * target keeps its ID. *err: errno when a LUN can't be read.
 */
static const struct fab_tpg_plan *match_plan(const struct run *r,
					     const char *tpg, int *err)
{
	char		 p[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	const struct fab_tpg_plan *t = NULL;

	*err = 0;
	if (mkpath(p, "%s/lun", tpg) || !(d = opendir(p))) {
		if (errno != ENOENT)
			*err = errno;
		return NULL;
	}
	while (!t && (errno = 0, (e = readdir(d)))) {
		char	ld[PATHLEN], path[PATHLEN], bs[PATHLEN] = "";
		int	i, j, rc;

		if (e->d_name[0] == '.')
			continue;
		if (mkpath(ld, "%s/%s", p, e->d_name) ||
		    (rc = lun_backstore(ld, path, bs, sizeof(bs))) < 0) {
			*err = errno;
			continue;
		}
		if (rc)		/* links nowhere */
			continue;
		for (i = 0; !t && i < r->n; i++)
			for (j = 0; j < r->plan[i]->n_luns; j++)
				if (!strcmp(r->plan[i]->luns[j].backstore, bs))
					t = r->plan[i];
	}
	if (!t && errno)	/* readdir() failed */
		*err = errno;
	closedir(d);
	return t;
}

/*
 * Before changing anything: find LUNs and mappings apply removes, relinks
 * or renumbers that hold registrations of an initiator the configuration
 * still lists for that target, or where that can't be ruled out. Initiators
 * and target records deleted from the configuration lose theirs without a
 * check. Nothing locks out a PERSISTENT RESERVE OUT while apply runs, so
 * one made after this check can still be lost. Problems go to errbuf
 * ("; "-separated, *bad set), or to stderr as warnings with fab_force.
 */
static void check_pr(const struct run *r, char *errbuf, size_t errlen,
		     int *bad, FILE *events)
{
	const struct fabric_ops	*ops = r->ops;
	const struct fab_tpg_plan *keep = NULL;
	char			 tpg[PATHLEN];
	int			 i, err;

	for (i = 0; i < r->o.n; i++) {
		if (run_has_wwn(r, r->o.wwn[i]))
			continue;
		if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name,
			   r->o.wwn[i]))
			err = errno;
		else
			keep = match_plan(r, tpg, &err);
		if (err)
			pr_fail(errbuf, errlen, bad,
				"%s: cannot tell which target it was: %s",
				r->o.wwn[i], strerror(err));
		else
			check_tpg(ops, r->o.wwn[i], NULL, keep, errbuf, errlen,
				  bad, events);
	}
	for (i = 0; i < r->n; i++)
		if (!r->plan[i]->degraded)
			check_tpg(ops, r->plan[i]->wwn_dir, r->plan[i],
				  r->plan[i], errbuf, errlen, bad, events);
}

#define PR_REFUSED "a handler restart does not bring them back; nothing was changed. Have the initiators release and unregister, or run mhvtl-fabrics -f apply"

/* ---- apply ---- */

/*
 * Add the ports of the portals live under the targets this tool manages to
 * ports[0..n), so a reload that moves a portal keeps the old port filtered
 * until apply has removed it. Fails rather than leave a live port out.
 */
static int live_ports(const struct run *r, int *ports, int n,
		      char *errbuf, size_t errlen)
{
	const struct fabric_ops	*ops = r->ops;
	const struct owned	*o = &r->o;
	int			 i, k;

	for (i = 0; i < o->n + r->n; i++) {
		const char	*wwn = i < o->n ? o->wwn[i] :
					   r->plan[i - o->n]->wwn_dir;
		char		 p[PATHLEN];
		DIR		*d;
		struct dirent	*e;

		if (mkpath(p, "%s/%s/%s/" TPG "/np", cfs_root, ops->name, wwn) ||
		    (!(d = opendir(p)) && errno != ENOENT)) {
			set_err(errbuf, errlen, "cannot list the portals of %s: %s",
				wwn, strerror(errno));
			return -1;
		}
		if (!d)
			continue;
		while ((errno = 0, e = readdir(d))) {
			const char	*c = strrchr(e->d_name, ':');
			long		 port;

			if (e->d_name[0] == '.' || !c)
				continue;
			port = strtol(c + 1, NULL, 10);
			for (k = 0; k < n && ports[k] != port; k++)
				;
			if (k < n)
				continue;
			if (n == FAB_MAX_PORTS) {
				closedir(d);
				set_err(errbuf, errlen,
					"more than %d portal ports live", FAB_MAX_PORTS);
				return -1;
			}
			ports[n++] = (int)port;
		}
		if (errno) {
			set_err(errbuf, errlen, "cannot list the portals of %s: %s",
				wwn, strerror(errno));
			closedir(d);
			return -1;
		}
		closedir(d);
	}
	return n;
}


/*
 * Remove from every ACL of tpg the mapped LUNs that link to TPG LUN <lun>.
 * They are found by their link, not their name: a mapped LUN's number need
 * not be its TPG LUN's.
 */
static void drop_mapped_lun(const char *tpg, unsigned lun)
{
	char		 p[PATHLEN], want[32];
	DIR		*d;
	struct dirent	*e;

	snprintf(want, sizeof(want), "lun_%u", lun);
	if (mkpath(p, "%s/acls", tpg) || !(d = opendir(p)))
		return;
	while ((e = readdir(d))) {
		char		 acl[PATHLEN];
		DIR		*a;
		struct dirent	*m;
		unsigned	 n;

		if (e->d_name[0] == '.' ||
		    mkpath(acl, "%s/acls/%s", tpg, e->d_name) ||
		    !(a = opendir(acl)))
			continue;
		while ((m = readdir(a))) {
			char ml[PATHLEN];

			if (parse_lun_dir(m->d_name, &n) ||
			    mkpath(ml, "%s/%s", acl, m->d_name) ||
			    !links_to_base(ml, want))
				continue;
			unlink_links(ml);
			cfs_rmdir(ml);
		}
		closedir(a);
	}
	closedir(d);
}

static int iscsi_apply_demomode(const char *tpg, const struct fab_target *t)
{
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/* "NULL" clears a value in LIO */
		{ "auth/userid", t->auth.name[0] ? t->auth.name : "NULL" },
		{ "auth/password", t->auth.secret[0] ? t->auth.secret : "NULL" },
		{ "auth/userid_mutual",
		  t->auth.mutual_name[0] ? t->auth.mutual_name : "NULL" },
		{ "auth/password_mutual",
		  t->auth.mutual_secret[0] ? t->auth.mutual_secret : "NULL" },
	};
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", tpg, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	return 0;
}

static int current_demo_mode(const char *tpg)
{
	char p[PATHLEN], v[16];

	if (mkpath(p, "%s/%s", tpg, "attrib/generate_node_acls") ||
	    cfs_read(p, v, sizeof(v)))
		return 0;
	return !strcmp(v, "1");
}

static void degrade(struct fab_tpg_plan *pl, const char *fmt, ...)
{
	va_list ap;

	pl->degraded = 1;
	pl->link_down = 0;
	va_start(ap, fmt);
	vsnprintf(pl->reason, sizeof(pl->reason), fmt, ap);
	va_end(ap);
}

static void degrade_not_owned(const struct run *r, struct fab_tpg_plan *pl)
{
	degrade(pl, "not owned: %s/%s exists and this tool didn't create it; take it over with mhvtl-fabrics adopt %s",
		r->ops->name, pl->wwn_dir, pl->wwn_dir);
}

/*
 * Reconcile the TPG of plan pl: create what is missing, then remove the
 * ACLs, mapped LUNs and TPG LUNs the plan doesn't list
 */
static int apply_tpg_plan(struct run *r, struct fab_tpg_plan *pl,
			  const struct fab_conf *conf, int fw,
			  char *errbuf, size_t errlen)
{
	const struct fabric_ops	*ops = r->ops;
	const struct fab_target	*t = pl->target;	/* iSCSI only */
	const char		*wwn = pl->wwn_dir;
	struct owned		*o = &r->o;
	char			 tpg[PATHLEN], p[PATHLEN], q[PATHLEN];
	DIR			*d;
	struct dirent		*e;
	int			 i, j;
	/* Only this run's mkdir makes it this tool's */
	int			 claim = !ops->own_existing && !is_owned(o, wwn);

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, wwn) ||
	    mkpath(p, "%s/%s/%s", cfs_root, ops->name, wwn) ||
	    (claim ? cfs_mkdir_new(p) : cfs_mkdir(p))) {
		/* Another tool made it after degrade_unowned() looked */
		if (claim && errno == EEXIST) {
			degrade_not_owned(r, pl);
			return 0;
		}
		set_err(errbuf, errlen, "%s: cannot create target: %s",
			wwn, strerror(errno));
		return -1;
	}
	/*
	 * A target directory this run created is this tool's, also when
	 * apply fails later on, so remove finds it. If it can't be
	 * recorded it goes again: the next apply would take it for another
	 * tool's.
	 */
	if (claim) {
		if (o->n == STATE_MAX) {
			cfs_rmdir(p);
			set_err(errbuf, errlen, "%s: more than %d targets to record in %s",
				wwn, STATE_MAX, fab_state_path);
			return -1;
		}
		strcpy(o->wwn[o->n++], wwn);
		if (state_write(r, o, fw)) {
			int err = errno, left = cfs_rmdir(p);

			o->n--;
			set_err(errbuf, errlen, "cannot write %s: %s%s%s",
				fab_state_path, strerror(err),
				left ? "; remove by hand: " : "",
				left ? p : "");
			return -1;
		}
	}
	if (cfs_mkdir(tpg)) {
		set_err(errbuf, errlen, "%s: cannot create target: %s",
			wwn, strerror(errno));
		return -1;
	}

	/* Blunt rejection of disabling a previously enabled demo_mode,
	 * because dynamic ACLs cannot be removed in the current target without
	 * destroying/recreating the target.
	 * This will change slightly, when PR #375 is merged, providing a -f to
	 * force the apply operation.
	 * The proper fix would be clearing the target's dynamic ACLs in the kernel
	 * when attrib/generate_node_acls transitions from 1 to 0.
	 */
	if (t && current_demo_mode(tpg) == 1 && t->demo_mode == 0) {
		set_err(errbuf, errlen, "%s: cannot set TPG attributes: %s",
			wwn, "Disabling a previously enabled demo mode requires recreation of the target");
		return -1;
	}

	if (ops->apply_tpg && ops->apply_tpg(tpg, pl)) {
		set_err(errbuf, errlen, "%s: cannot set TPG attributes: %s",
			wwn, strerror(errno));
		return -1;
	}

	for (i = 0; i < pl->n_luns; i++) {
		const struct fab_lun *l = &pl->luns[i];

		/*
		 * A LUN moving to another backstore (drive Slot values changed
		 * in device.conf): unlinking the TPG LUN removes it from every
		 * ACL in the kernel (core_clear_lun_from_tpg()), and relinking
		 * does not restore explicit ACLs. Drop their mapped LUNs so the
		 * ACL loop below creates them again.
		 */
		if (!mkpath(p, "%s/lun/lun_%u", tpg, l->lun) &&
		    links_elsewhere(p, l->backstore))
			drop_mapped_lun(tpg, l->lun);

		if (mkpath(p, "%s/lun/lun_%u", tpg, l->lun) || cfs_mkdir(p) ||
		    mkpath(q, "%s/core/user_0/%s", cfs_root, l->backstore) ||
		    ensure_link(p, l->backstore, q, l->backstore)) {
			set_err(errbuf, errlen, "%s: cannot map LUN %u to %s: %s",
				wwn, l->lun, l->backstore, strerror(errno));
			return -1;
		}
	}

	for (i = 0; i < pl->n_acls; i++) {
		const struct fab_acl_plan *a = &pl->acls[i];
		char acl[PATHLEN];

		/* fence_stuck: no write under an ACL whose step never returned */
		if (ops->fence && marker_find(&r->o, tpg, a->name) >= 0)
			continue;
		if (mkpath(acl, "%s/acls/%s", tpg, a->name) || cfs_mkdir(acl)) {
			set_err(errbuf, errlen, "%s: cannot add ACL %s: %s",
				wwn, a->name, strerror(errno));
			return -1;
		}
		for (j = 0; j < a->n_maps; j++) {
			const struct fab_mapping *m = &a->maps[j];
			char name[32];

			snprintf(name, sizeof(name), "lun_%u", m->tpg_lun);
			if (mkpath(p, "%s/lun_%u", acl, m->mapped_lun) ||
			    cfs_mkdir(p) ||
			    mkpath(q, "%s/lun/lun_%u", tpg, m->tpg_lun) ||
			    ensure_link(p, "lun", q, name)) {
				set_err(errbuf, errlen,
					"%s: cannot map LUN %u for %s: %s",
					wwn, m->mapped_lun, a->name,
					strerror(errno));
				return -1;
			}
		}
		if (!ops->fence)
			prune_luns(acl, acl_has_lun, a);
		else if (fence_acl_luns(r, tpg, a->name, a)) {
			set_err(errbuf, errlen, "%s: cannot unmap LUNs of %s: %s",
				wwn, a->name, strerror(errno));
			return -1;
		}
		if (ops->apply_acl && ops->apply_acl(acl, a)) {
			set_err(errbuf, errlen,
				"%s: cannot configure the ACL of %s: %s",
				wwn, a->name, strerror(errno));
			return -1;
		}
	}
	if (t && t->demo_mode) {
		if (iscsi_apply_demomode(tpg, t)) {
			set_err(errbuf, errlen,
				"%s: cannot configure demo mode: %s",
				wwn, strerror(errno));
			return -1;
		}
	}

	/* ACLs the plan no longer lists */
	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char acl[PATHLEN];

			if (e->d_name[0] == '.')
				continue;
			if (find_acl(pl, e->d_name) ||
			    mkpath(acl, "%s/acls/%s", tpg, e->d_name) ||
			    !is_dir(acl))
				continue;
			if (!ops->fence)
				remove_acl(acl);
			else if (fence_acl(r, tpg, e->d_name)) {
				set_err(errbuf, errlen,
					"%s: cannot fence the ACL of %s: %s",
					wwn, e->d_name, strerror(errno));
				closedir(d);
				return -1;
			}
		}
		closedir(d);
	}
	if (!mkpath(p, "%s/lun", tpg))
		prune_luns(p, plan_has_lun, pl);

	if (ops->apply_endpoints && ops->apply_endpoints(tpg, conf)) {
		set_err(errbuf, errlen, "%s: cannot add portal: %s",
			wwn, strerror(errno));
		return -1;
	}

	/* Kernels before 5.16 reject enabling an enabled iSCSI TPG */
	if (ops->enable_tpg ? ops->enable_tpg(tpg) :
	    mkpath(p, "%s/enable", tpg) ||
	    ((cfs_read(p, q, sizeof(q)) || strcmp(q, "1")) &&
	     cfs_write(p, "1"))) {
		set_err(errbuf, errlen, "%s: cannot enable: %s",
			wwn, strerror(errno));
		return -1;
	}
	return 0;
}

/* Directory of the state file, where the nftables ruleset is written */
static void state_dir(char *dir)
{
	char *slash;

	snprintf(dir, PATHLEN, "%s", fab_state_path);
	slash = strrchr(dir, '/');
	if (slash)
		*slash = '\0';
	else
		strcpy(dir, ".");
}

/*
 * Apply the plans of one fabric: remove the owned targets no plan names,
 * record ownership, load or drop the nftables filter (iSCSI), reconcile
 * each TPG
 */
/*
 * A port degraded by its link alone: leave it as it is, except remove the
 * ACLs the plan dropped whose session is known to be gone (not unknown).
 * On a point-to-point link the initiator going away takes the link down,
 * and it would log in again to a kept ACL when it comes back; once the
 * ACL is gone, generate_node_acls=0 turns it away. Their mapped LUNs,
 * normally fenced already, are unlinked first: configfs refuses to remove
 * an ACL holding mapped LUNs. Needs configfs only, no link.
 */
static void retire_acls(struct run *r, const struct fab_tpg_plan *pl)
{
	char		 tpg[PATHLEN], p[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	if (!r->ops->fence || !r->ops->session_present ||
	    !is_owned(&r->o, pl->wwn_dir) ||
	    mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, r->ops->name, pl->wwn_dir) ||
	    mkpath(p, "%s/acls", tpg) || !(d = opendir(p)))
		return;
	while ((e = readdir(d))) {
		char name[256];

		if (e->d_name[0] == '.' || find_acl(pl, e->d_name) ||
		    marker_find(&r->o, tpg, e->d_name) >= 0)
			continue;
		snprintf(name, sizeof(name), "%s", e->d_name);
		if (r->ops->session_present(tpg, name) != 0 ||
		    fence_acl_luns(r, tpg, name, NULL))
			continue;
		/* Checked again right before: the window is this call */
		if (r->ops->session_present(tpg, name) == 0)
			rmdir_acl(r, tpg, name);
	}
	closedir(d);
}

/*
 * A target-only port has no link until its TPG is enabled, so the check
 * before apply passes a down link on a TPG this run enabled. Check again,
 * giving the link fab_link_wait seconds to come up; still down: degraded
 * by its link, as the next apply would see it.
 */
static void recheck_link(const struct fabric_ops *ops, struct fab_tpg_plan *pl)
{
	const struct timespec	tick = { 0, 100 * 1000 * 1000 };
	time_t			deadline = now() + fab_link_wait;
	char			reason[sizeof(pl->reason)];

	/* Degraded: another tool's target, left alone whatever its link */
	if (!ops->check_port || pl->degraded)
		return;
	while (ops->check_port(pl->wwn_dir, reason, sizeof(reason)) == 1) {
		if (now() >= deadline) {
			pl->degraded = 1;
			pl->link_down = 1;
			memcpy(pl->reason, reason, sizeof(pl->reason));
			return;
		}
		nanosleep(&tick, NULL);
	}
}

static int apply_run(struct run *r, const struct fab_conf *conf,
		     char *errbuf, size_t errlen)
{
	const struct fabric_ops	*ops = r->ops;
	struct owned		*o = &r->o;
	char			 p[PATHLEN], dir[PATHLEN];
	int			 ports[FAB_MAX_PORTS], left[FAB_MAX_PORTS];
	/* Allowed network filters iSCSI portals only */
	int			 nets = ops == &fabric_iscsi ? conf->n_networks : 0;
	int			 n_new = 0, n_all = 0, i, rc, live = 0;

	/* Re-read: an earlier run may have rewritten the state file */
	if (state_load(ops, o, errbuf, errlen))
		return -1;
	for (i = 0; i < r->n; i++)
		live += !r->plan[i]->degraded;
	/*
	 * Nothing to apply or owned: don't create the fabric directory, which
	 * loads the fabric module. iSCSI keeps doing so unless the
	 * configuration is FC only.
	 */
	if (!live && !o->n && !o->fw &&
	    (ops != &fabric_iscsi || (conf->fc && !conf->iscsi)))
		return 0;

	if (live || ops == &fabric_iscsi) {
		if (mkpath(p, "%s/%s", cfs_root, ops->name) || cfs_mkdir(p)) {
			set_err(errbuf, errlen, "cannot create %s (is the %s fabric module available?): %s",
				p, ops->name, strerror(errno));
			return -1;
		}
	}

	/*
	 * Targets created by an earlier apply whose record is gone, or whose
	 * port another driver runs now. One that keeps ACLs of live sessions
	 * keeps its line (state_write: it still exists) for a later retry.
	 */
	for (i = 0; i < o->n; i++)
		if (!run_has_wwn(r, o->wwn[i]))
			remove_target(r, o->wwn[i]);

	/* Record ownership before creating anything, so remove finds a target
	 * even when apply fails half way, and the table before it is loaded */
	if (state_write(r, o, nets || o->fw)) {
		set_err(errbuf, errlen, "cannot write %s: %s", fab_state_path,
			strerror(errno));
		return -1;
	}

	/*
	 * Load the filter before any target is created or enabled. Until
	 * apply has moved them, the ports of the portals live now stay
	 * filtered too. Without networks, nft runs only to delete a table an
	 * earlier apply loaded.
	 */
	state_dir(dir);
	if (nets) {
		n_new = fab_ports(conf, ports, FAB_MAX_PORTS);
		memcpy(left, ports, sizeof(left));
		n_all = live_ports(r, ports, n_new, errbuf, errlen);
		if (n_all < 0)
			return -1;
		rc = fab_firewall_load(dir, conf, ports, n_all, errbuf, errlen);
		/* Without nft nothing was loaded: don't record a table that
		 * never was, or remove would need nft forever */
		if (rc == -2 && !o->fw && state_write(r, o, 0)) {
			size_t len = strlen(errbuf);

			snprintf(errbuf + len, errlen - len,
				 "; cannot clear the table record in %s, so remove will need nft",
				 fab_state_path);
		}
		if (rc)
			return -1;
	} else if (o->fw) {
		if (fab_firewall_remove(errbuf, errlen))
			return -1;
		if (state_write(r, o, 0)) {
			set_err(errbuf, errlen, "cannot write %s: %s",
				fab_state_path, strerror(errno));
			return -1;
		}
	}

	for (i = 0; i < r->n; i++) {
		if (r->plan[i]->link_down)
			retire_acls(r, r->plan[i]);
		else if (!r->plan[i]->degraded) {
			if (apply_tpg_plan(r, r->plan[i], conf, nets != 0,
					   errbuf, errlen))
				return -1;
			recheck_link(ops, r->plan[i]);
		}
	}

	/* Narrow the filter to the ports still in use */
	if (nets) {
		int n_left = live_ports(r, left, n_new, errbuf, errlen);

		if (n_left < 0 || (n_left != n_all &&
		    fab_firewall_load(dir, conf, left, n_left, errbuf, errlen)))
			return -1;
	}
	return 0;
}

/*
 * FC plans of r that apply must leave alone: a target directory this tool
 * doesn't own (made by hand or restored by target.service) until adopted,
 * and a TPG whose fence step never returned
 */
static void degrade_unowned(struct run *r)
{
	char	tpg[PATHLEN];
	int	i, k;

	for (i = 0; i < r->n; i++) {
		struct fab_tpg_plan *pl = r->plan[i];

		/* A down link still leaves configfs to check */
		if ((pl->degraded && !pl->link_down) || r->ops->own_existing)
			continue;
		if (target_exists(r->ops, pl->wwn_dir) &&
		    !is_owned(&r->o, pl->wwn_dir))
			degrade_not_owned(r, pl);
		else if (!mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, r->ops->name,
				 pl->wwn_dir) &&
			 (k = marker_find(&r->o, tpg, "-")) >= 0)
			degrade(pl, "fence stuck: %s never returned",
				marker_step(&r->o, k));
	}
}

/* "FC port <wwn>: <reason>" for each degraded plan, in errbuf */
static int list_degraded(const struct fab_tpgs *tpgs, char *errbuf,
			 size_t errlen)
{
	size_t	n = 0;
	int	i, count = 0;

	errbuf[0] = '\0';
	for (i = 0; i < tpgs->n; i++) {
		if (!tpgs->plan[i]->degraded)
			continue;
		if (n + 1 < errlen)
			n += snprintf(errbuf + n, errlen - n, "%sFC port %s: %s",
				      count ? "; " : "", tpgs->plan[i]->wwn_dir,
				      tpgs->plan[i]->reason);
		count++;
	}
	return count;
}

/*
 * Wait for every backstore, check persistent reservations across all
 * fabrics before changing anything, then apply each fabric in turn.
 * Degraded plans are left as they are; 1 when there are any.
 */
static int apply_runs(struct run *runs, int n_runs, const struct fab_tpgs *tpgs,
		      const struct fab_conf *conf, char *errbuf, size_t errlen)
{
	int i, bad = 0;

	if (wait_backstores(tpgs, errbuf, errlen))
		return -1;
	for (i = 0; i < n_runs; i++) {
		if (state_load(runs[i].ops, &runs[i].o, errbuf, errlen))
			return -1;
		if (runs[i].ops->fence &&
		    recheck_markers(&runs[i], errbuf, errlen))
			return -1;
		degrade_unowned(&runs[i]);
	}
	errbuf[0] = '\0';
	for (i = 0; i < n_runs; i++)
		check_pr(&runs[i], errbuf, errlen, &bad, NULL);
	if (bad) {
		pr_fail(errbuf, errlen, &bad, PR_REFUSED);
		return -2;
	}
	for (i = 0; i < n_runs; i++)
		if (apply_run(&runs[i], conf, errbuf, errlen))
			return -1;
	return list_degraded(tpgs, errbuf, errlen) ? 1 : 0;
}

int fab_apply(const struct fabric_ops *ops, const struct fab_conf *conf,
	      char *errbuf, size_t errlen)
{
	struct fab_tpgs	 tpgs, mine;
	struct run	*r;
	int		 ret = -1;

	r = calloc(1, sizeof(*r));
	if (!r) {
		set_err(errbuf, errlen, "out of memory");
		return -1;
	}
	if (fab_compile_tpgs(conf, &tpgs, errbuf, errlen))
		goto out;
	/* The iSCSI target records, which come first, through ops */
	r->ops = ops;
	r->plan = tpgs.plan;
	while (r->n < tpgs.n && tpgs.plan[r->n]->kind == FAB_KIND_ISCSI)
		tpgs.plan[r->n++]->ops = ops;
	mine.n = r->n;
	mine.plan = r->plan;
	ret = apply_runs(r, 1, &mine, conf, errbuf, errlen);
out:
	fab_free_tpgs(&tpgs);
	free(r);
	return ret;
}

/* sysfs port_name is "0x" and 16 hex digits */
int fab_fc_host(const char *wwn, char *host, size_t len)
{
	char		 p[PATHLEN], v[64], name[FAB_WWN_MAX];
	DIR		*d;
	struct dirent	*e;
	int		 found = -1;

	if (mkpath(p, "%s/class/fc_host", sysfs_root) || !(d = opendir(p)))
		return -1;
	while (found && (e = readdir(d))) {
		const char *h = v;

		if (e->d_name[0] == '.' ||
		    mkpath(p, "%s/class/fc_host/%s/port_name", sysfs_root,
			   e->d_name) || cfs_read(p, v, sizeof(v)))
			continue;
		if (fab_fc_wwn(h, name) || strcmp(name, wwn))
			continue;
		snprintf(host, len, "%s", e->d_name);
		found = 0;
	}
	closedir(d);
	return found;
}

/*
 * Which FC fabric exports port wwn: the one whose driver is bound to the
 * PCI function of its fc_host. NULL with the reason the port is degraded
 * otherwise; *driver_known set when the bound driver could be read, so an
 * owned target of another fabric for the port is a leftover to remove.
 */
static const struct fabric_ops *fc_resolve(const char *wwn, char *driver,
					   size_t dlen, int *driver_known,
					   char *reason, size_t rlen)
{
	char		 p[PATHLEN], l[PATHLEN], host[64];
	const char	*drv;
	ssize_t		 n;
	int		 i;

	*driver_known = 0;
	driver[0] = '\0';
	if (fab_fc_host(wwn, host, sizeof(host))) {
		snprintf(reason, rlen, "no FC host has this port name");
		return NULL;
	}
	/* hostN/device is the SCSI host; its parent the PCI function */
	if (mkpath(p, "%s/class/fc_host/%s/device/../driver", sysfs_root, host) ||
	    (n = readlink(p, l, sizeof(l) - 1)) < 0) {
		snprintf(reason, rlen, "%s: no driver bound", host);
		return NULL;
	}
	l[n] = '\0';
	drv = strrchr(l, '/') ? strrchr(l, '/') + 1 : l;
	snprintf(driver, dlen, "%.63s", drv);
	*driver_known = 1;
	for (i = 0; fab_fc_fabrics[i]; i++)
		if (fab_fc_fabrics[i]->driver &&
		    !strcmp(fab_fc_fabrics[i]->driver, drv))
			return fab_fc_fabrics[i];
	snprintf(reason, rlen, "%s: driver %.63s is not a target driver mhvtl-fabrics supports",
		 host, drv);
	return NULL;
}

/*
 * Resolve each FC plan's fabric and check its port; a port that can't be
 * used is degraded, not an error. A plan whose driver can't be read joins
 * every FC run, degraded, so no run takes its owned target for a leftover.
 */
static void resolve_fc_plans(struct fab_tpgs *tpgs)
{
	char	driver[64];
	int	i, rc;

	for (i = 0; i < tpgs->n; i++) {
		struct fab_tpg_plan *pl = tpgs->plan[i];

		if (pl->kind != FAB_KIND_FC)
			continue;
		pl->ops = fc_resolve(pl->wwn_dir, driver, sizeof(driver),
				     &pl->driver_known, pl->reason,
				     sizeof(pl->reason));
		if (!pl->ops)
			pl->degraded = 1;
		else if (pl->ops->check_port &&
			 (rc = pl->ops->check_port(pl->wwn_dir, pl->reason,
						   sizeof(pl->reason)))) {
			pl->degraded = 1;
			pl->link_down = rc > 0;
		}
	}
}

/* One run per fabric: iSCSI first, then each FC fabric */
static struct run *make_runs(struct fab_tpgs *tpgs, int *n_runs,
			     char *errbuf, size_t errlen)
{
	struct run	*runs;
	int		 n = 1, i, k;

	while (fab_fc_fabrics[n - 1])
		n++;
	runs = calloc(n, sizeof(*runs));
	if (!runs) {
		set_err(errbuf, errlen, "out of memory");
		return NULL;
	}
	runs[0].ops = &fabric_iscsi;
	for (k = 1; k < n; k++)
		runs[k].ops = fab_fc_fabrics[k - 1];
	for (k = 0; k < n; k++) {
		runs[k].plan = calloc(tpgs->n ? tpgs->n : 1,
				      sizeof(*runs[k].plan));
		if (!runs[k].plan) {
			set_err(errbuf, errlen, "out of memory");
			goto fail;
		}
	}
	resolve_fc_plans(tpgs);
	for (i = 0; i < tpgs->n; i++) {
		struct fab_tpg_plan *pl = tpgs->plan[i];

		if (pl->kind == FAB_KIND_ISCSI)
			pl->ops = &fabric_iscsi;
		for (k = 0; k < n; k++)
			if (runs[k].ops == pl->ops ||
			    (k && pl->kind == FAB_KIND_FC && !pl->ops &&
			     !pl->driver_known))
				runs[k].plan[runs[k].n++] = pl;
	}
	*n_runs = n;
	return runs;
fail:
	for (k = 0; k < n; k++)
		free(runs[k].plan);
	free(runs);
	return NULL;
}

static void free_runs(struct run *runs, int n_runs)
{
	int k;

	for (k = 0; k < n_runs; k++)
		free(runs[k].plan);
	free(runs);
}

int fab_apply_all(const struct fab_conf *conf, char *errbuf, size_t errlen)
{
	struct fab_tpgs	 tpgs;
	struct run	*runs = NULL;
	int		 n_runs = 0, ret = -1;

	if (!fab_compile_tpgs(conf, &tpgs, errbuf, errlen) &&
	    (runs = make_runs(&tpgs, &n_runs, errbuf, errlen))) {
		/* An FC-only configuration doesn't touch iSCSI unless an
		 * earlier apply left something there (apply_run checks) */
		ret = apply_runs(runs, n_runs, &tpgs, conf, errbuf, errlen);
		free_runs(runs, n_runs);
	}
	fab_free_tpgs(&tpgs);
	return ret;
}

int fab_check_fc(FILE *out, const struct fab_conf *conf)
{
	struct fab_tpgs	 tpgs;
	struct run	*runs = NULL;
	char		 err[4096];
	int		 n_runs = 0, i, k, bad = 0, force = fab_force;

	if (fab_compile_tpgs(conf, &tpgs, err, sizeof(err)) ||
	    !(runs = make_runs(&tpgs, &n_runs, err, sizeof(err)))) {
		fprintf(out, "%s\n", err);
		fab_free_tpgs(&tpgs);
		return -1;
	}
	/* As apply would see them, without changing the state file */
	for (k = 1; k < n_runs; k++) {
		if (state_load(runs[k].ops, &runs[k].o, err, sizeof(err))) {
			fprintf(out, "%s\n", err);
			free_runs(runs, n_runs);
			fab_free_tpgs(&tpgs);
			return -1;
		}
		degrade_unowned(&runs[k]);
	}
	for (i = 0; i < tpgs.n; i++)
		if (tpgs.plan[i]->degraded)
			fprintf(out, "FC port %s degraded: %s\n",
				tpgs.plan[i]->wwn_dir, tpgs.plan[i]->reason);
	/* The warnings status shows, for the fabrics running a port */
	for (k = 1; k < n_runs; k++) {
		char warn[512];

		for (i = 0; i < runs[k].n && runs[k].plan[i]->ops != runs[k].ops; i++)
			;
		if (i < runs[k].n && runs[k].ops->status_warning &&
		    runs[k].ops->status_warning(warn, sizeof(warn)))
			fprintf(out, "warning: %s\n", warn);
	}
	/* What apply would refuse, in err rather than as warnings */
	fab_force = 0;
	err[0] = '\0';
	for (k = 1; k < n_runs; k++)
		check_pr(&runs[k], err, sizeof(err), &bad, out);
	fab_force = force;
	if (bad)
		fprintf(out, "%s\n", err);
	free_runs(runs, n_runs);
	fab_free_tpgs(&tpgs);
	return bad;
}

int fab_remove_all(const struct fab_conf *conf, char *errbuf, size_t errlen)
{
	char	err[512];
	int	i, r, ret = 0;

	errbuf[0] = '\0';
	/* FC fabrics own only what their state lines list */
	for (i = 0; fab_fc_fabrics[i]; i++)
		if ((r = fab_remove(fab_fc_fabrics[i], conf, err, sizeof(err)))) {
			size_t n = strlen(errbuf);

			snprintf(errbuf + n, errlen - n, "%s%s", n ? "; " : "",
				 err);
			if (r < 0 || ret == 0)
				ret = r;
		}
	if ((r = fab_remove(&fabric_iscsi, conf, err, sizeof(err)))) {
		size_t n = strlen(errbuf);

		snprintf(errbuf + n, errlen - n, "%s%s", n ? "; " : "", err);
		ret = -1;
	}
	return ret;
}

int fab_adopt(const struct fab_conf *conf, const char *wwpn, char *errbuf,
	      size_t errlen)
{
	const struct fabric_ops	*ops;
	struct run		*r;
	char			 wwn[FAB_WWN_MAX], driver[64], reason[256];
	int			 i, known, ret = -1;

	if (fab_fc_wwn(wwpn, wwn)) {
		set_err(errbuf, errlen, "'%s' is not a WWPN", wwpn);
		return -1;
	}
	for (i = 0; i < conf->n_fc_ports && strcmp(conf->fc_ports[i], wwn); i++)
		;
	if (i == conf->n_fc_ports) {
		set_err(errbuf, errlen, "port %s is not listed in the FC record",
			wwn);
		return -1;
	}
	if (!(ops = fc_resolve(wwn, driver, sizeof(driver), &known, reason,
			       sizeof(reason)))) {
		set_err(errbuf, errlen, "FC port %s: %s", wwn, reason);
		return -1;
	}
	if (!target_exists(ops, wwn)) {
		set_err(errbuf, errlen, "%s/%s doesn't exist: nothing to adopt; apply creates it",
			ops->name, wwn);
		return -1;
	}
	r = calloc(1, sizeof(*r));
	if (!r) {
		set_err(errbuf, errlen, "out of memory");
		return -1;
	}
	r->ops = ops;
	if (state_load(ops, &r->o, errbuf, errlen)) {
		ret = -1;
	} else if (is_owned(&r->o, wwn)) {
		ret = 0;
	} else if (r->o.n == STATE_MAX) {
		set_err(errbuf, errlen, "more than %d targets to record in %s",
			STATE_MAX, fab_state_path);
	} else {
		strcpy(r->o.wwn[r->o.n++], wwn);
		/* r has no plan: state_write keeps every existing owned one */
		if (state_write(r, &r->o, 0))
			set_err(errbuf, errlen, "cannot write %s: %s",
				fab_state_path, strerror(errno));
		else
			ret = 0;
	}
	free(r);
	return ret;
}

/* ---- status ---- */

static void json_str(FILE *out, const char *s)
{
	fputc('"', out);
	for (; *s; s++) {
		unsigned char c = *s;

		if (c == '"' || c == '\\')
			fprintf(out, "\\%c", c);
		else if (c < 0x20)
			fprintf(out, "\\u%04x", c);
		else
			fputc(c, out);
	}
	fputc('"', out);
}

static const char *json_bool(int b)
{
	return b ? "true" : "false";
}

/* iSCSI: the ACL's info attribute names the session's type */
static int iscsi_session_present(const char *tpg, const char *acl)
{
	char p[PATHLEN], info[4096];

	if (mkpath(p, "%s/acls/%s/info", tpg, acl) ||
	    cfs_read(p, info, sizeof(info)))
		return 0;
	return strstr(info, "SessionType: Normal") != NULL;
}

static void status_target(FILE *out, const struct fabric_ops *ops,
			  const struct fab_target *t)
{
	char	tpg[PATHLEN], p[PATHLEN], v[16];
	int	i, present, enabled = 0;

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, t->wwn))
		return;
	present = is_dir(tpg);
	if (present && !mkpath(p, "%s/enable", tpg) && !cfs_read(p, v, sizeof(v)))
		enabled = !strcmp(v, "1");

	fprintf(out, "{\"id\":%ld,\"wwn\":", t->id);
	json_str(out, t->wwn);
	fprintf(out, ",\"present\":%s,\"enabled\":%s,\"endpoints\":",
		json_bool(present), json_bool(enabled));
	if (present && ops->status_endpoints)
		ops->status_endpoints(out, tpg);
	else
		fputs("[]", out);

	fputs(",\"luns\":[", out);
	for (i = 0; i < t->n_luns; i++) {
		const struct fab_lun *l = &t->luns[i];
		char link[PATHLEN];
		struct stat st;

		fprintf(out, "%s{\"lun\":%u,\"backstore\":", i ? "," : "", l->lun);
		json_str(out, l->backstore);
		fprintf(out, ",\"backstore_ready\":%s,\"mapped\":%s}",
			json_bool(backstore_ready(l->backstore)),
			json_bool(!mkpath(link, "%s/lun/lun_%u/%s", tpg, l->lun,
					  l->backstore) &&
				  !lstat(link, &st) && S_ISLNK(st.st_mode)));
	}

	fputs("],\"initiators\":[", out);
	for (i = 0; i < t->n_initiators; i++) {
		char acl[PATHLEN];
		int acl_present = !mkpath(acl, "%s/acls/%s", tpg,
					  t->initiators[i]) && is_dir(acl);

		fprintf(out, "%s{\"name\":", i ? "," : "");
		json_str(out, t->initiators[i]);
		/* Report whether CHAP is configured, never the secret */
		fprintf(out, ",\"present\":%s,\"chap\":%s,\"mutual_chap\":%s,\"logged_in\":%s}",
			json_bool(acl_present),
			json_bool(fab_initiator_auth(t, i)->name[0]),
			json_bool(fab_initiator_auth(t, i)->mutual_name[0]),
			json_bool(acl_present &&
				  ops->session_present(tpg, t->initiators[i]) > 0));
	}
	fputs("]}", out);
}

/* The iSCSI members of a status object: targets, stale, the firewall */
static void status_iscsi(FILE *out, const struct fabric_ops *ops,
			 const struct fab_conf *conf)
{
	struct owned	o;
	int		i, n = 0, fw;

	fputs("\"targets\":[", out);
	for (i = 0; i < conf->n_targets; i++) {
		fputs(i ? "," : "", out);
		status_target(out, ops, &conf->targets[i]);
	}
	/* Owned targets no longer configured: the next apply removes them */
	fputs("],\"stale\":[", out);
	(void)state_read(ops, &o);	/* list what could be read */
	for (i = 0; i < o.n; i++) {
		if (conf_has_wwn(conf, o.wwn[i]))
			continue;
		fputs(n++ ? "," : "", out);
		json_str(out, o.wwn[i]);
	}
	fputc(']', out);
	/* nft only for those who use it: networks set, or a table to delete */
	if (conf->n_networks || o.fw) {
		fputs(",\"allowed_networks\":[", out);
		for (i = 0; i < conf->n_networks; i++) {
			char net[FAB_ADDR_MAX + 8];

			snprintf(net, sizeof(net), "%s/%d",
				 conf->networks[i].addr,
				 conf->networks[i].prefix);
			fputs(i ? "," : "", out);
			json_str(out, net);
		}
		fw = fab_firewall_loaded();
		fprintf(out, "],\"firewall_loaded\":%s",
			fw > 0 ? "true" : fw ? "null" : "false");
	}
}

void fab_status(FILE *out, const struct fabric_ops *ops,
		const struct fab_conf *conf)
{
	fprintf(out, "{\"fabric\":");
	json_str(out, ops->name);
	fputc(',', out);
	status_iscsi(out, ops, conf);
	fputs("}\n", out);
}

/* A JSON boolean, or null when unknown (-1) */
static const char *json_tri(int v)
{
	return v < 0 ? "null" : json_bool(v);
}

/* A JSON string, or null for NULL or "" */
static void json_str_null(FILE *out, const char *s)
{
	if (s && s[0])
		json_str(out, s);
	else
		fputs("null", out);
}

/* The file dir/rel as a JSON string, null when it can't be read */
static void json_file_str(FILE *out, const char *dir, const char *rel)
{
	char p[PATHLEN], v[256];

	if (!dir[0] || mkpath(p, "%s/%s", dir, rel) || cfs_read(p, v, sizeof(v)))
		fputs("null", out);
	else
		json_str(out, v);
}

/* The file dir/rel as a JSON number ("0x1" too), null when unreadable */
static void json_file_num(FILE *out, const char *dir, const char *rel)
{
	char	 p[PATHLEN], v[64], *end;
	long	 n;

	if (!dir[0] || mkpath(p, "%s/%s", dir, rel) || cfs_read(p, v, sizeof(v)))
		goto null;
	errno = 0;
	n = strtol(v, &end, 0);
	if (errno || end == v || *end)
		goto null;
	fprintf(out, "%ld", n);
	return;
null:
	fputs("null", out);
}

/* The fence marker step of tpg and acl as a JSON value */
static void status_stuck(FILE *out, const struct owned *o, const char *tpg,
			 const char *acl)
{
	int k = o ? marker_find(o, tpg, acl) : -1;

	if (k < 0)
		fputs("null", out);
	else
		json_str(out, marker_step(o, k));
}

/*
 * The mappings configfs holds for ACL dir acl, sorted by mapped LUN:
 * acls/<init>/lun_M holds one link, of any name, to ../../lun/lun_N
 */
#define LIVE_MAPS	1024

static int cmp_maps(const void *a, const void *b)
{
	const struct fab_mapping *x = a, *y = b;

	return x->mapped_lun < y->mapped_lun ? -1 :
	       x->mapped_lun > y->mapped_lun;
}

static void status_live_maps(FILE *out, const char *acl)
{
	struct fab_mapping	*maps = malloc(LIVE_MAPS * sizeof(*maps));
	char			 p[PATHLEN], l[PATHLEN], *base;
	DIR			*d, *ld;
	struct dirent		*e, *le;
	unsigned		 m, t;
	ssize_t			 n;
	int			 i, k = 0;

	if (maps && (d = opendir(acl))) {
		while (k < LIVE_MAPS && (e = readdir(d))) {
			if (sscanf(e->d_name, "lun_%u", &m) != 1 ||
			    mkpath(p, "%s/%s", acl, e->d_name) ||
			    !(ld = opendir(p)))
				continue;
			while ((le = readdir(ld))) {
				if (le->d_name[0] == '.' ||
				    mkpath(p, "%s/%s/%s", acl, e->d_name,
					   le->d_name) ||
				    (n = readlink(p, l, sizeof(l) - 1)) < 0)
					continue;
				l[n] = '\0';
				base = strrchr(l, '/') ? strrchr(l, '/') + 1 : l;
				if (sscanf(base, "lun_%u", &t) != 1)
					continue;
				maps[k].mapped_lun = m;
				maps[k++].tpg_lun = t;
				break;
			}
			closedir(ld);
		}
		closedir(d);
		qsort(maps, k, sizeof(*maps), cmp_maps);
	}
	fputc('[', out);
	for (i = 0; i < k; i++)
		fprintf(out, "%s{\"mapped_lun\":%u,\"tpg_lun\":%u}", i ? "," : "",
			maps[i].mapped_lun, maps[i].tpg_lun);
	fputc(']', out);
	free(maps);
}

/* One ACL of an FC TPG; a NULL plan entry: an ACL the plan dropped */
static void status_fc_acl(FILE *out, const struct fabric_ops *ops,
			  const struct owned *o, const char *tpg,
			  const char *name, const struct fab_acl_plan *a,
			  int present)
{
	char	acl[PATHLEN];
	int	acl_present = present && !mkpath(acl, "%s/acls/%s", tpg, name) &&
			      is_dir(acl);
	int	session = acl_present && ops && ops->session_present ?
			  ops->session_present(tpg, name) : 0;
	int	j;

	fputs("{\"name\":", out);
	json_str(out, name);
	fprintf(out, ",\"configured\":%s,\"present\":%s,\"logged_in\":%s,"
		"\"acl_retained\":", json_bool(a != NULL),
		json_bool(acl_present), json_tri(session));
	/* An ACL the plan dropped that is still there: its session kept it */
	if (!a && acl_present)
		json_str(out, session > 0 ? "session active" :
			      session < 0 ? "session unknown" : "pending");
	else
		fputs("null", out);
	fputs(",\"fence_stuck\":", out);
	status_stuck(out, o, tpg, name);
	/* What configfs holds, then what apply would make it */
	fputs(",\"mapped_luns\":", out);
	if (acl_present)
		status_live_maps(out, acl);
	else
		fputs("[]", out);
	fputs(",\"planned_luns\":[", out);
	for (j = 0; a && j < a->n_maps; j++)
		fprintf(out, "%s{\"mapped_lun\":%u,\"tpg_lun\":%u}", j ? "," : "",
			a->maps[j].mapped_lun, a->maps[j].tpg_lun);
	fputs("]}", out);
}

/*
 * One FC port plan as a JSON object: pl->ops (NULL: no fabric runs the
 * port), pl->degraded and pl->reason as apply would see them; o: the
 * owned targets and fence markers of pl->ops
 */
static void status_port(FILE *out, const struct fab_tpg_plan *pl,
			const char *driver, const struct owned *o)
{
	const struct fabric_ops	*ops = pl->ops;
	char			 tpg[PATHLEN] = "", p[PATHLEN], v[16];
	char			 host[64] = "", fch[PATHLEN] = "";
	DIR			*d;
	struct dirent		*e;
	int			 i, n, present = 0, enabled = 0;

	if (ops && !mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name,
			   pl->wwn_dir))
		present = is_dir(tpg);
	if (present && !mkpath(p, "%s/enable", tpg) && !cfs_read(p, v, sizeof(v)))
		enabled = !strcmp(v, "1");
	if (!fab_fc_host(pl->wwn_dir, host, sizeof(host)) &&
	    mkpath(fch, "%s/class/fc_host/%s", sysfs_root, host))
		fch[0] = '\0';

	fputs("{\"wwpn\":", out);
	json_str(out, pl->wwn_dir);
	fputs(",\"fabric\":", out);
	json_str_null(out, ops ? ops->name : NULL);
	fputs(",\"driver\":", out);
	json_str_null(out, driver);
	fputs(",\"host\":", out);
	json_str_null(out, host);
	fputs(",\"link_state\":", out);
	json_file_str(out, fch, "port_state");
	fputs(",\"speed\":", out);
	json_file_str(out, fch, "speed");
	fputs(",\"degraded_reason\":", out);
	json_str_null(out, pl->degraded ? pl->reason : NULL);
	fprintf(out, ",\"fc_tape\":%s,\"experimental\":%s,\"rtpi\":",
		json_tri(ops && ops->fc_tape ? ops->fc_tape() : -1),
		json_bool(ops && ops->experimental));
	json_file_num(out, present ? tpg : "", "rtpi");
	fprintf(out, ",\"present\":%s,\"enabled\":%s,\"generate_node_acls\":",
		json_bool(present), json_bool(enabled));
	json_file_num(out, present ? tpg : "", "attrib/generate_node_acls");
	fputs(",\"cache_dynamic_acls\":", out);
	json_file_num(out, present ? tpg : "", "attrib/cache_dynamic_acls");
	fputs(",\"demo_mode_login_only\":", out);
	json_file_num(out, present ? tpg : "", "attrib/demo_mode_login_only");
	fputs(",\"demo_attributes\":", out);
	json_str_null(out, present && ops->attr_state ? ops->attr_state(tpg) :
		      NULL);
	fputs(",\"fence_stuck\":", out);
	status_stuck(out, present ? o : NULL, tpg, "-");
	fputs(",\"luns\":[", out);
	for (i = 0; i < pl->n_luns; i++) {
		const struct fab_lun *l = &pl->luns[i];
		char link[PATHLEN];
		struct stat st;

		fprintf(out, "%s{\"lun\":%u,\"backstore\":", i ? "," : "", l->lun);
		json_str(out, l->backstore);
		fprintf(out, ",\"backstore_ready\":%s,\"mapped\":%s}",
			json_bool(backstore_ready(l->backstore)),
			json_bool(present &&
				  !mkpath(link, "%s/lun/lun_%u/%s", tpg, l->lun,
					  l->backstore) &&
				  !lstat(link, &st) && S_ISLNK(st.st_mode)));
	}
	fputs("],\"acls\":[", out);
	for (i = n = 0; i < pl->n_acls; i++) {
		fputs(n++ ? "," : "", out);
		status_fc_acl(out, ops, o, tpg, pl->acls[i].name, &pl->acls[i],
			      present);
	}
	/* ACLs the plan dropped that are still there (retained or stuck) */
	if (present && !mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			if (e->d_name[0] == '.' || find_acl(pl, e->d_name))
				continue;
			fputs(n++ ? "," : "", out);
			status_fc_acl(out, ops, o, tpg, e->d_name, NULL, present);
		}
		closedir(d);
	}
	fputs("]}", out);
}

/* One FC target record: its ID, ports, LUN base and initiators */
static void status_fc_target(FILE *out, const struct fab_conf *conf,
			     const struct fab_fc_target *t)
{
	int i, n = t->n_ports ? t->n_ports : conf->n_fc_ports;

	fprintf(out, "{\"id\":%ld,\"ports\":[", t->id);
	for (i = 0; i < n; i++) {
		fputs(i ? "," : "", out);
		json_str(out, t->n_ports ? t->ports[i] : conf->fc_ports[i]);
	}
	fprintf(out, "],\"lun_base\":%u,\"initiators\":[", t->lun_base);
	for (i = 0; i < t->n_initiators; i++) {
		fputs(i ? "," : "", out);
		json_str(out, t->initiators[i]);
	}
	fputs("]}", out);
}

/* The FC members of a schema 2 status object */
static void status_fc(FILE *out, const struct fab_conf *conf, struct owned *o)
{
	struct fab_tpgs	tpgs;
	char		err[512], driver[64], reason[256], warn[512];
	int		used[FAB_MAX_FC_FABRICS] = { 0 };
	int		i, k, n = 0, known, rc;

	if (fab_compile_tpgs(conf, &tpgs, err, sizeof(err))) {
		fputs("\"error\":", out);
		json_str(out, err);
		fputs(",\"fc_targets\":[],\"ports\":[],\"fc_stale\":[],\"warnings\":[]",
		      out);
		fab_free_tpgs(&tpgs);
		return;
	}
	fputs("\"fc_targets\":[", out);
	for (i = 0; i < conf->n_fc_targets; i++) {
		fputs(i ? "," : "", out);
		status_fc_target(out, conf, &conf->fc_targets[i]);
	}
	fputs("],\"ports\":[", out);
	for (i = 0; i < tpgs.n; i++) {
		struct fab_tpg_plan	*pl = tpgs.plan[i];
		struct run		 r;

		if (pl->kind != FAB_KIND_FC)
			continue;
		pl->ops = fc_resolve(pl->wwn_dir, driver, sizeof(driver),
				     &known, reason, sizeof(reason));
		rc = pl->ops && pl->ops->check_port ?
		     pl->ops->check_port(pl->wwn_dir, reason, sizeof(reason)) : 0;
		pl->degraded = !pl->ops || rc;
		pl->link_down = rc > 0;
		snprintf(pl->reason, sizeof(pl->reason), "%s", reason);
		if (pl->ops) {
			for (k = 0; fab_fc_fabrics[k]; k++)
				used[k] |= fab_fc_fabrics[k] == pl->ops;
			memset(&r, 0, sizeof(r));
			r.ops = pl->ops;
			r.n = 1;
			r.plan = &pl;
			(void)state_read(pl->ops, o);
			r.o = *o;
			degrade_unowned(&r);
		}
		fputs(n++ ? "," : "", out);
		status_port(out, pl, driver, pl->ops ? o : NULL);
	}
	/* Owned ports no longer configured: the next apply removes them */
	fputs("],\"fc_stale\":[", out);
	n = 0;
	for (k = 0; fab_fc_fabrics[k]; k++) {
		(void)state_read(fab_fc_fabrics[k], o);
		for (i = 0; i < o->n; i++) {
			int j, planned = 0;

			for (j = 0; j < tpgs.n; j++)
				planned |= tpgs.plan[j]->kind == FAB_KIND_FC &&
					   !strcmp(tpgs.plan[j]->wwn_dir,
						   o->wwn[i]);
			if (planned)
				continue;
			fprintf(out, "%s{\"fabric\":", n++ ? "," : "");
			json_str(out, fab_fc_fabrics[k]->name);
			fputs(",\"wwpn\":", out);
			json_str(out, o->wwn[i]);
			fputc('}', out);
		}
	}
	/* Warnings of the fabrics that run a configured port */
	fputs("],\"warnings\":[", out);
	n = 0;
	for (k = 0; fab_fc_fabrics[k]; k++) {
		if (!used[k] || !fab_fc_fabrics[k]->status_warning ||
		    !fab_fc_fabrics[k]->status_warning(warn, sizeof(warn)))
			continue;
		fputs(n++ ? "," : "", out);
		json_str(out, warn);
	}
	fputc(']', out);
	fab_free_tpgs(&tpgs);
}

void fab_status_all(FILE *out, const struct fab_conf *conf)
{
	struct owned *o;

	/* iSCSI only: schema 1, as before FC */
	if (!conf->fc) {
		fab_status(out, &fabric_iscsi, conf);
		return;
	}
	fputs("{\"schema\":2,", out);
	status_iscsi(out, &fabric_iscsi, conf);
	fputc(',', out);
	o = malloc(sizeof(*o));
	if (o)
		status_fc(out, conf, o);
	else
		fputs("\"error\":\"out of memory\",\"fc_targets\":[],\"ports\":[],"
		      "\"fc_stale\":[],\"warnings\":[]", out);
	free(o);
	fputs("}\n", out);
}

/* ---- iSCSI ---- */

static int portal_name(const struct fab_portal *pt, char *buf, size_t len)
{
	int n = snprintf(buf, len, pt->ipv6 ? "[%s]:%d" : "%s:%d",
			 pt->addr, pt->port);

	return n < 0 || (size_t)n >= len ? -1 : 0;
}

static int iscsi_apply_endpoints(const char *tpg, const struct fab_conf *conf)
{
	struct fab_portal	 any = { "0.0.0.0", 3260, 0 };
	const struct fab_portal	*pts = conf->n_portals ? conf->portals : &any;
	int			 n = conf->n_portals ? conf->n_portals : 1;
	char			 np[PATHLEN], name[FAB_ADDR_MAX + 16];
	DIR			*d;
	struct dirent		*e;
	int			 i;

	for (i = 0; i < n; i++)
		if (portal_name(&pts[i], name, sizeof(name)) ||
		    mkpath(np, "%s/np/%s", tpg, name) || cfs_mkdir(np))
			return -1;

	if (mkpath(np, "%s/np", tpg) || !(d = opendir(np)))
		return 0;
	while ((e = readdir(d))) {
		int keep = 0;

		if (e->d_name[0] == '.')
			continue;
		for (i = 0; i < n; i++)
			keep |= !portal_name(&pts[i], name, sizeof(name)) &&
				!strcmp(name, e->d_name);
		if (!keep && !mkpath(np, "%s/np/%s", tpg, e->d_name))
			cfs_rmdir(np);
	}
	closedir(d);
	return 0;
}

static int iscsi_apply_tpg(const char *tpg, const struct fab_tpg_plan *plan)
{
	const struct fab_target *t = plan->target;
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/* Explicit ACLs only: no demo mode, no dynamic ACLs unless demo_mode
		 * (then these four attributes are inverted) */
		{ "attrib/generate_node_acls", t->demo_mode ? "1" : "0" },
		{ "attrib/cache_dynamic_acls", t->demo_mode ? "1" : "0" },
		{ "attrib/demo_mode_write_protect", t->demo_mode ? "0" : "1" },
		/* Unlisted initiators don't see the target in SendTargets */
		{ "attrib/demo_mode_discovery", t->demo_mode ? "1" : "0" },
		/*
		 * Tape runs one command at a time, so each round trip costs
		 * throughput. With InitialR2T=No and a 256 KiB first burst, a
		 * write of up to 256 KiB goes without waiting for an R2T; 1 MiB
		 * writes gained most in the phase 4 measurements
		 * (docs/design/iscsi-transport.md). Initiators that offer less
		 * negotiate down. Copied into each session at login, so they
		 * apply to new sessions; LIO checks FirstBurstLength against
		 * MaxBurstLength then (iscsi_enforce_integrity_rules()).
		 */
		{ "param/MaxBurstLength", "1048576" },
		{ "param/FirstBurstLength", "262144" },
		{ "param/MaxRecvDataSegmentLength", "262144" },
		{ "param/ImmediateData", "Yes" },
		{ "param/InitialR2T", "No" },
	};
	char	p[PATHLEN];
	size_t	i;
	int	chap = fab_target_chap(t);

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", tpg, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	/*
	 * What LIO declares to the initiator as its MaxRecvDataSegmentLength
	 * (RFC 7143 section 13.12) and checks received PDUs against is this
	 * parameter, not the one above (iscsi_check_acceptor_state()). LIO
	 * has had it since 3.7 (e004cb25927a); skipped where it is missing.
	 */
	if (mkpath(p, "%s/param/MaxXmitDataSegmentLength", tpg) ||
	    (cfs_write(p, "262144") && errno != ENOENT))
		return -1;
	if (mkpath(p, "%s/attrib/authentication", tpg) ||
	    cfs_write(p, chap ? "1" : "0"))
		return -1;
	/* AuthMethod, RFC 7143 section 12.1: offer only what the TPG enforces */
	if (mkpath(p, "%s/param/AuthMethod", tpg) ||
	    cfs_write(p, chap ? "CHAP" : "None"))
		return -1;
	return 0;
}

static int iscsi_apply_acl(const char *acl, const struct fab_acl_plan *acl_plan)
{
	const struct fab_auth *a = acl_plan->auth;
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/*
		 * LIO waits 3 s for write data (Data-Out PDUs), then at error
		 * recovery level 0 closes the connection, which fails the tape
		 * command in flight: a 4 s network stall ended a PBS backup.
		 * 30 s (LIO allows 2-60, NA_DATAOUT_TIMEOUT_MAX in
		 * iscsi_target_core.h) rides out short stalls; NOP-In and the
		 * initiator's timers still detect a dead connection. Read each
		 * time the timer starts, so it applies to live sessions too.
		 */
		{ "attrib/dataout_timeout", "30" },
		/* "NULL" clears a value in LIO */
		{ "auth/userid", a->name[0] ? a->name : "NULL" },
		{ "auth/password", a->secret[0] ? a->secret : "NULL" },
		{ "auth/userid_mutual",
		  a->mutual_name[0] ? a->mutual_name : "NULL" },
		{ "auth/password_mutual",
		  a->mutual_secret[0] ? a->mutual_secret : "NULL" },
	};
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", acl, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	return 0;
}

/* MTU of the interface that holds addr, or -1 (wildcard or not local) */
static int portal_mtu(const char *addr)
{
	struct ifaddrs	*ifa, *i;
	unsigned char	 want[sizeof(struct in6_addr)];
	int		 fam, mtu = -1;

	if (inet_pton(AF_INET, addr, want) == 1)
		fam = AF_INET;
	else if (inet_pton(AF_INET6, addr, want) == 1)
		fam = AF_INET6;
	else
		return -1;
	if (getifaddrs(&ifa))
		return -1;
	for (i = ifa; i; i = i->ifa_next) {
		const void	*a;
		char		 p[PATHLEN], v[16];

		if (!i->ifa_addr || i->ifa_addr->sa_family != fam)
			continue;
		a = fam == AF_INET ?
			(const void *)&((struct sockaddr_in *)i->ifa_addr)->sin_addr :
			(const void *)&((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr;
		if (memcmp(a, want, fam == AF_INET ? 4 : 16))
			continue;
		if (!mkpath(p, "/sys/class/net/%s/mtu", i->ifa_name) &&
		    !cfs_read(p, v, sizeof(v)))
			mtu = atoi(v);
		break;
	}
	freeifaddrs(ifa);
	return mtu;
}

static void iscsi_status_endpoints(FILE *out, const char *tpg)
{
	char		 np[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	fputc('[', out);
	if (!mkpath(np, "%s/np", tpg) && (d = opendir(np))) {
		while ((e = readdir(d))) {
			char addr[FAB_ADDR_MAX + 16], *c;
			int mtu;

			if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(addr))
				continue;
			/* "a.b.c.d:port" or "[v6]:port" */
			strcpy(addr, e->d_name[0] == '[' ? e->d_name + 1 : e->d_name);
			c = strrchr(addr, e->d_name[0] == '[' ? ']' : ':');
			if (c)
				*c = '\0';
			mtu = portal_mtu(addr);

			fprintf(out, "%s{\"portal\":", n++ ? "," : "");
			json_str(out, e->d_name);
			/* MTU is reported, never set: docs/design 3.6 */
			if (mtu > 0)
				fprintf(out, ",\"mtu\":%d}", mtu);
			else
				fputs(",\"mtu\":null}", out);
		}
		closedir(d);
	}
	fputc(']', out);
}

/*
 * Not fab_valid_iscsi_name(): a target created under looser name rules
 * must still be found and removed. A name empty up to a NUL would name the
 * fabric directory itself.
 */
static int iscsi_valid_wwn(const char *wwn)
{
	return wwn[0] && wwn[0] != '.' && !strchr(wwn, '/');
}

const struct fabric_ops fabric_iscsi = {
	.name			= "iscsi",
	.own_existing		= 1,
	.valid_wwn		= iscsi_valid_wwn,
	.apply_endpoints	= iscsi_apply_endpoints,
	.apply_tpg		= iscsi_apply_tpg,
	.apply_acl		= iscsi_apply_acl,
	.status_endpoints	= iscsi_status_endpoints,
	.session_present	= iscsi_session_present,
};

/* ---- FC fabrics, shared ---- */

/*
 * tcm_qla2xxx and efct name a port's target by its WWPN, lowercase with
 * colons (tcm_qla2xxx_npiv_extract_wwn() and efct_lio_parse_wwn() accept
 * that form), as fab_fc_wwn() writes
 */
static int fc_valid_wwn(const char *wwn)
{
	char n[FAB_WWN_MAX];

	return !fab_fc_wwn(wwn, n) && !strcmp(n, wwn);
}

/*
 * A port in target-only mode has no link until its target is enabled
 * (qla2xxx with qlini_mode disabled; efct, whose port starts offline and
 * goes online at the TPG enable), so a down link of host degrades port wwn
 * only once this fabric's TPG on it is enabled, and then as link-only (1)
 */
static int fc_link_check(const char *fabric, const char *wwn, const char *host,
			 char *reason, size_t len)
{
	char	p[PATHLEN], v[32];

	if (mkpath(p, "%s/%s/%s/" TPG "/enable", cfs_root, fabric, wwn) ||
	    cfs_read(p, v, sizeof(v)) || strcmp(v, "1"))
		return 0;
	if (mkpath(p, "%s/class/fc_host/%s/port_state", sysfs_root, host) ||
	    cfs_read(p, v, sizeof(v)))
		snprintf(v, sizeof(v), "unknown");
	if (!strcmp(v, "Online"))
		return 0;
	snprintf(reason, len, "%s: link %s", host, v);
	return 1;
}

/* The port WWN of tpg, a path ending in <fabric>/<wwn>/tpgt_1: 0, or -1 */
static int fc_tpg_wwn(const char *tpg, char *wwn)
{
	char	p[PATHLEN], *slash;

	snprintf(p, sizeof(p), "%s", tpg);
	if (!(slash = strrchr(p, '/')))
		return -1;
	*slash = '\0';
	if (!(slash = strrchr(p, '/')) || strlen(slash + 1) >= FAB_WWN_MAX)
		return -1;
	strcpy(wwn, slash + 1);
	return 0;
}

/* ---- qla2xxx ---- */

/* A qla2xxx module parameter, 0 or -1 */
int fab_qla_param(const char *name, char *v, size_t len)
{
	char p[PATHLEN];

	return mkpath(p, "%s/module/qla2xxx/parameters/%s", sysfs_root, name) ||
	       cfs_read(p, v, len) ? -1 : 0;
}

/*
 * The per-host qlini_mode file (qlini_mode_show(), qla_attr.c) reads
 *   Supported options: enabled | disabled | dual | exclusive
 *   Current selection: disabled
 * the mode is the value after "Current selection:"; a file holding just
 * the mode word is taken as it is. 0, or -1 when unreadable.
 */
int fab_qla_host_mode(const char *path, char *mode, size_t len)
{
	char	buf[512], *sel, *end;

	if (cfs_read(path, buf, sizeof(buf)))
		return -1;
	sel = strstr(buf, "Current selection:");
	if (sel)
		sel += strlen("Current selection:");
	else if (!strchr(buf, '\n') && !strchr(buf, ':'))
		sel = buf;
	else
		return -1;
	sel += strspn(sel, " \t");
	end = sel + strcspn(sel, " \t\n");
	*end = '\0';
	if (!*sel)
		return -1;
	snprintf(mode, len, "%s", sel);
	return 0;
}

/*
 * Ports serve as targets only: qlini_mode=disabled, or dual with the host's
 * own qlini_mode disabled. That attribute exists only in dual mode
 * (qla_host_attr_is_visible(), drivers/scsi/qla2xxx/qla_attr.c). The other
 * modes are valid driver setups, but in each one the port keeps or can
 * take the initiator role, and switching roles resets the ISP.
 */
static int qla_mode_check(const char *host, char *reason, size_t len)
{
	char	p[PATHLEN], mode[32], hmode[32];
	int	has_host;

	if (fab_qla_param("qlini_mode", mode, sizeof(mode))) {
		snprintf(reason, len, "cannot read the qla2xxx parameter qlini_mode; is qla2xxx loaded?");
		return -1;
	}
	has_host = !mkpath(p, "%s/class/scsi_host/%s/qlini_mode", sysfs_root,
			   host) && !access(p, F_OK);
	if (has_host && fab_qla_host_mode(p, hmode, sizeof(hmode))) {
		snprintf(reason, len, "cannot read the mode from %s/qlini_mode", host);
		return -1;
	}
	if (has_host && strcmp(mode, "dual")) {
		snprintf(reason, len, "%s has its own qlini_mode (%s) while the qla2xxx qlini_mode is %s; only dual mode has one",
			 host, hmode, mode);
		return -1;
	}
	if (!strcmp(mode, "disabled"))
		return 0;
	if (!strcmp(mode, "enabled")) {
		snprintf(reason, len, "qla2xxx qlini_mode=enabled makes every port an initiator; mhvtl-fabrics fc-prepare sets dual mode and this port's own qlini_mode to disabled");
		return -1;
	}
	if (!strcmp(mode, "exclusive")) {
		snprintf(reason, len, "qla2xxx qlini_mode=exclusive switches %s from initiator to target when a target is enabled; mhvtl-fabrics fc-prepare sets dual mode and this port's own qlini_mode to disabled",
			 host);
		return -1;
	}
	if (strcmp(mode, "dual")) {
		snprintf(reason, len, "qla2xxx qlini_mode=%s is not a mode mhvtl-fabrics knows", mode);
		return -1;
	}
	if (!has_host) {
		snprintf(reason, len, "qla2xxx qlini_mode=dual, but %s has no qlini_mode of its own", host);
		return -1;
	}
	if (strcmp(hmode, "disabled")) {
		snprintf(reason, len, "qla2xxx qlini_mode=dual leaves each port's role to its own qlini_mode, and %s's is %s; for the ports fc-prepare lists, mhvtl-fc-target-mode.service writes disabled to /sys/class/scsi_host/%s/qlini_mode at boot",
			 host, hmode, host);
		return -1;
	}
	return 0;
}

static int qla_check_port(const char *wwn, char *reason, size_t len)
{
	char	host[64];

	if (fab_fc_host(wwn, host, sizeof(host))) {
		snprintf(reason, len, "no FC host has this port name");
		return -1;
	}
	if (qla_mode_check(host, reason, len))
		return -1;
	return fc_link_check("qla2xxx", wwn, host, reason, len);
}

/*
 * Explicit ACLs only. tcm_qla2xxx creates a TPG in demo mode
 * (generate_node_acls=1, cache_dynamic_acls=1): any initiator would log in.
 * Written and read back before the first LUN is linked.
 */
static int qla_apply_tpg(const char *tpg, const struct fab_tpg_plan *plan)
{
	static const char *const attrs[][2] = {
		{ "generate_node_acls", "0" },
		{ "cache_dynamic_acls", "0" },
		{ "demo_mode_write_protect", "1" },
	};
	char	p[PATHLEN], v[16];
	size_t	i;

	(void)plan;
	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		if (mkpath(p, "%s/attrib/%s", tpg, attrs[i][0]) ||
		    cfs_write(p, attrs[i][1]) || cfs_read(p, v, sizeof(v)))
			return -1;
		if (strcmp(v, attrs[i][1])) {
			errno = EIO;
			return -1;
		}
	}
	return 0;
}

/*
 * The FC session source: the driver's session list in debugfs,
 * <debugfs>/qla2xxx/qla2xxx_<host_no>/tgt_sess (qla2x00_dfs_tgt_sess_show(),
 * drivers/scsi/qla2xxx/qla_dfs.c), one line per fc_port: port ID, port
 * name (%8phC, "21:00:00:24:ff:00:00:01") and, headed "Handle", its
 * loop_id (0 is a valid one). A logged-out port stays on vp_fcports:
 * qlt_free_session_done() (qla_target.c) sets its loop_id to
 * FC_NO_LOOP_ID (0x1000) through qla2x00_clear_loop_id() but doesn't
 * unlink it; only qla2x00_free_fcport() does. LIO's own
 * per-session statistics hang off mapped LUNs, which a fenced ACL no
 * longer has. Unreadable (debugfs not mounted): -1, counted as a session.
 */
#define QLA_NO_LOOP_ID	0x1000

static int qla_session_present(const char *tpg, const char *acl)
{
	char	 wwn[FAB_WWN_MAX], host[64], p[PATHLEN], line[256], name[FAB_WWN_MAX];
	char	*tok, *save;
	FILE	*fp;
	int	 listed = -1;

	if (fc_tpg_wwn(tpg, wwn) ||
	    fab_fc_host(wwn, host, sizeof(host)) || strncmp(host, "host", 4) ||
	    mkpath(p, "%s/qla2xxx/qla2xxx_%s/tgt_sess", fab_debugfs_root,
		   host + 4) || !(fp = fopen(p, "r")))
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		/* Without a target (TPG never enabled) only the host line */
		if (strstr(line, "Port Name")) {
			listed = 0;
			continue;
		}
		for (tok = strtok_r(line, " \t\n", &save); tok;
		     tok = strtok_r(NULL, " \t\n", &save)) {
			if (fab_fc_wwn(tok, name) || strcmp(name, acl))
				continue;
			tok = strtok_r(NULL, " \t\n", &save);
			if (tok && strtol(tok, NULL, 0) != QLA_NO_LOOP_ID) {
				fclose(fp);
				return 1;
			}
			break;
		}
	}
	fclose(fp);
	return listed;
}

/* The running kernel's major version, or fab_kernel_release's */
static int kernel_major(char *release, size_t len)
{
	struct utsname u;

	if (fab_kernel_release[0])
		snprintf(release, len, "%s", fab_kernel_release);
	else if (!uname(&u))
		snprintf(release, len, "%s", u.release);
	else
		snprintf(release, len, "unknown");
	return atoi(release);
}

/*
 * enable=0 ends tcm_qla2xxx's sessions, but on 6.12 a TPG toggle hung in
 * target_wait_for_cmds() <- tcm_qla2xxx_free_session(); 7.x passed 20 of
 * 20 (docs/design/fc-transport.md section 3). Older kernels keep the empty
 * ACLs of logged-in initiators instead.
 */
static int qla_disable_on_remove(void)
{
	char r[sizeof(((struct utsname *)0)->release)];

	return kernel_major(r, sizeof(r)) >= 7;
}

static int qla_status_warning(char *buf, size_t len)
{
	char r[sizeof(((struct utsname *)0)->release)];

	if (kernel_major(r, sizeof(r)) >= 7)
		return 0;
	snprintf(buf, len, "tcm_qla2xxx on kernel %.64s: below 7.0 remove doesn't disable the target (a toggle hung on 6.12, not on 7.x) and keeps the empty ACLs of initiators still logged in",
		 r);
	return 1;
}

/* FC-Tape (PRLI Retry, SRR) from ql2xtgt_tape_enable, Linux 6.19 on */
static int qla_fc_tape(void)
{
	char v[16];

	if (fab_qla_param("ql2xtgt_tape_enable", v, sizeof(v)))
		return -1;
	return strcmp(v, "0") != 0;
}

const struct fabric_ops fabric_qla2xxx = {
	.name			= "qla2xxx",
	.valid_wwn		= fc_valid_wwn,
	.driver			= "qla2xxx",
	.apply_tpg		= qla_apply_tpg,
	.check_port		= qla_check_port,
	.session_present	= qla_session_present,
	.fence			= fab_fence_unmap,
	.disable_on_remove	= qla_disable_on_remove,
	.fc_tape		= qla_fc_tape,
	.status_warning		= qla_status_warning,
};

/* ---- efct ---- */

/*
 * Emulex efct (drivers/scsi/elx/efct/efct_lio.c), experimental. What the
 * code relies on (docs/design/fc-transport.md section 3):
 *   - One TPG per port: efct_lio_make_tpg() points the port at the TPG it
 *     makes (efct->tgt_efct.tpg = tpg), so a second one takes the port
 *     from the first; a port with any TPG but tpgt_1 is left alone.
 *   - The port starts offline; writing 1 to enable brings it online, but
 *     efct_lio_tpg_enable_store() sets the flag before
 *     efct_xport_control() can fail, so enable reading 1 proves nothing.
 *     Writing 0 doesn't stop the target (it drops the nport and the link
 *     bounces), so remove never writes it.
 *   - efct_lio_check_demo_mode() returns 1 whatever generate_node_acls
 *     says: an initiator without an ACL always logs in, and only
 *     demo_mode_login_only=1 (the driver default) keeps it without LUNs.
 *   - No session list: efct and LIO show nothing per explicit ACL once its
 *     mapped LUNs are gone, so a dropped ACL is always kept.
 */

/* What apply_tpg writes, in order, and status reads back */
static const char *const efct_attrs[][2] = {
	{ "demo_mode_login_only", "1" },
	{ "generate_node_acls", "0" },
};

/*
 * Whether efct's attrib/ files reach the TPG. Mainline's DEF_EFCT_TPG_ATTRIB
 * handlers find it with to_tpg() instead of attrib_to_tpg(), 544 bytes off
 * on PVE 7.3.7: show and store then use memory past the end of the TPG, a
 * store is lost (and out of bounds), and a value written reads back from
 * the same wrong place, so a read-back can't tell. session_deletion_wait,
 * which this tool never writes and efct_lio_make_tpg() sets to 1, can: it
 * reads 1 only where the handlers reach the TPG (or an administrator set
 * it back to 1). On kernels with the attrib_to_tpg() fix it reads 1 unless
 * someone wrote 0, which only costs the verification. Found on VM 159
 * (umbrella .omc/itest/fc-m1/k0-findings.md; docs/design/fc-transport.md
 * section 3, f171b32).
 *
 * Residual risk: on an unfixed kernel the probe reads slab slack after the
 * TPG, normally 0 (kzalloc zeroes the slot) but not guaranteed. A stray 1
 * there would let the two writes below through: 4-byte stores into that
 * slack (inside the 2048-byte slot on PVE 7.3.7), lost, and out of bounds
 * as KASAN sees it. Accepted while efct is experimental.
 */
static int efct_attrs_live(const char *tpg)
{
	char	p[PATHLEN], v[16];

	return !mkpath(p, "%s/attrib/session_deletion_wait", tpg) &&
	       !cfs_read(p, v, sizeof(v)) && !strcmp(v, "1");
}

static const char *efct_attr_state(const char *tpg)
{
	char	p[PATHLEN], v[16];
	size_t	i;

	if (!efct_attrs_live(tpg))
		return "unverifiable";
	for (i = 0; i < sizeof(efct_attrs) / sizeof(efct_attrs[0]); i++)
		if (mkpath(p, "%s/attrib/%s", tpg, efct_attrs[i][0]) ||
		    cfs_read(p, v, sizeof(v)) || strcmp(v, efct_attrs[i][1]))
			return "mismatch";
	return "verified";
}

static int efct_check_port(const char *wwn, char *reason, size_t len)
{
	char		 host[64], p[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	if (fab_fc_host(wwn, host, sizeof(host))) {
		snprintf(reason, len, "no FC host has this port name");
		return -1;
	}
	if (!mkpath(p, "%s/efct/%s", cfs_root, wwn) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			if (strncmp(e->d_name, "tpgt_", 5) || !strcmp(e->d_name, TPG))
				continue;
			snprintf(reason, len, "efct/%s/%.32s exists: efct runs one TPG per port, and another one takes the port from the first; remove it",
				 wwn, e->d_name);
			closedir(d);
			return -1;
		}
		closedir(d);
	}
	return fc_link_check("efct", wwn, host, reason, len);
}

/*
 * Before any LUN: demo_mode_login_only=1 keeps initiators without an ACL,
 * which efct always lets in, without LUNs; generate_node_acls=0 for when
 * efct honours it. Where the attribute files don't reach the TPG nothing
 * is written and the driver defaults stay (demo_mode_login_only=1). A value
 * that doesn't read back is reported, not fatal: status shows the state.
 */
static int efct_apply_tpg(const char *tpg, const struct fab_tpg_plan *plan)
{
	char	p[PATHLEN], v[16];
	size_t	i;

	(void)plan;
	if (!efct_attrs_live(tpg)) {
		fprintf(stderr, "%s: efct attributes unverifiable (attrib/session_deletion_wait doesn't read 1: a kernel without the attrib_to_tpg() fix?); not written, the driver defaults apply\n",
			tpg_rel(tpg));
		return 0;
	}
	for (i = 0; i < sizeof(efct_attrs) / sizeof(efct_attrs[0]); i++) {
		if (mkpath(p, "%s/attrib/%s", tpg, efct_attrs[i][0]) ||
		    cfs_write(p, efct_attrs[i][1]))
			return -1;
		if (cfs_read(p, v, sizeof(v)))
			snprintf(v, sizeof(v), "nothing");
		if (strcmp(v, efct_attrs[i][1]))
			fprintf(stderr, "%s: efct attribute %s reads %s after writing %s\n",
				tpg_rel(tpg), efct_attrs[i][0], v,
				efct_attrs[i][1]);
	}
	return 0;
}

/*
 * Write 1 only when enable reads 0: the write's return covers
 * efct_xport_control() failing. The link coming up is left to the check
 * after enable (recheck_link()), which degrades the port if it doesn't,
 * as on qla2xxx.
 */
static int efct_enable_tpg(const char *tpg)
{
	char	p[PATHLEN], v[32];

	if (mkpath(p, "%s/enable", tpg) || cfs_read(p, v, sizeof(v)))
		return -1;
	if (!strcmp(v, "1"))
		return 0;
	if (strcmp(v, "0")) {
		errno = EIO;
		return -1;
	}
	return cfs_write(p, "1");
}

/* No session source (see above): unknown, so a dropped ACL is kept */
static int efct_session_present(const char *tpg, const char *acl)
{
	(void)tpg;
	(void)acl;
	return -1;
}

/* efct has no FC-Tape support */
static int efct_fc_tape(void)
{
	return 0;
}

/*
 * At probe efct requests <model>.grp (efct_request_firmware_update()):
 * LPE31004 for 10df:e307, LPE36000 for 10df:f407, unknown for any function
 * bound with driver_override, and flashes it when its revision differs
 */
static int efct_status_warning(char *buf, size_t len)
{
	static const char *const models[] = { "unknown", "LPE31004", "LPE36000" };
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(models) / sizeof(models[0]); i++) {
		if (mkpath(p, "%s/%s.grp", fab_firmware_root, models[i]) ||
		    access(p, F_OK))
			continue;
		snprintf(buf, len, "efct: %.400s exists: efct flashes it into each adapter it binds whose firmware revision differs; remove it unless that is wanted",
			 p);
		return 1;
	}
	return 0;
}

const struct fabric_ops fabric_efct = {
	.name			= "efct",
	.valid_wwn		= fc_valid_wwn,
	.driver			= "efct",
	.apply_tpg		= efct_apply_tpg,
	.enable_tpg		= efct_enable_tpg,
	.check_port		= efct_check_port,
	.session_present	= efct_session_present,
	.fence			= fab_fence_unmap,
	.experimental		= 1,
	.attr_state		= efct_attr_state,
	.fc_tape		= efct_fc_tape,
	.status_warning		= efct_status_warning,
};
