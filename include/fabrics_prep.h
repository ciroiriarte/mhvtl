/*
 * Internal to fc-prepare: usr/fabrics_prep.c (discovery and the printed
 * steps) and usr/fabrics_prep_txn.c (the --apply transaction).
 */
#ifndef FABRICS_PREP_H
#define FABRICS_PREP_H

#include <stdio.h>

#include "fabrics.h"

#define PATHLEN		1024
/*
 * At most: modprobe.d, fc-target-ports, the systemd drop-in, udev rule,
 * initramfs-tools modules, dracut.conf.d
 */
#define PLAN_FILES	6

/* The files fc-prepare writes, as printed */
#define QLA_CONF		"/etc/modprobe.d/qla2xxx-target.conf"
#define EFCT_RULES		"/etc/udev/rules.d/70-mhvtl-efct.rules"
#define INITRAMFS_MODULES	"/etc/initramfs-tools/modules"
#define DRACUT_CONF_D		"/etc/dracut.conf.d"
#define DRACUT_EFCT_CONF	DRACUT_CONF_D "/mhvtl-efct.conf"
/* Pulls mhvtl-fc-target-mode.service in at boot; the only directory made */
#define TMODE_UNIT		"mhvtl-fc-target-mode.service"
#define TMODE_DROPIN_D		"/etc/systemd/system/sysinit.target.d"
#define TMODE_DROPIN		TMODE_DROPIN_D "/mhvtl-fc-target-mode.conf"

enum distro { DISTRO_UNKNOWN, DISTRO_DEBIAN, DISTRO_DRACUT };

/*
 * What print mode tells the user to write: per file, the lines to write
 * (append 0) or to append, and whether the initrd must be rebuilt.
 * With apply set, what --apply can't do safely is refused: the first
 * reason in refuse.
 */
struct prep_plan {
	int		apply;
	int		ack_dual;	/* FAB_PREP_ACK_IN_USE_DUAL */
	/* --ack-dedicated: ports whose unknown use the admin vouches for */
	const char	(*ack)[FAB_WWN_MAX];
	int		n_ack;
	/* The FC record of fabrics.conf, and --port */
	const char	(*listed)[FAB_WWN_MAX];
	int		n_listed;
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

/*
 * Discover ports[0..n) and print the steps into *textp (malloc'd), filling
 * pl. 0; 2 refused, the reason in errbuf, *textp NULL; -1 error.
 */
int prep_text(const char (*ports)[FAB_WWN_MAX], int n,
	      const char (*listed)[FAB_WWN_MAX], int n_listed,
	      struct prep_plan *pl, char **textp, char *errbuf, size_t errlen);
void prep_plan_free(struct prep_plan *pl);

void prep_set_err(char *errbuf, size_t errlen, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
/* snprintf into a PATHLEN buffer: 0, or -1 when truncated */
int prep_mkpath(char *buf, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

/*
 * A line of FAB_FC_TARGET_PORTS (len bytes): 1 and its WWPN in wwn, 0 a
 * blank or comment line, -1 not a WWPN
 */
int prep_ports_line(const char *line, size_t len, char *wwn);

/* print mode: a warning when an --apply transaction is unfinished */
void prep_txn_warn(FILE *out);

#endif
