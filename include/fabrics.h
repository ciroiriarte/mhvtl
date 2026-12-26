/*
 * Fabric provisioner (mhvtl-fabrics): exports the TCMU backstores that
 * mhvtl_tcmu_handler creates to remote initiators through a LIO fabric.
 *
 * Three parts, each usable on its own so they can be unit tested:
 *   - fabrics.conf and device.conf parsing (usr/fabrics_conf.c)
 *   - the LIO configfs apply / remove / status engine (usr/fabrics_cfs.c)
 *   - one struct fabric_ops per LIO fabric; iSCSI is the first
 *
 * Every fabric links its LUNs to the handler's TCMU user backstores by name
 * (core/user_0/lib<ID>, core/user_0/tape<ID>), never to a pscsi backstore.
 */
#ifndef _FABRICS_H_
#define _FABRICS_H_

#include <stdio.h>
#include <stddef.h>

/* RFC 7143 section 4.2.7.1: an iSCSI name is at most 223 bytes */
#define FAB_NAME_MAX		224
/* MAX_USER_LEN and MAX_PASS_LEN in LIO's iscsi_target_core.h: 256 with NUL */
#define FAB_SECRET_MAX		256
/*
 * RFC 7143 section 9.2.1: below 96 random bits (12 octets) a CHAP secret
 * needs IPsec; 128-bit (16 octet) secrets must be supported
 */
#define FAB_SECRET_MIN		12
#define FAB_SECRET_WARN		16
#define FAB_ADDR_MAX		64
#define FAB_BS_MAX		32

#define FAB_MAX_PORTALS		16
#define FAB_MAX_INITIATORS	32
#define FAB_MAX_TARGETS		32
#define FAB_MAX_LUNS		64	/* MAX_DEVICES in the handler */
#define FAB_MAX_DEVS		256
#define FAB_MAX_NETWORKS	32
#define FAB_MAX_TPG_LUNS	FAB_MAX_DEVS	/* one TPG, several records */
/* An FC WWN as configfs names it: "xx:xx:xx:xx:xx:xx:xx:xx" */
#define FAB_WWN_MAX		24
#define FAB_MAX_FC_PORTS	16
#define FAB_MAX_FC_TARGETS	32
#define FAB_MAX_FC_FABRICS	4
/* SAM flat space addressing: LUNs 0-16383 */
#define FAB_MAX_MAPPED_LUN	16383

/* ---- fabrics.conf ---- */

struct fab_portal {
	char	addr[FAB_ADDR_MAX];	/* numeric address, no brackets */
	int	port;
	int	ipv6;
};

/* An "Allowed network": address with the host bits clear, and prefix length */
struct fab_network {
	char	addr[FAB_ADDR_MAX];	/* canonical, from inet_ntop() */
	int	prefix;
	int	ipv6;
};

struct fab_auth {
	char	name[FAB_SECRET_MAX];
	char	secret[FAB_SECRET_MAX];
	char	mutual_name[FAB_SECRET_MAX];
	char	mutual_secret[FAB_SECRET_MAX];
};

struct fab_lun {
	unsigned	lun;
	char		backstore[FAB_BS_MAX];	/* lib<ID> or tape<ID> */
};

struct fab_target {
	long		id;		/* device.conf Library or Drive ID */
	int		line;		/* record line in fabrics.conf */
	char		wwn[FAB_NAME_MAX];	/* empty until fab_plan() */
	int		n_initiators;
	char		initiators[FAB_MAX_INITIATORS][FAB_NAME_MAX];
	/* "Initiator CHAP ..." lines; when all empty the record's apply */
	struct fab_auth	initiator_auth[FAB_MAX_INITIATORS];
	struct fab_auth	auth;
	/* Filled by fab_plan() from device.conf */
	int		n_luns;
	struct fab_lun	luns[FAB_MAX_LUNS];
	unsigned char demo_mode;
	unsigned char demo_seen; /* Flag: have seen demo mode in config */
};

/*
 * A device of an FC target. Its TPG LUN is its device.conf ID, so adding or
 * removing a device never moves another; its mapped LUN is the record's
 * LUN base plus offset (0 for the changer, the drive slot for a drive), the
 * layout iSCSI initiators see.
 */
struct fab_fc_lun {
	long		id;
	unsigned	offset;
	char		backstore[FAB_BS_MAX];	/* lib<ID> or tape<ID> */
};

/* "Initiator devices: <wwpn> <ID>...": that initiator gets only these */
struct fab_fc_devices {
	char		wwpn[FAB_WWN_MAX];
	int		line;
	int		n;
	long		ids[FAB_MAX_LUNS];
};

/* An "FC target:" record: one library or standalone drive */
struct fab_fc_target {
	long		id;
	int		line;
	int		n_ports;	/* 0: every port of the FC record */
	char		ports[FAB_MAX_FC_PORTS][FAB_WWN_MAX];
	int		port_lines[FAB_MAX_FC_PORTS];
	unsigned	lun_base;
	int		lun_base_line;	/* 0: no "LUN base" line */
	int		n_initiators;
	char		initiators[FAB_MAX_INITIATORS][FAB_WWN_MAX];
	int		n_devices;
	struct fab_fc_devices devices[FAB_MAX_INITIATORS];
	/* Filled by fab_plan() from device.conf */
	int		is_library;
	int		n_luns;
	struct fab_fc_lun luns[FAB_MAX_LUNS];
};

struct fab_conf {
	int			iscsi;		/* an "iSCSI:" record was seen */
	char			base_name[FAB_NAME_MAX];	/* "" if not set */
	int			n_portals;
	struct fab_portal	portals[FAB_MAX_PORTALS];
	int			n_networks;	/* 0: no source address filter */
	struct fab_network	networks[FAB_MAX_NETWORKS];
	int			n_targets;
	struct fab_target	targets[FAB_MAX_TARGETS];
	int			has_secret;	/* any CHAP secret present */
	int			fc;		/* an "FC:" record was seen */
	int			n_fc_ports;
	char			fc_ports[FAB_MAX_FC_PORTS][FAB_WWN_MAX];
	int			n_fc_targets;
	struct fab_fc_target	fc_targets[FAB_MAX_FC_TARGETS];
};

/*
 * Parse fabrics.conf. Returns 0 on success, -1 with a message naming the line
 * in errbuf. Unknown records and fields are errors: a mistyped "Initiator
 * name" must not silently leave a library closed or, worse, open.
 */
int fab_conf_parse(FILE *fp, struct fab_conf *conf, char *errbuf, size_t errlen);

/* The CHAP credentials of initiator i of t: its own, else the record's */
const struct fab_auth *fab_initiator_auth(const struct fab_target *t, int i);

/* Whether t's target portal group requires CHAP: LIO sets it per TPG */
int fab_target_chap(const struct fab_target *t);

/* Write warnings about a parsed configuration to out, prefixed by path */
void fab_conf_warn(const struct fab_conf *conf, FILE *out, const char *path);

/*
 * An iSCSI name in the RFC 7143 section 4.2.7 iqn., eui. or naa. format, in
 * lower case; such a name is safe as a directory name
 */
int fab_valid_iscsi_name(const char *s);

/*
 * An FC WWN given as xx:xx:xx:xx:xx:xx:xx:xx or 0x and 16 hex digits, in
 * either case, into out (FAB_WWN_MAX bytes) lower case with colons, the
 * form FC target drivers name configfs directories. 0, or -1.
 */
int fab_fc_wwn(const char *s, char *out);

/* ---- device.conf ---- */

struct fab_dev {
	long	id;
	int	is_library;
	long	lib_id;		/* drives only; -1 when standalone */
	int	slot;		/* drives only; drive slot in that library */
};

struct fab_topology {
	int		n;
	struct fab_dev	devs[FAB_MAX_DEVS];
};

int fab_topology_parse(FILE *fp, struct fab_topology *topo,
		       char *errbuf, size_t errlen);

/*
 * Resolve every target: its WWN (from "Target name:" or base name + id) and
 * its LUNs. A library gets the changer on LUN 0 and each drive on the LUN of
 * its drive slot, so LUN numbers depend on device.conf content, not on the
 * order daemons register or records appear. A standalone drive gets LUN 0.
 * There is no default base name: an IQN's naming authority must be a domain
 * its user owns (RFC 7143 section 4.2.7.4), which only the administrator
 * knows, so a target without "Target name:" needs "Base name:".
 *
 * An FC target gets its devices with TPG LUN = device.conf ID and mapped
 * LUN = LUN base + 0 for the changer or + drive slot. Refused: a drive of a
 * library, an Initiator devices ID that isn't the library or one of its
 * drives or that names a standalone drive's, and two records giving one
 * initiator the same mapped LUN on one port.
 */
int fab_plan(struct fab_conf *conf, const struct fab_topology *topo,
	     char *errbuf, size_t errlen);

/*
 * The target that presents device <id> with the same layout: its library,
 * or the drive itself when it is standalone. Sets t->id to that Library or
 * Drive ID and t->luns as fab_plan() does (t->wwn stays empty). Returns the
 * LUN initiators see for <id> (changer 0, a drive its Slot), or -1 with a
 * message in errbuf. iSCSI and tcm_loop also use it as the TPG lun_N index;
 * a fabric whose TPG LUN differs from the mapped LUN needs its own
 * function for the TPG side. mhvtl_tcmu_handler uses it
 * for its tcm_loop targets, so a library has the same LUNs on this host as
 * over iSCSI.
 */
int fab_device_lun(const struct fab_topology *topo, long id,
		   struct fab_target *t, char *errbuf, size_t errlen);

/* ---- TPG plans ---- */

/*
 * What one TPG should hold, compiled from every record naming it: an iSCSI
 * target record gives one plan; all FC target records naming a port give
 * that port's plan. apply reconciles a TPG against its plan as a whole, so
 * libraries sharing a port don't prune each other's LUNs and ACLs.
 */
struct fab_mapping {
	unsigned	mapped_lun;	/* acls/<name>/lun_<mapped_lun> */
	unsigned	tpg_lun;	/* -> lun/lun_<tpg_lun> */
};

struct fab_acl_plan {
	char			 name[FAB_NAME_MAX];
	const struct fab_auth	*auth;		/* iSCSI CHAP; NULL for FC */
	int			 n_maps;
	struct fab_mapping	 maps[FAB_MAX_TPG_LUNS];
};

enum fab_kind { FAB_KIND_ISCSI, FAB_KIND_FC };

struct fabric_ops;

struct fab_tpg_plan {
	enum fab_kind		 kind;
	/* iSCSI: fabric_iscsi; FC: NULL until the port's driver is known */
	const struct fabric_ops	*ops;
	char			 wwn_dir[FAB_NAME_MAX];	/* <fabric>/<wwn_dir> */
	const struct fab_target	*target;	/* iSCSI: its record */
	int			 n_luns;
	struct fab_lun		 luns[FAB_MAX_TPG_LUNS];	/* lun = TPG LUN */
	int			 n_acls;
	struct fab_acl_plan	*acls;
	/*
	 * FC, filled at apply: a degraded plan is left as it is and the run
	 * goes on (exit 4). driver_known: the port's driver could be read,
	 * so an owned target of another fabric for it is a leftover.
	 */
	int			 degraded;
	int			 link_down;	/* degraded by its link alone */
	int			 driver_known;
	char			 reason[256];
};

/* Plans are allocated: a shared FC plan can exceed FAB_MAX_LUNS */
struct fab_tpgs {
	int			 n;
	struct fab_tpg_plan	**plan;
};

/*
 * Compile a planned configuration (fab_plan()) into TPG plans: iSCSI
 * targets first, in record order, then FC ports in the order of the FC
 * record. (kind, wwn_dir) is unique across plans. 0, or -1 with errbuf.
 * fab_free_tpgs() frees them, also after a failure.
 */
int fab_compile_tpgs(const struct fab_conf *conf, struct fab_tpgs *tpgs,
		     char *errbuf, size_t errlen);
void fab_free_tpgs(struct fab_tpgs *tpgs);

/* ---- LIO configfs engine ---- */

/*
 * What differs between LIO fabrics (docs/design/iscsi-transport.md 3.1).
 * Everything else - LUNs, ACLs, mapped LUNs, waiting for backstores,
 * ownership and status - is shared.
 */
struct fabric_ops {
	const char	*name;		/* directory under target/, e.g. "iscsi" */
	/*
	 * Whether a configured target whose directory already exists is
	 * this tool's. iSCSI: yes, fabrics.conf chooses its names. FC: no,
	 * the WWN directory is a port and may hold another tool's target;
	 * there only a directory apply created, or one the state file lists,
	 * is this tool's to change and remove.
	 */
	int		own_existing;
	/*
	 * Whether wwn may name a target of this fabric in the state file;
	 * other lines of the fabric are dropped. Never true for "", names
	 * starting with '.' or names holding '/'.
	 */
	int		(*valid_wwn)(const char *wwn);
	/* FC: the PCI driver whose ports this fabric exports; NULL for iSCSI */
	const char	*driver;
	/* Create configured endpoints under tpg and remove others */
	int		(*apply_endpoints)(const char *tpg,
					   const struct fab_conf *conf);
	/* TPG attributes and parameters; on a re-run the TPG is enabled */
	int		(*apply_tpg)(const char *tpg,
				     const struct fab_tpg_plan *plan);
	/*
	 * Enable tpg, last: 0, or -1 with errno. NULL: write 1 unless it
	 * reads 1.
	 */
	int		(*enable_tpg)(const char *tpg);
	/* Per-ACL attributes and authentication */
	int		(*apply_acl)(const char *acl,
				     const struct fab_acl_plan *acl_plan);
	/* Write the endpoints of tpg as a JSON array value */
	void		(*status_endpoints)(FILE *out, const char *tpg);
	/*
	 * Whether the port wwn can be a target now: 0, or -1 with the reason
	 * the port is degraded, or 1 with the reason when only its link is
	 * down: then configfs still works, and apply still removes dropped
	 * ACLs whose session is gone. Reads sysfs only, so check works
	 * offline.
	 */
	int		(*check_port)(const char *wwn, char *reason, size_t len);
	/*
	 * Whether initiator acl has a session on the TPG tpg (a path): 1, 0,
	 * or -1 when that can't be told, which counts as a session.
	 */
	int		(*session_present)(const char *tpg, const char *acl);
	/*
	 * Unmap mapped LUNs mapped[0..n) of ACL acl in tpg: the fence that
	 * revokes access without waiting for sessions. Set, a removed ACL
	 * is fenced and its directory removed only once no session is seen,
	 * and remove leaves ACLs with sessions; NULL: removed at once (iSCSI).
	 */
	int		(*fence)(const char *tpg, const char *acl,
				 const unsigned *mapped, int n);
	/*
	 * remove: whether to write enable=0 to end the sessions before the
	 * ACLs go. NULL: never.
	 */
	int		(*disable_on_remove)(void);
	/* status: the fabric is experimental (FC; known kernel defects) */
	int		experimental;
	/*
	 * status: whether the demo mode attributes apply_tpg sets on tpg
	 * can be read back: "verified", "mismatch" or "unverifiable" (the
	 * kernel's attribute files don't reach the TPG). NULL: not reported.
	 */
	const char	*(*attr_state)(const char *tpg);
	/* status: FC-Tape enabled on the fabric's ports: 1, 0, -1 unknown */
	int		(*fc_tape)(void);
	/* status: a warning about the fabric on this host into buf, or 0 */
	int		(*status_warning)(char *buf, size_t len);
};

/*
 * The usual fence: unlink each mapped LUN's link and remove its directory.
 * The unlink disables the mapping in the kernel at once.
 */
int fab_fence_unmap(const char *tpg, const char *acl, const unsigned *mapped,
		    int n);

extern const struct fabric_ops fabric_iscsi;
/* QLogic tcm_qla2xxx, for ports bound to qla2xxx */
extern const struct fabric_ops fabric_qla2xxx;
/* Emulex efct, for ports bound to efct (driver_override); experimental */
extern const struct fabric_ops fabric_efct;

/*
 * The FC fabrics, NULL-terminated. An FC port is exported by the one whose
 * driver is bound to the port's PCI function.
 */
extern const struct fabric_ops *fab_fc_fabrics[FAB_MAX_FC_FABRICS + 1];

/* sysfs root, normally /sys, where FC ports are found; tests change it */
extern char sysfs_root[512];
/* debugfs root, normally /sys/kernel/debug: qla2xxx session lists */
extern char fab_debugfs_root[512];
/* Kernel release ("7.3.4-1-pve"); "" (the default): the running kernel's */
extern char fab_kernel_release[64];
/* Firmware directory, normally /lib/firmware: efct's update images */
extern char fab_firmware_root[512];
/*
 * Seconds apply waits for an FC port's link after enabling its target
 * (FAB_LINK_WAIT); a port whose link stays down is degraded
 */
#define FAB_LINK_WAIT		10
extern int fab_link_wait;

/*
 * The fc_host of FC port wwn: its name ("host7") in host, 0, or -1 when no
 * fc_host has that port name
 */
int fab_fc_host(const char *wwn, char *host, size_t len);

/* Read a sysfs or configfs file, trailing newlines dropped: 0, or -1 */
int fab_read(const char *path, char *buf, size_t len);
/* A qla2xxx module parameter (sysfs_root/module/qla2xxx): 0, or -1 */
int fab_qla_param(const char *name, char *v, size_t len);
/* The mode a per-host qlini_mode file at path selects: 0, or -1 */
int fab_qla_host_mode(const char *path, char *mode, size_t len);

/* ---- fc-prepare (usr/fabrics_prep.c) ---- */

/*
 * The qla2xxx ports fc-prepare --apply makes targets, one WWPN a line;
 * fc-target-mode reads it at boot (under fab_prep_root in tests)
 */
#define FAB_FC_TARGET_PORTS	"/etc/mhvtl/fc-target-ports"

/*
 * fc-target-mode (usr/fabrics_tmode.c): wait up to wait_ms for qla2xxx
 * and the ports of FAB_FC_TARGET_PORTS, then set each one's own
 * qlini_mode to disabled unless it is already, read it back and, when
 * the write resets the ISP, wait as long for the reset to end. Logs to
 * out. 0 every port is a target; 1 not.
 * fab_tmode_hook (tests) sees "wait", "written:<host>", "settle:<host>".
 */
int fab_fc_target_mode(FILE *out, int wait_ms);
extern void (*fab_tmode_hook)(const char *point);

/*
 * Root under which fc-prepare reads /etc/os-release, /lib/modules and
 * /proc/self/mounts; "" normally, tests change it
 */
extern char fab_prep_root[512];

/*
 * fc-prepare print mode: discover each of ports[0..n) (WWPNs as
 * fab_fc_wwn() writes them) - fc_host, PCI function, driver, PCI ID, SCSI
 * host and what sits behind it - and print on out, per driver and sorted
 * by WWPN, the commands that make it a target port. listed[0..n_listed)
 * are the ports of the FC record; qla2xxx ports not in ports stay
 * initiators (dual mode) whether listed or not. Executes and writes
 * nothing. 0 printed; 2 refused, nothing printed, the reason in errbuf
 * (a port without fc_host, or a link of its chain unreadable); -1 error.
 */
int fab_fc_prepare(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
		   const char (*listed)[FAB_WWN_MAX], int n_listed,
		   char *errbuf, size_t errlen);

/*
 * fc-prepare --apply: what fab_fc_prepare() prints, then write the files
 * it names and rebuild the initrd, in a transaction recorded in
 * <fab_prep_root>/var/lib/mhvtl/fc-prepare.txn. Refuses what it can't do
 * safely: a SCSI device, dm map, mount or FC-NVMe controller behind a port
 * it changes (behind an unlisted port only going to dual mode,
 * FAB_PREP_ACK_IN_USE_DUAL accepts it), a changed port whose use is
 * unknown (port_state not Online, no remote ports) unless its WWPN is in
 * ack[0..n_ack), an unknown initrd tool. Never touches the running
 * system otherwise. 0 installed (or nothing to install); 1 error, nothing
 * written; 2 refused; 5 rolled back; 6 rollback incomplete, the manual
 * steps printed.
 */
#define FAB_PREP_ACK_IN_USE_DUAL 1	/* accept use behind unlisted dual ports */
int fab_fc_prepare_apply(FILE *out, const char (*ports)[FAB_WWN_MAX], int n,
			 const char (*listed)[FAB_WWN_MAX], int n_listed,
			 const char (*ack)[FAB_WWN_MAX], int n_ack,
			 unsigned flags, char *errbuf, size_t errlen);
/*
 * fc-prepare --recover: finish an interrupted --apply by its manifest
 * phase, idempotently. 0 recovered (or nothing to recover); 1 error;
 * 2 another fc-prepare runs; 6 incomplete, the manual steps printed.
 */
int fab_fc_prepare_recover(FILE *out, char *errbuf, size_t errlen);

/*
 * Test hooks of fc-prepare --apply, never set by default.
 * fab_prep_kill_at: the boundary that raises SIGKILL (planned, backup:<n>,
 * backed-up, before-install:<n>, after-install:<n>, before-rebuild,
 * after-rebuild, rebuilt, recovering:<n>, torn:<label> between a manifest
 * write and its rename). fab_prep_fail_at: comma-separated failures to
 * inject (rename:<n>, restore:<n>, restore:initrd). fab_prep_initrd_cmd:
 * run instead of update-initramfs or dracut, with the same arguments; with
 * fab_prep_root set, --apply refuses without it. fab_prep_txn_id: a fixed
 * transaction id. fab_prep_hook: called at each boundary.
 */
extern char fab_prep_kill_at[64];
extern char fab_prep_fail_at[128];
extern char fab_prep_initrd_cmd[512];
extern char fab_prep_txn_id[64];
extern void (*fab_prep_hook)(const char *point);

/*
 * configfs root, normally /sys/kernel/config/target. Tests point it at a
 * plain directory; cfs_fake then makes writes create files and rmdir remove
 * the attribute files configfs would remove by itself.
 */
extern char cfs_root[512];
extern int cfs_fake;
/*
 * With cfs_fake, each configfs change (mkdir, write, symlink, unlink, rmdir)
 * is appended here, path relative to cfs_root, in the order it is made
 */
extern FILE *cfs_fake_log;

/*
 * Seconds fab_apply() waits for the handler to create the backstores; -1
 * (the default) means 3 s per LUN, at least 60 s.
 */
extern int fab_wait_seconds;

/*
 * fab_apply() refuses to remove or relink a LUN when that drops persistent
 * reservation registrations of an initiator still configured for the target;
 * set, it goes ahead and lists them on stderr.
 */
extern int fab_force;

/* State file listing the targets this tool created, for remove */
extern char fab_state_path[512];

/*
 * Seconds to wait for an FC initiator's session to end before its fenced
 * ACL is removed (FAB_FENCE_TIMEOUT); the ACL is kept when it doesn't.
 */
#define FAB_FENCE_TIMEOUT	30
extern int fab_fence_timeout;

/* apply: drop the fence marker of this port and ACL first ("" for none) */
extern char fab_force_clear_wwn[FAB_WWN_MAX];
extern char fab_force_clear_acl[FAB_NAME_MAX];

/*
 * fab_apply_all() returns 1 when it applied everything but degraded FC
 * ports (port not usable, or a TPG this tool doesn't own), listed in errbuf.
 *
 * fab_apply() applies conf's iSCSI target records through ops;
 * fab_apply_all() applies every TPG plan, each through its fabric, under one
 * persistent reservation check. 0, -1 on failure, -2 when refused (see
 * fab_force).
 */
int fab_apply(const struct fabric_ops *ops, const struct fab_conf *conf,
	      char *errbuf, size_t errlen);
int fab_apply_all(const struct fab_conf *conf, char *errbuf, size_t errlen);
int fab_remove(const struct fabric_ops *ops, const struct fab_conf *conf,
	       char *errbuf, size_t errlen);
void fab_status(FILE *out, const struct fabric_ops *ops,
		const struct fab_conf *conf);
/*
 * For check: list on out each FC mapping apply would remove or renumber
 * for an initiator still configured, and the persistent reservation
 * registrations that would drop with them (apply refuses those without
 * fab_force). 0, 1 when there are such registrations, -1 on error.
 */
int fab_check_fc(FILE *out, const struct fab_conf *conf);
/*
 * Every fabric: iSCSI as fab_remove() and fab_status(), plus FC ports.
 * fab_remove_all(): 0, -1 on failure, 1 when FC targets were kept with
 * the empty ACLs of initiators still logged in (backstores unlinked).
 */
int fab_remove_all(const struct fab_conf *conf, char *errbuf, size_t errlen);
/* Record the existing target of FC port wwpn as this tool's */
int fab_adopt(const struct fab_conf *conf, const char *wwpn, char *errbuf,
	      size_t errlen);
/*
 * Without FC records, fab_status() of iSCSI (schema 1). With any, one
 * object of schema 2: the iSCSI fields plus fc_targets, ports, fc_stale and
 * warnings (tests/fabrics-status.schema.json, mhvtl-fabrics(1)).
 */
void fab_status_all(FILE *out, const struct fab_conf *conf);

/* ---- nftables source address filter (usr/fabrics_nft.c) ---- */

/*
 * LIO has no per-initiator address ACL, so "Allowed network" is enforced
 * with an nftables table of its own. Its input chain accepts TCP to the
 * portal ports only from the allowed networks and drops the rest. nft is
 * run only when networks are configured, or to delete a table the state
 * file says an earlier apply loaded.
 */
#define FAB_NFT_TABLE		"mhvtl_fabrics"
/* Distinct ports the table may filter: configured plus still-live ones */
#define FAB_MAX_PORTS		(2 * FAB_MAX_PORTALS)

/* nft executable, looked up in PATH; tests point it at a fake */
extern char fab_nft_path[512];

/* The distinct ports of the portals (3260 without any Portal) */
int fab_ports(const struct fab_conf *conf, int *ports, int max);
/* Write the "nft -f" input that atomically replaces the table */
void fab_nft_ruleset(FILE *fp, const struct fab_conf *conf, const int *ports,
		     int n_ports);
/*
 * Load the table, writing the ruleset to a temporary file in dir. Returns
 * 0, -1, or -2 when nft cannot be executed (so nothing was loaded).
 */
int fab_firewall_load(const char *dir, const struct fab_conf *conf,
		      const int *ports, int n_ports, char *errbuf, size_t errlen);
/* Delete the table; 0 also when it does not exist */
int fab_firewall_remove(char *errbuf, size_t errlen);
/* 1 loaded, 0 absent, -1 nft could not tell */
int fab_firewall_loaded(void);

#endif /* _FABRICS_H_ */
