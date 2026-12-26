/*
 * mhvtl-fabrics - export mhVTL's TCMU backstores to remote initiators.
 *
 *   mhvtl-fabrics [options] check|apply|remove|status
 *
 * check   parse fabrics.conf and device.conf and print the plan
 * apply   create or update the targets (idempotent)
 * remove  remove every target this tool created
 * status  JSON status on stdout, for scripts and mhvtl-control
 * adopt   take over the existing target of an FC port
 * fc-prepare  print how to make FC ports target ports (changes nothing);
 *             --apply writes those files, --recover undoes a crashed --apply
 *
 * The backstores belong to mhvtl_tcmu_handler; this tool only links LUNs to
 * them. See mhvtl-fabrics(1) and fabrics.conf(5).
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fabrics.h"

#ifndef MHVTL_CONFIG_PATH
#define MHVTL_CONFIG_PATH "/etc/mhvtl"
#endif

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-c fabrics.conf] [-d device.conf] [-w seconds] [-f]\n"
		"          [--fence-timeout seconds] [--force-clear wwpn acl]\n"
		"          check|apply|remove|status|adopt wwpn|\n"
		"          fc-prepare [--apply [--ack-dedicated wwpn]...\n"
		"                     [--ack-in-use-dual]] [--port wwpn]...|\n"
		"          fc-prepare --recover|fc-target-mode\n"
		"  -c FILE  fabric configuration (default " MHVTL_CONFIG_PATH "/fabrics.conf)\n"
		"  -d FILE  device configuration (default " MHVTL_CONFIG_PATH "/device.conf)\n"
		"  -w SECS  apply: wait this long for the TCMU backstores\n"
		"           (default 3 s per LUN, at least 60); fc-target-mode:\n"
		"           for the ports, then for each link (default 60)\n"
		"  -f       apply: remove or move LUNs even if that drops\n"
		"           persistent reservation registrations\n"
		"  --fence-timeout SECS\n"
		"           FC: wait this long for an initiator's session to end\n"
		"           before removing its fenced ACL (default 30)\n"
		"  --force-clear WWPN ACL\n"
		"           apply, remove: drop the fence marker of this port and\n"
		"           ACL (\"-\" for the port's TPG) and reconcile it again\n"
		"  --port WWPN\n"
		"           fc-prepare: this port instead of the FC record's,\n"
		"           repeatable\n"
		"  --apply  fc-prepare: write the files and rebuild the initrd\n"
		"  --ack-dedicated WWPN\n"
		"           fc-prepare --apply: this changed port's use is unknown\n"
		"           (link down, no remote ports), or this target port is an\n"
		"           initiator at boot under dual mode; accept it as\n"
		"           dedicated, repeatable\n"
		"  --ack-in-use-dual\n"
		"           fc-prepare --apply: accept what is behind unlisted\n"
		"           qla2xxx ports that stay initiators under dual mode\n"
		"  --recover\n"
		"           fc-prepare: roll back an interrupted --apply\n",
		prog);
}

/*
 * fabrics.conf decides who reaches the tapes, so only its owner may write
 * it; with CHAP secrets in it, as with /etc/iscsi/iscsid.conf, nobody else
 * may read it either. Checked on the descriptor that was parsed.
 */
static int check_conf_file(FILE *fp, const char *path,
			   const struct fab_conf *conf)
{
	struct stat st;

	if (fstat(fileno(fp), &st))
		return -1;
	if (st.st_uid != 0 && st.st_uid != geteuid()) {
		fprintf(stderr, "%s is owned by uid %u, not root\n",
			path, (unsigned)st.st_uid);
		return -1;
	}
	if (st.st_mode & 022) {
		fprintf(stderr,
			"%s is writable by group or others (mode %04o); run chmod go-w %s\n",
			path, (unsigned)(st.st_mode & 07777), path);
		return -1;
	}
	if (conf->has_secret && (st.st_mode & 077)) {
		fprintf(stderr,
			"%s holds CHAP secrets but is readable by group or others (mode %04o); run chmod 600 %s\n",
			path, (unsigned)(st.st_mode & 07777), path);
		return -1;
	}
	return 0;
}

static int load(const char *conf_path, const char *dev_path,
		struct fab_conf *conf, int quiet)
{
	struct fab_topology	*topo;
	FILE			*fp;
	char			 err[512] = "";
	int			 i, n;

	fp = fopen(conf_path, "re");
	if (!fp) {
		fprintf(stderr, "cannot open %s: %s\n", conf_path, strerror(errno));
		return -1;
	}
	if (fab_conf_parse(fp, conf, err, sizeof(err))) {
		fprintf(stderr, "%s: %s\n", conf_path, err);
		fclose(fp);
		return -1;
	}
	if (check_conf_file(fp, conf_path, conf)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);

	topo = malloc(sizeof(*topo));
	if (!topo)
		return -1;
	fp = fopen(dev_path, "re");
	if (!fp) {
		fprintf(stderr, "cannot open %s: %s\n", dev_path, strerror(errno));
		free(topo);
		return -1;
	}
	n = fab_topology_parse(fp, topo, err, sizeof(err));
	fclose(fp);
	if (n) {
		fprintf(stderr, "%s: %s\n", dev_path, err);
		free(topo);
		return -1;
	}

	n = fab_plan(conf, topo, err, sizeof(err));
	free(topo);
	if (n) {
		fprintf(stderr, "%s: %s\n", conf_path, err);
		return -1;
	}

	/* No ACL means no access: the target is not exported at all */
	for (i = n = 0; i < conf->n_targets; i++) {
		if ((!conf->targets[i].n_initiators) && (!conf->targets[i].demo_mode)) {
			if (!quiet)
				fprintf(stderr,
					"%s: iSCSI target %ld lists no Initiator name; not exported\n",
					conf_path, conf->targets[i].id);
			continue;
		}
		if (conf->targets[i].demo_mode) {
			if (!quiet) {
				/* As apply sets the TPG's authentication */
				int hasauth = fab_target_chap(&conf->targets[i]);
				fprintf(stderr,
					"%s: iSCSI target %ld is in demo mode and is discoverable/usable by ANY initiator!%s",
					conf_path, conf->targets[i].id, hasauth ? "\n" : "");
				if (!hasauth) {
					fprintf(stderr, " Furthermore, NO AUTHENTICATION is configured\n");
				}
			}
		}
		if (n != i)
			conf->targets[n] = conf->targets[i];
		n++;
	}
	conf->n_targets = n;
	for (i = n = 0; i < conf->n_fc_targets; i++) {
		if (!conf->fc_targets[i].n_initiators) {
			if (!quiet)
				fprintf(stderr,
					"%s: FC target %ld lists no Initiator WWPN; not exported\n",
					conf_path, conf->fc_targets[i].id);
			continue;
		}
		if (n != i)
			conf->fc_targets[n] = conf->fc_targets[i];
		n++;
	}
	conf->n_fc_targets = n;
	if (!quiet)
		fab_conf_warn(conf, stderr, conf_path);
	return 0;
}

/* The FC part of the plan: per port, its TPG LUNs and each ACL's mappings */
static int print_fc_plan(const struct fab_conf *conf)
{
	struct fab_tpgs	tpgs;
	char		err[512];
	int		i, j, k;

	if (fab_compile_tpgs(conf, &tpgs, err, sizeof(err))) {
		fprintf(stderr, "%s\n", err);
		fab_free_tpgs(&tpgs);
		return -1;
	}
	for (i = 0; i < tpgs.n; i++) {
		const struct fab_tpg_plan *pl = tpgs.plan[i];

		if (pl->kind != FAB_KIND_FC)
			continue;
		printf("fc port %s\n", pl->wwn_dir);
		for (j = 0; j < pl->n_luns; j++)
			printf("  lun %u -> core/user_0/%s\n", pl->luns[j].lun,
			       pl->luns[j].backstore);
		for (j = 0; j < pl->n_acls; j++) {
			printf("  initiator %s:", pl->acls[j].name);
			for (k = 0; k < pl->acls[j].n_maps; k++)
				printf(" %u->%u", pl->acls[j].maps[k].mapped_lun,
				       pl->acls[j].maps[k].tpg_lun);
			printf("\n");
		}
	}
	fab_free_tpgs(&tpgs);
	return 0;
}

static int print_plan(const struct fab_conf *conf)
{
	int i, j;

	/* An FC-only configuration has no portal */
	if (conf->fc && !conf->iscsi)
		return print_fc_plan(conf);
	if (!conf->n_portals)
		printf("portal 0.0.0.0:3260\n");
	for (i = 0; i < conf->n_portals; i++)
		printf(conf->portals[i].ipv6 ? "portal [%s]:%d\n" : "portal %s:%d\n",
		       conf->portals[i].addr, conf->portals[i].port);
	for (i = 0; i < conf->n_networks; i++)
		printf("allowed network %s/%d\n", conf->networks[i].addr,
		       conf->networks[i].prefix);
	for (i = 0; i < conf->n_targets; i++) {
		const struct fab_target *t = &conf->targets[i];

		printf("target %s (device.conf %ld)%s%s\n", t->wwn, t->id,
		       t->auth.name[0] ? ", CHAP" : "",
		       t->auth.mutual_name[0] ? ", mutual CHAP" : "");
		for (j = 0; j < t->n_luns; j++)
			printf("  lun %u -> core/user_0/%s\n", t->luns[j].lun,
			       t->luns[j].backstore);
		if (t->demo_mode) {
			printf("  Demo mode: yes\n");
		}
		for (j = 0; j < t->n_initiators; j++) {
			const struct fab_auth *a = fab_initiator_auth(t, j);

			printf("  initiator %s%s%s\n", t->initiators[j],
			       a != &t->auth ? ", own CHAP" : "",
			       a != &t->auth && a->mutual_name[0] ?
			       ", mutual CHAP" : "");
		}
	}
	return conf->fc ? print_fc_plan(conf) : 0;
}

/* apply and remove from systemd and from mhvtl-control must not interleave */
static int lock_state(void)
{
	char	path[600], *slash;
	int	fd;

	/* /run/mhvtl comes from tmpfiles.d or the handler; don't depend on it */
	snprintf(path, sizeof(path), "%s", fab_state_path);
	slash = strrchr(path, '/');
	if (slash && slash != path) {
		*slash = '\0';
		mkdir(path, 0755);
	}
	snprintf(path, sizeof(path), "%s.lock", fab_state_path);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0 || flock(fd, LOCK_EX)) {
		fprintf(stderr, "cannot lock %s: %s\n", path, strerror(errno));
		return -1;
	}
	return fd;
}

/*
 * fc-prepare: the ports of the FC record, or those given with --port. Only
 * fabrics.conf is read; with --port it may be missing. Print mode: 0, 1
 * error, 2 refused (incomplete discovery). apply: the codes of
 * fab_fc_prepare_apply().
 */
static int fc_prepare(const char *conf_path, struct fab_conf *conf,
		      const char (*ports)[FAB_WWN_MAX], int n_ports, int apply,
		      const char (*ack)[FAB_WWN_MAX], int n_ack, unsigned flags)
{
	char	(*listed)[FAB_WWN_MAX];
	char	 err[512] = "";
	FILE	*fp;
	int	 n_listed, ret;

	fp = fopen(conf_path, "re");
	if (!fp && !(errno == ENOENT && n_ports)) {
		fprintf(stderr, "cannot open %s: %s\n", conf_path, strerror(errno));
		return 1;
	}
	if (fp && (fab_conf_parse(fp, conf, err, sizeof(err)) ||
		   check_conf_file(fp, conf_path, conf))) {
		if (err[0])
			fprintf(stderr, "%s: %s\n", conf_path, err);
		fclose(fp);
		return 1;
	}
	if (fp)
		fclose(fp);
	if (!n_ports && !conf->n_fc_ports) {
		fprintf(stderr, "%s has no FC record; name the ports with --port\n",
			conf_path);
		return 1;
	}
	/* The ports mhvtl-fabrics may use: the FC record's and --port's */
	listed = calloc(FAB_MAX_FC_PORTS * 2, sizeof(*listed));
	if (!listed)
		return 1;
	memcpy(listed, conf->fc_ports, conf->n_fc_ports * sizeof(*listed));
	memcpy(listed + conf->n_fc_ports, ports, n_ports * sizeof(*ports));
	n_listed = conf->n_fc_ports + n_ports;
	if (apply)
		ret = fab_fc_prepare_apply(stdout, n_ports ? ports :
				(const char (*)[FAB_WWN_MAX])conf->fc_ports,
				n_ports ? n_ports : conf->n_fc_ports,
				(const char (*)[FAB_WWN_MAX])listed, n_listed,
				ack, n_ack, flags, err, sizeof(err));
	else
		ret = fab_fc_prepare(stdout, n_ports ? ports :
				(const char (*)[FAB_WWN_MAX])conf->fc_ports,
				n_ports ? n_ports : conf->n_fc_ports,
				(const char (*)[FAB_WWN_MAX])listed, n_listed,
				err, sizeof(err));
	free(listed);
	if (apply) {
		if (ret)
			fprintf(stderr, "fc-prepare --apply %s: %s\n",
				ret == 2 ? "refused" : ret == 5 ? "rolled back" :
				ret == 6 ? "rollback incomplete" : "failed", err);
		return ret;
	}
	if (ret == 2)
		fprintf(stderr, "fc-prepare refused: %s\n", err);
	else if (ret)
		fprintf(stderr, "fc-prepare failed%s%s\n", err[0] ? ": " : "", err);
	return ret == 2 ? 2 : ret ? 1 : 0;
}

int main(int argc, char *argv[])
{
	char		 conf_path[512] = MHVTL_CONFIG_PATH "/fabrics.conf";
	char		 dev_path[512] = MHVTL_CONFIG_PATH "/device.conf";
	char		 err[4096] = "";
	const char	*cmd, *env;
	struct fab_conf	*conf;
	int		 opt, n, ret = 0, lock = -1, nargs = 1, n_ports = 0;
	int		 apply = 0, recover = 0;
	unsigned	 prep_flags = 0;
	int		 n_ack = 0;
	char		 ports[FAB_MAX_FC_PORTS][FAB_WWN_MAX];
	char		 ack[FAB_MAX_FC_PORTS][FAB_WWN_MAX];
	static const struct option longopts[] = {
		{ "fence-timeout", required_argument, NULL, 'T' },
		{ "force-clear", required_argument, NULL, 'C' },
		{ "port", required_argument, NULL, 'P' },
		{ "apply", no_argument, NULL, 'A' },
		{ "recover", no_argument, NULL, 'R' },
		{ "ack-in-use-dual", no_argument, NULL, 'D' },
		{ "ack-dedicated", required_argument, NULL, 'K' },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};

	while ((opt = getopt_long(argc, argv, "c:d:w:fh", longopts, NULL)) != -1) {
		switch (opt) {
		case 'T': {
			char *end;
			long w = strtol(optarg, &end, 10);

			if (!*optarg || *end || w < 0 || w > 3600) {
				fprintf(stderr, "--fence-timeout takes 0 to 3600 seconds\n");
				return 1;
			}
			fab_fence_timeout = (int)w;
			break;
		}
		case 'C':
			/* Two values: the WWPN, then the ACL */
			if (optind >= argc ||
			    fab_fc_wwn(optarg, fab_force_clear_wwn) ||
			    strlen(argv[optind]) >= sizeof(fab_force_clear_acl)) {
				fprintf(stderr, "--force-clear takes a port WWPN and an ACL name\n");
				return 1;
			}
			if (fab_fc_wwn(argv[optind], fab_force_clear_acl))
				snprintf(fab_force_clear_acl,
					 sizeof(fab_force_clear_acl), "%s",
					 argv[optind]);
			optind++;
			break;
		case 'P':
			if (n_ports == FAB_MAX_FC_PORTS ||
			    fab_fc_wwn(optarg, ports[n_ports])) {
				fprintf(stderr, "--port takes a port WWPN, at most %d times\n",
					FAB_MAX_FC_PORTS);
				return 1;
			}
			n_ports++;
			break;
		case 'A':
			apply = 1;
			break;
		case 'R':
			recover = 1;
			break;
		case 'D':
			prep_flags |= FAB_PREP_ACK_IN_USE_DUAL;
			break;
		case 'K':
			if (n_ack == FAB_MAX_FC_PORTS ||
			    fab_fc_wwn(optarg, ack[n_ack])) {
				fprintf(stderr, "--ack-dedicated takes a port WWPN, at most %d times\n",
					FAB_MAX_FC_PORTS);
				return 1;
			}
			n_ack++;
			break;
		case 'c':
			snprintf(conf_path, sizeof(conf_path), "%s", optarg);
			break;
		case 'd':
			snprintf(dev_path, sizeof(dev_path), "%s", optarg);
			break;
		case 'w': {
			char *end;
			long w = strtol(optarg, &end, 10);

			if (!*optarg || *end || w < 0 || w > 3600) {
				fprintf(stderr, "-w takes 0 to 3600 seconds\n");
				return 1;
			}
			fab_wait_seconds = (int)w;
			break;
		}
		case 'f':
			fab_force = 1;
			break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 1;
		}
	}
	if (optind < argc && !strcmp(argv[optind], "adopt"))
		nargs = 2;
	if (optind != argc - nargs) {
		usage(argv[0]);
		return 1;
	}
	cmd = argv[optind];
	if (((n_ports || apply || recover) && strcmp(cmd, "fc-prepare")) ||
	    (recover && (apply || n_ports)) || ((prep_flags || n_ack) && !apply)) {
		usage(argv[0]);
		return 1;
	}

	/*
	 * Test hooks: point the engine at a plain directory. Never as root or
	 * set-id/with file capabilities (AT_SECURE, getauxval(3)), so a
	 * privileged caller passing its environment through can't redirect
	 * writes.
	 */
	if (geteuid() != 0 && !getauxval(AT_SECURE)) {
		env = getenv("MHVTL_FABRICS_CONFIGFS");
		if (env) {
			snprintf(cfs_root, sizeof(cfs_root), "%s", env);
			cfs_fake = 1;
		}
		env = getenv("MHVTL_FABRICS_STATE");
		if (env)
			snprintf(fab_state_path, sizeof(fab_state_path), "%s", env);
		env = getenv("MHVTL_NFT");
		if (env)
			snprintf(fab_nft_path, sizeof(fab_nft_path), "%s", env);
		env = getenv("MHVTL_SYSFS");
		if (env)
			snprintf(sysfs_root, sizeof(sysfs_root), "%s", env);
		env = getenv("MHVTL_DEBUGFS");
		if (env)
			snprintf(fab_debugfs_root, sizeof(fab_debugfs_root), "%s", env);
		env = getenv("MHVTL_KERNEL_RELEASE");
		if (env)
			snprintf(fab_kernel_release, sizeof(fab_kernel_release), "%s", env);
		env = getenv("MHVTL_PREP_ROOT");
		if (env)
			snprintf(fab_prep_root, sizeof(fab_prep_root), "%s", env);
		env = getenv("MHVTL_PREP_INITRD_CMD");
		if (env)
			snprintf(fab_prep_initrd_cmd, sizeof(fab_prep_initrd_cmd), "%s", env);
		env = getenv("MHVTL_PREP_KILL_AT");
		if (env)
			snprintf(fab_prep_kill_at, sizeof(fab_prep_kill_at), "%s", env);
		env = getenv("MHVTL_PREP_FAIL_AT");
		if (env)
			snprintf(fab_prep_fail_at, sizeof(fab_prep_fail_at), "%s", env);
	}

	conf = calloc(1, sizeof(*conf));
	if (!conf)
		return 1;

	if (!strcmp(cmd, "check")) {
		if (load(conf_path, dev_path, conf, 0) || print_plan(conf))
			ret = 1;
		/* FC mapping changes apply would make (#342) */
		else if (conf->fc && fab_check_fc(stdout, conf) < 0)
			ret = 1;
	} else if (!strcmp(cmd, "apply")) {
		/* The kernel module backend has no TCMU backstores to export */
		env = getenv("MHVTL_BACKEND");
		if (env && strcmp(env, "tcmu")) {
			fprintf(stderr, "MHVTL_BACKEND is '%s', not 'tcmu'; nothing to export\n",
				env);
		} else if (load(conf_path, dev_path, conf, 0) ||
			   (lock = lock_state()) < 0) {
			ret = 1;
		} else if ((n = fab_apply_all(conf, err, sizeof(err))) > 0) {
			/* Everything else applied; the unit counts 4 as success */
			fprintf(stderr, "applied with degraded ports: %s\n", err);
			ret = 4;
		} else if (n) {
			fprintf(stderr, "apply failed: %s\n", err);
			/* mhvtl-fabrics.service then keeps the targets */
			ret = n == -2 ? 3 : 1;
		}
	} else if (!strcmp(cmd, "remove")) {
		/* Without a readable configuration the state file still lists
		 * what to remove */
		if (load(conf_path, dev_path, conf, 1))
			memset(conf, 0, sizeof(*conf));
		if ((lock = lock_state()) < 0) {
			ret = 1;
		} else if ((n = fab_remove_all(conf, err, sizeof(err))) > 0) {
			/* Backstores unlinked; empty ACLs of live sessions kept */
			fprintf(stderr, "removed, but kept: %s\n", err);
			ret = 4;
		} else if (n) {
			fprintf(stderr, "remove failed: %s\n", err);
			ret = 1;
		}
	} else if (!strcmp(cmd, "adopt")) {
		if (load(conf_path, dev_path, conf, 1) ||
		    (lock = lock_state()) < 0) {
			ret = 1;
		} else if (fab_adopt(conf, argv[optind + 1], err, sizeof(err))) {
			fprintf(stderr, "adopt failed: %s\n", err);
			ret = 1;
		}
	} else if (!strcmp(cmd, "fc-target-mode")) {
		/* Run by mhvtl-fc-target-mode.service at boot; logs to the journal */
		ret = fab_fc_target_mode(stdout,
					 (fab_wait_seconds < 0 ? 60 : fab_wait_seconds) * 1000);
	} else if (!strcmp(cmd, "fc-prepare") && recover) {
		ret = fab_fc_prepare_recover(stdout, err, sizeof(err));
		if (ret)
			fprintf(stderr, "fc-prepare --recover %s%s%s\n",
				ret == 6 ? "incomplete" : "failed", err[0] ? ": " : "",
				err);
	} else if (!strcmp(cmd, "fc-prepare")) {
		ret = fc_prepare(conf_path, conf,
				 (const char (*)[FAB_WWN_MAX])ports, n_ports, apply,
				 (const char (*)[FAB_WWN_MAX])ack, n_ack, prep_flags);
	} else if (!strcmp(cmd, "status")) {
		if (load(conf_path, dev_path, conf, 1))
			ret = 1;
		else
			fab_status_all(stdout, conf);
	} else {
		usage(argv[0]);
		ret = 1;
	}

	if (lock >= 0)
		close(lock);
	free(conf);
	return ret;
}
