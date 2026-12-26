/*
 * mhvtl-fabrics fc-prepare --apply and --recover: the transaction that
 * writes the files print mode shows and rebuilds the initrd, recorded in
 * a manifest so a crash at any point can be rolled back.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "fabrics.h"
#include "fabrics_prep.h"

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
 *	release <kernel release>	the initrd's kernel
 *	tool update-initramfs|dracut	what rebuilds it
 *	content fnv1a64:<hex>	the target files as --apply leaves them
 *	initrd-mode <octal>
 *	initrd-owner <uid> <gid>
 *	initrd-selinux <context>|-
 *	initrd-new fnv1a64:<hex>|-	the rebuilt initrd, once rebuilt
 *	file <path>		then, for that file:
 *	existed 0|1
 *	mode <octal>
 *	owner <uid> <gid>
 *	selinux <context>|-
 *	backup <path>|-
 *	staged <path>
 *	new fnv1a64:<hex>	the checksum of the content --apply writes
 *	installed 0|1
 *	made-dir 0|1		its directory was made (TMODE_DROPIN only)
 *	end
 *
 * Paths are as printed (/etc/...), under fab_prep_root. The checksum
 * tells whether a file holds what --apply wrote; it guards against
 * accidents, not attacks. --recover as root deletes and overwrites what
 * the manifest names, so txn_check() accepts only what --apply could
 * have written: the known target files, names derived from them and the
 * id, an initrd under /boot as find_initrd() names it.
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
	int	 existed, installed, made;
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
	char		release[128];
	char		tool[24];
	char		content[SUM_LEN];
	struct txn_file	im;		/* the initrd: meta, sum = initrd-new */
	int		lock;		/* not recorded: the lock's fd */
};

/* path under fab_prep_root */
static int real(char *buf, const char *path)
{
	return prep_mkpath(buf, "%s%s", fab_prep_root, path);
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

/*
 * Test hook: whether the comma-separated fab_prep_fail_at names this;
 * "<name>=ENOSPC" fails with ENOSPC, else EIO
 */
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
		if (!strncmp(s, name, k) && (s[k] == ',' || s[k] == '=' || !s[k])) {
			errno = s[k] == '=' && !strncmp(s + k, "=ENOSPC", 7) ?
				ENOSPC : EIO;
			return 1;
		}
		s += strcspn(s, ",");
		s += *s == ',';
	}
	return 0;
}

#define FNV_BASIS	0xcbf29ce484222325ULL

static unsigned long long fnv(unsigned long long h, const char *data, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++) {
		h ^= (unsigned char)data[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

static void sum_buf(const char *data, size_t len, char *sum)
{
	snprintf(sum, SUM_LEN, "fnv1a64:%016llx", fnv(FNV_BASIS, data, len));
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

/* The checksum of a file (real path): 0, or -1 with errno. Streams. */
static int sum_file(const char *path, char *sum)
{
	static char		buf[65536];
	unsigned long long	h = FNV_BASIS;
	ssize_t			k;
	int			fd = open(path, O_RDONLY | O_CLOEXEC), e;

	if (fd < 0)
		return -1;
	while ((k = read(fd, buf, sizeof(buf))) != 0) {
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			e = errno;
			close(fd);
			errno = e;
			return -1;
		}
		h = fnv(h, buf, k);
	}
	close(fd);
	snprintf(sum, SUM_LEN, "fnv1a64:%016llx", h);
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

	/* fchown() clears set-id bits: the mode after it */
	if (fstat(fd, &st) ||
	    ((st.st_uid != f->uid || st.st_gid != f->gid) &&
	     fchown(fd, f->uid, f->gid)) ||
	    fchmod(fd, f->mode))
		return -1;
	if (f->selinux[0] &&
	    fsetxattr(fd, "security.selinux", f->selinux,
		      strlen(f->selinux) + 1, 0))
		return -1;
	return 0;
}

/* mode, owner and SELinux context of path (real) into f: 0, or -1 */
static int get_meta(const char *path, struct txn_file *f)
{
	struct stat	st;
	ssize_t		k;

	if (lstat(path, &st))
		return -1;
	f->mode = st.st_mode & 07777;
	f->uid = st.st_uid;
	f->gid = st.st_gid;
	k = lgetxattr(path, "security.selinux", f->selinux, sizeof(f->selinux) - 1);
	if (k < 0 && errno != ENODATA && errno != ENOTSUP)
		return -1;
	f->selinux[k < 0 ? 0 : k] = '\0';
	return 0;
}

/*
 * Write data to a new file dst (real path; excl: it must not exist), with
 * meta (or mode only), fsync it, then its directory. src instead of data:
 * a copy of that file, with its access and modification times, so a
 * backup restored by cp -p, or by a rollback, has the original's. On
 * failure dst is removed. fail: the fail_at test hook that fails the
 * write.
 */
static int put_sync(const char *dst, const char *data, size_t len,
		    const char *src, const struct txn_file *meta,
		    unsigned mode, int excl, const char *fail)
{
	char		 chunk[65536];
	struct stat	 st;
	struct timespec	 times[2];
	ssize_t		 k;
	int		 in = -1, out, e = 0;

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
	if (!e && fail && fail_at("%s", fail))
		e = errno;
	if (!e && (meta ? set_meta(out, meta) : fchmod(out, mode)))
		e = errno;
	if (!e && src && fstat(in, &st))
		e = errno;
	if (!e && src) {
		times[0] = st.st_atim;
		times[1] = st.st_mtim;
		if (futimens(out, times))
			e = errno;
	}
	if (!e && fsync(out))
		e = errno;
	if (close(out) && !e)
		e = errno;
	if (!e && sync_dir(dst))
		e = errno;
	if (e)
		unlink(dst);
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

	if (real(path, TXN_PATH) || prep_mkpath(tmp, "%s.tmp", path))
		return -1;
	fp = open_memstream(&text, &len);
	if (!fp)
		return -1;
	fprintf(fp, TXN_MAGIC "\nid %s\nphase %s\n", t->id, t->phase);
	if (t->outcome[0])
		fprintf(fp, "outcome %s\n", t->outcome);
	fprintf(fp, "recovering %d\ninitrd %s\ninitrd-backup %s\nrelease %s\n"
		"tool %s\ncontent %s\ninitrd-mode %04o\ninitrd-owner %u %u\n"
		"initrd-selinux %s\ninitrd-new %s\n",
		t->recovering, t->initrd, t->initrd_backup, t->release, t->tool,
		t->content, t->im.mode, t->im.uid, t->im.gid,
		t->im.selinux[0] ? t->im.selinux : "-",
		t->im.sum[0] ? t->im.sum : "-");
	for (i = 0; i < t->n; i++) {
		const struct txn_file *f = &t->f[i];

		fprintf(fp, "file %s\nexisted %d\nmode %04o\nowner %u %u\n"
			"selinux %s\nbackup %s\nstaged %s\nnew %s\ninstalled %d\n"
			"made-dir %d\n",
			f->path, f->existed, f->mode, f->uid, f->gid,
			f->selinux[0] ? f->selinux : "-",
			f->backup[0] ? f->backup : "-", f->staged, f->sum,
			f->installed, f->made);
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

static int is_target(const char *path)
{
	return !strcmp(path, QLA_CONF) || !strcmp(path, EFCT_RULES) ||
	       !strcmp(path, INITRAMFS_MODULES) || !strcmp(path, DRACUT_EFCT_CONF) ||
	       !strcmp(path, FAB_FC_TARGET_PORTS) || !strcmp(path, TMODE_DROPIN);
}

/* Whether s is one or more of chars, and shorter than max */
static int only(const char *s, const char *chars, size_t max)
{
	size_t k = strlen(s);

	return k && k < max && s[strspn(s, chars)] == '\0';
}

#define ALNUM	"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"

static int valid_sum(const char *s)
{
	return !strncmp(s, "fnv1a64:", 8) && strlen(s) == 24 &&
	       only(s + 8, "0123456789abcdef", 17);
}

static int valid_context(const char *s)
{
	for (; *s; s++)
		if (*s <= ' ' || *s > '~')
			return 0;
	return 1;
}

/* An initrd of the tool for release, as find_initrd() names it */
static int valid_initrd(const struct txn *t)
{
	char	a[PATHLEN], b[PATHLEN];

	if (!strcmp(t->tool, "update-initramfs"))
		return !prep_mkpath(a, "/boot/initrd.img-%s", t->release) &&
		       !strcmp(a, t->initrd);
	return !prep_mkpath(a, "/boot/initramfs-%s.img", t->release) &&
	       !prep_mkpath(b, "/boot/initrd-%s", t->release) &&
	       (!strcmp(a, t->initrd) || !strcmp(b, t->initrd));
}

/* NULL when t is a record --apply could have written, else what isn't */
static const char *txn_check(const struct txn *t)
{
	char	want[PATHLEN];
	int	i, j;

	if (!only(t->id, ALNUM ".-", sizeof(t->id)))
		return "id";
	if (strcmp(t->phase, "planned") && strcmp(t->phase, "backed-up") &&
	    strcmp(t->phase, "installing") && strcmp(t->phase, "rebuilt") &&
	    strcmp(t->phase, "done"))
		return "phase";
	if (strcmp(t->phase, "done") ? t->outcome[0] != '\0' :
	    strcmp(t->outcome, "installed") && strcmp(t->outcome, "rolled-back"))
		return "outcome";
	if (t->recovering < 0 || t->recovering > t->n + 1)
		return "recovering";
	if (strcmp(t->tool, "update-initramfs") && strcmp(t->tool, "dracut"))
		return "tool";
	if (!only(t->release, ALNUM "._+~-", sizeof(t->release)))
		return "release";
	if (!valid_initrd(t))
		return "initrd";
	if (!valid_sum(t->content) || (t->im.sum[0] && !valid_sum(t->im.sum)) ||
	    t->im.mode > 07777 || !valid_context(t->im.selinux))
		return "content or initrd-*";
	if (prep_mkpath(want, "%s.mhvtl-bak.%s", t->initrd, t->id) ||
	    strcmp(want, t->initrd_backup))
		return "initrd-backup";
	for (i = 0; i < t->n; i++) {
		const struct txn_file *f = &t->f[i];

		if (!is_target(f->path))
			return "file";
		for (j = 0; j < i; j++)
			if (!strcmp(t->f[j].path, f->path))
				return "file";
		if ((f->existed | f->installed | f->made) & ~1 || f->mode > 07777 ||
		    (f->made && (f->existed || strcmp(f->path, TMODE_DROPIN))))
			return "existed, installed, made-dir or mode";
		if (prep_mkpath(want, "%s.mhvtl-new.%s", f->path, t->id) ||
		    strcmp(want, f->staged))
			return "staged";
		if (f->existed ?
		    prep_mkpath(want, "%s.mhvtl-bak.%s", f->path, t->id) ||
		    strcmp(want, f->backup) : f->backup[0] != '\0')
			return "backup";
		if (!valid_sum(f->sum))
			return "new";
		if (!valid_context(f->selinux))
			return "selinux";
	}
	return NULL;
}

/* 0 read; 1 no manifest; -1 unreadable or not valid, why in errbuf */
static int txn_load(struct txn *t, char *errbuf, size_t errlen)
{
	char		 path[PATHLEN], *line = NULL, *v;
	size_t		 cap = 0;
	ssize_t		 k;
	FILE		*fp;
	struct txn_file	*f = NULL;
	const char	*why = NULL;
	int		 ln = 0, end = 0, bad = 0;
	struct stat	 st;

	memset(t, 0, sizeof(*t));
	if (real(path, TXN_PATH))
		return -1;
	fp = fopen(path, "re");
	if (!fp) {
		if (errno == ENOENT)
			return 1;
		prep_set_err(errbuf, errlen, "cannot read %s: %s", path,
			strerror(errno));
		return -1;
	}
	/*
	 * --recover restores and deletes the files it names: only a manifest
	 * no one else could have written counts
	 */
	if (fstat(fileno(fp), &st) || !S_ISREG(st.st_mode) ||
	    (st.st_uid && st.st_uid != geteuid()) || (st.st_mode & 022)) {
		prep_set_err(errbuf, errlen, "%s is not a regular file owned by root and writable only by it",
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
			snprintf(t->initrd, sizeof(t->initrd), "%s", v);
		} else if (!strcmp(line, "initrd-backup")) {
			snprintf(t->initrd_backup, sizeof(t->initrd_backup), "%s", v);
		} else if (!strcmp(line, "release")) {
			snprintf(t->release, sizeof(t->release), "%s", v);
		} else if (!strcmp(line, "tool")) {
			snprintf(t->tool, sizeof(t->tool), "%s", v);
		} else if (!strcmp(line, "content")) {
			snprintf(t->content, sizeof(t->content), "%s", v);
		} else if (!strcmp(line, "initrd-mode")) {
			bad = sscanf(v, "%o", &t->im.mode) != 1;
		} else if (!strcmp(line, "initrd-owner")) {
			bad = sscanf(v, "%u %u", &t->im.uid, &t->im.gid) != 2;
		} else if (!strcmp(line, "initrd-selinux")) {
			snprintf(t->im.selinux, sizeof(t->im.selinux), "%s",
				 strcmp(v, "-") ? v : "");
		} else if (!strcmp(line, "initrd-new")) {
			snprintf(t->im.sum, sizeof(t->im.sum), "%s",
				 strcmp(v, "-") ? v : "");
		} else if (!strcmp(line, "file")) {
			if (t->n == PLAN_FILES) {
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
			snprintf(f->backup, sizeof(f->backup), "%s",
				 strcmp(v, "-") ? v : "");
		} else if (!strcmp(line, "staged")) {
			snprintf(f->staged, sizeof(f->staged), "%s", v);
		} else if (!strcmp(line, "new")) {
			snprintf(f->sum, sizeof(f->sum), "%s", v);
		} else if (!strcmp(line, "installed")) {
			bad = sscanf(v, "%d", &f->installed) != 1;
		} else if (!strcmp(line, "made-dir")) {
			bad = sscanf(v, "%d", &f->made) != 1;
		} else {
			bad = 1;
		}
	}
	free(line);
	fclose(fp);
	if (!bad && !end)
		bad = 1;
	if (bad) {
		prep_set_err(errbuf, errlen, "%s is not a valid fc-prepare record (line %d)",
			path, ln);
		return -1;
	}
	why = txn_check(t);
	if (why) {
		prep_set_err(errbuf, errlen, "%s is not a record fc-prepare --apply writes (%s); nothing done",
			path, why);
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
		prep_set_err(errbuf, errlen, "cannot create %s: %s", p, strerror(errno));
		return -1;
	}
	if (!S_ISDIR(st.st_mode) || (st.st_uid && st.st_uid != geteuid()) ||
	    (st.st_mode & 022)) {
		prep_set_err(errbuf, errlen, "%s is not a directory owned by root and writable only by it",
			p);
		return -1;
	}
	if (real(p, TXN_LOCK) ||
	    (fd = open(p, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644)) < 0) {
		prep_set_err(errbuf, errlen, "cannot open %s: %s", p, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		prep_set_err(errbuf, errlen, "another fc-prepare holds %s", p);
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
		if (t->f[i].made)
			fprintf(out, "    rmdir %s" TMODE_DROPIN_D "\n", fab_prep_root);
	}
	fprintf(out, "    cp -p %s%s %s%s\n", fab_prep_root, t->initrd_backup,
		fab_prep_root, t->initrd);
}

/*
 * Remove the directory the transaction made for f, if it did and the
 * directory is empty: 0, or -1 with the reason printed
 */
static int rm_made_dir(FILE *out, const struct txn_file *f)
{
	char p[PATHLEN];

	if (!f->made || real(p, TMODE_DROPIN_D))
		return 0;
	if (rmdir(p)) {
		if (errno == ENOENT || errno == ENOTEMPTY || errno == EEXIST)
			return 0;
		fprintf(out, "  cannot remove %s: %s\n", p, strerror(errno));
		return -1;
	}
	fprintf(out, "  removed %s\n", p);
	return sync_dir(p);
}

/*
 * Put backup back at path (real paths) with f's metadata: copied beside
 * it, then renamed over it. step names the fail_at test hook.
 */
static int restore(const char *backup, const char *path,
		   const struct txn_file *f, const char *id, const char *step)
{
	char tmp[PATHLEN], hook[32];

	snprintf(hook, sizeof(hook), "restore-copy:%s", step);
	if (prep_mkpath(tmp, "%s.mhvtl-restore.%s", path, id) ||
	    put_sync(tmp, NULL, 0, backup, f, 0, 0, hook))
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

	if (real(p, f->path) || real(s, f->staged) ||
	    prep_mkpath(b, "%s.mhvtl-restore.%s", p, t->id))
		return -1;
	/* A restore killed before its rename */
	unlink(b);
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
			/* What --apply wrote, or someone's edit to keep */
			if (sum_file(p, sum) || strcmp(sum, f->sum)) {
				fprintf(out, "  %s holds neither what fc-prepare wrote nor %s; left in place\n",
					p, b);
				return -1;
			}
			if (restore(b, p, f, t->id, step)) {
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
	return rm_made_dir(out, f);
}

static int run_initrd(FILE *out, const struct txn *t);
static int sync_file(const char *path);

/* Whether the initrd tool runs proxmox-boot-tool's hook here */
static int proxmox(void)
{
	char p[PATHLEN];

	return !real(p, "/etc/kernel/proxmox-boot-uuids") && !access(p, F_OK);
}

/*
 * Put the previous initrd back. The files are restored by then, so the
 * tool rebuilds it from them as the distribution would, hooks included
 * (proxmox-boot-tool copies it to the ESPs). Only when that fails is the
 * backup copied back. 0, or -1 with the reason printed.
 */
static int undo_initrd(FILE *out, struct txn *t)
{
	char	p[PATHLEN], b[PATHLEN], sum[SUM_LEN];
	int	r;

	if (real(p, t->initrd) || prep_mkpath(b, "%s.mhvtl-restore.%s", p, t->id))
		return -1;
	unlink(b);
	if (real(b, t->initrd_backup))
		return -1;
	r = same_file(p, b);
	if (r == 1)
		return 0;
	if (r < 0 && access(b, R_OK)) {
		fprintf(out, "  cannot read the previous initrd %s: %s\n", b,
			strerror(errno));
		return -1;
	}
	if (t->im.sum[0]) {
		if (sum_file(p, sum) || strcmp(sum, t->im.sum)) {
			fprintf(out, "  %s holds neither the image fc-prepare built nor %s; left in place\n",
				p, b);
			return -1;
		}
		/* Rebuilt below: from here on its image is not the one recorded */
		t->im.sum[0] = '\0';
		if (txn_save(t, "recovering")) {
			fprintf(out, "  cannot update the manifest: %s\n",
				strerror(errno));
			return -1;
		}
	}
	if (!fail_at("rollback-rebuild") && !run_initrd(out, t) && !sync_file(p)) {
		fprintf(out, "  rebuilt %s from the restored files\n", p);
		return 0;
	}
	if (restore(b, p, &t->im, t->id, "initrd")) {
		fprintf(out, "  cannot restore %s from %s: %s\n", p, b,
			strerror(errno));
		return -1;
	}
	fprintf(out, "  warning: the rebuild failed; restored %s from %s by copy\n",
		p, b);
	if (proxmox())
		fprintf(out, "  warning: run proxmox-boot-tool refresh, so the boot partitions get it too\n");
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
		if (rm_made_dir(out, &t->f[i]))
			bad = 1;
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
			prep_set_err(errbuf, errlen, "%s%s: which initrd the tool rebuilds is unclear",
				fab_prep_root, c[i]);
			return -1;
		}
		found = i;
	}
	if (found < 0) {
		prep_set_err(errbuf, errlen, "no initrd for kernel %s: %s%s%s",
			pl->release, c[0], nc > 1 ? " or " : "",
			nc > 1 ? c[1] : "");
		return -1;
	}
	snprintf(path, PATHLEN, "%s", c[found]);
	return 0;
}

/* The initrd tool name, by absolute path: 0, or -1 */
static int initrd_tool(const char *name, char *tool, size_t len)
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
		snprintf(tool, len, "%s/%s", dirs[i], name);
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
static int run_initrd(FILE *out, const struct txn *t)
{
	char		 tool[PATHLEN], img[PATHLEN];
	const char	*name = t->tool, *argv[6];
	pid_t		 pid;
	int		 status;

	if (real(img, t->initrd) || initrd_tool(name, tool, sizeof(tool))) {
		fprintf(out, "  no %s to run\n", name);
		return -1;
	}
	if (!strcmp(name, "update-initramfs")) {
		/* update-initramfs(8): -u -k <version> */
		argv[0] = name, argv[1] = "-u", argv[2] = "-k";
		argv[3] = t->release, argv[4] = NULL;
	} else {
		/* dracut(8): dracut [OPTION...] [<image> [<kernel version>]] */
		argv[0] = name, argv[1] = "-f", argv[2] = img;
		argv[3] = t->release, argv[4] = NULL;
	}
	fprintf(out, "  running %s %s %s %s\n", tool, argv[1], argv[2], argv[3]);
	fflush(NULL);
	pid = fork();
	if (pid < 0)
		return -1;
	if (!pid) {
		/*
		 * The tool keeps the lock until it exits, so a --recover after
		 * this process died waits for it instead of racing it
		 */
		if (t->lock >= 0 && fcntl(t->lock, F_SETFD, 0))
			_exit(127);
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
 * content would not change is left out. seen gets what each file held,
 * as fingerprint() puts it; t->content what they will hold. 0; 2
 * refused; -1 error.
 */
static int txn_plan(struct txn *t, const struct prep_plan *pl, char *seen,
		    size_t seenlen, char *errbuf, size_t errlen)
{
	struct stat	 st;
	static const char *const targets[] = {
		QLA_CONF, EFCT_RULES, INITRAMFS_MODULES, DRACUT_EFCT_CONF,
		FAB_FC_TARGET_PORTS, TMODE_DROPIN,
	};
	char		 p[PATHLEN], *old, *sl, sum[SUM_LEN], after[1024] = "";
	char		 planned[PLAN_FILES][SUM_LEN];
	size_t		 olen, sk = 0, ak = 0, j;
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
				prep_set_err(errbuf, errlen, "%s is not a regular file", p);
				return 2;
			}
			old = slurp(p, &olen);
			if (!old || get_meta(p, f)) {
				prep_set_err(errbuf, errlen, "cannot read %s: %s", p,
					strerror(errno));
				free(old);
				return -1;
			}
			f->existed = 1;
			sum_buf(old, olen, sum);
			sk += snprintf(seen + sk, seenlen - sk, "%s %s\n", f->path, sum);
			if (prep_mkpath(f->backup, "%s.mhvtl-bak.%s", f->path,
				   t->id)) {
				free(old);
				return -1;
			}
		} else if (errno == ENOENT) {
			f->mode = 0644;
			f->uid = geteuid();
			f->gid = getegid();
			sk += snprintf(seen + sk, seenlen - sk, "%s absent %d\n",
				       f->path, ENOENT);
			/*
			 * fc-prepare creates files, and one directory: the
			 * drop-in's, which systemd doesn't ship
			 */
			sl = strrchr(p, '/');
			*sl = '\0';
			if (!strcmp(f->path, TMODE_DROPIN) && lstat(p, &st) &&
			    errno == ENOENT) {
				f->made = 1;
				sl = strrchr(p, '/');
				*sl = '\0';
			}
			if (stat(p, &st) || !S_ISDIR(st.st_mode)) {
				prep_set_err(errbuf, errlen, "%s: no such directory", p);
				return -1;
			}
			if (real(p, f->path))
				return -1;
		} else {
			prep_set_err(errbuf, errlen, "cannot read %s: %s", p,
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
		sum_buf(f->data, f->len, f->sum);
		snprintf(planned[i], SUM_LEN, "%s", f->sum);
		if (old && f->len == olen && !memcmp(old, f->data, olen)) {
			free(old);
			free(f->data);
			f->data = NULL;
			continue;
		}
		free(old);
		if (prep_mkpath(f->staged, "%s.mhvtl-new.%s", f->path, t->id) ||
		    real(p, f->staged))
			return -1;
		/* Names this transaction removes again must be its own */
		if (!lstat(p, &st) || (f->existed && (real(p, f->backup) || !lstat(p, &st)))) {
			prep_set_err(errbuf, errlen, "%s exists already", p);
			return -1;
		}
		t->n++;
	}
	/*
	 * All the files fc-prepare writes as this transaction leaves them,
	 * whichever it changes: a later run finds the same when nothing
	 * changed since
	 */
	for (j = 0; j < sizeof(targets) / sizeof(targets[0]); j++) {
		for (i = 0; i < pl->n && strcmp(pl->f[i].path, targets[j]); i++)
			;
		if (i < pl->n)
			snprintf(sum, sizeof(sum), "%s", planned[i]);
		else if (real(p, targets[j]) || sum_file(p, sum))
			snprintf(sum, sizeof(sum), "absent");
		ak += snprintf(after + ak, sizeof(after) - ak, "%s %s\n",
			       targets[j], sum);
	}
	if (sk >= seenlen || ak >= sizeof(after))
		return -1;
	sum_buf(after, ak, t->content);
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
	char			 hook[32];
	int			 i, k = 0, rc;

	snprintf(t->phase, sizeof(t->phase), "planned");
	if (txn_save(t, "planned")) {
		prep_set_err(errbuf, errlen, "cannot write the manifest: %s",
			strerror(errno));
		/* Nothing else written: no manifest either */
		if (!real(p, TXN_PATH)) {
			unlink(p);
			if (!prep_mkpath(p, "%s%s.tmp", fab_prep_root, TXN_PATH))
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
		snprintf(hook, sizeof(hook), "backup:%d", k + 1);
		if (stat(p, &st) ||
		    put_sync(q, NULL, 0, p, i < t->n ? &t->f[i] : &t->im,
			     st.st_mode & 07777, 1, hook)) {
			prep_set_err(errbuf, errlen, "cannot back up %s to %s: %s", p,
				q, strerror(errno));
			goto discard;
		}
		point("backup:%d", ++k);
	}
	for (i = 0; i < t->n; i++) {
		snprintf(hook, sizeof(hook), "stage:%d", i + 1);
		if (t->f[i].made && (real(q, TMODE_DROPIN_D) ||
				     (mkdir(q, 0755) && errno != EEXIST) ||
				     sync_dir(q))) {
			prep_set_err(errbuf, errlen, "cannot create %s: %s", q,
				strerror(errno));
			goto discard;
		}
		if (real(q, t->f[i].staged) ||
		    put_sync(q, t->f[i].data, t->f[i].len, NULL, &t->f[i], 0, 1,
			     hook)) {
			prep_set_err(errbuf, errlen, "cannot write %s: %s", q,
				strerror(errno));
			goto discard;
		}
	}
	snprintf(t->phase, sizeof(t->phase), "backed-up");
	if (txn_save(t, "backed-up")) {
		prep_set_err(errbuf, errlen, "cannot update the manifest: %s",
			strerror(errno));
		goto discard;
	}
	point("backed-up");

	/* The same ports, the same steps, the same files as when planned */
	memset(&pl2, 0, sizeof(pl2));
	pl2.apply = 1;
	pl2.ack_dual = pl->ack_dual;
	pl2.ack = pl->ack;
	pl2.n_ack = pl->n_ack;
	rc = prep_text(ports, n, listed, n_listed, &pl2, &text2, errbuf, errlen);
	fp2 = rc ? NULL : fingerprint(text2, &pl2);
	free(text2);
	prep_plan_free(&pl2);
	if (rc || !fp2 || strcmp(fp1, fp2)) {
		if (!rc)
			prep_set_err(errbuf, errlen, "the ports or files changed while fc-prepare ran; run it again");
		free(fp2);
		fprintf(out, "changed since planned, nothing installed:\n");
		return txn_discard(out, t, 0) ? 6 : 2;
	}
	free(fp2);

	snprintf(t->phase, sizeof(t->phase), "installing");
	if (txn_save(t, "installing")) {
		prep_set_err(errbuf, errlen, "cannot update the manifest: %s",
			strerror(errno));
		goto discard;
	}
	for (i = 0; i < t->n; i++) {
		if (real(p, t->f[i].path) || real(q, t->f[i].staged) ||
		    sync_dir(p))
			goto rollback;
		point("before-install:%d", i + 1);
		if (fail_at("rename:%d", i + 1) || rename(q, p)) {
			prep_set_err(errbuf, errlen, "cannot rename %s to %s: %s", q,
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
	rc = run_initrd(out, t);
	point("after-rebuild");
	if (rc || real(p, t->initrd) || sync_file(p) || sum_file(p, t->im.sum)) {
		t->im.sum[0] = '\0';
		prep_set_err(errbuf, errlen, "the initrd rebuild failed");
		goto rollback;
	}
	if (!real(q, t->initrd_backup) && same_file(p, q) == 1)
		fprintf(out, "  warning: %s is the same as before the rebuild\n", p);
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
		prep_set_err(errbuf, errlen, "%s", strerror(errno));
	fprintf(out, "rolling back: %s\n", errbuf);
	return txn_rollback(out, t) ? 6 : 5;
discard:
	/* Nothing installed: an error before any change, per exit status 1 */
	return txn_discard(out, t, 0) ? 6 : 1;
}

/* print mode: say so when a transaction was left unfinished */
void prep_txn_warn(FILE *out)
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

int fab_fc_prepare_apply(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
			 const char (*listed)[FAB_WWN_MAX], int n_listed,
			 const char (*ack)[FAB_WWN_MAX], int n_ack,
			 unsigned flags, char *errbuf, size_t errlen)
{
	struct prep_plan	 pl;
	struct txn		*t;
	struct statvfs		 vfs;
	struct stat		 st;
	char			 p[PATHLEN], q[PATHLEN], *text = NULL;
	char			*fp1 = NULL, old_id[64] = "", seen[1024] = "";
	char			 old_content[SUM_LEN] = "", old_new[SUM_LEN] = "";
	char			 old_initrd[PATHLEN] = "", sum[SUM_LEN];
	int			 i, lock, ret;
	time_t			 now = time(NULL);
	struct tm		 tm;

	errbuf[0] = '\0';
	memset(&pl, 0, sizeof(pl));
	pl.apply = 1;
	pl.ack_dual = !!(flags & FAB_PREP_ACK_IN_USE_DUAL);
	pl.ack = ack;
	pl.n_ack = n_ack;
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
			prep_set_err(errbuf, errlen, "%s: an fc-prepare --apply stopped in phase %s; run mhvtl-fabrics fc-prepare --recover first",
				p, t->phase);
		ret = 2;
		goto out;
	}
	if (!ret) {
		snprintf(old_id, sizeof(old_id), "%s", t->id);
		if (!strcmp(t->outcome, "installed")) {
			snprintf(old_content, sizeof(old_content), "%s", t->content);
			snprintf(old_new, sizeof(old_new), "%s", t->im.sum);
			snprintf(old_initrd, sizeof(old_initrd), "%s", t->initrd);
		}
	}
	memset(t, 0, sizeof(*t));
	t->lock = lock;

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
	snprintf(t->release, sizeof(t->release), "%s", pl.release);
	snprintf(t->tool, sizeof(t->tool), "%s",
		 pl.dist == DISTRO_DEBIAN ? "update-initramfs" : "dracut");
	ret = txn_plan(t, &pl, seen, sizeof(seen), errbuf, errlen);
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
	/*
	 * The files hold what the last --apply installed and its initrd is
	 * the one it built: rebuilding again would change nothing
	 */
	if (!t->n && old_new[0] && !strcmp(old_content, t->content) &&
	    !strcmp(old_initrd, t->initrd) && !real(p, t->initrd) &&
	    !sum_file(p, sum) && !strcmp(sum, old_new)) {
		fprintf(out, "nothing to install: %s%s records the rebuild of %s for these files\n",
			fab_prep_root, TXN_PATH, t->initrd);
		goto out;
	}
	if (prep_mkpath(t->initrd_backup, "%s.mhvtl-bak.%s", t->initrd, t->id) ||
	    real(p, t->initrd) || real(q, t->initrd_backup)) {
		ret = 1;
		goto out;
	}
	if (get_meta(p, &t->im)) {
		prep_set_err(errbuf, errlen, "cannot read %s: %s", p, strerror(errno));
		ret = 1;
		goto out;
	}
	if (!lstat(q, &st)) {
		prep_set_err(errbuf, errlen, "%s exists already", q);
		ret = 1;
		goto out;
	}
	if (initrd_tool(t->tool, p, sizeof(p))) {
		prep_set_err(errbuf, errlen, fab_prep_root[0] ?
			"a test root without a test initrd command; not running the real one" :
			"no %s in /usr/sbin, /sbin, /usr/bin or /bin",
			pl.dist == DISTRO_DEBIAN ? "update-initramfs" : "dracut");
		ret = 1;
		goto out;
	}
	if (real(p, t->initrd) || stat(p, &st) || statvfs(p, &vfs)) {
		prep_set_err(errbuf, errlen, "cannot read %s: %s", p, strerror(errno));
		ret = 1;
		goto out;
	}
	/* The backup, the new image, and a restore's copy beside it */
	if ((unsigned long long)vfs.f_bavail * vfs.f_frsize <
	    3ULL * (unsigned long long)st.st_size) {
		prep_set_err(errbuf, errlen, "%s: less room than 3 times its size, for its backup, the new image and a copy when rolling back",
			p);
		ret = 1;
		goto out;
	}
	/* What the files held when planned, so an edit since then shows */
	if (asprintf(&fp1, "%s%s", text, seen) < 0) {
		fp1 = NULL;
		ret = 1;
		goto out;
	}
	/* A finished transaction stays as fc-prepare.txn.<id> */
	if (old_id[0] && (real(p, TXN_PATH) || prep_mkpath(q, "%s.%s", p, old_id) ||
			  rename(p, q) || sync_dir(p))) {
		prep_set_err(errbuf, errlen, "cannot keep the previous record %s: %s",
			p, strerror(errno));
		ret = 1;
		goto out;
	}
	fprintf(out, "fc-prepare --apply, transaction %s:\n", t->id);
	if (!strcmp(t->tool, "update-initramfs") && proxmox())
		fprintf(out, "  proxmox-boot-tool: update-initramfs runs its hook, which copies the initrd to the boot partitions of /etc/kernel/proxmox-boot-uuids, also when rolling back\n");
	ret = txn_run(out, t, &pl, fp1, ports, n, listed, n_listed, errbuf,
		      errlen);
out:
	for (i = 0; i < PLAN_FILES; i++)
		free(t->f[i].data);
	free(fp1);
	free(text);
	free(t);
	prep_plan_free(&pl);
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
	t->lock = lock;
	if (ret) {
		if (ret > 0) {
			/* A manifest write torn before its rename */
			if (!prep_mkpath(p, "%s%s.tmp", fab_prep_root, TXN_PATH))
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
