/*
 * mhvtl-fabrics fc-target-mode: at boot, make the qla2xxx ports that
 * fc-prepare --apply listed in /etc/mhvtl/fc-target-ports targets.
 *
 * fc-prepare loads qla2xxx with qlini_mode=dual, so ports it doesn't list
 * stay initiators, and lists the target ports by WWPN, which survives the
 * renumbering of SCSI hosts. Each listed port's own qlini_mode
 * (/sys/class/scsi_host/hostN/qlini_mode, which exists only in dual mode)
 * is set to disabled: initiator mode off. A port already disabled is not
 * written: a change of a port's mode can reset its ISP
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
	char	 p[PATHLEN], *line = NULL, w[FAB_WWN_MAX];
	size_t	 cap = 0;
	ssize_t	 k;
	FILE	*fp;
	int	 n = 0, ln = 0, bad = 0, r;

	if (prep_mkpath(p, "%s%s", fab_prep_root, FAB_FC_TARGET_PORTS))
		return -1;
	fp = fopen(p, "re");
	if (!fp) {
		fprintf(out, "fc-target-mode: cannot read %s: %s\n", p,
			strerror(errno));
		return -1;
	}
	while (!bad && (k = getline(&line, &cap, fp)) > 0) {
		ln++;
		r = prep_ports_line(line, k, w);
		if (!r)
			continue;
		if (n < max && r > 0)
			snprintf(wwn[n], FAB_WWN_MAX, "%s", w);
		if (n == max || r < 0) {
			fprintf(out, "fc-target-mode: %s line %d: %s\n", p, ln,
				n == max ? "too many ports" : "not a WWPN");
			bad = 1;
		}
		n++;
	}
	if (!bad && !feof(fp)) {
		fprintf(out, "fc-target-mode: cannot read %s to its end: %s\n",
			p, strerror(errno));
		bad = 1;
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

/* A scsi_host attribute of host as a string: 0, or -1 */
static int host_attr(const char *host, const char *name, char *v, size_t len)
{
	char p[PATHLEN];

	return prep_mkpath(p, "%s/class/scsi_host/%s/%s", sysfs_root, host,
			   name) || fab_read(p, v, len) ? -1 : 0;
}

/* total_isp_aborts of host, or -1 when it can't be read */
static long long isp_aborts(const char *host)
{
	char		 v[32], *end;
	long long	 n;

	if (host_attr(host, "total_isp_aborts", v, sizeof(v)))
		return -1;
	n = strtoll(v, &end, 10);
	return end == v || n < 0 ? -1 : n;
}

/*
 * How long a finished reset must stay finished: a failed abort sets the
 * host online again and leaves the retry to the DPC thread, which
 * qla2x00_timer() wakes every WATCH_INTERVAL (1 s) while
 * ISP_ABORT_NEEDED is set (qla2x00_abort_isp() in qla_init.c,
 * qla2x00_do_dpc() in qla_os.c); the retry counts another abort
 */
#define RESET_QUIET_MS	2000

/*
 * Set the port of host to target only: 0, or -1 with the reason logged.
 *
 * The write doesn't always reset the ISP. qla_set_ini_mode()
 * (drivers/scsi/qla2xxx/qla_attr.c) schedules a reset (ISP_ABORT_NEEDED,
 * run later by the DPC thread) from enabled always, and from dual only
 * when the host's active_mode already has Target (then setting
 * active_mode to Target); from dual with active_mode Initiator alone it
 * only records the mode ("Mode is set. No action taken"), and initiator
 * mode ends when tcm_qla2xxx enables the target (qlt_enable_vha() in
 * qla_target.c resets the ISP and waits for it). From exclusive it
 * resets only for an exchange offload change, which this doesn't make.
 * For a reset, wait until total_isp_aborts has gone up
 * (qla2x00_abort_isp_cleanup() counts it and takes the host offline)
 * and the reset is over: for RESET_QUIET_MS the count unchanged and
 * port_state not Offline (qla2x00_get_host_port_state() reports Offline
 * until qla2x00_abort_isp() sets the host online again). Not for Online:
 * a port with initiator mode off has no link until its target is
 * enabled, and mhvtl-fabrics apply waits for that link itself.
 */
static int set_disabled(FILE *out, const char *wwn, const char *host,
			int settle_ms)
{
	char		 p[PATHLEN], q[PATHLEN], mode[32], state[64] = "";
	char		 active[64] = "";
	long long	 t0, end, before, now = -1, last = -1, quiet = -1;
	int		 fd, r, reset;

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
	before = isp_aborts(host);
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
	/*
	 * active_mode after the write; unreadable counts as Target: wait for
	 * a reset rather than miss one
	 */
	if (host_attr(host, "active_mode", active, sizeof(active)))
		snprintf(active, sizeof(active), "unreadable");
	reset = !strcmp(mode, "enabled") ||
		(strcmp(mode, "exclusive") &&
		 (strstr(active, "Target") || !strcmp(active, "unreadable")));
	if (!reset) {
		fprintf(out, "fc-target-mode: %s (%s): qlini_mode %s -> disabled; no ISP reset now (active_mode %s): initiator mode ends when mhvtl-fabrics enables its target\n",
			wwn, host, mode, active);
		return 0;
	}
	if (before < 0) {
		fprintf(out, "fc-target-mode: %s (%s): qlini_mode %s -> disabled, but /sys/class/scsi_host/%s/total_isp_aborts can't be read, so the end of the ISP reset can't be seen\n",
			wwn, host, mode, host);
		return -1;
	}
	fflush(out);	/* the ports before this one, as in fab_fc_target_mode() */
	t0 = now_ms();
	end = t0 + settle_ms;
	for (;;) {
		now = isp_aborts(host);
		if (prep_mkpath(q, "%s/class/fc_host/%s/port_state", sysfs_root,
				host) || fab_read(q, state, sizeof(state)))
			state[0] = '\0';
		if (now > before && now == last && state[0] &&
		    strcmp(state, "Offline")) {
			if (quiet < 0)
				quiet = now_ms();
			if (now_ms() - quiet >= RESET_QUIET_MS)
				break;
		} else {
			quiet = -1;
		}
		if (now_ms() >= end) {
			fprintf(out, "fc-target-mode: %s (%s): qlini_mode %s -> disabled, but the ISP reset %s after %d s (total_isp_aborts %lld -> %lld, port_state %s)\n",
				wwn, host, mode, now > before ?
				"did not finish" : "did not start", settle_ms / 1000,
				before, now, state[0] ? state : "unreadable");
			return -1;
		}
		last = now;
		hook("settle:%s", host);
		usleep(100000);
	}
	fprintf(out, "fc-target-mode: %s (%s): qlini_mode %s -> disabled; ISP reset done after %.1f s (total_isp_aborts %lld -> %lld, port_state %s)\n",
		wwn, host, mode, (now_ms() - t0) / 1000.0, before, now, state);
	return 0;
}

/*
 * Each listed port is switched as soon as it is there and qla2xxx has
 * named every host (qla_settled()); only the missing ones are waited
 * for, so one missing port doesn't hold up the others (on VM 159 a dead
 * port delayed the write to a present one by the whole 60 s). At the end
 * of the wait, ports found are switched even if some host still has no
 * name; a port never found is logged and makes the exit status 1.
 */
int fab_fc_target_mode(FILE *out, int wait_ms)
{
	char		 wwn[FAB_MAX_FC_PORTS * 2][FAB_WWN_MAX], host[64];
	char		 mode[32];
	int		 done[FAB_MAX_FC_PORTS * 2] = { 0 };
	long long	 end = now_ms() + wait_ms;
	int		 i, n, ret = 0, left, last = 0, settled;

	n = read_ports(out, wwn, FAB_MAX_FC_PORTS * 2);
	if (n < 0)
		return 1;
	if (!n) {
		fprintf(out, "fc-target-mode: no ports listed\n");
		return 0;
	}
	for (left = n;; ) {
		if (!fab_qla_param("qlini_mode", mode, sizeof(mode))) {
			if (strcmp(mode, "dual")) {
				fprintf(out, "fc-target-mode: qla2xxx runs with qlini_mode=%s: a port's own mode needs dual (fc-prepare --apply writes it; the initrd must have it)\n",
					mode);
				return 1;
			}
			last = last || now_ms() >= end;
			settled = last || qla_settled();
			for (i = 0; i < n && settled; i++) {
				if (done[i] || fab_fc_host(wwn[i], host, sizeof(host)))
					continue;
				done[i] = 1;
				left--;
				if (set_disabled(out, wwn[i], host, wait_ms))
					ret = 1;
			}
		} else if (now_ms() >= end) {
			fprintf(out, "fc-target-mode: qla2xxx is not loaded after %d s\n",
				wait_ms / 1000);
			return 1;
		}
		if (!left || last)
			break;
		/* stdout is a pipe to the journal: log a switch when it happens */
		fflush(out);
		hook("wait");
		usleep(100000);
	}
	for (i = 0; i < n; i++) {
		if (done[i])
			continue;
		fprintf(out, "fc-target-mode: %s: no FC host has this port name after %d s\n",
			wwn[i], wait_ms / 1000);
		ret = 1;
	}
	return ret;
}
