/*
 * mhvtl-fabrics fc-target-mode: at boot, make the qla2xxx ports that
 * fc-prepare --apply listed in /etc/mhvtl/fc-target-ports targets.
 *
 * fc-prepare loads qla2xxx with qlini_mode=dual, so ports it doesn't list
 * stay initiators, and lists the target ports by WWPN, which survives the
 * renumbering of SCSI hosts. Each listed port's own qlini_mode
 * (/sys/class/scsi_host/hostN/qlini_mode, which exists only in dual mode)
 * is set to disabled: initiator mode off. A port already disabled is not
 * written: every change of a port's mode resets its ISP
 * (qla_set_ini_mode(), drivers/scsi/qla2xxx/qla_attr.c). Hosts that are
 * not listed are never touched. Only the file decides, not fabrics.conf,
 * so a port changes role only through fc-prepare.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fabrics.h"
#include "fabrics_prep.h"

void (*fab_tmode_hook)(const char *point);

static void hook(const char *fmt, ...)
{
	char	name[96];
	va_list	ap;

	if (!fab_tmode_hook)
		return;
	va_start(ap, fmt);
	vsnprintf(name, sizeof(name), fmt, ap);
	va_end(ap);
	fab_tmode_hook(name);
}

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* The WWPNs of the ports file: how many, or -1 with the reason logged */
static int read_ports(FILE *out, char (*wwn)[FAB_WWN_MAX], int max)
{
	char	 p[PATHLEN], *line = NULL, *s;
	size_t	 cap = 0;
	FILE	*fp;
	int	 n = 0, ln = 0, bad = 0;

	if (prep_mkpath(p, "%s%s", fab_prep_root, FAB_FC_TARGET_PORTS))
		return -1;
	fp = fopen(p, "re");
	if (!fp) {
		fprintf(out, "fc-target-mode: cannot read %s: %s\n", p,
			strerror(errno));
		return -1;
	}
	while (!bad && getline(&line, &cap, fp) > 0) {
		ln++;
		s = line + strspn(line, " \t");
		s[strcspn(s, " \t\r\n")] = '\0';
		if (!*s || *s == '#')
			continue;
		if (n == max || fab_fc_wwn(s, wwn[n])) {
			fprintf(out, "fc-target-mode: %s line %d: %s\n", p, ln,
				n == max ? "too many ports" : "not a WWPN");
			bad = 1;
		}
		n++;
	}
	free(line);
	fclose(fp);
	return bad ? -1 : n;
}

/*
 * Whether qla2xxx is loaded and every one of its fc_hosts has a port
 * name: qla2xxx adds the SCSI host before it sets the port name
 * (qla2x00_probe_one()), so a new host reads 0 for a moment
 */
static int qla_settled(void)
{
	char		 p[PATHLEN], v[64], l[PATHLEN], mode[32];
	DIR		*d;
	struct dirent	*e;
	ssize_t		 k;
	int		 ok = 1;

	if (fab_qla_param("qlini_mode", mode, sizeof(mode)) ||
	    prep_mkpath(p, "%s/class/fc_host", sysfs_root) || !(d = opendir(p)))
		return 0;
	while (ok && (e = readdir(d))) {
		if (e->d_name[0] == '.' ||
		    prep_mkpath(p, "%s/class/fc_host/%s/device/../driver",
				sysfs_root, e->d_name) ||
		    (k = readlink(p, l, sizeof(l) - 1)) < 0)
			continue;
		l[k] = '\0';
		if (strcmp(strrchr(l, '/') ? strrchr(l, '/') + 1 : l, "qla2xxx"))
			continue;
		ok = !prep_mkpath(p, "%s/class/fc_host/%s/port_name", sysfs_root,
				  e->d_name) && !fab_read(p, v, sizeof(v)) &&
		     strtoull(v, NULL, 16) != 0;
	}
	closedir(d);
	return ok;
}

/* Set the port of host to target only: 0, or -1 with the reason logged */
static int set_disabled(FILE *out, const char *wwn, const char *host,
			int settle_ms)
{
	char		 p[PATHLEN], q[PATHLEN], mode[32], state[64] = "";
	long long	 t0, end;
	int		 fd, r;

	if (prep_mkpath(p, "%s/class/scsi_host/%s/qlini_mode", sysfs_root, host))
		return -1;
	if (access(p, F_OK)) {
		fprintf(out, "fc-target-mode: %s (%s): no %s although qla2xxx runs in dual mode: this kernel has no per-host qlini_mode\n",
			wwn, host, p);
		return -1;
	}
	if (fab_qla_host_mode(p, mode, sizeof(mode))) {
		fprintf(out, "fc-target-mode: %s (%s): cannot read %s\n", wwn,
			host, p);
		return -1;
	}
	if (!strcmp(mode, "disabled")) {
		fprintf(out, "fc-target-mode: %s (%s): already a target (qlini_mode disabled)\n",
			wwn, host);
		return 0;
	}
	fd = open(p, O_WRONLY | O_TRUNC | O_CLOEXEC);
	r = fd < 0 ? -1 : (int)write(fd, "disabled\n", 9);
	if (fd >= 0 && close(fd))
		r = -1;
	if (r != 9) {
		fprintf(out, "fc-target-mode: %s (%s): cannot write disabled to %s: %s\n",
			wwn, host, p, strerror(errno));
		return -1;
	}
	hook("written:%s", host);
	if (fab_qla_host_mode(p, q, sizeof(q)) || strcmp(q, "disabled")) {
		fprintf(out, "fc-target-mode: %s (%s): wrote disabled to %s, but it reads %s\n",
			wwn, host, p, fab_qla_host_mode(p, q, sizeof(q)) ? "nothing" : q);
		return -1;
	}
	/* The ISP resets; wait for the link to come back, then say how */
	t0 = now_ms();
	end = t0 + settle_ms;
	for (;;) {
		if (!prep_mkpath(q, "%s/class/fc_host/%s/port_state", sysfs_root,
				 host) && !fab_read(q, state, sizeof(state)) &&
		    !strcmp(state, "Online"))
			break;
		if (now_ms() >= end)
			break;
		hook("settle:%s", host);
		usleep(100000);
	}
	fprintf(out, "fc-target-mode: %s (%s): qlini_mode %s -> disabled; port_state %s after %.1f s\n",
		wwn, host, mode, state[0] ? state : "unreadable",
		(now_ms() - t0) / 1000.0);
	return 0;
}

int fab_fc_target_mode(FILE *out, int wait_ms)
{
	char		 wwn[FAB_MAX_FC_PORTS * 2][FAB_WWN_MAX], host[64];
	char		 mode[32];
	long long	 end = now_ms() + wait_ms;
	int		 i, n, ret = 0, found;

	n = read_ports(out, wwn, FAB_MAX_FC_PORTS * 2);
	if (n < 0)
		return 1;
	if (!n) {
		fprintf(out, "fc-target-mode: no ports listed\n");
		return 0;
	}
	/* qla2xxx loaded, every port named, every listed port there */
	for (;;) {
		for (i = 0, found = 0; i < n; i++)
			found += !fab_fc_host(wwn[i], host, sizeof(host));
		if ((found == n && qla_settled()) || now_ms() >= end)
			break;
		hook("wait");
		usleep(100000);
	}
	if (fab_qla_param("qlini_mode", mode, sizeof(mode))) {
		fprintf(out, "fc-target-mode: qla2xxx is not loaded after %d s\n",
			wait_ms / 1000);
		return 1;
	}
	if (strcmp(mode, "dual")) {
		fprintf(out, "fc-target-mode: qla2xxx runs with qlini_mode=%s: a port's own mode needs dual (fc-prepare --apply writes it; the initrd must have it)\n",
			mode);
		return 1;
	}
	for (i = 0; i < n; i++) {
		if (fab_fc_host(wwn[i], host, sizeof(host))) {
			fprintf(out, "fc-target-mode: %s: no FC host has this port name after %d s\n",
				wwn[i], wait_ms / 1000);
			ret = 1;
			continue;
		}
		if (set_disabled(out, wwn[i], host, wait_ms))
			ret = 1;
	}
	return ret;
}
