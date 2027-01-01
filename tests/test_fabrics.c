/*
 * test_fabrics — unit tests for mhvtl-fabrics (usr/fabrics_conf.c and
 * usr/fabrics_cfs.c): fabrics.conf parsing, the LUN plan from device.conf,
 * and apply / remove / status against a plain directory standing in for
 * /sys/kernel/config/target.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "acutest.h"
#include "fabrics.h"

static const char DEVICE_CONF[] =
	"VERSION: 5\n"
	"\n"
	"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
	" Vendor identification: STK\n"
	" NAA: 10:22:33:44:ab:00:00:00\n"
	"\n"
	"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n"
	" Library ID: 10 Slot: 01\n"
	"\n"
	"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n"
	" Library ID: 10 Slot: 02\n"
	"\n"
	"Library: 30 CHANNEL: 00 TARGET: 08 LUN: 00\n"
	"\n"
	"Drive: 31 CHANNEL: 00 TARGET: 09 LUN: 00\n"
	" Library ID: 30 Slot: 04\n"
	"\n"
	"Drive: 50 CHANNEL: 00 TARGET: 10 LUN: 00\n"
	" Vendor identification: IBM\n";

static FILE *mem(const char *s)
{
	return fmemopen((void *)s, strlen(s), "r");
}

static int parse(const char *s, struct fab_conf *c, char *err, size_t len)
{
	FILE	*fp = mem(s);
	int	 r = fab_conf_parse(fp, c, err, len);

	fclose(fp);
	return r;
}

/* Parse fabrics.conf text and plan it against DEVICE_CONF */
static int plan(const char *s, struct fab_conf *c, char *err, size_t len)
{
	static struct fab_topology topo;
	FILE *fp;

	if (parse(s, c, err, len))
		return -1;
	fp = mem(DEVICE_CONF);
	TEST_ASSERT(fab_topology_parse(fp, &topo, err, len) == 0);
	fclose(fp);
	return fab_plan(c, &topo, err, len);
}

/* The prefix the shipped fabrics.conf.sample uses: LIO's targetcli default */
#define BASE "iqn.2003-01.org.linux-iscsi.host-a:mhvtl"
#define W10 BASE ".lib10"
#define W30 BASE ".lib30"

static struct fab_conf conf;
static char err[4096];

void test_parse_full(void)
{
	const char *s =
		"VERSION: 1\n"
		"# comment\n"
		"iSCSI:\n"
		" Portal: 192.0.2.10:3261\n"
		" Portal: [2001:db8::1]\n"
		" Base name: iqn.2024-01.com.example:vtl\n"
		"\n"
		"iSCSI target: 10\n"
		" Initiator name: iqn.2024-01.com.example:pbs1   # PBS\n"
		" Initiator name: iqn.2024-01.com.example:pbs2\n"
		" CHAP name: pbs\n"
		" CHAP secret: abcdefghijkl#x\n"
		" Mutual CHAP name: vtl\n"
		" Mutual CHAP secret: mnopqrstuvwx\n";

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.iscsi);
	TEST_CHECK(conf.n_portals == 2);
	TEST_CHECK(!strcmp(conf.portals[0].addr, "192.0.2.10") &&
		   conf.portals[0].port == 3261 && !conf.portals[0].ipv6);
	TEST_CHECK(!strcmp(conf.portals[1].addr, "2001:db8::1") &&
		   conf.portals[1].port == 3260 && conf.portals[1].ipv6);
	TEST_CHECK(!strcmp(conf.base_name, "iqn.2024-01.com.example:vtl"));
	TEST_CHECK(conf.n_targets == 1 && conf.targets[0].id == 10);
	TEST_CHECK(conf.targets[0].n_initiators == 2);
	TEST_CHECK(!strcmp(conf.targets[0].initiators[0],
			   "iqn.2024-01.com.example:pbs1"));
	/* '#' without a blank before it is part of the value */
	TEST_CHECK(!strcmp(conf.targets[0].auth.secret, "abcdefghijkl#x"));
	TEST_CHECK(!strcmp(conf.targets[0].auth.mutual_name, "vtl"));
	TEST_CHECK(conf.has_secret);
}

void test_parse_field_names_are_loose(void)
{
	/* Field names ignore case and runs of blanks, values keep case */
	const char *s =
		"iscsi:\n"
		"\tportal:\t192.0.2.1\n"
		"ISCSI   TARGET: 10\n"
		"  initiator   NAME: iqn.2024-01.com.example:a\n"
		"  chap name: PBS\n"
		"  chap secret: Secret123456\n";

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.targets[0].n_initiators == 1);
	TEST_CHECK(!strcmp(conf.targets[0].auth.name, "PBS"));
	TEST_CHECK(!strcmp(conf.targets[0].auth.secret, "Secret123456"));
}

static void expect_error(const char *s, const char *what)
{
	TEST_CHECK_(parse(s, &conf, err, sizeof(err)) != 0,
		    "should fail: %s", what);
	TEST_MSG("error was: %s", err);
}

void test_parse_errors(void)
{
	expect_error("iSCSI:\n Portl: 1.2.3.4\n", "typo in field");
	expect_error("iSCSI:\niSCSI target: 10\n Initator name: iqn.2024-01.x:y\n",
		     "typo in initiator field");
	expect_error("SAS:\n", "unknown record");
	expect_error("iSCSI:\n Portal: 1.2.3.4:0\n", "port 0");
	expect_error("iSCSI:\n Portal: 1.2.3.4:70000\n", "port too large");
	expect_error("iSCSI:\n Portal: host.example:3260\n", "host name portal");
	expect_error("iSCSI:\n Portal: 2001:db8::1\n", "IPv6 without brackets");
	expect_error("iSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n",
		     "target without iSCSI record");
	expect_error("iSCSI:\niSCSI target: x\n", "non numeric id");
	expect_error("iSCSI:\niSCSI target: 10\niSCSI target: 10\n",
		     "duplicate target");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: IQN.2024-01.x:y\n",
		     "upper case iSCSI name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x/../y\n",
		     "slash in iSCSI name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " Initiator name: iqn.2024-01.x:y\n", "duplicate initiator");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n",
		     "CHAP name without secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP secret: a b\n",
		     "blank in secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: NULLuser\n CHAP secret: abcdefghijkl\n",
		     "NULL prefix clears the value in LIO");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijkl\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: abcdefghijkl\n",
		     "same secret both directions");
	expect_error("iSCSI:\niSCSI target: 10\n Mutual CHAP name: b\n"
		     " Mutual CHAP secret: abcdefghijkl\n", "mutual without CHAP");
	expect_error("VERSION: 2\n", "future version");
	expect_error(" Portal: 1.2.3.4\n", "field outside a record");
	expect_error("iSCSI:\n Portal 1.2.3.4\n", "no colon");
	expect_error("iSCSI:\n Portal: 1.2.3.4\n Portal: 1.2.3.4:3260\n",
		     "same portal twice");
	expect_error("iSCSI:\n Portal: 0.0.0.0\n Portal: 192.0.2.1\n",
		     "wildcard and specific address on one port");
	expect_error("iSCSI:\n Portal: [2001:db8::1]\n Portal: [::]:3260\n",
		     "IPv6 wildcard and specific address on one port");
	expect_error("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " Demo mode: no\n", "Multiple conflicting demo modes");
	expect_error("iSCSI:\niSCSI target: 10\n Demo mode: no\n"
		     " Demo mode: yes\n", "Multiple conflicting demo modes (reversed)");
	/* Portal addresses are canonical: other spellings of the same one */
	expect_error("iSCSI:\n Portal: [2001:db8::1]\n Portal: [0:0:0:0:0:0:0:0]\n",
		     "[0:0:0:0:0:0:0:0] is the IPv6 wildcard");
	expect_error("iSCSI:\n Portal: [2001:DB8::1]\n Portal: [2001:db8:0::1]\n",
		     "same IPv6 portal spelled twice");
	expect_error("iSCSI:\n Portal: [::ffff:192.0.2.1]\n", "IPv4-mapped portal");
}

void test_iscsi_names(void)
{
	static const char *good[] = {
		"iqn.2024-01.com.example",
		"iqn.2024-01.com.example:pbs1",
		"iqn.1994-05.com.redhat:5c6e2e6c8ba6",
		"iqn.2004-10.com.ubuntu:01:abcdef:x.y-z",
		"iqn.1991-05.com.microsoft:host.domain",
		"iqn.2024-12.x",
		"eui.02004567a425678d",
		"naa.52004567ba64678d",
		"naa.62004567ba64678d0123456789abcdef",
	};
	static const char *bad[] = {
		"iqn.x",
		"iqn.2024.com.example",			/* no month */
		"iqn.2024-1.com.example",
		"iqn.2024-00.com.example",
		"iqn.2024-13.com.example",
		"iqn.2024-01",				/* no naming authority */
		"iqn.2024-01.",
		"iqn.2024-01:x",
		"iqn.2024-01.com..example",
		"iqn.2024-01.com.example.:x",
		"iqn.2024-01.-com.example",
		"iqn.2024-01.com-.example",
		"iqn.2024-01.com.example:a/b",
		"iqn.2024-01.com.Example",		/* upper case is not folded */
		"IQN.2024-01.com.example",
		"eui.02004567A425678D",
		"eui.02004567a425678",			/* 15 digits */
		"eui.02004567a425678d0",
		"eui.02004567a425678g",
		"eui.02004567a425678d.lib10",
		"naa.52004567ba64678d01",		/* neither 16 nor 32 */
		"naa.",
		"iqm.2024-01.com.example",
		"",
	};
	char	long_name[FAB_NAME_MAX + 1];
	size_t	i;

	for (i = 0; i < sizeof(good) / sizeof(good[0]); i++)
		TEST_CHECK_(fab_valid_iscsi_name(good[i]), "valid: %s", good[i]);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		TEST_CHECK_(!fab_valid_iscsi_name(bad[i]), "invalid: %s", bad[i]);

	/* RFC 7143 section 4.2.7.1: up to 223 bytes */
	memset(long_name, 'a', sizeof(long_name));
	memcpy(long_name, "iqn.2024-01.com.example:", 24);
	long_name[223] = '\0';
	TEST_CHECK(fab_valid_iscsi_name(long_name));
	long_name[223] = 'a';
	long_name[224] = '\0';
	TEST_CHECK(!fab_valid_iscsi_name(long_name));
}

void test_base_name_must_be_iqn(void)
{
	/* .lib<ID> cannot be appended to a fixed-length eui. or naa. name */
	expect_error("iSCSI:\n Base name: eui.02004567a425678d\n", "eui. base name");
	TEST_CHECK_(strstr(err, "iqn.") != NULL, "error: %s", err);
	expect_error("iSCSI:\n Base name: naa.52004567ba64678d\n", "naa. base name");
	expect_error("iSCSI:\n Base name: iqn.2024.example\n", "malformed iqn.");
	/* eui. and naa. stay valid as explicit names */
	TEST_CHECK_(parse("iSCSI:\niSCSI target: 10\n"
			  " Target name: naa.52004567ba64678d\n"
			  " Initiator name: eui.02004567a425678d\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Target name: eui.xyz\n",
		     "malformed eui. target name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-13.x:y\n",
		     "invalid month in initiator name");
}

void test_parse_portals_that_coexist(void)
{
	const char *s =
		"iSCSI:\n"
		" Portal: 0.0.0.0:3260\n"
		" Portal: 192.0.2.1:3261\n"
		" Portal: [2001:db8::1]:3260\n";

	TEST_CHECK_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.n_portals == 3);
}

void test_parse_allowed_networks(void)
{
	const char *s =
		"iSCSI:\n"
		" Portal: [::0]\n"
		" Allowed network: 192.0.2.0/24\n"
		" allowed   NETWORK: 2001:DB8::/32\n"
		" Allowed network: 192.0.2.7\n";
	char	big[2048];
	int	i, n;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!strcmp(conf.portals[0].addr, "::"));
	TEST_CHECK(conf.n_networks == 3);
	TEST_CHECK(!strcmp(conf.networks[0].addr, "192.0.2.0") &&
		   conf.networks[0].prefix == 24 && !conf.networks[0].ipv6);
	TEST_CHECK(!strcmp(conf.networks[1].addr, "2001:db8::") &&
		   conf.networks[1].prefix == 32 && conf.networks[1].ipv6);
	/* A bare address is one host */
	TEST_CHECK(!strcmp(conf.networks[2].addr, "192.0.2.7") &&
		   conf.networks[2].prefix == 32);

	expect_error("iSCSI:\n Allowed network: 192.0.2.0/33\n", "prefix too long");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/4294967320\n",
		     "prefix wrapping to 24 as int");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/\n", "empty prefix");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/2x\n", "junk in prefix");
	expect_error("iSCSI:\n Allowed network: 2001:db8::/-1\n", "negative prefix");
	expect_error("iSCSI:\n Allowed network: storage.example\n", "host name");
	expect_error("iSCSI:\n Allowed network: 192.0.2.1/24\n", "host bits");
	expect_error("iSCSI:\n Allowed network: ::ffff:192.0.2.0/120\n",
		     "IPv4-mapped network");
	expect_error("iSCSI:\n Allowed network: 2001:db8::/32\n"
		     " Allowed network: 2001:DB8:0::/32\n", "duplicate");
	n = snprintf(big, sizeof(big), "iSCSI:\n");
	for (i = 0; i <= FAB_MAX_NETWORKS; i++)
		n += snprintf(big + n, sizeof(big) - n,
			      " Allowed network: 10.0.%d.0/24\n", i);
	expect_error(big, "too many networks");
}

void test_nft_ruleset(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	int	 ports[FAB_MAX_PORTS], n;
	FILE	*fp;

	TEST_ASSERT(parse("iSCSI:\n Portal: 192.0.2.10\n Portal: [::]:3261\n"
			  " Portal: 198.51.100.1:3261\n"
			  " Allowed network: 192.0.2.0/24\n"
			  " Allowed network: 198.51.100.7\n",
			  &conf, err, sizeof(err)) == 0);
	n = fab_ports(&conf, ports, FAB_MAX_PORTS);
	fp = open_memstream(&buf, &len);
	fab_nft_ruleset(fp, &conf, ports, n);
	fclose(fp);
	TEST_CHECK_(!strcmp(buf,
		"add table inet mhvtl_fabrics\n"
		"delete table inet mhvtl_fabrics\n"
		"table inet mhvtl_fabrics {\n"
		"\tset ports {\n\t\ttype inet_service\n\t\telements = { 3260, 3261 }\n\t}\n"
		"\tset allowed4 {\n\t\ttype ipv4_addr\n\t\tflags interval\n"
		"\t\telements = { 192.0.2.0/24, 198.51.100.7/32 }\n\t}\n"
		"\tset allowed6 {\n\t\ttype ipv6_addr\n\t\tflags interval\n\t}\n"
		"\tchain input {\n"
		"\t\ttype filter hook input priority 0; policy accept;\n"
		"\t\tiifname \"lo\" accept\n"
		"\t\ttcp dport @ports ip saddr @allowed4 accept\n"
		"\t\ttcp dport @ports ip6 saddr @allowed6 accept\n"
		"\t\ttcp dport @ports drop\n"
		"\t}\n}\n"), "%s", buf);
	free(buf);
}

void test_secret_never_in_error(void)
{
	TEST_CHECK(parse("iSCSI:\niSCSI target: 10\n CHAP secret: hunter2 x\n",
			 &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "hunter2") == NULL, "error leaks secret: %s", err);
}

void test_chap_secret_length(void)
{
	char	buf[1024], secret[FAB_SECRET_MAX + 1];

	/* RFC 7143 section 9.2.1: 96 bits, 12 octets, or more */
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijk\n",
		     "11-octet CHAP secret");
	TEST_CHECK_(strstr(err, "abcdefghijk") == NULL, "error leaks secret: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijkl\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: mnopqrstuvw\n",
		     "11-octet mutual CHAP secret");

	/* LIO stores at most 255 bytes (MAX_PASS_LEN 256 with the NUL) */
	memset(secret, 'x', sizeof(secret));
	secret[FAB_SECRET_MAX - 1] = '\0';
	snprintf(buf, sizeof(buf),
		 "iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: %s\n", secret);
	TEST_CHECK_(parse(buf, &conf, err, sizeof(err)) == 0, "%s", err);
	secret[FAB_SECRET_MAX - 1] = 'x';
	secret[FAB_SECRET_MAX] = '\0';
	snprintf(buf, sizeof(buf),
		 "iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: %s\n", secret);
	expect_error(buf, "256-octet CHAP secret");
}

void test_chap_secret_one_direction(void)
{
	/* RFC 7143 section 9.2.1: never one secret for both directions,
	 * also across records */
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n CHAP name: b\n CHAP secret: 0123456789abcdef\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: abcdefghijklmnop\n",
		     "CHAP secret of one record is the mutual secret of another");
	TEST_CHECK_(strstr(err, "abcdefghijklmnop") == NULL, "error leaks secret: %s", err);
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: 0123456789abcdef\n"
		     "iSCSI target: 30\n CHAP name: b\n CHAP secret: 0123456789abcdef\n",
		     "mutual secret of one record is the CHAP secret of a later one");
	/* The same secret in the same direction is allowed (with a warning) */
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
			  "iSCSI target: 30\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
}

/* fab_conf_warn() output for a configuration that parses */
static char *warnings(const char *s)
{
	static char	 out[4096];
	char		*buf = NULL;
	size_t		 len = 0;
	FILE		*fp;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	fp = open_memstream(&buf, &len);
	fab_conf_warn(&conf, fp, "f.conf");
	fclose(fp);
	snprintf(out, sizeof(out), "%s", buf);
	free(buf);
	return out;
}

void test_warn_short_secret(void)
{
	char *w;

	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmno\n");
	TEST_CHECK_(strstr(w, "target 10: CHAP secret shorter than 16 octets") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "IPsec") != NULL, "warnings: %s", w);
	TEST_CHECK_(strstr(w, "abcdefghijklmno") == NULL, "warning leaks secret");
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: 0123456789abcde\n");
	TEST_CHECK_(strstr(w, "shorter than 16") != NULL, "mutual: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "shorter") == NULL, "16 octets: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmno\n");
	TEST_CHECK_(strstr(w, "target 10, initiator iqn.2024-01.x:y: CHAP secret shorter") != NULL,
		    "initiator: %s", w);
	/* No initiator falls back to the record's short secret */
	w = warnings("iSCSI:\niSCSI target: 10\n CHAP name: r\n CHAP secret: abcdefghijklm\n"
		     " Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "shorter") == NULL, "unused record secret: %s", w);
	/* Demo mode authenticates unlisted initiators with it */
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " CHAP name: r\n CHAP secret: abcdefghijklm\n"
		     " Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "target 10: CHAP secret shorter") != NULL,
		    "demo mode record secret: %s", w);
}

/* A family with portals but no Allowed network gets only local connections */
void test_warn_allowed_network(void)
{
	char *w;

	w = warnings("iSCSI:\n Portal: 192.0.2.10\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "f.conf: no IPv4 Allowed network") != NULL, "v4 portal: %s", w);
	w = warnings("iSCSI:\n Portal: [2001:db8::1]\n Allowed network: 192.0.2.0/24\n");
	TEST_CHECK_(strstr(w, "no IPv6 Allowed network") != NULL, "v6 portal: %s", w);
	/* [::] takes IPv4 too */
	w = warnings("iSCSI:\n Portal: [::]\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "no IPv4 Allowed network") != NULL, "[::] portal: %s", w);
	/* No Portal line: the default portal is IPv4 */
	w = warnings("iSCSI:\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "no IPv4 Allowed network") != NULL, "default portal: %s", w);
	w = warnings("iSCSI:\n Portal: 192.0.2.10\n Portal: [2001:db8::1]\n"
		     " Allowed network: 192.0.2.0/24\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "Allowed network") == NULL, "both families: %s", w);
	/* Without any Allowed network nothing is filtered */
	w = warnings("iSCSI:\n Portal: 192.0.2.10\n");
	TEST_CHECK_(strstr(w, "Allowed network") == NULL, "no filter: %s", w);
}

void test_per_initiator_chap(void)
{
	const char *s =
		"iSCSI:\n"
		"iSCSI target: 10\n"
		" CHAP name: shared\n"
		" CHAP secret: abcdefghijklmnop\n"
		" Initiator name: iqn.2024-01.com.example:a\n"
		"  Initiator CHAP name: a\n"
		"  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: tttttttttttttttt\n"
		" Initiator name: iqn.2024-01.com.example:b\n"
		" Initiator name: iqn.2024-01.com.example:c\n"
		"  initiator chap NAME: c\n"
		"  Initiator CHAP secret: cccccccccccccccc\n";
	const struct fab_target *t;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	t = &conf.targets[0];
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 0)->name, "a"));
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 0)->mutual_secret, "tttttttttttttttt"));
	/* No lines of its own: the record's */
	TEST_CHECK(fab_initiator_auth(t, 1) == &t->auth);
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 1)->name, "shared"));
	/* Own lines replace the record's completely, mutual CHAP included */
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 2)->secret, "cccccccccccccccc"));
	TEST_CHECK(!fab_initiator_auth(t, 2)->mutual_name[0]);

	/* Only per-initiator CHAP: still a secret, still CHAP */
	TEST_CHECK_(parse("iSCSI:\niSCSI target: 10\n"
			  " Initiator name: iqn.2024-01.com.example:a\n"
			  "  Initiator CHAP name: a\n"
			  "  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.has_secret);
}

void test_per_initiator_chap_errors(void)
{
	expect_error("iSCSI:\niSCSI target: 10\n Initiator CHAP name: a\n"
		     " Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "initiator CHAP before any Initiator name");
	TEST_CHECK_(strstr(err, "Initiator name line") != NULL, "error: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP name: a\n", "initiator CHAP name without secret");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP secret: aaaaaaaaaaa\n", "short initiator secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     " Initiator mutual CHAP name: t\n"
		     " Initiator mutual CHAP secret: tttttttttttttttt\n",
		     "initiator mutual CHAP without CHAP");
	TEST_CHECK_(strstr(err, "replace the record's") != NULL, "error: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP nme: a\n", "typo in initiator CHAP field");
	TEST_CHECK_(strstr(err, "unknown") != NULL, "error: %s", err);
	/* LIO enables authentication per TPG: all initiators or none */
	expect_error("iSCSI:\niSCSI target: 10\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     " Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n"
		     "  Initiator CHAP secret: bbbbbbbbbbbbbbbb\n",
		     "one initiator with CHAP, one without");
	TEST_CHECK_(strstr(err, "iqn.2024-01.x:b has CHAP and iqn.2024-01.x:a has none") != NULL,
		    "error: %s", err);
	/* RFC 7143 section 9.2.1 across initiators and records */
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n  Initiator CHAP secret: bbbbbbbbbbbbbbbb\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "initiator CHAP secret is another initiator's mutual secret");
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:b\n",
		     "initiator mutual secret is the record's CHAP secret");
	/* Record lines every initiator overrides are not checked against */
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
			  " Initiator name: iqn.2024-01.x:a\n"
			  "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
			  "  Initiator mutual CHAP name: t\n"
			  "  Initiator mutual CHAP secret: rrrrrrrrrrrrrrrr\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
}

/* LIO authenticates demo mode (dynamic) sessions with the TPG's auth/ */
void test_demo_mode_chap(void)
{
	char *w;

	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Demo mode: yes\n"
		     " CHAP name: r\n CHAP secret: rrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: rrrrrrrrrrrr\n",
		     "demo mode record secret is an initiator's mutual secret");
	TEST_CHECK_(strstr(err, "one secret must not authenticate both") != NULL,
		    "error: %s", err);
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Demo mode: yes\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "demo mode, initiator CHAP, no record CHAP");
	TEST_CHECK_(strstr(err, "line 2: target 10: demo mode with CHAP needs the record's CHAP") != NULL,
		    "error: %s", err);
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n Demo mode: yes\n"
			  " CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
			  " Initiator name: iqn.2024-01.x:a\n"
			  "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
			  " Initiator name: iqn.2024-01.x:b\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(fab_target_chap(&conf.targets[0]));
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " Initiator name: iqn.2024-01.x:y\n");
	TEST_CHECK(!fab_target_chap(&conf.targets[0]));
	TEST_CHECK_(strstr(w, "target 10 has no CHAP") != NULL, "warnings: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n");
	TEST_CHECK_(strstr(w, "CHAP") == NULL, "warnings: %s", w);
}

void test_warn_no_chap(void)
{
	char *w;

	/* RFC 7143 section 9: no security is a SHOULD NOT */
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "iSCSI target: 30\n");
	TEST_CHECK_(strstr(w, "target 10 has no CHAP") != NULL, "warnings: %s", w);
	/* A record without initiators exports nothing: no warning */
	TEST_CHECK_(strstr(w, "target 30") == NULL, "warnings: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "no CHAP") == NULL, "warnings: %s", w);
}

void test_warn_shared_secret(void)
{
	char *w;

	/* A record's CHAP applies to all its initiators */
	w = warnings("iSCSI:\niSCSI target: 10\n"
		     " Initiator name: iqn.2024-01.x:a\n Initiator name: iqn.2024-01.x:b\n"
		     " CHAP name: s\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: 0123456789abcdef\n");
	TEST_CHECK_(strstr(w, "iqn.2024-01.x:a and iqn.2024-01.x:b (target 10) share a CHAP secret") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "share a mutual CHAP secret") != NULL, "warnings: %s", w);
	TEST_CHECK_(strstr(w, "abcdefghijklmnop") == NULL, "warning leaks secret");

	/* Across records, between per-initiator secrets, reported once */
	w = warnings("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     " Initiator name: iqn.2024-01.x:c\n"
		     "  Initiator CHAP name: c\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "iqn.2024-01.x:a and iqn.2024-01.x:b (target 30) share") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "x:b and") == NULL, "reported twice: %s", w);

	/* One initiator, one secret, several targets: allowed by 9.2.1 */
	w = warnings("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "share") == NULL, "warnings: %s", w);
}

void test_plan_library(void)
{
	const char *s =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n"
		"iSCSI target: 30\n"
		" Target name: iqn.2024-01.com.example:custom\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n"
		"iSCSI target: 50\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n";
	struct fab_target *t;

	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);

	t = &conf.targets[0];
	TEST_CHECK_(!strcmp(t->wwn, W10), "wwn %s", t->wwn);
	TEST_CHECK(t->n_luns == 3);
	TEST_CHECK(t->luns[0].lun == 0 && !strcmp(t->luns[0].backstore, "lib10"));
	TEST_CHECK(t->luns[1].lun == 1 && !strcmp(t->luns[1].backstore, "tape11"));
	TEST_CHECK(t->luns[2].lun == 2 && !strcmp(t->luns[2].backstore, "tape12"));

	/* LUN follows the drive slot, not the record order */
	t = &conf.targets[1];
	TEST_CHECK(!strcmp(t->wwn, "iqn.2024-01.com.example:custom"));
	TEST_CHECK(t->n_luns == 2 && t->luns[1].lun == 4 &&
		   !strcmp(t->luns[1].backstore, "tape31"));

	/* Standalone drive: LUN 0 */
	t = &conf.targets[2];
	TEST_CHECK(!strcmp(t->wwn, BASE ".tape50"));
	TEST_CHECK(t->n_luns == 1 && t->luns[0].lun == 0 &&
		   !strcmp(t->luns[0].backstore, "tape50"));
}

void test_plan_errors(void)
{
	TEST_CHECK(plan("iSCSI:\niSCSI target: 99\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* A drive inside a library is exported with its library */
	TEST_CHECK(plan("iSCSI:\niSCSI target: 11\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* Two targets ending up with the same name */
	TEST_CHECK(plan("iSCSI:\n Base name: " BASE "\niSCSI target: 10\n"
			"iSCSI target: 30\n Target name: " W10 "\n",
			&conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* ... also when the later one is a standalone drive */
	TEST_CHECK(plan("iSCSI:\n Base name: " BASE "\n"
			"iSCSI target: 10\n Target name: " BASE ".tape50\n"
			"iSCSI target: 50\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
}

void test_plan_base_name_required(void)
{
	/* No default: the naming authority is the administrator's domain */
	TEST_CHECK(plan("iSCSI:\niSCSI target: 10\n", &conf, err, sizeof(err)));
	TEST_CHECK_(strstr(err, "Base name") != NULL, "error: %s", err);
	/* Not needed when every target is named */
	TEST_CHECK_(plan("iSCSI:\niSCSI target: 10\n Target name: " W10 "\n",
			 &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!strcmp(conf.targets[0].wwn, W10));
}

/* mhvtl_tcmu_handler's tcm_loop layout: the same LUNs, found per device */
void test_device_lun(void)
{
	static const char dup[] =
		"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
		"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n"
		" Library ID: 10 Slot: 01\n"
		"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n"
		" Library ID: 10 Slot: 01\n"
		"Drive: 13 CHANNEL: 00 TARGET: 03 LUN: 00\n"
		" Library ID: 20 Slot: 01\n"
		"Library: 30 CHANNEL: 00 TARGET: 08 LUN: 00\n"
		"Drive: 31 CHANNEL: 00 TARGET: 09 LUN: 00\n"
		" Library ID: 30 Slot: 04\n";
	static struct fab_topology topo;
	static struct fab_target t;
	struct {
		long	id, target;
		int	lun;
	} ok[] = {
		{ 10, 10, 0 }, { 11, 10, 1 }, { 12, 10, 2 },
		{ 30, 30, 0 }, { 31, 30, 4 },	/* LUN = Slot */
		{ 50, 50, 0 },			/* standalone drive */
	};
	FILE	*fp = mem(DEVICE_CONF);
	size_t	 i;

	TEST_ASSERT(fab_topology_parse(fp, &topo, err, sizeof(err)) == 0);
	fclose(fp);
	for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		int lun = fab_device_lun(&topo, ok[i].id, &t, err, sizeof(err));

		TEST_CHECK_(lun == ok[i].lun && t.id == ok[i].target,
			    "device %ld: LUN %d of target %ld (%s)", ok[i].id,
			    lun, t.id, lun < 0 ? err : "");
	}
	TEST_CHECK(fab_device_lun(&topo, 30, &t, err, sizeof(err)) == 0 &&
		   t.n_luns == 2 && t.luns[1].lun == 4 &&
		   !strcmp(t.luns[1].backstore, "tape31"));
	TEST_CHECK(fab_device_lun(&topo, 99, &t, err, sizeof(err)) < 0);
	TEST_MSG("%s", err);

	fp = mem(dup);
	TEST_ASSERT(fab_topology_parse(fp, &topo, err, sizeof(err)) == 0);
	fclose(fp);
	/* Two drives in one slot: that library fails, others do not */
	TEST_CHECK(fab_device_lun(&topo, 11, &t, err, sizeof(err)) < 0);
	TEST_CHECK_(strstr(err, "LUN 1") != NULL, "error: %s", err);
	TEST_CHECK(fab_device_lun(&topo, 31, &t, err, sizeof(err)) == 4);
	/* A drive whose library is not in device.conf */
	TEST_CHECK(fab_device_lun(&topo, 13, &t, err, sizeof(err)) < 0);
	TEST_MSG("%s", err);
}

/* ---- configfs engine against a fake tree ---- */

static char root[256], state[300];

/*
 * Stands in for nft: logs its arguments, and the ruleset of -f, to nft.log.
 * Exits with the number in nft.rc (default 0); when that is not 0 it prints
 * the kernel's "does not exist" error, as nft does for a missing table.
 */
static void fake_nft(void)
{
	char	p[512];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/nft", root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp,
		"#!/bin/sh\n"
		"d=%s\n"
		"echo \"ARGS $*\" >> $d/nft.log\n"
		"[ \"$1\" = -f ] && cat \"$2\" >> $d/nft.log\n"
		"rc=$(cat $d/nft.rc 2>/dev/null || echo 0)\n"
		"[ $rc = 0 ] || echo 'Error: No such file or directory' >&2\n"
		"exit $rc\n", root);
	fclose(fp);
	chmod(p, 0755);
	snprintf(fab_nft_path, sizeof(fab_nft_path), "%s", p);
}

static void set_nft_rc(const char *rc)
{
	char	p[512];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/nft.rc", root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs(rc, fp);
	fclose(fp);
}

/* nft.log, emptied after reading */
static char *nft_log(void)
{
	static char	log[16384];
	char		p[512];
	FILE		*fp;
	size_t		n = 0;

	snprintf(p, sizeof(p), "%s/nft.log", root);
	fp = fopen(p, "r");
	if (fp) {
		n = fread(log, 1, sizeof(log) - 1, fp);
		fclose(fp);
		unlink(p);
	}
	log[n] = '\0';
	return log;
}

static void fake_setup(void)
{
	const char *bs[] = { "lib10", "tape11", "tape12", "lib30", "tape31" };
	char p[512];
	size_t i;

	snprintf(root, sizeof(root), "/tmp/mhvtl-fabrics-XXXXXX");
	TEST_ASSERT(mkdtemp(root) != NULL);
	snprintf(state, sizeof(state), "%s/state", root);
	snprintf(cfs_root, sizeof(cfs_root), "%s/target", root);
	snprintf(fab_state_path, sizeof(fab_state_path), "%s", state);
	cfs_fake = 1;
	fab_wait_seconds = 0;
	fake_nft();

	/* The handler's backstores, enabled */
	for (i = 0; i < sizeof(bs) / sizeof(bs[0]); i++) {
		FILE *fp;

		snprintf(p, sizeof(p), "%s/target", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s", root, bs[i]);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s/enable", root, bs[i]);
		fp = fopen(p, "w");
		fputs("1\n", fp);
		fclose(fp);
	}
}

static void fake_teardown(void)
{
	char cmd[300];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	(void)!system(cmd);
}

static int exists(const char *fmt, const char *a, const char *b)
{
	char		p[1024], q[512];
	struct stat	st;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	return lstat(p, &st) == 0;
}

static char *read_file(const char *fmt, const char *a, const char *b)
{
	static char	v[256];
	char		p[1024], q[512];
	FILE		*fp;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	v[0] = '\0';
	fp = fopen(p, "r");
	if (fp) {
		if (!fgets(v, sizeof(v), fp))
			v[0] = '\0';
		fclose(fp);
	}
	return v;
}

#define DATAOUT	"iscsi/%s/tpgt_1/acls/%s/attrib/dataout_timeout"

/* Session parameters apply_tpg sets for tape on every target */
static void check_tape_params(const char *wwn)
{
	static const struct {
		const char *param, *val;
	} want[] = {
		{ "InitialR2T", "No" },
		{ "ImmediateData", "Yes" },
		{ "FirstBurstLength", "262144" },
		{ "MaxBurstLength", "1048576" },
		{ "MaxRecvDataSegmentLength", "262144" },
		{ "MaxXmitDataSegmentLength", "262144" },
	};
	size_t	i;

	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		TEST_CHECK_(!strcmp(read_file("iscsi/%s/tpgt_1/param/%s", wwn,
					      want[i].param), want[i].val),
			    "%s %s", wwn, want[i].param);
}

#define I1  "iqn.2024-01.com.example:pbs1"
#define I2  "iqn.2024-01.com.example:pbs2"

static const char CONF_TWO[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
	" Initiator name: " I1 "\n"
	" Initiator name: " I2 "\n"
	" CHAP name: pbs\n"
	" CHAP secret: abcdefghijkl\n"
	"iSCSI target: 30\n"
	" Initiator name: " I1 "\n";

void test_apply_builds_tree(void)
{
	fake_setup();
	TEST_ASSERT_(plan(CONF_TWO, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_0/lib10%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/enable%s", W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I1), "abcdefghijkl"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid_mutual",
				     W10, I1), "NULL"));
	check_tape_params(W10);
	check_tape_params(W30);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I2), "30"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W30, ""), "None"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_4/tape31%s", W30, ""));

	/* Second apply changes nothing and succeeds */
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));

	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	/* Backstores belong to the handler and stay */
	TEST_CHECK(exists("core/user_0/lib10%s%s", "", ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

static const char CONF_TWO_DEMO[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
    " Demo mode: yes\n"
	" Initiator name: " I1 "\n"
	" Initiator name: " I2 "\n"
	" CHAP name: pbs\n"
	" CHAP secret: abcdefghijkl\n"
	"iSCSI target: 30\n"
    " Demo mode: no\n"
	" Initiator name: " I1 "\n";

void test_apply_builds_tree_demo(void)
{
	fake_setup();
	TEST_ASSERT_(plan(CONF_TWO_DEMO, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_0/lib10%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/enable%s", W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid%s",
				     W10, ""), "pbs"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/password%s",
				     W10, ""), "abcdefghijkl"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid_mutual%s",
				     W10, ""), "NULL"));
	check_tape_params(W10);
	check_tape_params(W30);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I2), "30"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W30, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W30, ""), "None"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_4/tape31%s", W30, ""));

	/* Second apply changes nothing and succeeds */
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));

	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	/* Backstores belong to the handler and stay */
	TEST_CHECK(exists("core/user_0/lib10%s%s", "", ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

/* Demo mode with the record's CHAP and an initiator's own: unlisted
 * initiators authenticate with the record's lines in the TPG auth/ group,
 * the listed one with its own in its ACL. */
void test_apply_demo_initiator_chap(void)
{
	const char *s =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Demo mode: yes\n"
		" CHAP name: demo\n"
		" CHAP secret: dddddddddddddddd\n"
		" Initiator name: " I1 "\n"
		"  Initiator CHAP name: pbs1\n"
		"  Initiator CHAP secret: 1111111111111111\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: mmmmmmmmmmmmmmmm\n";

	fake_setup();
	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W10, ""), "CHAP"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid%s",
				     W10, ""), "demo"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/password%s",
				     W10, ""), "dddddddddddddddd"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid_mutual%s",
				     W10, ""), "NULL"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "pbs1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I1), "1111111111111111"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password_mutual",
				     W10, I1), "mmmmmmmmmmmmmmmm"));
	fake_teardown();
}

void test_apply_per_initiator_chap(void)
{
	const char *s =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n"
		"  Initiator CHAP name: pbs1\n"
		"  Initiator CHAP secret: 1111111111111111\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: mmmmmmmmmmmmmmmm\n"
		" Initiator name: " I2 "\n"
		"  Initiator CHAP name: pbs2\n"
		"  Initiator CHAP secret: 2222222222222222\n";
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W10, ""), "CHAP"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "pbs1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password_mutual",
				     W10, I1), "mmmmmmmmmmmmmmmm"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I2), "2222222222222222"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid_mutual",
				     W10, I2), "NULL"));

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK(strstr(buf, "\"name\":\"" I1 "\",\"present\":true,\"chap\":true,\"mutual_chap\":true") != NULL);
	TEST_CHECK(strstr(buf, "\"name\":\"" I2 "\",\"present\":true,\"chap\":true,\"mutual_chap\":false") != NULL);
	TEST_CHECK_(strstr(buf, "1111111111111111") == NULL, "status leaks secret");
	TEST_MSG("%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_reconciles(void)
{
	const char *smaller =
		"iSCSI:\n"
		" Portal: 192.0.2.11\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* Drop initiator 2, library 30, CHAP, and move the portal */
	TEST_ASSERT_(plan(smaller, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s", W10, I1));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s", W10, I2));
	TEST_CHECK_(!exists("iscsi/%s%s", W30, ""),
		    "target removed from the config is torn down");
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.11:3260%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "NULL"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "0"));
	/* A re-apply keeps the tape parameters and the Data-Out timeout */
	check_tape_params(W10);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));

	/* remove with an empty configuration still uses the state file */
	memset(&conf, 0, sizeof(conf));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_apply_prunes_lun(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* A drive removed from device.conf: its LUN and mapped LUNs go */
	conf.targets[0].n_luns = 2;
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_2%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s/lun_2", W10, I1));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

static void touch(const char *fmt, const char *a, const char *b)
{
	char	p[1024], q[512];
	FILE	*fp;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	fp = fopen(p, "w");
	if (fp)
		fclose(fp);
}

static int links_to(const char *fmt, const char *a, const char *b,
		    const char *base)
{
	char	p[1024], q[512], l[1024], *c;
	ssize_t	n;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	n = readlink(p, l, sizeof(l) - 1);
	if (n < 0)
		return 0;
	l[n] = '\0';
	c = strrchr(l, '/');
	return !strcmp(c ? c + 1 : l, base);
}

void test_apply_lun_moves_backstore(void)
{
	char tmp[FAB_BS_MAX];

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	/* Marks the mapped LUN group, so its rebuild can be seen */
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);

	/* Drives 11 and 12 swap Slot values in device.conf. The fake
	 * backstores have no pr/ directory, as with a kernel without one:
	 * no registrations, so the move goes ahead */
	strcpy(tmp, conf.targets[0].luns[1].backstore);
	strcpy(conf.targets[0].luns[1].backstore, conf.targets[0].luns[2].backstore);
	strcpy(conf.targets[0].luns[2].backstore, tmp);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, ""));
	/* The kernel drops mapped LUNs when the TPG LUN is unlinked, so the
	 * ACL's group must have been rebuilt, in every ACL */
	TEST_CHECK_(!exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1),
		    "mapped LUN 1 was not rebuilt");
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1, "lun_1"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_2/lun", W10, I2, "lun_2"));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

/*
 * A mapped LUN is found by its link, not its number: with lun_1 linking
 * TPG LUN 11 and lun_11 linking TPG LUN 5, moving LUN 11 to another
 * backstore drops lun_1, before LUN 11 is relinked, and not lun_11.
 */
void test_apply_drops_mapped_lun_by_link(void)
{
	char	 tpg[768], p[1024], q[1024], *ops = NULL, *drop, *relink;
	size_t	 len = 0;
	FILE	*fp;

	fake_setup();
	snprintf(p, sizeof(p), "%s/core/user_0/tape13", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/core/user_0/tape13/enable", cfs_root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs("1\n", fp);
	fclose(fp);

	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	conf.targets[0].luns[1].lun = 5;
	conf.targets[0].luns[2].lun = 11;
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	/* Hand-built in I1's ACL: lun_1 -> lun_11, lun_11 -> lun_5 */
	snprintf(tpg, sizeof(tpg), "%s/iscsi/%s/tpgt_1", cfs_root, W10);
	snprintf(p, sizeof(p), "%s/acls/%s/lun_1", tpg, I1);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/acls/%s/lun_1/lun", tpg, I1);
	snprintf(q, sizeof(q), "%s/lun/lun_11", tpg);
	TEST_ASSERT(symlink(q, p) == 0);
	snprintf(p, sizeof(p), "%s/acls/%s/lun_11/lun", tpg, I1);
	snprintf(q, sizeof(q), "%s/lun/lun_5", tpg);
	TEST_ASSERT(unlink(p) == 0 && symlink(q, p) == 0);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_11/marker", W10, I1);

	strcpy(conf.targets[0].luns[2].backstore, "tape13");
	cfs_fake_log = open_memstream(&ops, &len);
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;

	snprintf(p, sizeof(p), "rmdir iscsi/%s/tpgt_1/acls/%s/lun_1\n", W10, I1);
	snprintf(q, sizeof(q), "unlink iscsi/%s/tpgt_1/lun/lun_11/tape12\n", W10);
	drop = strstr(ops, p);
	relink = strstr(ops, q);
	TEST_CHECK_(drop && relink && drop < relink,
		    "lun_1 not dropped before LUN 11 is relinked:\n%s", ops);
	snprintf(p, sizeof(p), "rmdir iscsi/%s/tpgt_1/acls/%s/lun_11\n", W10, I1);
	TEST_CHECK_(!strstr(ops, p), "lun_11 dropped:\n%s", ops);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_11/marker", W10, I1));
	/* Other ACLs' mapped LUN 11, which links LUN 11, is dropped too */
	snprintf(p, sizeof(p), "rmdir iscsi/%s/tpgt_1/acls/%s/lun_11\n", W10, I2);
	TEST_CHECK_(strstr(ops, p) != NULL, "I2 lun_11 kept:\n%s", ops);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_11/tape13%s", W10, "", "tape13"));
	free(ops);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

/* One line of LIO's pr/res_pr_registered_i_pts */
#define REG(node) node ",i,0x00023d000001 Key: 0x0000000000000001 PRgen: 0x00000001"
#define REG_I1	REG("iSCSI Node: " I1)
#define REG_I2	REG("iSCSI Node: " I2)

/* LIO's pr/res_pr_registered_i_pts of backstore bs */
static void write_pr(const char *bs, const char *regs)
{
	char	p[1024];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr", cfs_root, bs);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr/res_pr_registered_i_pts",
		 cfs_root, bs);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp, "SPC-3 PR Registrations:\n%s\n", regs);
	fclose(fp);
}

/* Drives 11 and 12 swap Slot values in device.conf */
static void swap_slots(void)
{
	char tmp[FAB_BS_MAX];

	strcpy(tmp, conf.targets[0].luns[1].backstore);
	strcpy(conf.targets[0].luns[1].backstore, conf.targets[0].luns[2].backstore);
	strcpy(conf.targets[0].luns[2].backstore, tmp);
}

/* fab_apply() (all: fab_apply_all()) with its stderr in out */
static int run_stderr(int all, char *out, size_t len)
{
	char	p[512];
	FILE	*fp;
	int	saved, fd, r;
	size_t	n;

	snprintf(p, sizeof(p), "%s/stderr", root);
	fflush(stderr);
	saved = dup(2);
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	TEST_ASSERT(saved >= 0 && fd >= 0);
	dup2(fd, 2);
	close(fd);
	r = all ? fab_apply_all(&conf, err, sizeof(err)) :
		  fab_apply(&fabric_iscsi, &conf, err, sizeof(err));
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fp = fopen(p, "r");
	TEST_ASSERT(fp != NULL);
	n = fread(out, 1, len - 1, fp);
	out[n] = '\0';
	fclose(fp);
	return r;
}

static int apply_stderr(char *out, size_t len)
{
	return run_stderr(0, out, len);
}

static int apply_all_stderr(char *out, size_t len)
{
	return run_stderr(1, out, len);
}

/* Apply CONF_TWO, and mark the mapped LUN groups to see them rebuilt */
static void pr_setup(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_2/marker", W10, I1);
}

void test_apply_pr_slot_swap(void)
{
	char out[4096];

	pr_setup();
	/* No registrations: the move goes ahead */
	write_pr("tape11", "None");
	write_pr("tape12", "None");
	swap_slots();
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));

	/* Moving back drops registrations on both: refused, every LUN
	 * named, nothing changed */
	write_pr("tape12", REG("loopback Node: naa.500140512345678") "\n" REG_I1);
	write_pr("tape11", REG_I2);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 1 would drop the persistent reservation registrations on backstore tape12 of: " REG_I1) &&
		    strstr(err, W10 " LUN 2 would drop the persistent reservation registrations on backstore tape11 of: " REG_I2) &&
		    !strstr(err, "loopback") && strstr(err, "handler restart") &&
		    strstr(err, "-f apply"), "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape11%s", W10, "", "tape11"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));

	/* Forced, it moves and lists what it drops, not the loopback line */
	fab_force = 1;
	TEST_CHECK_(apply_stderr(out, sizeof(out)) == 0, "%s", err);
	fab_force = 0;
	TEST_CHECK_(strstr(out, "LUN 1: dropping these persistent reservation registrations on backstore tape12: " REG_I1) &&
		    strstr(out, "LUN 2: dropping") && !strstr(out, "loopback"),
		    "stderr: %s", out);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, "", "tape11"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, "", "tape12"));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1, "lun_1"));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_pr_move_to_free_lun(void)
{
	pr_setup();
	write_pr("tape11", REG_I1);
	/* Drive 11 moves from Slot 1 to the free Slot 5 */
	conf.targets[0].luns[1].lun = 5;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 1 would drop") != NULL, "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, "", "tape11"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_5%s", W10, ""));
	fake_teardown();
}

void test_apply_pr_removed_lun(void)
{
	pr_setup();
	write_pr("tape12", REG_I1);
	/* Drive 12 removed from the library */
	conf.targets[0].n_luns = 2;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2 would drop") != NULL, "error: %s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_2/marker", W10, I1));
	fake_teardown();
}

void test_apply_pr_others_not_protected(void)
{
	const char *only10 =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3260\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";

	pr_setup();
	/* Loopback and initiators without an ACL on the target: theirs
	 * aren't freed, the move goes ahead */
	write_pr("tape12", REG("loopback Node: naa.500140512345678") "\n"
		 REG("iSCSI Node: iqn.2024-01.com.example:other"));
	swap_slots();
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));

	/* An initiator removed from the record, and a record deleted: their
	 * registrations go without a check */
	write_pr("tape11", REG_I2);
	write_pr("tape31", REG_I1);
	TEST_ASSERT(plan(only10, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s", W10, I2));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_pr_target_renamed(void)
{
	const char *renamed =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3260\n"
		" Base name: iqn.2003-01.org.linux-iscsi.host-b:mhvtl\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n"
		" Initiator name: " I2 "\n"
		"iSCSI target: 30\n"
		" Initiator name: " I1 "\n";

	pr_setup();
	write_pr("lib10", REG_I2);
	TEST_ASSERT(plan(renamed, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 0 would drop the persistent reservation registrations on backstore lib10 of: " REG_I2) != NULL,
		    "error: %s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_0/lun", W10, I2));
	TEST_CHECK(!exists("iscsi/iqn.2003-01.org.linux-iscsi.host-b:mhvtl.lib10%s%s", "", ""));
	fake_teardown();
}

void test_apply_pr_unreadable(void)
{
	char p[1024];

	pr_setup();
	/* Not ENOENT: can't tell, so refused */
	snprintf(p, sizeof(p), "%s/core/user_0/tape12/pr", cfs_root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/core/user_0/tape12/pr/res_pr_registered_i_pts",
		 cfs_root);
	mkdir(p, 0755);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2: cannot read the persistent reservation registrations of backstore tape12: Is a directory") != NULL,
		    "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, "", "tape12"));
	fake_teardown();
}

void test_apply_pr_listing_full(void)
{
	char	regs[4096] = "";
	int	i;

	pr_setup();
	/* A full page may hide registrations: refused */
	for (i = 0; i < 40; i++)
		strcat(regs, REG("loopback Node: naa.500140512345678") "\n");
	write_pr("tape12", regs);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2: the persistent reservation registrations of backstore tape12 may be incomplete") != NULL,
		    "error: %s", err);
	fake_teardown();
}

void test_apply_keeps_unremovable_stale_target(void)
{
	const char *only10 =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";
	char			blocker[1024];
	static struct fab_conf	empty;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* A symlink left in the TPG makes its removal fail, as a busy
	 * configfs group would */
	snprintf(blocker, sizeof(blocker), "%s/iscsi/%s/tpgt_1/blocker",
		 cfs_root, W30);
	TEST_ASSERT(symlink("/", blocker) == 0);

	TEST_ASSERT(plan(only10, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(exists("iscsi/%s%s", W30, ""));

	/* Still owned: once it can go, remove with no configuration takes it */
	unlink(blocker);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK_(!exists("iscsi/%s%s", W30, ""),
		    "stale target dropped from the state file");
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_remove_finds_target_with_old_name(void)
{
	static struct fab_conf	empty;
	char		p[1024];
	FILE		*fp;

	/* Created before names were fully validated: still owned */
	fake_setup();
	fp = fopen(state, "w");
	TEST_ASSERT(fp != NULL);
	fputs("iscsi iqn.x\n", fp);
	fclose(fp);
	snprintf(p, sizeof(p), "mkdir -p %s/iscsi/iqn.x/tpgt_1", cfs_root);
	TEST_ASSERT(system(p) == 0);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/iqn.x%s%s", "", ""));
	fake_teardown();
}

void test_remove_skips_empty_state_name(void)
{
	static struct fab_conf	empty;
	char		p[1024];
	FILE		*fp;

	/* fscanf reads "\0x" as a word whose string is empty: it must not
	 * be owned, or remove would rmdir the fabric directory */
	fake_setup();
	fp = fopen(state, "w");
	TEST_ASSERT(fp != NULL);
	fwrite("iscsi \0x\n", 1, 9, fp);
	fclose(fp);
	snprintf(p, sizeof(p), "%s/iscsi", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(exists("iscsi%s%s", "", ""));
	fake_teardown();
}

void test_apply_waits_for_backstore(void)
{
	char p[1024];

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	snprintf(p, sizeof(p), "%s/core/user_0/tape31/enable", cfs_root);
	unlink(p);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "tape31") != NULL, "error: %s", err);
	/* Nothing is created while a backstore is missing */
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_status_json(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK(strstr(buf, "\"wwn\":\"" W10 "\",\"present\":true,\"enabled\":true") != NULL);
	TEST_CHECK(strstr(buf, "{\"portal\":\"192.0.2.10:3260\",\"mtu\":null}") != NULL);
	TEST_CHECK(strstr(buf, "{\"lun\":2,\"backstore\":\"tape12\",\"backstore_ready\":true,\"mapped\":true}") != NULL);
	TEST_CHECK(strstr(buf, "\"chap\":true") != NULL);
	TEST_CHECK_(strstr(buf, "abcdefghijkl") == NULL, "status leaks secret");
	TEST_CHECK(strstr(buf, "\"stale\":[]") != NULL);
	TEST_MSG("%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

static const char CONF_NET[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Allowed network: 192.0.2.0/24\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
	" Initiator name: " I1 "\n";

#define NFT_DELETE	"ARGS delete table inet mhvtl_fabrics\n"

void test_apply_firewall(void)
{
	const char *moved =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3261\n"
		" Allowed network: 198.51.100.0/24\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";
	char	*log, *second, *buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	log = nft_log();
	TEST_CHECK_(!strncmp(log, "ARGS -f ", 8) &&
		    strstr(log, "elements = { 3260 }") &&
		    strstr(log, "elements = { 192.0.2.0/24 }") &&
		    !strstr(strstr(log, "ARGS") + 1, "ARGS"), "%s", log);

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK_(strstr(buf, "\"stale\":[],\"allowed_networks\":[\"192.0.2.0/24\"],"
			   "\"firewall_loaded\":true}\n") != NULL, "%s", buf);
	free(buf);
	nft_log();

	/* A moved portal: both ports while apply runs, then only the new one */
	TEST_ASSERT(plan(moved, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	log = nft_log();
	second = strstr(log + 1, "ARGS -f ");
	TEST_ASSERT_(second != NULL, "%s", log);
	*second++ = '\0';
	TEST_CHECK_(strstr(log, "elements = { 3261, 3260 }") &&
		    strstr(log, "elements = { 198.51.100.0/24 }"), "%s", log);
	TEST_CHECK_(strstr(second, "elements = { 3261 }") != NULL, "%s", second);

	/* remove deletes the table once the targets are gone */
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(nft_log(), NFT_DELETE), "remove");
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_remove_keeps_firewall_for_stuck_target(void)
{
	char blocker[1024];

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	nft_log();

	snprintf(blocker, sizeof(blocker), "%s/iscsi/%s/tpgt_1/blocker",
		 cfs_root, W10);
	TEST_ASSERT(symlink("/", blocker) == 0);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "table deleted with a target left");

	unlink(blocker);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!strcmp(nft_log(), NFT_DELETE));
	fake_teardown();
}

void test_apply_fails_without_firewall(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);

	/* nft not installed: nothing created, and nothing recorded, so
	 * remove does not need nft */
	unlink(fab_nft_path);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "install nftables") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);

	/* nft refuses the table */
	fake_nft();
	set_nft_rc("1");
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "nft") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));

	/* Once a table was loaded, a vanished nft does not untrack it */
	set_nft_rc("0");
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	unlink(fab_nft_path);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	fake_nft();
	nft_log();
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(strstr(nft_log(), NFT_DELETE) != NULL);
	fake_teardown();
}

void test_no_networks_no_nft(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	/* Without Allowed network, apply, status and remove never run nft */
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK_(strstr(buf, "firewall") == NULL, "%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran");

	/* ... except once, to delete the table an earlier apply loaded */
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	nft_log();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!strcmp(nft_log(), NFT_DELETE));
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran again");
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_state_records_firewall_first(void)
{
	char	p[1024], line[128] = "";
	FILE	*fp;

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);

	/* The state cannot be written: nothing is loaded without the record */
	snprintf(p, sizeof(p), "%s.tmp", state);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran without the state record");
	rmdir(p);

	/* The record comes first, ahead of any number of targets */
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fp = fopen(state, "r");
	TEST_ASSERT(fp != NULL);
	TEST_CHECK(fgets(line, sizeof(line), fp) != NULL);
	fclose(fp);
	TEST_CHECK_(!strcmp(line, "nft mhvtl_fabrics\n"), "first line: %s", line);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

/*
 * A test-only FC-like fabric: WWPN-named targets whose directories may
 * exist before apply (own_existing = 0), no endpoints. apply_tpg fails
 * while fakefc_fail_tpg is set; with fakefc_block_state it makes the
 * next write of the state file fail; with fakefc_race another tool
 * creates that target meanwhile.
 */
static const char *fakefc_race;
static int fakefc_fail_tpg;
static int fakefc_block_state;

static int fakefc_valid_wwn(const char *wwn)
{
	int i;

	/* xx:xx:xx:xx:xx:xx:xx:xx, lower case */
	for (i = 0; i < 23; i++)
		if (i % 3 == 2 ? wwn[i] != ':' :
		    !strchr("0123456789abcdef", wwn[i]) || !wwn[i])
			return 0;
	return wwn[23] == '\0';
}

static int fakefc_apply_tpg(const char *tpg, const struct fab_tpg_plan *t)
{
	char p[600];

	(void)tpg;
	(void)t;
	if (fakefc_block_state) {
		/* A directory where state_write() creates its file */
		snprintf(p, sizeof(p), "%s.tmp", state);
		mkdir(p, 0755);
	}
	if (fakefc_race) {
		snprintf(p, sizeof(p), "%s/fakefc/%s", cfs_root, fakefc_race);
		mkdir(p, 0755);
	}
	if (!fakefc_fail_tpg)
		return 0;
	errno = EIO;
	return -1;
}

static const struct fabric_ops fabric_fakefc = {
	.name		= "fakefc",
	.valid_wwn	= fakefc_valid_wwn,
	.apply_tpg	= fakefc_apply_tpg,
};

#define FC_A	"20:01:34:80:0d:20:51:a8"
#define FC_B	"20:01:34:80:0d:20:51:a9"

/* The whole state file, "" when there is none */
static char *state_text(void)
{
	static char	buf[4096];
	FILE		*fp = fopen(state, "r");
	size_t		 n = 0;

	if (fp) {
		n = fread(buf, 1, sizeof(buf) - 1, fp);
		fclose(fp);
	}
	buf[n] = '\0';
	return buf;
}

static void put_state(const char *text)
{
	FILE *fp = fopen(state, "w");

	TEST_ASSERT(fp != NULL);
	fputs(text, fp);
	fclose(fp);
}

/* CONF_TWO with its two targets renamed to FC WWPNs */
static void plan_fc(void)
{
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	strcpy(conf.targets[0].wwn, FC_A);
	strcpy(conf.targets[1].wwn, FC_B);
}

void test_state_keeps_other_fabrics(void)
{
	static struct fab_conf	empty;

	fake_setup();
	put_state("fakefc " FC_A "\n");
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);

	/* iSCSI apply and remove leave the other fabric's line as it is */
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"
			    "iscsi " W10 "\niscsi " W30 "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* The other fabric keeps iSCSI's lines and the table record, and
	 * drops a line of its own that is no WWN of it */
	put_state("nft mhvtl_fabrics\nfakefc ../x\nfakefc " FC_A "\n"
		  "iscsi " W10 "\n");
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\niscsi " W10 "\n"),
		    "state: %s", state_text());

	/* The file goes only once no fabric has a line left */
	put_state("fakefc " FC_A "\n");
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

void test_state_owns_only_created_targets(void)
{
	static struct fab_conf	empty;

	fake_setup();
	plan_fc();

	/* An apply that fails after creating A keeps A in the state */
	fakefc_fail_tpg = 1;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	fakefc_fail_tpg = 0;
	TEST_CHECK_(strstr(err, FC_A ": cannot set TPG attributes") != NULL,
		    "error: %s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1%s", FC_A, ""));
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* A retry keeps it and records B, which it creates */
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\nfakefc " FC_B "\n"),
		    "state: %s", state_text());

	/* remove deletes both, from the state alone */
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK(access(state, F_OK) != 0);

	fake_teardown();
}

/* A target another tool made is left alone (degraded: not owned); the
 * other port is applied */
void test_apply_skips_foreign_target(void)
{
	char	p[1024];

	fake_setup();
	plan_fc();
	snprintf(p, sizeof(p), "%s/fakefc", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B, cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1/lun", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1/lun/lun_9", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);

	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 1);
	TEST_CHECK_(strstr(err, FC_B ": not owned") != NULL, "error: %s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun%s", FC_A, ""));
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_9%s", FC_B, ""));
	TEST_CHECK(!exists("fakefc/%s/tpgt_1/acls%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* remove leaves it too, although it is configured */
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_9%s", FC_B, ""));
	fake_teardown();
}

/* A target another tool makes while apply runs is not taken over */
void test_apply_skips_late_foreign_target(void)
{
	fake_setup();
	plan_fc();
	fakefc_race = FC_B;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 1);
	fakefc_race = NULL;
	TEST_CHECK_(strstr(err, FC_B ": not owned") != NULL, "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s/tpgt_1%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(exists("fakefc/%s%s", FC_B, ""));
	fake_teardown();
}

/* A malformed line doesn't hide the targets after it */
void test_state_skips_malformed_line(void)
{
	static struct fab_conf	empty;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	put_state("iscsi " W10 "\ngarbage\n\niscsi " W30 "\n");
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

/* A state file that can't be read stops apply and remove, unchanged */
void test_unreadable_state_is_kept(void)
{
	struct stat	st;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	for (i = 0; i < 2; i++) {
		/* A directory opens but read() fails; a symlink isn't opened */
		unlink(state);
		TEST_ASSERT((i ? symlink("/dev/null", state) :
			     mkdir(state, 0755)) == 0);
		TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
		TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
		TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
		TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
		TEST_CHECK(exists("iscsi/%s%s", W10, ""));
		TEST_CHECK(lstat(state, &st) == 0 &&
			   (i ? S_ISLNK(st.st_mode) : S_ISDIR(st.st_mode)));
		TEST_ASSERT(remove(state) == 0);
	}
	fake_teardown();
}

/* More lines that format fmt makes than fit: refused before any change */
static void state_overflow(const char *fmt)
{
	static char	text[8192];
	size_t		n;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	n = snprintf(text, sizeof(text), "iscsi " W10 "\n");
	for (i = 0; i < FAB_MAX_TARGETS * 2 + 1; i++)
		n += snprintf(text + n, sizeof(text) - n, fmt, i);
	put_state(text);
	conf.n_targets = 1;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK(exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(!strcmp(state_text(), text));
	fake_teardown();
}

void test_state_overflow_changes_nothing(void)
{
	state_overflow("other t%d\n");
	state_overflow("iscsi " BASE ".t%d\n");
}

/* A repeated line is one target, not one more towards the limit */
void test_state_duplicate_lines(void)
{
	static char	text[8192];
	size_t		n = 0;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	for (i = 0; i < FAB_MAX_TARGETS * 2; i++)
		n += snprintf(text + n, sizeof(text) - n, "iscsi " W10 "\n");
	snprintf(text + n, sizeof(text) - n, "iscsi " W30 "\n");
	put_state(text);
	conf.n_targets = 0;
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	fake_teardown();
}

/*
 * Old targets that can't be removed plus the configured ones are more than
 * fit: refused, as the next run couldn't read the file
 */
void test_state_write_overflow(void)
{
	static char	text[8192];
	char		p[1024];
	size_t		n = 0;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	for (i = 0; i < FAB_MAX_TARGETS * 2 - 1; i++) {
		n += snprintf(text + n, sizeof(text) - n, "iscsi " BASE ".t%d\n", i);
		/* A symlink keeps rmdir from removing the target */
		snprintf(p, sizeof(p), "d=%s/iscsi/" BASE ".t%d; mkdir -p $d && ln -s x $d/busy",
			 cfs_root, i);
		TEST_ASSERT(system(p) == 0);
	}
	put_state(text);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "cannot write ") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!strcmp(state_text(), text));

	/* One target fewer fits */
	conf.n_targets = 1;
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

/* A target that can't be recorded is not left behind unowned */
void test_unrecorded_target_is_removed(void)
{
	char	p[600];

	fake_setup();
	plan_fc();
	fakefc_block_state = 1;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	fakefc_block_state = 0;
	TEST_CHECK_(strstr(err, "cannot write ") != NULL, "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* So the next apply creates and records it */
	snprintf(p, sizeof(p), "%s.tmp", state);
	TEST_ASSERT(rmdir(p) == 0);
	TEST_CHECK_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\nfakefc " FC_B "\n"),
		    "state: %s", state_text());
	fake_teardown();
}

/* Allowed network is iSCSI's: another fabric neither loads nor records it */
void test_other_fabric_leaves_firewall(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	strcpy(conf.targets[0].wwn, FC_A);
	nft_log();
	put_state("nft mhvtl_fabrics\n");
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\nfakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\n"),
		    "state: %s", state_text());
	TEST_CHECK_(!strstr(nft_log(), "ARGS"), "nft was called");
	fake_teardown();
}

/* ---- TPG plans and FC ports (fakefc through fab_apply_all) ---- */

#define FC_I1	"21:00:00:24:ff:00:00:01"
#define FC_I2	"21:00:00:24:ff:00:00:02"

/*
 * The FC hooks of the fake fabric: a port listed in fakefc_down fails
 * check_port, every initiator has a session while fakefc_session is set,
 * and remove writes enable=0 while fakefc_disable is set
 */
static char fakefc_down[32];
static int fakefc_session, fakefc_disable;

static int fakefc_check_port(const char *wwn, char *reason, size_t len)
{
	if (strcmp(wwn, fakefc_down))
		return 0;
	snprintf(reason, len, "link down");
	return -1;
}

static int fakefc_session_present(const char *tpg, const char *acl)
{
	(void)tpg;
	(void)acl;
	return fakefc_session;
}

static int fakefc_disable_on_remove(void)
{
	return fakefc_disable;
}

static const struct fabric_ops fabric_fakefc_pci = {
	.name			= "fakefc",
	.valid_wwn		= fakefc_valid_wwn,
	.driver			= "fakefc_pci",
	.apply_tpg		= fakefc_apply_tpg,
	.check_port		= fakefc_check_port,
	.session_present	= fakefc_session_present,
	.fence			= fab_fence_unmap,
	.disable_on_remove	= fakefc_disable_on_remove,
};

static void add_backstore(const char *bs)
{
	char	p[1024];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/core/user_0/%s", cfs_root, bs);
	if (mkdir(p, 0755) && errno == EEXIST)
		return;
	snprintf(p, sizeof(p), "%s/core/user_0/%s/enable", cfs_root, bs);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs("1\n", fp);
	fclose(fp);
}

/*
 * A fake sysfs FC port: class/fc_host/<host>/port_name, its SCSI host under
 * a PCI function bound to driver, as Linux lays them out
 */
static void fake_fc_host(const char *host, const char *wwn, const char *driver)
{
	char	 p[1024], q[1024], pci[64];
	char	 hex[17];
	FILE	*fp;
	int	 i, k = 0;

	snprintf(sysfs_root, sizeof(sysfs_root), "%s/sys", root);
	for (i = 0; wwn[i]; i++)
		if (wwn[i] != ':')
			hex[k++] = wwn[i];
	hex[k] = '\0';
	snprintf(pci, sizeof(pci), "0000:0%c:00.0", host[4]);
	snprintf(p, sizeof(p), "mkdir -p %s/sys/class/fc_host/%s "
		 "%s/sys/devices/pci0000:00/%s/%s %s/sys/bus/pci/drivers/%s",
		 root, host, root, pci, host, root, driver);
	TEST_ASSERT(system(p) == 0);
	snprintf(p, sizeof(p), "%s/sys/class/fc_host/%s/port_name", root, host);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp, "0x%s\n", hex);
	fclose(fp);
	snprintf(p, sizeof(p), "%s/sys/class/fc_host/%s/device", root, host);
	snprintf(q, sizeof(q), "../../../devices/pci0000:00/%s/%s", pci, host);
	TEST_ASSERT(symlink(q, p) == 0);
	snprintf(p, sizeof(p), "%s/sys/devices/pci0000:00/%s/driver", root, pci);
	snprintf(q, sizeof(q), "../../../bus/pci/drivers/%s", driver);
	TEST_ASSERT(symlink(q, p) == 0);
}

static void fc_setup(void)
{
	char	bs[16];
	int	i;

	fake_setup();
	for (i = 10; i <= 24; i++) {
		snprintf(bs, sizeof(bs), "%s%d", i % 10 ? "tape" : "lib", i);
		add_backstore(bs);
	}
	fake_fc_host("host5", FC_A, "fakefc_pci");
	fab_fc_fabrics[0] = &fabric_fakefc_pci;
	fab_fc_fabrics[1] = NULL;
	memset(&conf, 0, sizeof(conf));
}

static void fc_teardown(void)
{
	fakefc_down[0] = '\0';
	fakefc_session = fakefc_disable = 0;
	fab_fence_timeout = FAB_FENCE_TIMEOUT;
	fab_force_clear_wwn[0] = fab_force_clear_acl[0] = '\0';
	fab_link_wait = FAB_LINK_WAIT;
	snprintf(fab_firmware_root, sizeof(fab_firmware_root), "/lib/firmware");
	fab_fc_fabrics[0] = &fabric_qla2xxx;
	fab_fc_fabrics[1] = &fabric_efct;
	fab_fc_fabrics[2] = NULL;
	snprintf(sysfs_root, sizeof(sysfs_root), "/sys");
	fake_teardown();
}

static void fc_port(struct fab_conf *c, const char *port)
{
	int i;

	c->fc = 1;
	for (i = 0; i < c->n_fc_ports; i++)
		if (!strcmp(c->fc_ports[i], port))
			return;
	strcpy(c->fc_ports[c->n_fc_ports++], port);
}

/*
 * An FC target record as fab_plan() leaves it: library lib with drives
 * lib+1..lib+drives in slots 1..drives, on port, LUN base base, for init
 */
static struct fab_fc_target *fc_lib(struct fab_conf *c, long lib, int drives,
				    unsigned base, const char *port,
				    const char *init)
{
	struct fab_fc_target	*r = &c->fc_targets[c->n_fc_targets++];
	int			 k;

	memset(r, 0, sizeof(*r));
	r->id = lib;
	r->line = (int)lib;
	r->n_ports = 1;
	strcpy(r->ports[0], port);
	r->lun_base = base;
	r->n_initiators = 1;
	strcpy(r->initiators[0], init);
	r->is_library = 1;
	for (k = 0; k <= drives; k++) {
		r->luns[k].id = lib + k;
		r->luns[k].offset = (unsigned)k;
		snprintf(r->luns[k].backstore, FAB_BS_MAX, "%s%ld",
			 k ? "tape" : "lib", lib + k);
	}
	r->n_luns = drives + 1;
	fc_port(c, port);
	return r;
}

static const struct fab_acl_plan *plan_acl_named(const struct fab_tpg_plan *pl,
						 const char *name)
{
	int i;

	for (i = 0; i < pl->n_acls; i++)
		if (!strcmp(pl->acls[i].name, name))
			return &pl->acls[i];
	return NULL;
}

static int plan_maps(const struct fab_acl_plan *a, unsigned mapped,
		     unsigned tpg_lun)
{
	int i;

	for (i = 0; a && i < a->n_maps; i++)
		if (a->maps[i].mapped_lun == mapped &&
		    a->maps[i].tpg_lun == tpg_lun)
			return 1;
	return 0;
}

void test_compile_shared_port(void)
{
	static struct fab_conf	c;
	struct fab_tpgs		tpgs;
	const struct fab_acl_plan *a;
	unsigned		k;

	memset(&c, 0, sizeof(c));
	fc_lib(&c, 10, 2, 0, FC_A, FC_I1);
	fc_lib(&c, 20, 2, 16, FC_A, FC_I1);
	TEST_ASSERT_(fab_compile_tpgs(&c, &tpgs, err, sizeof(err)) == 0,
		     "%s", err);
	/* Two records naming one port: one plan with both libraries */
	TEST_CHECK(tpgs.n == 1);
	TEST_CHECK(tpgs.plan[0]->kind == FAB_KIND_FC);
	TEST_CHECK(!strcmp(tpgs.plan[0]->wwn_dir, FC_A));
	TEST_CHECK(tpgs.plan[0]->n_luns == 6);
	TEST_CHECK(tpgs.plan[0]->n_acls == 1);
	a = plan_acl_named(tpgs.plan[0], FC_I1);
	TEST_ASSERT(a != NULL);
	TEST_CHECK(a->n_maps == 6);
	for (k = 0; k < 3; k++) {
		TEST_CHECK_(plan_maps(a, k, 10 + k), "lun_%u -> lun_%u", k, 10 + k);
		TEST_CHECK_(plan_maps(a, 16 + k, 20 + k), "lun_%u -> lun_%u",
			    16 + k, 20 + k);
	}
	fab_free_tpgs(&tpgs);

	/* A port listed twice would give two plans for one TPG */
	strcpy(c.fc_ports[c.n_fc_ports++], FC_A);
	TEST_CHECK(fab_compile_tpgs(&c, &tpgs, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "two TPG plans for FC port " FC_A) != NULL,
		    "error: %s", err);
	fab_free_tpgs(&tpgs);

	/* So would two iSCSI targets of one name */
	TEST_ASSERT(plan(CONF_TWO, &c, err, sizeof(err)) == 0);
	strcpy(c.targets[1].wwn, c.targets[0].wwn);
	TEST_CHECK(fab_compile_tpgs(&c, &tpgs, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "two TPG plans for iSCSI target " W10) != NULL,
		    "error: %s", err);
	fab_free_tpgs(&tpgs);

	/* Two records giving one initiator the same mapped LUN on a port */
	memset(&c, 0, sizeof(c));
	fc_lib(&c, 10, 2, 0, FC_A, FC_I1);
	fc_lib(&c, 20, 2, 2, FC_A, FC_I1);
	TEST_CHECK(fab_compile_tpgs(&c, &tpgs, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "gets mapped LUN 2 twice") != NULL,
		    "error: %s", err);
	fab_free_tpgs(&tpgs);
}

/* Every line of log naming path, "" when none */
static int log_names(const char *log, const char *path)
{
	const char *l;

	for (l = log; (l = strstr(l, path)); l++)
		if (l[strlen(path)] == '\n' || l[strlen(path)] == '/' ||
		    l[strlen(path)] == ' ')
			return 1;
	return 0;
}

void test_apply_shared_port_drive_add(void)
{
	char	 p[256], *ops = NULL;
	size_t	 len = 0;
	unsigned k;

	fc_setup();
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	fc_lib(&conf, 20, 4, 16, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(links_to("fakefc/%s/tpgt_1/acls/" FC_I1 "/lun_16/lun%s",
			    FC_A, "", "lun_20"));
	TEST_CHECK(links_to("fakefc/%s/tpgt_1/lun/lun_12/tape12%s", FC_A, "",
			    "tape12"));
	/* The iSCSI fabric is left alone by an FC-only configuration */
	TEST_CHECK(!exists("iscsi%s%s", "", ""));

	/* Library 10 gains drive 13 in slot 3 */
	conf.fc_targets[0].luns[3].id = 13;
	conf.fc_targets[0].luns[3].offset = 3;
	strcpy(conf.fc_targets[0].luns[3].backstore, "tape13");
	conf.fc_targets[0].n_luns = 4;
	cfs_fake_log = open_memstream(&ops, &len);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;

	snprintf(p, sizeof(p), "mkdir fakefc/%s/tpgt_1/acls/" FC_I1 "/lun_3\n",
		 FC_A);
	TEST_CHECK_(strstr(ops, p) != NULL, "lun_3 not mapped:\n%s", ops);
	/* Library 20's TPG LUNs and mappings: no change at all */
	for (k = 0; k < 5; k++) {
		snprintf(p, sizeof(p), "fakefc/%s/tpgt_1/acls/" FC_I1 "/lun_%u",
			 FC_A, 16 + k);
		TEST_CHECK_(!log_names(ops, p), "%s touched:\n%s", p, ops);
		snprintf(p, sizeof(p), "fakefc/%s/tpgt_1/lun/lun_%u", FC_A, 20 + k);
		TEST_CHECK_(!log_names(ops, p), "%s touched:\n%s", p, ops);
	}
	TEST_CHECK_(!strstr(ops, "rmdir "), "something removed:\n%s", ops);
	free(ops);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

void test_apply_fc_port_state(void)
{
	char		*out = NULL, p[256];
	const char	*want;
	size_t		 len = 0;
	FILE	*fp;

	fc_setup();
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	/* The port apply created is recorded */
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* A second apply finds it owned: kept, recorded, not stale */
	touch("fakefc/%s/tpgt_1/lun/lun_10/marker%s", FC_A, "");
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_10/marker%s", FC_A, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* status lists it */
	fp = open_memstream(&out, &len);
	fab_status_all(fp, &conf);
	fclose(fp);
	want = "{\"schema\":2,\"targets\":[],\"stale\":[],"
	       "\"fc_targets\":[{\"id\":10,\"ports\":[\"" FC_A "\"],"
	       "\"lun_base\":0,\"initiators\":[\"" FC_I1 "\"]}],"
	       "\"ports\":[{\"wwpn\":\"" FC_A "\",\"fabric\":\"fakefc\","
	       "\"driver\":\"fakefc_pci\",\"host\":\"host5\","
	       "\"link_state\":null,\"speed\":null,"
	       "\"degraded_reason\":null,\"fc_tape\":null,"
	       "\"experimental\":false,\"rtpi\":null,\"present\":true,"
	       "\"enabled\":true,";
	TEST_CHECK_(!strncmp(out, want, strlen(want)), "status: %s", out);
	TEST_CHECK_(strstr(out, "\"acls\":[{\"name\":\"" FC_I1
			   "\",\"configured\":true,\"present\":true,\"logged_in\":false,"
			   "\"acl_retained\":null,\"fence_stuck\":null,\"mapped_luns\":["
			   "{\"mapped_lun\":0,\"tpg_lun\":10},{\"mapped_lun\":1,\"tpg_lun\":11},"
			   "{\"mapped_lun\":2,\"tpg_lun\":12}],\"planned_luns\":["
			   "{\"mapped_lun\":0,\"tpg_lun\":10},{\"mapped_lun\":1,\"tpg_lun\":11},"
			   "{\"mapped_lun\":2,\"tpg_lun\":12}]}]}],\"fc_stale\":[],"
			   "\"warnings\":[]}\n")
		    != NULL, "status: %s", out);
	/* One object, no iSCSI line of its own */
	TEST_CHECK_(!strstr(out, "\"fabric\":\"iscsi\"") &&
		    strchr(out, '\n') == out + strlen(out) - 1, "status: %s", out);
	free(out);

	/* A port no longer configured is stale until apply removes it */
	conf.n_fc_ports = 0;
	conf.n_fc_targets = 0;
	fp = open_memstream(&out, &len);
	fab_status_all(fp, &conf);
	fclose(fp);
	TEST_CHECK_(strstr(out, "\"fc_stale\":[{\"fabric\":\"fakefc\",\"wwpn\":\""
			   FC_A "\"}]") != NULL, "status: %s", out);
	free(out);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK_(!strcmp(state_text(), ""), "state: %s", state_text());

	/* remove deletes it */
	fc_port(&conf, FC_A);
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(access(state, F_OK) != 0);

	/* A port no fc_host has, or one another driver runs, is degraded
	 * and left alone; the other port is applied */
	snprintf(p, sizeof(p), "%s", FC_B);
	fc_port(&conf, p);
	conf.fc_targets[0].n_ports = 0;		/* every port of the record */
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": no FC host has this port name"),
		    "error: %s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_10%s", FC_A, ""));
	fake_fc_host("host6", FC_B, "lpfc");
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": host6: driver lpfc is not a target driver mhvtl-fabrics supports"),
		    "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

/*
 * iSCSI and FC in one configuration: one apply builds both, each fabric
 * keeps its own state lines, remove clears both
 */
void test_apply_all_mixed(void)
{
	char	*out = NULL;
	size_t	 len = 0;
	FILE	*fp;

	fc_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "iscsi " W10 "\niscsi " W30 "\n"
			    "fakefc " FC_A "\n"), "state: %s", state_text());
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/" I1 "/lun_1/lun%s", W10, "",
			    "lun_1"));
	TEST_CHECK(links_to("fakefc/%s/tpgt_1/acls/" FC_I1 "/lun_1/lun%s", FC_A,
			    "", "lun_11"));
	fp = open_memstream(&out, &len);
	fab_status_all(fp, &conf);
	fclose(fp);
	TEST_CHECK_(!strncmp(out, "{\"schema\":2,\"targets\":[{\"id\":10,", 31) &&
		    strstr(out, "],\"ports\":[{\"wwpn\":\"" FC_A) &&
		    strchr(out, '\n') == out + strlen(out) - 1,
		    "status: %s", out);
	free(out);
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fc_teardown();
}

/* ---- FC records ---- */

/* Libraries 10 and 20 with four drives each, standalone drive 50 */
static const char DEVICE_CONF_FC[] =
	"VERSION: 5\n"
	"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
	"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n Library ID: 10 Slot: 01\n"
	"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n Library ID: 10 Slot: 02\n"
	"Drive: 13 CHANNEL: 00 TARGET: 03 LUN: 00\n Library ID: 10 Slot: 03\n"
	"Drive: 14 CHANNEL: 00 TARGET: 04 LUN: 00\n Library ID: 10 Slot: 04\n"
	"Library: 20 CHANNEL: 00 TARGET: 05 LUN: 00\n"
	"Drive: 21 CHANNEL: 00 TARGET: 06 LUN: 00\n Library ID: 20 Slot: 01\n"
	"Drive: 22 CHANNEL: 00 TARGET: 07 LUN: 00\n Library ID: 20 Slot: 02\n"
	"Drive: 23 CHANNEL: 00 TARGET: 08 LUN: 00\n Library ID: 20 Slot: 03\n"
	"Drive: 24 CHANNEL: 00 TARGET: 09 LUN: 00\n Library ID: 20 Slot: 04\n"
	"Drive: 50 CHANNEL: 00 TARGET: 10 LUN: 00\n";

static int plan_fc_conf(const char *s, struct fab_conf *c)
{
	static struct fab_topology topo;
	FILE *fp;

	if (parse(s, c, err, sizeof(err)))
		return -1;
	fp = mem(DEVICE_CONF_FC);
	TEST_ASSERT(fab_topology_parse(fp, &topo, err, sizeof(err)) == 0);
	fclose(fp);
	return fab_plan(c, &topo, err, sizeof(err));
}

/* The FC record of the shared-port tests: two ports, lib 10 and 20 */
#define FC_HDR	"FC:\n Port: " FC_A "\n Port: 0x200134800D2051A9\n"

void test_parse_fc(void)
{
	const char *s =
		FC_HDR
		"\n"
		"FC target: 10   # library 10\n"
		" Port: " FC_A "\n"
		" Initiator WWPN: 21:00:00:24:FF:00:00:01\n"
		" Initiator WWPN: " FC_I2 "\n"
		" Initiator devices: 0x21000024ff000002 10 12\n"
		"\n"
		"FC target: 20\n"
		" LUN base: 16\n"
		" Initiator WWPN: " FC_I1 "\n";
	const struct fab_fc_target *r;

	TEST_ASSERT_(plan_fc_conf(s, &conf) == 0, "%s", err);
	/* An FC-only file: no iSCSI record needed */
	TEST_CHECK(conf.fc && !conf.iscsi && !conf.n_targets);
	TEST_CHECK(conf.n_fc_ports == 2);
	/* WWNs in configfs form whatever their spelling */
	TEST_CHECK(!strcmp(conf.fc_ports[1], FC_B));
	TEST_ASSERT(conf.n_fc_targets == 2);
	r = &conf.fc_targets[0];
	TEST_CHECK(r->id == 10 && r->n_ports == 1 && !strcmp(r->ports[0], FC_A));
	TEST_CHECK(!strcmp(r->initiators[0], FC_I1));
	TEST_CHECK(r->n_devices == 1 && !strcmp(r->devices[0].wwpn, FC_I2) &&
		   r->devices[0].n == 2 && r->devices[0].ids[1] == 12);
	TEST_CHECK(r->is_library && r->n_luns == 5);
	TEST_CHECK(r->luns[0].id == 10 && r->luns[0].offset == 0 &&
		   !strcmp(r->luns[0].backstore, "lib10"));
	TEST_CHECK(r->luns[4].id == 14 && r->luns[4].offset == 4 &&
		   !strcmp(r->luns[4].backstore, "tape14"));
	r = &conf.fc_targets[1];
	TEST_CHECK(r->id == 20 && r->n_ports == 0 && r->lun_base == 16);

	/* One library in an iSCSI and an FC record */
	TEST_ASSERT_(plan_fc_conf("iSCSI:\n Base name: " BASE "\n"
				  "iSCSI target: 10\n Initiator name: " I1 "\n"
				  FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1
				  "\n", &conf) == 0, "%s", err);
	TEST_CHECK(conf.n_targets == 1 && conf.n_fc_targets == 1);
	/* ... and a standalone drive */
	TEST_ASSERT_(plan_fc_conf(FC_HDR "FC target: 50\n Initiator WWPN: "
				  FC_I1 "\n", &conf) == 0, "%s", err);
	TEST_CHECK(!conf.fc_targets[0].is_library &&
		   conf.fc_targets[0].n_luns == 1 &&
		   !strcmp(conf.fc_targets[0].luns[0].backstore, "tape50"));
}

/* s is refused at line, with want in the message */
static void fc_refused(const char *s, int line, const char *want)
{
	char prefix[32] = "";
	int  r = plan_fc_conf(s, &conf);

	if (line)
		snprintf(prefix, sizeof(prefix), "line %d: ", line);
	TEST_CHECK_(r != 0 && !strncmp(err, prefix, strlen(prefix)) &&
		    strstr(err, want), "%s at line %d", want, line);
	TEST_MSG("error was: %s", r ? err : "(accepted)");
}

void test_parse_fc_errors(void)
{
	fc_refused(FC_HDR "FC target: 10\nFC target: 10\n", 5,
		   "second FC target record for 10");
	fc_refused("FC:\n Port: " FC_A "\n Port: 0x200134800d2051A8\n", 3,
		   "port " FC_A " is listed twice");
	fc_refused(FC_HDR "FC target: 10\n Port: " FC_A "\n Port: " FC_A "\n",
		   6, "port " FC_A " is listed twice");
	fc_refused("FC:\n Port: " FC_A "\nFC target: 10\n Port: " FC_B "\n", 4,
		   "port " FC_B " is not listed in the FC record");
	fc_refused("FC:\n Port: 20:01:34:80:0d:20:51\n", 2, "is not a WWN");
	fc_refused("FC:\n Port: 0x2001348\n", 2, "is not a WWN");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: 21-00-00-24-ff-00-00-01\n",
		   5, "initiator WWPN '21-00-00-24-ff-00-00-01' is not a WWN");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1 "\n"
		   " Initiator WWPN: " FC_I1 "\n", 6, "listed twice");
	/* Reported once the record is read, at the Initiator devices line */
	fc_refused(FC_HDR "FC target: 10\n Initiator devices: " FC_I2 " 10\n"
		   " Initiator WWPN: " FC_I1 "\n", 5,
		   "Initiator devices for " FC_I2 ", which has no Initiator WWPN line");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I2 "\n"
		   " Initiator devices: " FC_I2 " 10\n"
		   " Initiator devices: " FC_I2 " 12\n", 7,
		   "second Initiator devices line for " FC_I2);
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I2 "\n"
		   " Initiator devices: " FC_I2 "\n", 6, "at least one");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I2 "\n"
		   " Initiator devices: " FC_I2 " ten\n", 6, "'ten'");
	/* iSCSI fields, in either FC record */
	fc_refused(FC_HDR "FC target: 10\n CHAP name: pbs\n", 5,
		   "'chap name' is an iSCSI field");
	fc_refused(FC_HDR "FC target: 10\n Demo mode: yes\n", 5,
		   "'demo mode' is an iSCSI field");
	fc_refused(FC_HDR "FC target: 10\n Allowed network: 192.0.2.0/24\n", 5,
		   "'allowed network' is an iSCSI field");
	fc_refused(FC_HDR "FC target: 10\n Target name: " W10 "\n", 5,
		   "'target name' is an iSCSI field");
	fc_refused(FC_HDR "FC target: 10\n Initiator CHAP secret: abcdefghijkl\n",
		   5, "'initiator chap secret' is an iSCSI field");
	fc_refused(FC_HDR " Allowed network: 192.0.2.0/24\n", 4,
		   "'allowed network' is an iSCSI field");
	fc_refused(FC_HDR " Base name: " BASE "\n", 4, "'base name' is an iSCSI field");
	fc_refused(FC_HDR "FC target: 10\n Initiator nme: x\n", 5,
		   "unknown FC target field 'initiator nme'");
	fc_refused(FC_HDR "FC:\n", 4, "second FC record");
	fc_refused("FC:\n", 1, "FC record lists no Port");
	fc_refused("FC target: 10\n Initiator WWPN: " FC_I1 "\n", 0,
		   "FC target records need an FC record");
	fc_refused(FC_HDR "FC target: 10\n LUN base: 16\n LUN base: 32\n", 6,
		   "second LUN base line (line 5)");
	fc_refused(FC_HDR "FC target: 10\n LUN base: 16384\n", 5,
		   "LUN base must be 0 to 16383");
	fc_refused(FC_HDR "FC target: 10\n LUN base: 16382\n", 5,
		   "LUN base 16382 puts LUN 2 above 16383");
	/* iSCSI target records still need theirs */
	fc_refused(FC_HDR "iSCSI target: 10\n Initiator name: " I1 "\n", 0,
		   "iSCSI target records need an iSCSI record");

	/* From fab_plan, at the record line */
	fc_refused(FC_HDR "FC target: 99\n", 4, "no Library or Drive 99");
	fc_refused(FC_HDR "FC target: 11\n", 4,
		   "FC target 11: drive belongs to library 10; export the library");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I2 "\n"
		   " Initiator devices: " FC_I2 " 10 21\n", 4,
		   "lists 21, which is neither library 10 nor one of its drives");
	fc_refused(FC_HDR "FC target: 50\n Initiator WWPN: " FC_I2 "\n"
		   " Initiator devices: " FC_I2 " 50\n", 6,
		   "standalone drive; Initiator devices is for libraries");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1 "\n"
		   "FC target: 20\n Initiator WWPN: " FC_I1 "\n", 6,
		   "initiator " FC_I1 " would get mapped LUN 0 from it and from FC target 10 on port " FC_A "; give this record a LUN base");
	fc_refused(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1 "\n"
		   "FC target: 20\n LUN base: 3\n Initiator WWPN: " FC_I1 "\n", 7,
		   "LUN base 3 collides with FC target 10: initiator " FC_I1 " would get mapped LUN 3 from both");
}

void test_plan_fc_no_overlap(void)
{
	/* Different initiators, ports or devices don't overlap */
	TEST_CHECK_(plan_fc_conf(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1
				 "\nFC target: 20\n Initiator WWPN: " FC_I2 "\n",
				 &conf) == 0, "%s", err);
	TEST_CHECK_(plan_fc_conf(FC_HDR "FC target: 10\n Port: " FC_A "\n"
				 " Initiator WWPN: " FC_I1 "\nFC target: 20\n"
				 " Port: " FC_B "\n Initiator WWPN: " FC_I1 "\n",
				 &conf) == 0, "%s", err);
	TEST_CHECK_(plan_fc_conf(FC_HDR "FC target: 10\n Initiator WWPN: " FC_I1
				 "\n Initiator devices: " FC_I1 " 10 11\n"
				 "FC target: 20\n LUN base: 2\n"
				 " Initiator WWPN: " FC_I1 "\n", &conf) == 0,
		    "%s", err);
}

/* fabrics.conf of the cfs_fake FC tests: one port, both libraries */
#define FC_ONE	"FC:\n Port: " FC_A "\n"
static const char CONF_FC_SHARED[] =
	FC_ONE
	"FC target: 10\n"
	" Initiator WWPN: " FC_I1 "\n"
	" Initiator WWPN: " FC_I2 "\n"
	" Initiator devices: " FC_I2 " 10 12\n"
	"FC target: 20\n"
	" LUN base: 16\n"
	" Initiator WWPN: " FC_I1 "\n";

#define FCACL(init, lun)	"fakefc/%s/tpgt_1/acls/" init "/lun_" #lun "/lun%s"

void test_apply_fc_lun_base(void)
{
	char		 p[1024];
	unsigned	 k;

	fc_setup();
	TEST_ASSERT_(plan_fc_conf(CONF_FC_SHARED, &conf) == 0, "%s", err);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	for (k = 0; k <= 4; k++) {
		char lun[16];

		snprintf(p, sizeof(p), "fakefc/%%s/tpgt_1/acls/" FC_I1 "/lun_%u/lun%%s", k);
		snprintf(lun, sizeof(lun), "lun_%u", 10 + k);
		TEST_CHECK_(links_to(p, FC_A, "", lun), "lun_%u -> %s", k, lun);
		snprintf(p, sizeof(p), "fakefc/%%s/tpgt_1/acls/" FC_I1 "/lun_%u/lun%%s", 16 + k);
		snprintf(lun, sizeof(lun), "lun_%u", 20 + k);
		TEST_CHECK_(links_to(p, FC_A, "", lun), "lun_%u -> %s", 16 + k, lun);
		snprintf(p, sizeof(p), "fakefc/%%s/tpgt_1/lun/lun_%u/%s%u%%s",
			 10 + k, k ? "tape" : "lib", 10 + k);
		snprintf(lun, sizeof(lun), "%s%u", k ? "tape" : "lib", 10 + k);
		TEST_CHECK_(links_to(p, FC_A, "", lun), "TPG lun_%u", 10 + k);
	}
	TEST_CHECK(!exists(FCACL(FC_I1, 5), FC_A, ""));
	TEST_CHECK(!exists(FCACL(FC_I1, 21), FC_A, ""));
	/* Initiator devices: the changer and drive 12 only, at 0 and 2 */
	TEST_CHECK(links_to(FCACL(FC_I2, 0), FC_A, "", "lun_10"));
	TEST_CHECK(links_to(FCACL(FC_I2, 2), FC_A, "", "lun_12"));
	TEST_CHECK(!exists(FCACL(FC_I2, 1), FC_A, ""));
	TEST_CHECK(!exists(FCACL(FC_I2, 3), FC_A, ""));
	TEST_CHECK(!exists(FCACL(FC_I2, 16), FC_A, ""));
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

#define REG_FC1	REG("fakefc Node: " FC_I1)

/* A LUN base change renumbers library 20's mappings: a #342 event */
void test_check_fc_lun_base_change(void)
{
	static const char moved[] =
		FC_ONE
		"FC target: 10\n"
		" Initiator WWPN: " FC_I1 "\n"
		" Initiator WWPN: " FC_I2 "\n"
		" Initiator devices: " FC_I2 " 10 12\n"
		"FC target: 20\n"
		" LUN base: 32\n"
		" Initiator WWPN: " FC_I1 "\n";
	char	*out = NULL, *ops = NULL, stderr_buf[2048];
	size_t	 len = 0, olen = 0;
	FILE	*fp;

	fc_setup();
	TEST_ASSERT_(plan_fc_conf(CONF_FC_SHARED, &conf) == 0, "%s", err);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	write_pr("tape22", REG_FC1);

	/* Nothing changes: nothing listed */
	fp = open_memstream(&out, &len);
	TEST_CHECK(fab_check_fc(fp, &conf) == 0);
	fclose(fp);
	TEST_CHECK_(!strcmp(out, ""), "check: %s", out);
	free(out);

	TEST_ASSERT_(plan_fc_conf(moved, &conf) == 0, "%s", err);
	fp = open_memstream(&out, &len);
	TEST_CHECK(fab_check_fc(fp, &conf) == 1);
	fclose(fp);
	TEST_CHECK_(strstr(out, FC_A ": initiator " FC_I1
			   " loses mapped LUN 18 (TPG LUN 22)\n") != NULL,
		    "check: %s", out);
	TEST_CHECK_(strstr(out, FC_A ": initiator " FC_I1
			   " loses mapped LUN 16 (TPG LUN 20)\n") != NULL,
		    "check: %s", out);
	/* Library 10's mappings stay */
	TEST_CHECK_(!strstr(out, "(TPG LUN 1"), "check: %s", out);
	TEST_CHECK_(strstr(out, FC_A " LUN 22 would drop the persistent reservation registrations on backstore tape22 of: "
			   REG_FC1 "\n") != NULL, "check: %s", out);
	TEST_CHECK_(!strstr(out, "LUN 20 would drop"), "check: %s", out);
	free(out);

	/* apply refuses (exit 3) and changes nothing */
	cfs_fake_log = open_memstream(&ops, &olen);
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == -2);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	TEST_CHECK_(strstr(err, "LUN 22 would drop the persistent reservation registrations on backstore tape22 of: " REG_FC1)
		    != NULL, "error: %s", err);
	TEST_CHECK_(!strcmp(ops, ""), "changed:\n%s", ops);
	free(ops);
	TEST_CHECK(links_to(FCACL(FC_I1, 18), FC_A, "", "lun_22"));

	/* -f goes ahead, with the registrations as warnings: the mappings
	 * move to 32 + slot */
	fab_force = 1;
	TEST_CHECK_(apply_all_stderr(stderr_buf, sizeof(stderr_buf)) == 0,
		    "%s", err);
	fab_force = 0;
	TEST_CHECK_(strstr(stderr_buf, "warning: " FC_A " LUN 22: dropping these persistent reservation registrations on backstore tape22: "
			   REG_FC1 "\n") != NULL, "stderr: %s", stderr_buf);
	TEST_CHECK(links_to(FCACL(FC_I1, 34), FC_A, "", "lun_22"));
	TEST_CHECK(!exists(FCACL(FC_I1, 18), FC_A, ""));
	TEST_CHECK(links_to(FCACL(FC_I1, 2), FC_A, "", "lun_12"));
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

void test_warn_fc_no_lun0(void)
{
	char	*out = NULL;
	size_t	 len = 0;
	FILE	*fp;

	TEST_ASSERT_(plan_fc_conf(FC_ONE "FC target: 10\n"
				  " Initiator WWPN: " FC_I2 "\n"
				  " Initiator devices: " FC_I2 " 11 12\n"
				  "FC target: 20\n LUN base: 16\n"
				  " Initiator WWPN: " FC_I1 "\n", &conf) == 0,
		     "%s", err);
	fp = open_memstream(&out, &len);
	fab_conf_warn(&conf, fp, "f");
	fclose(fp);
	TEST_CHECK_(!strcmp(out,
		"f: FC port " FC_A ": initiator " FC_I2 " has no LUN 0, so it sees LIO's virtual LUN 0 there\n"
		"f: FC port " FC_A ": initiator " FC_I1 " has no LUN 0, so it sees LIO's virtual LUN 0 there\n"),
		"warnings: %s", out);
	free(out);
}

/* ---- degraded ports, foreign targets, fences (fab_apply_all) ---- */

/* fab_apply_all() with its configfs changes in *log (to free) */
static int apply_logged(char **log)
{
	size_t	len = 0;
	int	r;

	cfs_fake_log = open_memstream(log, &len);
	r = fab_apply_all(&conf, err, sizeof(err));
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	return r;
}

static char *status_all_text(void)
{
	static char	*out;
	size_t		 len = 0;
	FILE		*fp;

	free(out);
	out = NULL;
	fp = open_memstream(&out, &len);
	fab_status_all(fp, &conf);
	fclose(fp);
	return out;
}

/* Library 10 for I1 and I2 on FC_A */
static void fc_two_initiators(void)
{
	struct fab_fc_target *r = fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);

	strcpy(r->initiators[r->n_initiators++], FC_I2);
}

void test_degraded_port(void)
{
	fc_setup();
	fake_fc_host("host6", FC_B, "fakefc_pci");
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	conf.fc_targets[0].n_ports = 0;		/* both ports */
	fc_port(&conf, FC_B);
	strcpy(fakefc_down, FC_A);
	/* Port A is left alone, port B applied: 1, exit 4 */
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_A ": link down"), "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(links_to(FCACL(FC_I1, 1), FC_B, "", "lun_11"));
	TEST_CHECK_(strstr(status_all_text(), "{\"wwpn\":\"" FC_A "\",\"fabric\":\"fakefc\",\"driver\":\"fakefc_pci\",\"host\":\"host5\",\"link_state\":null,\"speed\":null,\"degraded_reason\":\"link down\"")
		    != NULL, "status: %s", status_all_text());
	/* Any other failure still stops the run: exit 1 */
	fakefc_fail_tpg = 1;
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == -1);
	fakefc_fail_tpg = 0;
	TEST_CHECK_(strstr(err, FC_B ": cannot set TPG attributes") != NULL,
		    "error: %s", err);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

void test_foreign_target_adopt(void)
{
	char	p[1024], *log = NULL;
	int	i;

	fc_setup();
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	/* Made by hand: not this tool's */
	snprintf(p, sizeof(p), "mkdir -p %s/fakefc/" FC_A "/tpgt_1/acls/" FC_I2,
		 cfs_root);
	TEST_ASSERT(system(p) == 0);
	for (i = 0; i < 2; i++) {
		TEST_CHECK(apply_logged(&log) == 1);
		TEST_CHECK_(strstr(err, "FC port " FC_A ": not owned") != NULL,
			    "error: %s", err);
		TEST_CHECK_(!strstr(log, "fakefc/" FC_A), "wrote:\n%s", log);
		free(log);
		log = NULL;
		TEST_CHECK_(!strcmp(state_text(), ""), "state: %s", state_text());
	}
	TEST_CHECK_(strstr(status_all_text(), "\"degraded_reason\":\"not owned: fakefc/" FC_A)
		    != NULL, "status: %s", status_all_text());
	TEST_CHECK(fab_adopt(&conf, "0x200134800D2051A9", err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "not listed in the FC record") != NULL,
		    "error: %s", err);
	TEST_CHECK_(fab_adopt(&conf, FC_A, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	/* Adopted: configured as planned, its stray ACL removed */
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(links_to(FCACL(FC_I1, 2), FC_A, "", "lun_12"));
	TEST_CHECK(!exists("fakefc/%s/tpgt_1/acls/" FC_I2 "%s", FC_A, ""));
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fc_teardown();
}

void test_driver_swap(void)
{
	char p[1024];

	fc_setup();
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1%s", FC_A, ""));
	/* The PCI function is rebound to an initiator driver */
	snprintf(p, sizeof(p), "mkdir -p %s/sys/bus/pci/drivers/lpfc && "
		 "ln -sfn ../../../bus/pci/drivers/lpfc %s/sys/devices/pci0000:00/0000:05:00.0/driver",
		 root, root);
	TEST_ASSERT(system(p) == 0);
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(strstr(err, "FC port " FC_A ": host5: driver lpfc is not a target driver")
		    != NULL, "error: %s", err);
	/* The old fabric's target for the port is a leftover: removed */
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK_(!strcmp(state_text(), ""), "state: %s", state_text());
	fc_teardown();
}

#define ACLDIR(init)	"fakefc/" FC_A "/tpgt_1/acls/" init

void test_fence_session_present(void)
{
	char	*log = NULL;

	fc_setup();
	fc_two_initiators();
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	/* I2 is revoked while it stays logged in */
	conf.fc_targets[0].n_initiators = 1;
	fakefc_session = 1;
	fab_fence_timeout = 2;
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(strstr(log, "unlink " ACLDIR(FC_I2) "/lun_0/lun\n"
			   "rmdir " ACLDIR(FC_I2) "/lun_0\n") &&
		    strstr(log, "rmdir " ACLDIR(FC_I2) "/lun_2\n"),
		    "mappings not unlinked:\n%s", log);
	TEST_CHECK_(!strstr(log, "rmdir " ACLDIR(FC_I2) "\n"),
		    "ACL removed:\n%s", log);
	free(log);
	log = NULL;
	TEST_CHECK(exists(ACLDIR(FC_I2) "%s%s", "", ""));
	TEST_CHECK_(strstr(status_all_text(), "{\"name\":\"" FC_I2 "\",\"configured\":false,\"present\":true,\"logged_in\":true,\"acl_retained\":\"session active\"")
		    != NULL, "status: %s", status_all_text());
	/* Logged out: the next apply removes it */
	fakefc_session = 0;
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(strstr(log, "rmdir " ACLDIR(FC_I2) "\n") != NULL,
		    "ACL kept:\n%s", log);
	free(log);
	TEST_CHECK(!exists(ACLDIR(FC_I2) "%s%s", "", ""));
	TEST_CHECK(exists(ACLDIR(FC_I1) "/lun_2%s%s", "", ""));
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

/* A session the fabric can't tell about: the ACL is kept without waiting */
void test_fence_session_unknown(void)
{
	time_t t0;

	fc_setup();
	fc_two_initiators();
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	conf.fc_targets[0].n_initiators = 1;
	fakefc_session = -1;
	t0 = time(NULL);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK_(time(NULL) - t0 < 5, "waited %ld s of %d",
		    (long)(time(NULL) - t0), fab_fence_timeout);
	TEST_CHECK(exists(ACLDIR(FC_I2) "%s%s", "", ""));
	TEST_CHECK(!exists(ACLDIR(FC_I2) "/lun_0%s%s", "", ""));
	TEST_CHECK_(strstr(status_all_text(), "\"logged_in\":null,\"acl_retained\":\"session unknown\"")
		    != NULL, "status: %s", status_all_text());
	fakefc_session = 0;
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

void test_fence_reversal(void)
{
	char	*log = NULL;

	fc_setup();
	fc_two_initiators();
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	conf.fc_targets[0].n_initiators = 1;
	fakefc_session = 1;
	fab_fence_timeout = 0;
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists(ACLDIR(FC_I2) "/lun_0%s%s", "", ""));
	/* Re-added: the retained ACL is reused, its mappings come back */
	conf.fc_targets[0].n_initiators = 2;
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(!strstr(log, "mkdir " ACLDIR(FC_I2) "\n") &&
		    !strstr(log, "rmdir "), "ACL not reused:\n%s", log);
	TEST_CHECK_(strstr(log, "mkdir " ACLDIR(FC_I2) "/lun_0\n") != NULL,
		    "mapping not recreated:\n%s", log);
	free(log);
	TEST_CHECK(links_to(FCACL(FC_I2, 1), FC_A, "", "lun_11"));
	fakefc_session = 0;
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

void test_fence_revoke_one_library(void)
{
	char	*log = NULL;

	fc_setup();
	fc_lib(&conf, 10, 2, 0, FC_A, FC_I1);
	fc_lib(&conf, 20, 2, 16, FC_A, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	/* Library 10 is revoked from I1, which keeps library 20 */
	strcpy(conf.fc_targets[0].initiators[0], FC_I2);
	fakefc_session = 1;
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(strstr(log, "rmdir " ACLDIR(FC_I1) "/lun_0\n") &&
		    strstr(log, "rmdir " ACLDIR(FC_I1) "/lun_2\n"),
		    "library 10 not unmapped:\n%s", log);
	TEST_CHECK_(!strstr(log, "lun_16") && !strstr(log, "lun_17") &&
		    !strstr(log, "rmdir " ACLDIR(FC_I1) "\n"),
		    "library 20 or the ACL touched:\n%s", log);
	free(log);
	TEST_CHECK(links_to(FCACL(FC_I1, 16), FC_A, "", "lun_20"));
	TEST_CHECK(links_to(FCACL(FC_I1, 18), FC_A, "", "lun_22"));
	fakefc_session = 0;
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

/* remove with sessions up: backstores freed, empty ACLs kept */
static void remove_live(int disable)
{
	char	*log = NULL, *enable, *last;
	size_t	 len = 0;

	fc_setup();
	fc_two_initiators();
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	fakefc_session = 1;
	fakefc_disable = disable;
	fab_fence_timeout = 0;
	cfs_fake_log = open_memstream(&log, &len);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	TEST_CHECK_(strstr(err, "kept the empty ACLs") != NULL, "error: %s", err);
	TEST_CHECK_(strstr(log, "unlink " ACLDIR(FC_I2) "/lun_1/lun\n") &&
		    strstr(log, "unlink fakefc/" FC_A "/tpgt_1/lun/lun_12/tape12\n") &&
		    strstr(log, "rmdir fakefc/" FC_A "/tpgt_1/lun/lun_10\n"),
		    "not unlinked:\n%s", log);
	TEST_CHECK(!exists("fakefc/%s/tpgt_1/lun/lun_10%s", FC_A, ""));
	TEST_CHECK(!exists(ACLDIR(FC_I1) "/lun_0%s%s", "", ""));
	TEST_CHECK(exists(ACLDIR(FC_I1) "%s%s", "", ""));
	TEST_CHECK(exists(ACLDIR(FC_I2) "%s%s", "", ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	enable = strstr(log, "write fakefc/" FC_A "/tpgt_1/enable 0\n");
	last = strstr(log, "rmdir fakefc/" FC_A "/tpgt_1/lun/lun_12\n");
	if (disable)
		TEST_CHECK_(enable && last && enable > last,
			    "enable=0 not after the LUN unlinks:\n%s", log);
	else
		TEST_CHECK_(!enable, "enable written:\n%s", log);
	free(log);
	/* Once logged out, the next remove finishes */
	fakefc_session = 0;
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fc_teardown();
}

void test_remove_live_session(void)
{
	remove_live(1);
	remove_live(0);
}

void test_fence_marker(void)
{
	char	*log = NULL, p[1024];

	fc_setup();
	fc_two_initiators();
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	/* An earlier run never came back from removing I2's ACL */
	put_state("fakefc " FC_A "\nin progress: fakefc/" FC_A "/tpgt_1 "
		  FC_I2 " rmdir\n");
	conf.fc_targets[0].n_initiators = 1;
	conf.fc_targets[0].luns[2].id = 13;	/* I1 changes too: drive 13 */
	strcpy(conf.fc_targets[0].luns[2].backstore, "tape13");
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(!strstr(log, ACLDIR(FC_I2)), "wrote under I2:\n%s", log);
	TEST_CHECK_(strstr(log, "symlink " ACLDIR(FC_I1) "/lun_2/lun") != NULL,
		    "I1 not reconciled:\n%s", log);
	free(log);
	log = NULL;
	TEST_CHECK_(strstr(status_all_text(), "{\"name\":\"" FC_I2 "\",\"configured\":false,\"present\":true,\"logged_in\":false,\"acl_retained\":\"pending\",\"fence_stuck\":\"rmdir\"")
		    != NULL, "status: %s", status_all_text());
	TEST_CHECK_(strstr(state_text(), "in progress: ") != NULL,
		    "state: %s", state_text());

	/* The step finished after all: the re-check drops the marker */
	snprintf(p, sizeof(p), "rm -rf %s/" ACLDIR(FC_I2), cfs_root);
	TEST_ASSERT(system(p) == 0);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* --force-clear drops it, and the ACL is fenced again */
	conf.fc_targets[0].n_initiators = 2;
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	conf.fc_targets[0].n_initiators = 1;
	put_state("fakefc " FC_A "\nin progress: fakefc/" FC_A "/tpgt_1 "
		  FC_I2 " rmdir\n");
	strcpy(fab_force_clear_wwn, FC_A);
	strcpy(fab_force_clear_acl, FC_I2);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists(ACLDIR(FC_I2) "%s%s", "", ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

/* A remove that ended between a step and its marker: the next one goes on */
void test_remove_marker_retry(void)
{
	char	p[1024];

	fc_setup();
	fc_two_initiators();
	fakefc_disable = 1;
	fab_fence_timeout = 0;
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);

	/* I2's ACL is stuck and I1 is logged in: both are reported */
	put_state("fakefc " FC_A "\nin progress: fakefc/" FC_A "/tpgt_1 "
		  FC_I2 " rmdir\n");
	fakefc_session = 1;
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(strstr(err, "still logged in") &&
		    strstr(err, "never returned: fakefc/" FC_A "/tpgt_1 " FC_I2 " rmdir"),
		    "error: %s", err);
	TEST_CHECK(exists(ACLDIR(FC_I2) "/lun_1%s%s", "", ""));
	fakefc_session = 0;
	unlink(state);
	put_state("fakefc " FC_A "\n");
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);

	/* The TPG still reads enabled: the step may hang, leave it alone */
	put_state("fakefc " FC_A "\nin progress: fakefc/" FC_A "/tpgt_1 - disable\n");
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(strstr(err, "never returned: fakefc/" FC_A "/tpgt_1 - disable") &&
		    !strstr(err, "logged in"), "error: %s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_10%s", FC_A, ""));
	TEST_CHECK_(strstr(state_text(), "in progress: ") != NULL,
		    "state: %s", state_text());

	/* --force-clear names it */
	strcpy(fab_force_clear_wwn, FC_A);
	strcpy(fab_force_clear_acl, "-");
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fab_force_clear_wwn[0] = fab_force_clear_acl[0] = '\0';

	/* The disable is done, only its marker is left */
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	snprintf(p, sizeof(p), "echo 0 > %s/fakefc/" FC_A "/tpgt_1/enable",
		 cfs_root);
	TEST_ASSERT(system(p) == 0);
	put_state("fakefc " FC_A "\nin progress: fakefc/" FC_A "/tpgt_1 - disable\n");
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fc_teardown();
}

#define REG_FC2	REG("fakefc Node: " FC_I2)

void test_exit_precedence(void)
{
	fc_setup();
	fake_fc_host("host6", FC_B, "fakefc_pci");
	fc_two_initiators();
	fc_lib(&conf, 20, 2, 0, FC_B, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	write_pr("tape11", REG_FC2);
	strcpy(fakefc_down, FC_B);
	/* A PR-guard hit and a degraded port: refused (exit 3) */
	conf.fc_targets[0].luns[1].offset = 3;	/* drive 11 moves to LUN 3 */
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, "would drop the persistent reservation registrations on backstore tape11")
		    != NULL, "error: %s", err);
	conf.fc_targets[0].luns[1].offset = 1;
	/* A hard error and a degraded port: exit 1 */
	fakefc_fail_tpg = 1;
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == -1);
	fakefc_fail_tpg = 0;
	/* Only a retained ACL: exit 0 */
	fakefc_down[0] = '\0';
	fakefc_session = 1;
	fab_fence_timeout = 0;
	conf.fc_targets[0].n_initiators = 1;
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(exists(ACLDIR(FC_I2) "%s%s", "", ""));
	fakefc_session = 0;
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	fc_teardown();
}

/* ---- qla2xxx (fake sysfs and debugfs) ---- */

#define FC_C	"20:01:34:80:0d:20:51:aa"
#define QTPG	"qla2xxx/" FC_B "/tpgt_1"
#define QACL(init)	QTPG "/acls/" init

/* Write val to root/rel, creating its directories */
static void put_file(const char *rel, const char *val)
{
	char	 p[1024], *slash;
	FILE	*fp;

	snprintf(p, sizeof(p), "mkdir -p %s/%s", root, rel);
	slash = strrchr(p, '/');
	*slash = '\0';
	TEST_ASSERT(system(p) == 0);
	snprintf(p, sizeof(p), "%s/%s", root, rel);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs(val, fp);
	fclose(fp);
}

static void del_file(const char *rel)
{
	char p[1024];

	snprintf(p, sizeof(p), "%s/%s", root, rel);
	unlink(p);
}

/* The qla2xxx session list of host7 */
static void tgt_sess(const char *sessions)
{
	char text[1024];

	snprintf(text, sizeof(text), "qla2xxx_7\nPort ID   Port Name                Handle\n%s",
		 sessions);
	put_file("debug/qla2xxx/qla2xxx_7/tgt_sess", text);
}

/* host7 runs FC_B under qla2xxx in module mode mode, host mode hmode */
static void qla_setup(const char *mode, const char *hmode)
{
	fc_setup();
	fake_fc_host("host7", FC_B, "qla2xxx");
	fab_fc_fabrics[0] = &fabric_qla2xxx;
	fab_fc_fabrics[1] = NULL;
	put_file("sys/module/qla2xxx/parameters/qlini_mode", mode);
	if (hmode) {
		char text[256];

		/* As qlini_mode_show() prints it (VM 159, Linux 7.3.7) */
		snprintf(text, sizeof(text),
			 "Supported options: enabled | disabled | dual | exclusive\n"
			 "Current selection: %s\n", hmode);
		put_file("sys/class/scsi_host/host7/qlini_mode", text);
	}
	put_file("sys/class/fc_host/host7/port_state", "Online\n");
	put_file("sys/class/fc_host/host7/speed", "16 Gbit\n");
	put_file("sys/module/qla2xxx/parameters/ql2xtgt_tape_enable", "1\n");
	snprintf(fab_debugfs_root, sizeof(fab_debugfs_root), "%s/debug", root);
	tgt_sess("");
	strcpy(fab_kernel_release, "7.3.4-1-pve");
}

static void qla_teardown(void)
{
	fab_kernel_release[0] = '\0';
	snprintf(fab_debugfs_root, sizeof(fab_debugfs_root), "/sys/kernel/debug");
	fc_teardown();
}

void test_qla_valid_wwn(void)
{
	TEST_CHECK(fabric_qla2xxx.valid_wwn(FC_B));
	TEST_CHECK(!fabric_qla2xxx.valid_wwn("20:01:34:80:0D:20:51:A9"));
	TEST_CHECK(!fabric_qla2xxx.valid_wwn("0x200134800d2051a9"));
	TEST_CHECK(!fabric_qla2xxx.valid_wwn("naa.200134800d2051a9"));
	TEST_CHECK(!fabric_qla2xxx.valid_wwn(""));
}

void test_qla_modes(void)
{
	static const struct {
		const char *mode, *hmode, *reason;
	} cases[] = {
		/* accepted */
		{ "disabled", NULL, NULL },
		{ "dual", "disabled", NULL },
		/* refused */
		{ "enabled", NULL, "qlini_mode=enabled makes every port an initiator" },
		{ "exclusive", NULL, "qlini_mode=exclusive switches host7 from initiator to target" },
		{ "dual", "enabled", "host7's is enabled; for the ports fc-prepare lists, mhvtl-fc-target-mode.service writes disabled to /sys/class/scsi_host/host7/qlini_mode at boot" },
		{ "dual", "exclusive", "host7's is exclusive" },
		{ "dual", "dual", "host7's is dual" },
		{ "disabled", "disabled", "host7 has its own qlini_mode (disabled) while the qla2xxx qlini_mode is disabled" },
		{ "dual", NULL, "qla2xxx qlini_mode=dual, but host7 has no qlini_mode of its own" },
	};
	char	reason[256];
	size_t	i;
	int	r;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		qla_setup(cases[i].mode, cases[i].hmode);
		reason[0] = '\0';
		r = fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason));
		if (!cases[i].reason)
			TEST_CHECK_(r == 0, "%s/%s: %s", cases[i].mode,
				    cases[i].hmode ? cases[i].hmode : "-", reason);
		else
			TEST_CHECK_(r == -1 && strstr(reason, cases[i].reason),
				    "%s/%s: %d %s", cases[i].mode,
				    cases[i].hmode ? cases[i].hmode : "-", r, reason);
		qla_teardown();
	}

	/* A per-host file holding just the word */
	qla_setup("dual", NULL);
	put_file("sys/class/scsi_host/host7/qlini_mode", "disabled\n");
	TEST_CHECK_(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == 0,
		    "%s", reason);
	put_file("sys/class/scsi_host/host7/qlini_mode", "enabled\n");
	TEST_CHECK(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == -1);
	TEST_CHECK_(strstr(reason, "host7's is enabled;"), "%s", reason);
	/* Neither form */
	put_file("sys/class/scsi_host/host7/qlini_mode",
		 "Supported options: enabled | disabled | dual | exclusive\n");
	TEST_CHECK(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == -1);
	TEST_CHECK_(!strcmp(reason, "cannot read the mode from host7/qlini_mode"),
		    "%s", reason);
	qla_teardown();

	/* No module loaded */
	qla_setup("disabled", NULL);
	del_file("sys/module/qla2xxx/parameters/qlini_mode");
	TEST_CHECK(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == -1);
	TEST_CHECK_(strstr(reason, "cannot read the qla2xxx parameter qlini_mode"),
		    "%s", reason);
	qla_teardown();
}

void test_qla_link(void)
{
	char	reason[256];

	qla_setup("disabled", NULL);
	fab_link_wait = 0;
	/* No link before the target is enabled: not degraded */
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	TEST_CHECK(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == 0);
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	/* Enabled by this apply, link still down after the wait: exit 4 */
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 1, "%s", err);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": host7: link Linkdown"),
		    "%s", err);
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_1/lun%s%s", "", "", "lun_11"));
	/* Enabled, link down: degraded by its link (1), left alone, exit 4 */
	TEST_CHECK(fabric_qla2xxx.check_port(FC_B, reason, sizeof(reason)) == 1);
	TEST_CHECK_(!strcmp(reason, "host7: link Linkdown"), "%s", reason);
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": host7: link Linkdown"),
		    "%s", err);
	put_file("sys/class/fc_host/host7/port_state", "Online\n");
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	qla_teardown();
}

/*
 * The port's link stays down after the TPG this apply created is enabled
 * (VM 159 V2 step 5: systemctl restart with the initiator port down). The
 * target is applied in full, and the run is degraded by the link (exit 4)
 * instead of succeeding; once the link is up the same apply returns 0.
 */
void test_qla_link_down_after_enable(void)
{
	char *log = NULL;

	qla_setup("disabled", NULL);
	fab_link_wait = 0;
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": host7: link Linkdown"),
		    "%s", err);
	TEST_CHECK_(strstr(log, "write " QTPG "/enable 1\n") != NULL, "%s", log);
	free(log);
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK_(!strcmp(state_text(), "qla2xxx " FC_B "\n"),
		    "state: %s", state_text());
	put_file("sys/class/fc_host/host7/port_state", "Online\n");
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	qla_teardown();
}

static int fakefc_b_link_down(const char *wwn, char *reason, size_t len)
{
	if (strcmp(wwn, FC_B))
		return 0;
	snprintf(reason, len, "link Linkdown");
	return 1;
}

/* A target another tool makes while apply runs stays "not owned" when the
 * link of its port is down too */
void test_late_foreign_target_link_down(void)
{
	struct fabric_ops ops = fabric_fakefc;

	fake_setup();
	plan_fc();
	ops.check_port = fakefc_b_link_down;
	fab_link_wait = 0;
	fakefc_race = FC_B;
	TEST_CHECK(fab_apply(&ops, &conf, err, sizeof(err)) == 1);
	fakefc_race = NULL;
	TEST_CHECK_(strstr(err, FC_B ": not owned") != NULL, "error: %s", err);
	TEST_CHECK_(!strstr(err, "Linkdown"), "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s/tpgt_1%s", FC_B, ""));
	fake_teardown();
}

void test_qla_apply_tpg(void)
{
	char		*log = NULL, *gen, *lun, p[2048];
	const char	*st;

	qla_setup("dual", "disabled");
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	TEST_ASSERT_(apply_logged(&log) == 0, "%s", err);
	gen = strstr(log, "write " QTPG "/attrib/generate_node_acls 0\n");
	lun = strstr(log, "mkdir " QTPG "/lun/lun_");
	TEST_CHECK_(gen && lun && gen < lun,
		    "generate_node_acls=0 not before the first LUN:\n%s", log);
	TEST_CHECK_(strstr(log, "write " QTPG "/attrib/cache_dynamic_acls 0\n") &&
		    strstr(log, "write " QTPG "/attrib/demo_mode_write_protect 1\n") &&
		    strstr(log, "write " QTPG "/attrib/cache_dynamic_acls 0\n") < lun,
		    "attributes:\n%s", log);
	free(log);
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK_(!strcmp(state_text(), "qla2xxx " FC_B "\n"),
		    "state: %s", state_text());
	st = status_all_text();
	TEST_CHECK_(strstr(st, "{\"wwpn\":\"" FC_B "\",\"fabric\":\"qla2xxx\","
			   "\"driver\":\"qla2xxx\",\"host\":\"host7\","
			   "\"link_state\":\"Online\",\"speed\":\"16 Gbit\","
			   "\"degraded_reason\":null,\"fc_tape\":true,"
			   "\"experimental\":false,\"rtpi\":null,\"present\":true,"
			   "\"enabled\":true,\"generate_node_acls\":0,"
			   "\"cache_dynamic_acls\":0,\"demo_mode_login_only\":null,"),
		    "status: %s", st);
	TEST_CHECK_(strstr(st, "\"warnings\":[]}"), "status: %s", st);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);

	/* An attribute that doesn't read back as written fails the apply */
	snprintf(p, sizeof(p), "mkdir -p %s/" QTPG "/attrib && ln -s /dev/null %s/"
		 QTPG "/attrib/generate_node_acls", cfs_root, cfs_root);
	TEST_ASSERT(system(p) == 0);
	put_state("qla2xxx " FC_B "\n");
	TEST_CHECK(fab_apply_all(&conf, err, sizeof(err)) == -1);
	TEST_CHECK_(strstr(err, FC_B ": cannot set TPG attributes"), "%s", err);
	TEST_CHECK(!exists(QTPG "/lun/lun_0%s%s", "", ""));
	qla_teardown();
}

void test_qla_session_present(void)
{
	char tpg[1024];

	qla_setup("disabled", NULL);
	snprintf(tpg, sizeof(tpg), "%s/" QTPG, cfs_root);
	/* No debugfs: unknown */
	del_file("debug/qla2xxx/qla2xxx_7/tgt_sess");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == -1);
	/* No target yet: only the host line, unknown */
	put_file("debug/qla2xxx/qla2xxx_7/tgt_sess", "qla2xxx_7\n");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == -1);
	tgt_sess("");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == 0);
	tgt_sess("01:02:00  " FC_I2 "  1\n01:03:00  " FC_I1 "  2\n");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == 1);
	/* VM 159 (Linux 7.3.7), the LPe31004 logged in with loop_id 0 */
	put_file("debug/qla2xxx/qla2xxx_7/tgt_sess",
		 "qla2xxx_7\n"
		 "Port ID   Port Name                Handle\n"
		 "00:00:02  10:00:00:90:fa:cc:8d:7d  0\n");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, "10:00:00:90:fa:cc:8d:7d") == 1);
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == 0);
	/* Listed after logout with FC_NO_LOOP_ID */
	tgt_sess("01:03:00  " FC_I1 "  4096\n");
	TEST_CHECK(fabric_qla2xxx.session_present(tpg, FC_I1) == 0);
	qla_teardown();
}

/* remove with I1 logged in, on kernel release */
static void qla_remove_live(const char *release, int disables)
{
	char	*log = NULL, *enable, *last;
	size_t	 len = 0;

	qla_setup("disabled", NULL);
	strcpy(fab_kernel_release, release);
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	tgt_sess("01:03:00  " FC_I1 "  2\n");
	fab_fence_timeout = 0;
	TEST_CHECK(fabric_qla2xxx.disable_on_remove() == disables);
	cfs_fake_log = open_memstream(&log, &len);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	enable = strstr(log, "write " QTPG "/enable 0\n");
	last = strstr(log, "rmdir " QTPG "/lun/lun_10\n");
	if (disables)
		TEST_CHECK_(enable && last && enable > last, "%s:\n%s", release, log);
	else
		TEST_CHECK_(!enable && last, "%s:\n%s", release, log);
	free(log);
	TEST_CHECK(exists(QACL(FC_I1) "%s%s", "", ""));
	TEST_CHECK(!exists(QTPG "/lun/lun_0%s%s", "", ""));
	/* Logged out */
	tgt_sess("");
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("qla2xxx/" FC_B "%s%s", "", ""));
	qla_teardown();
}

void test_qla_enable_policy(void)
{
	const char *st;

	qla_remove_live("7.3.4-1-pve", 1);
	qla_remove_live("6.12.118+deb13-amd64", 0);

	qla_setup("disabled", NULL);
	strcpy(fab_kernel_release, "6.12.118+deb13-amd64");
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	st = status_all_text();
	TEST_CHECK_(strstr(st, "\"warnings\":[\"tcm_qla2xxx on kernel 6.12.118+deb13-amd64: ")
		    != NULL, "status: %s", st);
	qla_teardown();
}

void test_qla_fence(void)
{
	char		*log = NULL;
	struct fab_fc_target *r;

	qla_setup("disabled", NULL);
	r = fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	strcpy(r->initiators[r->n_initiators++], FC_I2);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	/* I2 revoked while logged in: unmapped, ACL kept */
	r->n_initiators = 1;
	tgt_sess("01:03:00  " FC_I2 "  2\n");
	fab_fence_timeout = 0;
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(strstr(log, "unlink " QACL(FC_I2) "/lun_0/lun\n") &&
		    !strstr(log, "rmdir " QACL(FC_I2) "\n"), "%s", log);
	free(log);
	TEST_CHECK_(strstr(status_all_text(), "{\"name\":\"" FC_I2 "\",\"configured\":false,"
			   "\"present\":true,\"logged_in\":true,"
			   "\"acl_retained\":\"session active\",\"fence_stuck\":null,"
			   "\"mapped_luns\":[],\"planned_luns\":[]}"), "status: %s", status_all_text());
	/* Logged out: removed */
	tgt_sess("01:03:00  " FC_I2 "  4096\n");
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists(QACL(FC_I2) "%s%s", "", ""));
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	qla_teardown();
}

/* VM 159 (Linux 7.3.7): the LPe31004 port offline, as tgt_sess lists it */
#define SESS_GONE(init)	"00:00:02  " init "  4096\n"
#define SESS_UP(init)	"00:00:02  " init "  0\n"

/* Library 10 on FC_B for I1 and I2, I2 then revoked while logged in */
static struct fab_fc_target *qla_retained_i2(void)
{
	struct fab_fc_target *r;

	qla_setup("disabled", NULL);
	r = fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	strcpy(r->initiators[r->n_initiators++], FC_I2);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	r->n_initiators = 1;
	tgt_sess(SESS_UP(FC_I2));
	fab_fence_timeout = 0;
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT(exists(QACL(FC_I2) "%s%s", "", ""));
	return r;
}

/*
 * Point to point: the revoked initiator going offline takes the link
 * down. The degraded port still loses the dropped ACL whose session is
 * gone, and nothing else.
 */
void test_qla_link_down_retires_acl(void)
{
	char	*log = NULL, *line;

	qla_retained_i2();
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");

	/* Still logged in, or unknown: kept */
	tgt_sess(SESS_UP(FC_I2));
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;
	del_file("debug/qla2xxx/qla2xxx_7/tgt_sess");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;

	/* Gone: the ACL alone is removed, the exit stays degraded */
	tgt_sess(SESS_GONE(FC_I2) SESS_GONE(FC_I1));
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_B ": host7: link Linkdown"),
		    "%s", err);
	for (line = log; line && *line; line = strchr(line, '\n') + 1)
		TEST_CHECK_(!strncmp(line, "rmdir " QACL(FC_I2) "\n",
				     strlen("rmdir " QACL(FC_I2) "\n")),
			    "other change:\n%s", log);
	TEST_CHECK_(strstr(log, "rmdir " QACL(FC_I2) "\n") != NULL, "%s", log);
	free(log);
	TEST_CHECK(!exists(QACL(FC_I2) "%s%s", "", ""));
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK_(!strcmp(state_text(), "qla2xxx " FC_B "\n"),
		    "state: %s", state_text());
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 0);
	qla_teardown();
}

/* Degraded for any other reason: nothing is removed, link or not */
void test_qla_degraded_keeps_acl(void)
{
	char *log = NULL;

	qla_retained_i2();
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	tgt_sess(SESS_GONE(FC_I2));
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "enabled\n");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "disabled\n");
	/* Not owned (the state lost) */
	put_state("");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(strstr(err, "not owned"), "%s", err);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;
	/* A stuck marker on the ACL */
	put_state("qla2xxx " FC_B "\nin progress: qla2xxx/" FC_B "/tpgt_1 "
		  FC_I2 " rmdir\n");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;
	/* A stuck marker on the TPG */
	put_state("qla2xxx " FC_B "\nin progress: qla2xxx/" FC_B "/tpgt_1 - disable\n");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(strstr(err, "fence stuck: disable"), "%s", err);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	TEST_CHECK(exists(QACL(FC_I2) "%s%s", "", ""));
	qla_teardown();
}

/* remove with the initiators offline and the link down */
void test_qla_remove_link_down(void)
{
	qla_retained_i2();
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	tgt_sess(SESS_GONE(FC_I1) SESS_GONE(FC_I2));
	TEST_CHECK_(fab_remove_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!exists("qla2xxx/" FC_B "%s%s", "", ""));
	TEST_CHECK(access(state, F_OK) != 0);
	qla_teardown();
}

/*
 * A hand-wired TPG (VM 159): TPG lun_0..2, links named by targetcli. status
 * shows the live mappings apart from the planned ones
 */
void test_qla_live_mappings(void)
{
	char		 p[2048];
	const char	*st;
	int		 i;

	qla_setup("disabled", NULL);
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	for (i = 0; i < 3; i++) {
		snprintf(p, sizeof(p), "mkdir -p %s/" QACL(FC_I1) "/lun_%d %s/" QTPG
			 "/lun/lun_%d && ln -s ../../lun/lun_%d %s/" QACL(FC_I1)
			 "/lun_%d/a1b2c3d4%d", cfs_root, i, cfs_root, i, i, cfs_root,
			 i, i);
		TEST_ASSERT(system(p) == 0);
	}
	put_state("qla2xxx " FC_B "\n");
	st = status_all_text();
	TEST_CHECK_(strstr(st, "\"mapped_luns\":[{\"mapped_lun\":0,\"tpg_lun\":0},"
			   "{\"mapped_lun\":1,\"tpg_lun\":1},{\"mapped_lun\":2,\"tpg_lun\":2}],"
			   "\"planned_luns\":[{\"mapped_lun\":0,\"tpg_lun\":10},"
			   "{\"mapped_lun\":1,\"tpg_lun\":11},{\"mapped_lun\":2,\"tpg_lun\":12}]"),
		    "status: %s", st);
	qla_teardown();
}

/* ---- efct ---- */

#define FC_E	"10:00:00:90:fa:cc:8d:7c"
#define ETPG	"efct/" FC_E "/tpgt_1"
#define EACL(init)	ETPG "/acls/" init

/* host9 runs FC_E under efct (driver_override), link up */
static void efct_ports(void)
{
	fake_fc_host("host9", FC_E, "efct");
	put_file("sys/class/fc_host/host9/port_state", "Online\n");
	put_file("sys/class/fc_host/host9/speed", "16 Gbit\n");
	snprintf(fab_firmware_root, sizeof(fab_firmware_root), "%s/firmware",
		 root);
	fab_link_wait = 0;
}

static void efct_setup(void)
{
	fc_setup();
	efct_ports();
	fab_fc_fabrics[0] = &fabric_efct;
	fab_fc_fabrics[1] = NULL;
}

/*
 * FC_E's TPG as efct shows it right after mkdir (enable 0, the driver's
 * attribute defaults), owned. sdw: what attrib/session_deletion_wait reads,
 * "0" as on a kernel whose attribute files miss the TPG.
 */
static void efct_tpg(const char *sdw)
{
	FILE *fp;

	put_file("target/" ETPG "/enable", "0\n");
	put_file("target/" ETPG "/rtpi", "0x0\n");
	put_file("target/" ETPG "/attrib/session_deletion_wait", sdw);
	put_file("target/" ETPG "/attrib/demo_mode_login_only", "1\n");
	put_file("target/" ETPG "/attrib/generate_node_acls", "1\n");
	fp = fopen(state, "a");
	TEST_ASSERT(fp != NULL);
	fputs("efct " FC_E "\n", fp);
	fclose(fp);
}

void test_efct_apply_tpg(void)
{
	char		*log = NULL, *login, *gen, *lun, *enable;
	const char	*st;

	efct_setup();
	efct_tpg("1\n");
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	TEST_ASSERT_(apply_logged(&log) == 0, "%s", err);
	login = strstr(log, "write " ETPG "/attrib/demo_mode_login_only 1\n");
	gen = strstr(log, "write " ETPG "/attrib/generate_node_acls 0\n");
	lun = strstr(log, "mkdir " ETPG "/lun/lun_");
	enable = strstr(log, "write " ETPG "/enable 1\n");
	TEST_CHECK_(login && gen && lun && login < gen && gen < lun,
		    "attributes not before the first LUN:\n%s", log);
	TEST_CHECK_(enable && enable > lun, "enable:\n%s", log);
	TEST_CHECK_(!strstr(log, "session_deletion_wait"), "%s", log);
	free(log);
	log = NULL;
	TEST_CHECK(links_to(EACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	st = status_all_text();
	TEST_CHECK_(strstr(st, "{\"wwpn\":\"" FC_E "\",\"fabric\":\"efct\","
			   "\"driver\":\"efct\",\"host\":\"host9\","
			   "\"link_state\":\"Online\",\"speed\":\"16 Gbit\","
			   "\"degraded_reason\":null,\"fc_tape\":false,"
			   "\"experimental\":true,\"rtpi\":0,\"present\":true,"
			   "\"enabled\":true,\"generate_node_acls\":0,"
			   "\"cache_dynamic_acls\":null,\"demo_mode_login_only\":1,"
			   "\"demo_attributes\":\"verified\","),
		    "status: %s", st);
	TEST_CHECK_(strstr(st, "\"warnings\":[]}"), "status: %s", st);

	/* Enabled: not written again */
	TEST_ASSERT_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(!strstr(log, "/enable"), "%s", log);
	free(log);
	fc_teardown();
}

/*
 * attrib/session_deletion_wait doesn't read 1: the attribute files don't
 * reach the TPG, so nothing is written there; apply goes on
 */
void test_efct_attrs_unverifiable(void)
{
	char *log = NULL;

	efct_setup();
	efct_tpg("0\n");
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	TEST_ASSERT_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(!strstr(log, "/attrib/"), "wrote attributes:\n%s", log);
	TEST_CHECK_(strstr(log, "write " ETPG "/enable 1\n") != NULL, "%s", log);
	free(log);
	TEST_CHECK_(strstr(status_all_text(), "\"demo_attributes\":\"unverifiable\","),
		    "status: %s", status_all_text());
	fc_teardown();
}

/* An attribute that doesn't read back: reported, not fatal */
void test_efct_attrs_mismatch(void)
{
	char p[2048];

	efct_setup();
	efct_tpg("1\n");
	snprintf(p, sizeof(p), "rm %s/" ETPG "/attrib/generate_node_acls && "
		 "ln -s /dev/null %s/" ETPG "/attrib/generate_node_acls",
		 cfs_root, cfs_root);
	TEST_ASSERT(system(p) == 0);
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(links_to(EACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK_(strstr(status_all_text(), "\"demo_attributes\":\"mismatch\","),
		    "status: %s", status_all_text());
	fc_teardown();
}

/* A TPG other than tpgt_1: degraded, nothing created */
void test_efct_second_tpg(void)
{
	char	*log = NULL;
	char	 reason[256];

	efct_setup();
	efct_tpg("1\n");
	put_file("target/efct/" FC_E "/tpgt_2/enable", "0\n");
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(strstr(err, "FC port " FC_E ": efct/" FC_E "/tpgt_2 exists: efct runs one TPG per port"),
		    "%s", err);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	log = NULL;

	/* Only tpgt_2, no state: still no tpgt_1 */
	fc_teardown();
	efct_setup();
	put_file("target/efct/" FC_E "/tpgt_2/enable", "1\n");
	TEST_CHECK(fabric_efct.check_port(FC_E, reason, sizeof(reason)) == -1);
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(log, ""), "wrote:\n%s", log);
	free(log);
	TEST_CHECK(!exists(ETPG "%s%s", "", ""));
	fc_teardown();
}

void test_efct_enable(void)
{
	char	*log = NULL, reason[256];

	efct_setup();
	efct_tpg("1\n");
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);

	/* Neither 0 nor 1: refused, nothing written to enable */
	put_file("target/" ETPG "/enable", "2\n");
	TEST_CHECK(apply_logged(&log) == -1);
	TEST_CHECK_(strstr(err, FC_E ": cannot enable"), "%s", err);
	TEST_CHECK_(!strstr(log, "/enable"), "%s", log);
	free(log);
	log = NULL;

	/* Written, but the link doesn't come up: degraded by its link */
	put_file("target/" ETPG "/enable", "0\n");
	put_file("sys/class/fc_host/host9/port_state", "Offline\n");
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_E ": host9: link Offline"),
		    "%s", err);
	TEST_CHECK_(strstr(log, "write " ETPG "/enable 1\n") != NULL, "%s", log);
	free(log);
	log = NULL;

	/* Then enable reads 1 with the link down: degraded by its link */
	TEST_CHECK(fabric_efct.check_port(FC_E, reason, sizeof(reason)) == 1);
	TEST_CHECK_(!strcmp(reason, "host9: link Offline"), "%s", reason);
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strstr(log, "/enable"), "%s", log);
	free(log);
	log = NULL;

	/* Link up: enable reads 1, so it isn't written again */
	put_file("sys/class/fc_host/host9/port_state", "Online\n");
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(!strstr(log, "/enable"), "%s", log);
	free(log);
	fc_teardown();
}

/*
 * The efct port's link stays down after the TPG this apply created is
 * enabled (VM 159: the initiator port of a fresh target disabled), mirroring
 * qla_link_down_after_enable: the target is applied in full and the run
 * exits 4 instead of failing; the qla2xxx port of the same apply is served.
 * Once the link is up the same apply returns 0.
 */
void test_efct_link_down_after_enable(void)
{
	char *log = NULL;

	qla_setup("disabled", NULL);
	efct_ports();
	fab_fc_fabrics[1] = &fabric_efct;
	fab_fc_fabrics[2] = NULL;
	efct_tpg("1\n");
	put_file("sys/class/fc_host/host9/port_state", "Linkdown\n");
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	fc_lib(&conf, 20, 2, 0, FC_E, FC_I1);
	TEST_CHECK(apply_logged(&log) == 1);
	TEST_CHECK_(!strcmp(err, "FC port " FC_E ": host9: link Linkdown"),
		    "%s", err);
	TEST_CHECK_(strstr(log, "write " ETPG "/enable 1\n") != NULL, "%s", log);
	free(log);
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK(links_to(EACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_22"));
	TEST_CHECK_(strstr(state_text(), "qla2xxx " FC_B "\n") &&
		    strstr(state_text(), "efct " FC_E "\n"), "state: %s",
		    state_text());
	TEST_CHECK_(strstr(status_all_text(),
			   "\"degraded_reason\":\"host9: link Linkdown\""),
		    "status: %s", status_all_text());
	put_file("sys/class/fc_host/host9/port_state", "Online\n");
	TEST_CHECK_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	qla_teardown();
}

/*
 * No session source: a revoked initiator's ACL is unmapped and kept at
 * once, without waiting out the fence timeout; remove never writes
 * enable and keeps the ACLs (exit 4)
 */
void test_efct_fence(void)
{
	char			*log = NULL;
	struct fab_fc_target	*r;
	time_t			 t0;
	const char		*st;
	size_t			 len = 0;

	efct_setup();
	efct_tpg("1\n");
	r = fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	strcpy(r->initiators[r->n_initiators++], FC_I2);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	r->n_initiators = 1;
	t0 = time(NULL);
	TEST_CHECK_(apply_logged(&log) == 0, "%s", err);
	TEST_CHECK_(time(NULL) - t0 < 5, "waited %ld s", (long)(time(NULL) - t0));
	TEST_CHECK_(strstr(log, "unlink " EACL(FC_I2) "/lun_0/lun\n") &&
		    !strstr(log, "rmdir " EACL(FC_I2) "\n") &&
		    !strstr(log, "/enable"), "%s", log);
	free(log);
	log = NULL;
	st = status_all_text();
	TEST_CHECK_(strstr(st, "{\"name\":\"" FC_I2 "\",\"configured\":false,"
			   "\"present\":true,\"logged_in\":null,"
			   "\"acl_retained\":\"session unknown\",\"fence_stuck\":null,"
			   "\"mapped_luns\":[],\"planned_luns\":[]}") &&
		    strstr(st, "{\"name\":\"" FC_I1 "\",\"configured\":true,"
			   "\"present\":true,\"logged_in\":null,"
			   "\"acl_retained\":null,"), "status: %s", st);

	cfs_fake_log = open_memstream(&log, &len);
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	TEST_CHECK_(strstr(log, "rmdir " ETPG "/lun/lun_10\n") &&
		    !strstr(log, "/enable") && !strstr(log, "rmdir " EACL(FC_I1) "\n"),
		    "%s", log);
	free(log);
	TEST_CHECK(exists(EACL(FC_I1) "%s%s", "", ""));
	TEST_CHECK(exists(EACL(FC_I2) "%s%s", "", ""));
	TEST_CHECK(!exists(ETPG "/lun/lun_10%s%s", "", ""));
	TEST_CHECK_(!strcmp(state_text(), "efct " FC_E "\n"), "state: %s",
		    state_text());
	fc_teardown();
}

/* An efct firmware image in /lib/firmware: warned about, check and status */
void test_efct_firmware_warning(void)
{
	char	*out = NULL;
	size_t	 len = 0;
	FILE	*fp;

	efct_setup();
	fc_lib(&conf, 10, 2, 0, FC_E, FC_I1);
	put_file("firmware/unknown.grp", "x");
	TEST_CHECK_(strstr(status_all_text(), "\"warnings\":[\"efct: ") &&
		    strstr(status_all_text(), "/firmware/unknown.grp exists: efct flashes it"),
		    "status: %s", status_all_text());
	fp = open_memstream(&out, &len);
	TEST_CHECK(fab_check_fc(fp, &conf) == 0);
	fclose(fp);
	TEST_CHECK_(strstr(out, "warning: efct: ") != NULL, "check: %s", out);
	free(out);
	fc_teardown();
}

/* qla2xxx and efct ports from one apply and one state file */
void test_efct_mixed_qla(void)
{
	const char *st;

	qla_setup("disabled", NULL);
	efct_ports();
	fab_fc_fabrics[1] = &fabric_efct;
	fab_fc_fabrics[2] = NULL;
	efct_tpg("1\n");
	fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	fc_lib(&conf, 20, 2, 0, FC_E, FC_I1);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(links_to(QACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_12"));
	TEST_CHECK(links_to(EACL(FC_I1) "/lun_2/lun%s%s", "", "", "lun_22"));
	TEST_CHECK_(strstr(state_text(), "qla2xxx " FC_B "\n") &&
		    strstr(state_text(), "efct " FC_E "\n"), "state: %s",
		    state_text());
	st = status_all_text();
	TEST_CHECK_(strstr(st, "\"fabric\":\"qla2xxx\",\"driver\":\"qla2xxx\"") &&
		    strstr(st, "\"fabric\":\"efct\",\"driver\":\"efct\""),
		    "status: %s", st);
	/* remove: qla2xxx's target gone, efct's kept with its ACL (exit 4) */
	TEST_CHECK(fab_remove_all(&conf, err, sizeof(err)) == 1);
	TEST_CHECK(!exists("qla2xxx/" FC_B "%s%s", "", ""));
	TEST_CHECK(exists(EACL(FC_I1) "%s%s", "", ""));
	TEST_CHECK_(!strcmp(state_text(), "efct " FC_E "\n"), "state: %s",
		    state_text());
	qla_teardown();
}

/* ---- fc-prepare (print mode) ---- */

#define OS_DEBIAN	"PRETTY_NAME=\"Debian GNU/Linux 13 (trixie)\"\nID=debian\n"
#define OS_ROCKY	"NAME=\"Rocky Linux\"\nID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\nVERSION_ID=\"9.5\"\nPRETTY_NAME=\"Rocky Linux 9.5 (Blue Onyx)\"\n"
#define REL		"7.3.4-1-pve"
#define MODDEP		"lib/modules/" REL "/modules.dep"
#define MODDEP_INTREE	"kernel/drivers/scsi/qla2xxx/tcm_qla2xxx.ko: kernel/drivers/scsi/qla2xxx/qla2xxx.ko\nkernel/drivers/scsi/elx/efct.ko: kernel/drivers/target/target_core_mod.ko\n"

static int raw_hosts;	/* prep_fill_hosts() leaves the fake hosts alone */

/* The PCI ID of the fake function under host (fake_fc_host()'s naming) */
static void prep_pci_id(const char *host, const char *vendor, const char *device)
{
	char rel[256];

	snprintf(rel, sizeof(rel), "sys/devices/pci0000:00/0000:0%c:00.0/vendor",
		 host[4]);
	put_file(rel, vendor);
	snprintf(rel, sizeof(rel), "sys/devices/pci0000:00/0000:0%c:00.0/device",
		 host[4]);
	put_file(rel, device);
}

/* The fake root as fc-prepare reads it: os-release and modules.dep */
static void prep_root(const char *os, const char *moddep)
{
	snprintf(fab_prep_root, sizeof(fab_prep_root), "%s", root);
	snprintf(fab_firmware_root, sizeof(fab_firmware_root), "%s/firmware",
		 root);
	strcpy(fab_kernel_release, REL);
	if (os)
		put_file("etc/os-release", os);
	put_file(MODDEP, moddep);
}

/* host7 FC_B under qla2xxx, PCI 1077:2031, and the fake root */
static void prep_qla(const char *mode, const char *hmode, const char *os)
{
	qla_setup(mode, hmode);
	prep_pci_id("host7", "0x1077\n", "0x2031\n");
	prep_root(os, MODDEP_INTREE);
}

/* host9 FC_E under driver (lpfc or efct), PCI 10df:e300, and the fake root */
static void prep_efct(const char *driver, const char *os, const char *moddep)
{
	fc_setup();
	fake_fc_host("host9", FC_E, driver);
	prep_pci_id("host9", "0x10df\n", "0xe300\n");
	prep_root(os, moddep);
}

static void prep_teardown(void)
{
	fab_prep_root[0] = '\0';
	raw_hosts = 0;
	qla_teardown();
}

/*
 * Unless raw_hosts: each fake fc_host without them gets port_state
 * Online and one remote port with nothing behind it, so its use is known
 * (port_unknown()); a test sets either itself to try other states
 */
static void prep_fill_hosts(void)
{
	char p[1024];

	if (raw_hosts)
		return;
	snprintf(p, sizeof(p),
		 "for h in %s/sys/class/fc_host/host*; do [ -d \"$h\" ] || continue; "
		 "[ -e $h/port_state ] || echo Online > $h/port_state; "
		 "ls -d $h/device/rport-* >/dev/null 2>&1 || mkdir $h/device/rport-${h##*host}:0-0; done",
		 root);
	TEST_ASSERT(system(p) == 0);
}

/* fab_fc_prepare() of ports[0..n), all of them listed: its output */
static int prep_run(const char (*ports)[FAB_WWN_MAX], int n, char **text)
{
	size_t	 len = 0;
	FILE	*fp;
	int	 rc;

	*text = NULL;
	prep_fill_hosts();
	fp = open_memstream(text, &len);
	TEST_ASSERT(fp != NULL);
	err[0] = '\0';
	rc = fab_fc_prepare(fp, ports, n, ports, n, err, sizeof(err));
	fclose(fp);
	return rc;
}

static void prep_expect(const char (*ports)[FAB_WWN_MAX], int n,
			const char *want)
{
	char	*out;
	int	 rc = prep_run(ports, n, &out);

	TEST_CHECK_(rc == 0, "rc %d: %s", rc, err);
	TEST_CHECK_(!strcmp(out, want), "got:\n%s\nwant:\n%s", out, want);
	free(out);
}

static const char PORTS_B[][FAB_WWN_MAX] = { FC_B };
static const char PORTS_BC[][FAB_WWN_MAX] = { FC_B, FC_C };
static const char PORTS_E[][FAB_WWN_MAX] = { FC_E };

#define QLA_CONF	"etc/modprobe.d/qla2xxx-target.conf"
#define NEW_QLA_CONF	"options qla2xxx qlini_mode=dual\noptions qla2xxx ql2xtgt_tape_enable=1\n"
#define PORTS_FILE	"etc/mhvtl/fc-target-ports"
#define DROPIN_D	"etc/systemd/system/sysinit.target.d"
#define DROPIN		DROPIN_D "/mhvtl-fc-target-mode.conf"
#define PORTS_HDR	"# Written by mhvtl-fabrics fc-prepare --apply: qla2xxx target ports\n"
#define NEW_PORTS	PORTS_HDR FC_B "\n"
#define NEW_DROPIN	"[Unit]\nWants=mhvtl-fc-target-mode.service\n"
#define TMODE_UNIT_F	"usr/lib/systemd/system/mhvtl-fc-target-mode.service"

#define QLA_CONF_E(tape) \
	"  module options: dual mode, so other qla2xxx ports stay initiators:\n" \
	"    echo 'options qla2xxx qlini_mode=dual' > /etc/modprobe.d/qla2xxx-target.conf\n" \
	tape
#define QLA_TAPE_E "    echo 'options qla2xxx ql2xtgt_tape_enable=1' >> /etc/modprobe.d/qla2xxx-target.conf\n"
#define QLA_PORTS_E(wwn) \
	"  the ports mhvtl-fc-target-mode.service makes targets at each boot:\n" \
	"    echo '# Written by mhvtl-fabrics fc-prepare --apply: qla2xxx target ports' > /etc/mhvtl/fc-target-ports\n" \
	"    echo '" wwn "' >> /etc/mhvtl/fc-target-ports\n" \
	"  start it at boot:\n" \
	"    mkdir -p /etc/systemd/system/sysinit.target.d\n" \
	"    echo '[Unit]' > /etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf\n" \
	"    echo 'Wants=mhvtl-fc-target-mode.service' >> /etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf\n"
#define QLA_REBOOT_E \
	"  then reboot: qla2xxx loads in dual mode with these options, and mhvtl-fc-target-mode.service turns initiator mode off on the ports listed\n"

/*
 * qla2xxx in initiator mode: always dual mode, so other qla2xxx ports stay
 * initiators, and the listed port in fc-target-ports for the boot unit
 */
void test_prep_qla_disabled(void)
{
	prep_qla("enabled\n", NULL, OS_DEBIAN);
	prep_expect(PORTS_B, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"qla2xxx (tcm_qla2xxx):\n"
		"  " FC_B " host7 0000:07:00.0 1077:2031 qla2xxx: qlini_mode=enabled, not a target\n"
		QLA_CONF_E(QLA_TAPE_E)
		QLA_PORTS_E(FC_B)
		"  qla2xxx loads from the initrd: rebuild it:\n"
		"    update-initramfs -u\n"
		QLA_REBOOT_E
		"  tcm_qla2xxx is not loaded; mhvtl-fabrics.service loads it, or now:\n"
		"    modprobe tcm_qla2xxx\n");
	prep_teardown();
}

/*
 * An unlisted qla2xxx sibling changes nothing: it stays initiator under
 * dual mode. Below 6.19 no FC-Tape line, a note instead; no tcm_qla2xxx
 * built, and on EL8 to EL10 how to get it.
 */
void test_prep_qla_dual(void)
{
	static const struct { const char *version, *note; } el[] = {
		{ "8.10", "note: EL8 kernels build no FC target modules; " },
		{ "10.1", "note: EL10 kernels build no FC target modules; " },
		{ "11.0", NULL },
	};
	char os[128], *out;
	int  i;

	prep_qla("enabled\n", NULL, OS_ROCKY);
	fake_fc_host("host8", FC_C, "qla2xxx");
	strcpy(fab_kernel_release, "5.14.0-503.el9.x86_64");
	put_file("lib/modules/5.14.0-503.el9.x86_64/modules.dep",
		 "kernel/drivers/scsi/qla2xxx/qla2xxx.ko.xz:\n");
	prep_expect(PORTS_B, 1,
		"kernel 5.14.0-503.el9.x86_64, Rocky Linux 9.5 (Blue Onyx): initrd by dracut\n"
		"qla2xxx (tcm_qla2xxx):\n"
		"  " FC_B " host7 0000:07:00.0 1077:2031 qla2xxx: qlini_mode=enabled, not a target\n"
		QLA_CONF_E("")
		QLA_PORTS_E(FC_B)
		"  qla2xxx loads from the initrd: rebuild it:\n"
		"    dracut -f\n"
		QLA_REBOOT_E
		"note: tcm_qla2xxx on kernel 5.14.0-503.el9.x86_64: below 7.0 remove doesn't disable the target (a toggle hung on 6.12, not on 7.x) and keeps the empty ACLs of initiators still logged in\n"
		"note: FC-Tape (ql2xtgt_tape_enable) needs Linux 6.19 or later\n"
		"note: tcm_qla2xxx is not built for kernel 5.14.0-503.el9.x86_64\n"
		"note: EL9 kernels build no FC target modules; build tcm_qla2xxx as a kmod from the matching kernel SRPM (CONFIG_TCM_QLA2XXX=m)\n");
	prep_teardown();

	/* The same for EL8 and EL10, not for a release nobody has checked */
	for (i = 0; i < (int)(sizeof(el) / sizeof(el[0])); i++) {
		snprintf(os, sizeof(os),
			 "ID=\"rocky\"\nID_LIKE=\"rhel centos fedora\"\nVERSION_ID=\"%s\"\n",
			 el[i].version);
		prep_qla("enabled\n", NULL, os);
		strcpy(fab_kernel_release, "0.0.0-el");
		put_file("lib/modules/0.0.0-el/modules.dep",
			 "kernel/drivers/scsi/qla2xxx/qla2xxx.ko.xz:\n");
		TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
		TEST_CHECK_(strstr(out, "note: tcm_qla2xxx is not built for kernel 0.0.0-el\n") &&
			    (el[i].note ? !!strstr(out, el[i].note) :
			     !strstr(out, "kernels build no FC")),
			    "%s: %s", el[i].version, out);
		free(out);
		prep_teardown();
	}

	/* Already dual with the files set: the port's own mode only, now */
	prep_qla("dual\n", "enabled", OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	put_file(QLA_CONF, NEW_QLA_CONF);
	put_file(PORTS_FILE, NEW_PORTS);
	put_file(DROPIN, NEW_DROPIN);
	TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, ": qlini_mode=dual, host7 qlini_mode=enabled, not a target\n"
			   "  module options: dual mode, so other qla2xxx ports stay initiators:\n"
			   "    /etc/modprobe.d/qla2xxx-target.conf: already set\n"
			   "  the ports mhvtl-fc-target-mode.service makes targets at each boot:\n"
			   "    /etc/mhvtl/fc-target-ports: already set\n"
			   "  start it at boot:\n"
			   "    /etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf: already set\n"
			   "  then reboot, or now (each port it changes resets):\n"
			   "    mhvtl-fabrics fc-target-mode\n") &&
		    !strstr(out, "echo") && !strstr(out, "    update-initramfs"), "%s", out);
	free(out);
	prep_teardown();
}

/*
 * A port in target mode the old way (module-wide disabled): ready, but the
 * module moves to dual mode, so it is an initiator at each boot until its
 * target is enabled: said (VM 159, 2026-12-26: 61 s of PRLI attempts
 * against the peer); set up as fc-prepare does: nothing to do. A target
 * port has no remote ports and maybe no link: no "unknown" note.
 */
void test_prep_qla_ready(void)
{
	char *out;

	prep_qla("disabled\n", NULL, OS_DEBIAN);
	put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
	prep_expect(PORTS_B, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"qla2xxx (tcm_qla2xxx):\n"
		"  " FC_B " host7 0000:07:00.0 1077:2031 qla2xxx: qlini_mode=disabled, ready\n"
		"    note: with qla2xxx in dual mode it is an initiator at each boot until mhvtl-fabrics enables its target\n"
		QLA_CONF_E(QLA_TAPE_E)
		QLA_PORTS_E(FC_B)
		"  qla2xxx loads from the initrd: rebuild it:\n"
		"    update-initramfs -u\n"
		QLA_REBOOT_E);
	prep_teardown();

	prep_qla("dual\n", "disabled", OS_DEBIAN);
	put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
	put_file(QLA_CONF, NEW_QLA_CONF);
	put_file(PORTS_FILE, NEW_PORTS);
	put_file(DROPIN, NEW_DROPIN);
	TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "qlini_mode=dual, host7 qlini_mode=disabled, ready\n") &&
		    !strstr(out, "echo") && !strstr(out, "reboot") &&
		    !strstr(out, "    update-initramfs") &&
		    !strstr(out, "note:"), "%s", out);
	free(out);
	prep_teardown();

	prep_qla("dual\n", "disabled", OS_DEBIAN);
	put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	raw_hosts = 1;
	TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "host7 qlini_mode=disabled, ready\n") &&
		    !strstr(out, "what sits behind it is unknown"), "%s", out);
	free(out);
	prep_teardown();
}

#define EFCT_RULE_E	"    echo 'ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"0000:09:00.0\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"' >> /etc/udev/rules.d/70-mhvtl-efct.rules\n"
#define EFCT_MOVE_E	"  to move a port now, after stopping whatever uses it:\n" \
	"    echo efct > /sys/bus/pci/devices/0000:09:00.0/driver_override\n" \
	"    echo 0000:09:00.0 > /sys/bus/pci/drivers/lpfc/unbind\n" \
	"    echo 0000:09:00.0 > /sys/bus/pci/drivers_probe\n"

/* An LPe31000 function under lpfc: the udev rule, initrd, move commands */
void test_prep_efct_lpfc(void)
{
	char *out;

	prep_efct("lpfc", OS_DEBIAN, MODDEP_INTREE);
	prep_expect(PORTS_E, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 lpfc: not a target, move it to efct\n"
		"  a udev rule sets driver_override at every boot and loads efct:\n"
		EFCT_RULE_E
		"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n"
		"    echo efct >> /etc/initramfs-tools/modules\n"
		"    update-initramfs -u\n"
		EFCT_MOVE_E);
	prep_teardown();

	prep_efct("lpfc", OS_ROCKY, MODDEP_INTREE);
	prep_expect(PORTS_E, 1,
		"kernel " REL ", Rocky Linux 9.5 (Blue Onyx): initrd by dracut\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 lpfc: not a target, move it to efct\n"
		"  a udev rule sets driver_override at every boot and loads efct:\n"
		EFCT_RULE_E
		"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n"
		"    echo 'add_drivers+=\" efct \"' > /etc/dracut.conf.d/mhvtl-efct.conf\n"
		"    dracut -f\n"
		EFCT_MOVE_E);
	prep_teardown();

	/* No os-release: both initrd tools */
	prep_efct("lpfc", NULL, MODDEP_INTREE);
	TEST_CHECK_(prep_run(PORTS_E, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, ", unknown distribution: initrd tool unknown, both are shown\n") &&
		    strstr(out, "    # Debian, Ubuntu, Proxmox VE:\n    echo efct >> /etc/initramfs-tools/modules\n") &&
		    strstr(out, "    # RHEL, Rocky, openSUSE:\n    dracut -f\n"), "%s", out);
	free(out);
	prep_teardown();
}

/* A port bound to efct: ready */
void test_prep_efct_ready(void)
{
	prep_efct("efct", OS_DEBIAN, MODDEP_INTREE);
	prep_expect(PORTS_E, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 efct: ready\n");
	prep_teardown();
}

/*
 * efct.ko from updates/ (DKMS): initramfs-tools adds kernel/drivers/scsi
 * by path, so without efct in its modules file the initrd loads the
 * in-tree copy (VM 159, 2026-12-14)
 */
void test_prep_efct_updates(void)
{
	const char *dep = "updates/dkms/efct.ko.xz: kernel/drivers/target/target_core_mod.ko\n";
	char *out;

	/* A ready port: the initrd step is printed here, not "above" */
	prep_efct("efct", OS_DEBIAN, dep);
	prep_expect(PORTS_E, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 efct: ready\n"
		"  efct for kernel " REL " is updates/dkms/efct.ko.xz, outside kernel/: unless efct is in the initrd modules (below), the initrd loads the in-tree efct\n"
		"  add efct to the initrd modules and rebuild it:\n"
		"    echo efct >> /etc/initramfs-tools/modules\n"
		"    update-initramfs -u\n");
	prep_teardown();

	/* Already listed (VM 159): no step, no rebuild */
	prep_efct("efct", OS_DEBIAN, dep);
	put_file("etc/initramfs-tools/modules", "# List of modules\nlpfc_x\n  efct\n");
	prep_expect(PORTS_E, 1,
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 efct: ready\n"
		"  efct for kernel " REL " is updates/dkms/efct.ko.xz, outside kernel/: efct is in the initrd modules, so the initrd holds it\n"
		"  efct: already in the initrd modules\n");
	prep_teardown();

	/* dracut: add_drivers in any dracut.conf.d file counts */
	prep_efct("efct", OS_ROCKY, dep);
	put_file("etc/dracut.conf.d/local.conf", "add_drivers+=\" foo efct \"\n");
	TEST_CHECK_(prep_run(PORTS_E, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  efct: already in the initrd modules\n") &&
		    !strstr(out, "dracut -f"), "%s", out);
	free(out);
	prep_teardown();
}

/*
 * Steps already done are not printed again: a udev rule for the port's
 * PCI address in 70-mhvtl-efct.rules, efct in the initrd modules. The
 * rebuild only comes with a step that needs it.
 */
void test_prep_efct_already_set(void)
{
	static const char ports[][FAB_WWN_MAX] = { FC_E, FC_C };
	char *out;

	prep_efct("lpfc", OS_DEBIAN, MODDEP_INTREE);
	fake_fc_host("host8", FC_C, "lpfc");
	prep_pci_id("host8", "0x10df\n", "0xe300\n");
	put_file("etc/udev/rules.d/70-mhvtl-efct.rules",
		 "ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"0000:09:00.0\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"\n");
	put_file("etc/initramfs-tools/modules", "efct\n");
	/* One rule missing: it and the rebuild, not the modules line */
	TEST_CHECK_(prep_run(ports, 2, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out,
		"  udev rule for 0000:09:00.0: already in /etc/udev/rules.d/70-mhvtl-efct.rules\n"
		"  a udev rule sets driver_override at every boot and loads efct:\n"
		"    echo 'ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"0000:08:00.0\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"' >> /etc/udev/rules.d/70-mhvtl-efct.rules\n"
		"  efct: already in the initrd modules\n"
		"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n"
		"    update-initramfs -u\n"
		"  to move a port now") != NULL, "%s", out);
	free(out);
	/* Everything set: the move commands only */
	TEST_CHECK_(prep_run(PORTS_E, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out,
		"  udev rule for 0000:09:00.0: already in /etc/udev/rules.d/70-mhvtl-efct.rules\n"
		"  efct: already in the initrd modules\n"
		"  to move a port now") && !strstr(out, "update-initramfs -u") &&
		!strstr(out, "echo 'ACTION"), "%s", out);
	free(out);
	prep_teardown();
}

/* An efct update image in /lib/firmware: the flash warning */
void test_prep_efct_firmware(void)
{
	char *out;

	prep_efct("lpfc", OS_DEBIAN, MODDEP_INTREE);
	put_file("firmware/LPE31004.grp", "x");
	TEST_CHECK_(prep_run(PORTS_E, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  warning: efct: ") &&
		    strstr(out, "/firmware/LPE31004.grp exists: efct flashes it"),
		    "%s", out);
	free(out);
	prep_teardown();
}

/* Incomplete discovery is refused (exit 2) and prints nothing */
void test_prep_refused(void)
{
	static const char ports[][FAB_WWN_MAX] = { FC_E, FC_I1 };
	char p[1024], *out;

	/* The PCI function's driver link can't be read */
	prep_efct("lpfc", OS_DEBIAN, MODDEP_INTREE);
	snprintf(p, sizeof(p), "%s/sys/devices/pci0000:00/0000:09:00.0/driver",
		 root);
	TEST_ASSERT(unlink(p) == 0);
	TEST_CHECK(prep_run(PORTS_E, 1, &out) == 2);
	TEST_CHECK_(!strcmp(err, FC_E ": cannot read the driver of PCI function 0000:09:00.0: No such file or directory"),
		    "%s", err);
	TEST_CHECK_(!*out, "%s", out);
	free(out);
	prep_teardown();

	/* A WWPN no fc_host has, after one that is fine */
	prep_efct("efct", OS_DEBIAN, MODDEP_INTREE);
	TEST_CHECK(prep_run(ports, 2, &out) == 2);
	TEST_CHECK_(!strcmp(err, FC_I1 ": no FC host has this port name"),
		    "%s", err);
	TEST_CHECK_(!*out, "%s", out);
	free(out);
	prep_teardown();

	/*
	 * The driver of another fc_host can't be read: whether it is a
	 * qla2xxx target now, which dual mode would end, is unknown. Refused
	 * after the port was discovered, still silent.
	 */
	prep_qla("enabled\n", NULL, OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	snprintf(p, sizeof(p), "%s/sys/devices/pci0000:00/0000:08:00.0/driver",
		 root);
	TEST_ASSERT(unlink(p) == 0);
	TEST_CHECK(prep_run(PORTS_B, 1, &out) == 2);
	TEST_CHECK_(strstr(err, "host8: cannot read its port name and driver, so whether it is a qla2xxx target now is unknown") != NULL,
		    "%s", err);
	TEST_CHECK_(!*out, "%s", out);
	free(out);
	prep_teardown();
}

/* Disks, partitions, dm maps and mounts behind the port's SCSI host */
void test_prep_holders(void)
{
	const char *lun = "sys/devices/pci0000:00/0000:07:00.0/host7/rport-7:0-0/target7:0:0/7:0:0:0/block/sdb";
	char rel[512], *out;

	prep_qla("enabled\n", NULL, OS_DEBIAN);
	snprintf(rel, sizeof(rel), "%s/holders/dm-0/dm/name", lun);
	put_file(rel, "mpatha\n");
	snprintf(rel, sizeof(rel), "%s/holders/dm-0/dm/uuid", lun);
	put_file(rel, "mpath-3600140512345\n");
	snprintf(rel, sizeof(rel), "%s/sdb1/partition", lun);
	put_file(rel, "1\n");
	snprintf(rel, sizeof(rel), "%s/sdb1/holders/dm-1/dm/name", lun);
	put_file(rel, "vg0-backup\n");
	snprintf(rel, sizeof(rel), "%s/sdb1/holders/dm-1/dm/uuid", lun);
	put_file(rel, "LVM-abc\n");
	put_file("proc/self/mounts",
		 "/dev/mapper/vg0-backup /srv/backup xfs rw 0 0\n"
		 "/dev/sda1 / ext4 rw 0 0\n");
	TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "not a target\n"
			   "    in use: disk sdb\n"
			   "    in use: multipath map mpatha (dm-0) on sdb\n"
			   "    in use: sdb1 is an LVM PV: volume vg0-backup (dm-1)\n"
			   "    in use: vg0-backup mounted on /srv/backup\n"
			   "  module options: dual mode") != NULL, "%s", out);
	free(out);
	prep_teardown();
}

/* ---- fc-prepare --apply and --recover ---- */

#define INITRD		"boot/initrd.img-" REL
#define OLD_INITRD	"old initrd\n"
#define OLD_MODULES	"# List of modules\nlpfc_x"
#define MANIFEST	"var/lib/mhvtl/fc-prepare.txn"
#define RULES		"etc/udev/rules.d/70-mhvtl-efct.rules"
#define MODULES		"etc/initramfs-tools/modules"
#define NEW_RULES	"ACTION==\"add\", SUBSYSTEM==\"pci\", KERNEL==\"0000:09:00.0\", ATTR{driver_override}=\"efct\", RUN{builtin}+=\"kmod load efct\"\n"

static const char PORTS_BE[][FAB_WWN_MAX] = { FC_B, FC_E };
static unsigned apply_flags;
static char apply_ack[4][FAB_WWN_MAX];	/* --ack-dedicated */
static int n_apply_ack;

/* root/rel, malloc'd, or NULL when it can't be read */
static char *slurp_rel(const char *rel)
{
	char	 p[1024], *buf;
	FILE	*fp;
	long	 n;

	snprintf(p, sizeof(p), "%s/%s", root, rel);
	fp = fopen(p, "r");
	if (!fp)
		return NULL;
	fseek(fp, 0, SEEK_END);
	n = ftell(fp);
	rewind(fp);
	buf = calloc(1, n + 1);
	if (buf && fread(buf, 1, n, fp) != (size_t)n) {
		free(buf);
		buf = NULL;
	}
	fclose(fp);
	return buf;
}

/* Whether root/rel holds exactly want (NULL: doesn't exist) */
static int holds(const char *rel, const char *want)
{
	char	*got = slurp_rel(rel);
	int	 ok = want ? got && !strcmp(got, want) : !got;

	if (!ok)
		TEST_MSG("%s: got [%s], want [%s]", rel, got ? got : "(absent)",
			 want ? want : "(absent)");
	free(got);
	return ok;
}

/* Files under root whose name contains s */
static int count_named(const char *s)
{
	char	 cmd[1024];
	FILE	*fp;
	int	 n = -1;

	snprintf(cmd, sizeof(cmd), "find %s -name '*%s*' 2>/dev/null | wc -l",
		 root, s);
	fp = popen(cmd, "r");
	TEST_ASSERT(fp != NULL);
	if (fscanf(fp, "%d", &n) != 1)
		n = -1;
	pclose(fp);
	return n;
}

/*
 * qla2xxx port FC_B (host7, initiator mode) and LPe31000 function FC_E
 * (host9, lpfc) on os; /etc/initramfs-tools/modules without its last
 * newline; an initrd; a stand-in initrd tool that logs its arguments and
 * builds the image from the files: "new initrd" with fc-prepare's, "old
 * initrd" without; with initrd.rc set (or initrd.fail-once, once) it
 * writes "torn" and fails
 */
static void apply_fixture(const char *os)
{
	char	 p[300];
	FILE	*fp;

	prep_qla("enabled\n", NULL, os);
	fake_fc_host("host9", FC_E, "lpfc");
	prep_pci_id("host9", "0x10df\n", "0xe300\n");
	put_file(MODULES, OLD_MODULES);
	put_file(INITRD, OLD_INITRD);
	put_file("boot/initramfs-" REL ".img", OLD_INITRD);
	put_file("etc/modprobe.d/.keep", "");
	put_file("etc/udev/rules.d/.keep", "");
	put_file("etc/dracut.conf.d/.keep", "");
	put_file("var/lib/.keep", "");
	put_file("etc/mhvtl/.keep", "");
	put_file("etc/systemd/system/.keep", "");
	put_file(TMODE_UNIT_F, "[Unit]\n");
	snprintf(p, sizeof(p), "%s/initrd-tool", root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp,
		"#!/bin/sh\n"
		"d=%s\n"
		"echo \"$*\" >> $d/initrd.log\n"
		"case \"$1\" in -u) f=$d/boot/initrd.img-$3;; *) f=$2;; esac\n"
		"if [ -e $d/initrd.sleep ]; then touch $d/initrd.started; sleep $(cat $d/initrd.sleep); fi\n"
		"rc=$(cat $d/initrd.rc 2>/dev/null || echo 0)\n"
		"if [ -e $d/initrd.fail-once ]; then rm $d/initrd.fail-once; rc=1; fi\n"
		"if [ \"$rc\" != 0 ]; then echo torn > \"$f\"; exit $rc; fi\n"
		"if [ -e $d/" QLA_CONF " ] || [ -e $d/" RULES " ]; then\n"
		"  echo 'new initrd' > \"$f\"\n"
		"elif [ -e $d/initrd.stamp ]; then\n"
		"  echo \"old initrd $(cat $d/initrd.stamp)\" > \"$f\"\n"
		"else\n"
		"  echo 'old initrd' > \"$f\"\n"
		"fi\n", root);
	fclose(fp);
	chmod(p, 0755);
	snprintf(fab_prep_initrd_cmd, sizeof(fab_prep_initrd_cmd), "%s", p);
	strcpy(fab_prep_txn_id, "T1");
}

static void apply_teardown(void)
{
	fab_prep_initrd_cmd[0] = fab_prep_kill_at[0] = '\0';
	fab_prep_fail_at[0] = fab_prep_txn_id[0] = '\0';
	fab_prep_hook = NULL;
	apply_flags = 0;
	n_apply_ack = 0;
	prep_teardown();
}

/* Nothing changed: the files and the initrd as apply_fixture() left them */
static int untouched(void)
{
	return holds(QLA_CONF, NULL) && holds(RULES, NULL) &&
	       holds(PORTS_FILE, NULL) && holds(DROPIN, NULL) &&
	       count_named("sysinit.target.d") == 0 &&
	       holds(MODULES, OLD_MODULES) && holds(INITRD, OLD_INITRD) &&
	       count_named(".mhvtl-new.") == 0 &&
	       count_named(".mhvtl-restore.") == 0;
}

static int installed(void)
{
	return holds(QLA_CONF, NEW_QLA_CONF) && holds(RULES, NEW_RULES) &&
	       holds(PORTS_FILE, NEW_PORTS) && holds(DROPIN, NEW_DROPIN) &&
	       holds(MODULES, OLD_MODULES "\nefct\n") &&
	       holds(INITRD, "new initrd\n") && count_named(".mhvtl-new.") == 0;
}

static int apply_ports(const char (*ports)[FAB_WWN_MAX], int n,
		       const char (*listed)[FAB_WWN_MAX], int n_listed,
		       char **text)
{
	size_t	 len = 0;
	FILE	*fp;
	int	 rc;

	*text = NULL;
	prep_fill_hosts();
	fp = open_memstream(text, &len);
	TEST_ASSERT(fp != NULL);
	err[0] = '\0';
	rc = fab_fc_prepare_apply(fp, ports, n, listed, n_listed,
				  (const char (*)[FAB_WWN_MAX])apply_ack,
				  n_apply_ack, apply_flags, err, sizeof(err));
	fclose(fp);
	return rc;
}

/* --apply of FC_B and FC_E: its exit code, its output in *text */
static int apply_run(char **text)
{
	return apply_ports(PORTS_BE, 2, PORTS_BE, 2, text);
}

static int recover_run(char **text)
{
	size_t	 len = 0;
	FILE	*fp;
	int	 rc;

	*text = NULL;
	fp = open_memstream(text, &len);
	TEST_ASSERT(fp != NULL);
	err[0] = '\0';
	rc = fab_fc_prepare_recover(fp, err, sizeof(err));
	fclose(fp);
	return rc;
}

/*
 * --apply (or --recover) in a child with MHVTL_PREP_KILL_AT=at: whether
 * it died of SIGKILL, as a crash or power loss would stop it
 */
static int killed_at(const char *at, int recover)
{
	pid_t	pid;
	int	st;

	prep_fill_hosts();
	fflush(NULL);
	pid = fork();
	TEST_ASSERT(pid >= 0);
	if (!pid) {
		FILE *fp = fopen("/dev/null", "w");

		snprintf(fab_prep_kill_at, sizeof(fab_prep_kill_at), "%s", at);
		_exit(recover ? fab_fc_prepare_recover(fp, err, sizeof(err)) :
		      fab_fc_prepare_apply(fp, PORTS_BE, 2, PORTS_BE, 2, NULL, 0, 0, err,
					   sizeof(err)));
	}
	TEST_ASSERT(waitpid(pid, &st, 0) == pid);
	TEST_CHECK_(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
		    "%s: not killed (status 0x%x)", at, st);
	return WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL;
}

/* A clean host: every step installed, the initrd rebuilt; then undone */
void test_prep_apply(void)
{
	char	*out, *undo, *line, *save = NULL, *m;

	apply_fixture(OS_DEBIAN);
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK(installed());
	TEST_CHECK(holds("initrd.log", "-u -k " REL "\n"));
	m = slurp_rel(MANIFEST);
	TEST_CHECK_(m && strstr(m, "phase done\noutcome installed\n") &&
		    strstr(m, "file /etc/modprobe.d/qla2xxx-target.conf\nexisted 0\nmode 0644\n") &&
		    strstr(m, "file /etc/initramfs-tools/modules\nexisted 1\n") &&
		    strstr(m, "backup /etc/initramfs-tools/modules.mhvtl-bak.T1\n") &&
		    strstr(m, "initrd-backup /boot/initrd.img-" REL ".mhvtl-bak.T1\n"),
		    "%s", m ? m : "");
	free(m);
	TEST_CHECK(holds(MODULES ".mhvtl-bak.T1", OLD_MODULES));
	TEST_CHECK(holds(INITRD ".mhvtl-bak.T1", OLD_INITRD));
	/* Done: nothing to recover; print mode doesn't warn */
	free(out);
	TEST_CHECK(recover_run(&out) == 0);
	TEST_CHECK_(strstr(out, "nothing to recover") != NULL, "%s", out);
	free(out);
	TEST_CHECK(prep_run(PORTS_BE, 2, &out) == 0);
	TEST_CHECK_(!strstr(out, "warning:"), "%s", out);
	free(out);

	/*
	 * Again before the reboot: the files are set and the module still
	 * runs in initiator mode, but the initrd is the one T1 built for
	 * these files, so nothing to do; T1 stays the record.
	 */
	strcpy(fab_prep_txn_id, "T2");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "nothing to install: ") && !strstr(out, "  running "),
		    "%s", out);
	free(out);
	TEST_CHECK(installed());
	m = slurp_rel(MANIFEST);
	TEST_CHECK(m && strstr(m, "id T1\n"));
	free(m);
	apply_teardown();

	/* The printed undo steps give back the same bytes */
	apply_fixture(OS_DEBIAN);
	TEST_ASSERT(apply_run(&out) == 0);
	undo = strstr(out, "to undo:\n");
	TEST_ASSERT_(undo != NULL, "%s", out);
	for (line = strtok_r(undo + 9, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save))
		TEST_CHECK_(system(line) == 0, "%s", line);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();
}

/* Exact output for a clean host, per driver and initrd tool */
void test_prep_apply_golden(void)
{
	char *out, want[8192];

	apply_fixture(OS_DEBIAN);
	TEST_CHECK_(apply_ports(PORTS_B, 1, PORTS_B, 1, &out) == 0, "%s", err);
	snprintf(want, sizeof(want),
		"kernel " REL ", Debian GNU/Linux 13 (trixie): initrd by update-initramfs\n"
		"qla2xxx (tcm_qla2xxx):\n"
		"  " FC_B " host7 0000:07:00.0 1077:2031 qla2xxx: qlini_mode=enabled, not a target\n"
		QLA_CONF_E(QLA_TAPE_E)
		QLA_PORTS_E(FC_B)
		"  qla2xxx loads from the initrd: rebuild it:\n"
		"    update-initramfs -u\n"
		QLA_REBOOT_E
		"  tcm_qla2xxx is not loaded; mhvtl-fabrics.service loads it, or now:\n"
		"    modprobe tcm_qla2xxx\n"
		"fc-prepare --apply, transaction T1:\n"
		"  new %s/etc/modprobe.d/qla2xxx-target.conf\n"
		"  new %s/etc/mhvtl/fc-target-ports\n"
		"  new %s/etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf\n"
		"  running %s/initrd-tool -u -k " REL "\n"
		"installed; reboot, or run the commands above that change the running system.\n"
		"record: %s/var/lib/mhvtl/fc-prepare.txn; to undo:\n"
		"    rm -f %s/etc/modprobe.d/qla2xxx-target.conf\n"
		"    rm -f %s/etc/mhvtl/fc-target-ports\n"
		"    rm -f %s/etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf\n"
		"    rmdir %s/etc/systemd/system/sysinit.target.d\n"
		"    cp -p %s/boot/initrd.img-" REL ".mhvtl-bak.T1 %s/boot/initrd.img-" REL "\n",
		root, root, root, root, root, root, root, root, root, root, root);
	TEST_CHECK_(!strcmp(out, want), "got:\n%s\nwant:\n%s", out, want);
	free(out);
	apply_teardown();

	apply_fixture(OS_ROCKY);
	TEST_CHECK_(apply_ports(PORTS_E, 1, PORTS_E, 1, &out) == 0, "%s", err);
	snprintf(want, sizeof(want),
		"kernel " REL ", Rocky Linux 9.5 (Blue Onyx): initrd by dracut\n"
		"efct (experimental):\n"
		"  " FC_E " host9 0000:09:00.0 10df:e300 lpfc: not a target, move it to efct\n"
		"  a udev rule sets driver_override at every boot and loads efct:\n"
		EFCT_RULE_E
		"  lpfc is in the initrd, so the rule and efct must be too; then rebuild it:\n"
		"    echo 'add_drivers+=\" efct \"' > /etc/dracut.conf.d/mhvtl-efct.conf\n"
		"    dracut -f\n"
		EFCT_MOVE_E
		"fc-prepare --apply, transaction T1:\n"
		"  new %s/etc/udev/rules.d/70-mhvtl-efct.rules\n"
		"  new %s/etc/dracut.conf.d/mhvtl-efct.conf\n"
		"  running %s/initrd-tool -f %s/boot/initramfs-" REL ".img " REL "\n"
		"installed; reboot, or run the commands above that change the running system.\n"
		"record: %s/var/lib/mhvtl/fc-prepare.txn; to undo:\n"
		"    rm -f %s/etc/udev/rules.d/70-mhvtl-efct.rules\n"
		"    rm -f %s/etc/dracut.conf.d/mhvtl-efct.conf\n"
		"    cp -p %s/boot/initramfs-" REL ".img.mhvtl-bak.T1 %s/boot/initramfs-" REL ".img\n",
		root, root, root, root, root, root, root, root, root);
	TEST_CHECK_(!strcmp(out, want), "got:\n%s\nwant:\n%s", out, want);
	TEST_CHECK(holds("etc/dracut.conf.d/mhvtl-efct.conf", "add_drivers+=\" efct \"\n"));
	free(out);
	apply_teardown();
}

/* Refused (exit 2) with nothing written: no manifest, no backup */
static void expect_refused(const char *why)
{
	char *out;

	TEST_CHECK_(apply_run(&out) == 2, "%s", err);
	TEST_CHECK_(strstr(err, why) != NULL, "err: %s", err);
	TEST_CHECK_(!*out, "%s", out);
	free(out);
	TEST_CHECK(untouched());
	TEST_CHECK(holds(MANIFEST, NULL));
	TEST_CHECK(count_named(".mhvtl-bak.") == 0);
}

#define LUN7	"sys/devices/pci0000:00/0000:07:00.0/host7/rport-7:0-0/target7:0:0/7:0:0:0"

/*
 * A port an earlier fc-prepare listed that no fc_host has now (VM 159,
 * 2026-12-26: a dead PCI function): print mode warns that the new file
 * leaves it out, --apply refuses with nothing written; deleting its line
 * settles it
 */
void test_prep_absent_listed(void)
{
	char *out;

	prep_qla("dual\n", "enabled", OS_DEBIAN);
	put_file(PORTS_FILE, PORTS_HDR FC_I1 "\n" FC_B "\n");
	TEST_CHECK_(prep_run(PORTS_B, 1, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  warning: " FC_I1 " is in /etc/mhvtl/fc-target-ports, but no FC host has it now; the file below leaves it out, so it would be an initiator when it is back\n") != NULL,
		    "%s", out);
	free(out);
	prep_teardown();

	apply_fixture(OS_DEBIAN);
	put_file(PORTS_FILE, PORTS_HDR FC_I1 "\n" FC_B "\n");
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, FC_I1 " is in /etc/mhvtl/fc-target-ports, but no FC host has it now, so whether it is still a target port is unknown: bring it back and name it with --port too, or delete its line to let it be an initiator") != NULL,
		    "%s", err);
	TEST_CHECK_(!*out, "%s", out);
	free(out);
	TEST_CHECK(holds(PORTS_FILE, PORTS_HDR FC_I1 "\n" FC_B "\n") &&
		   holds(QLA_CONF, NULL) && holds(MANIFEST, NULL) &&
		   count_named(".mhvtl-bak.") == 0);
	/* Read as fc-target-mode reads it: blanks, CRLF, a trailing comment */
	put_file(PORTS_FILE, PORTS_HDR "  " FC_I1 "\t# old HBA\r\n" FC_B "\n");
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, FC_I1 " is in /etc/mhvtl/fc-target-ports, but no FC host has it now") != NULL,
		    "%s", err);
	free(out);
	put_file(PORTS_FILE, PORTS_HDR FC_B "\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(holds(PORTS_FILE, NEW_PORTS));
	apply_teardown();
}

/* What sits behind the HBA, or can't be read: refused */
void test_prep_apply_refused_in_use(void)
{
	char p[1024], *out;

	apply_fixture(OS_DEBIAN);
	put_file(LUN7 "/block/sdb/size", "0\n");
	expect_refused(FC_B ": in use behind host7: disk sdb");
	apply_teardown();

	/* A dm map on the disk (a multipath map, a dm-crypt mapping) */
	apply_fixture(OS_DEBIAN);
	put_file(LUN7 "/block/sdb/holders/dm-0/dm/name", "mpatha\n");
	put_file(LUN7 "/block/sdb/holders/dm-0/dm/uuid", "mpath-3600140512345\n");
	expect_refused("disk sdb; multipath map mpatha (dm-0) on sdb");
	apply_teardown();

	/* An LVM PV on a partition */
	apply_fixture(OS_DEBIAN);
	put_file(LUN7 "/block/sdb/sdb1/partition", "1\n");
	put_file(LUN7 "/block/sdb/sdb1/holders/dm-1/dm/name", "vg0-backup\n");
	put_file(LUN7 "/block/sdb/sdb1/holders/dm-1/dm/uuid", "LVM-abc\n");
	expect_refused("sdb1 is an LVM PV: volume vg0-backup (dm-1)");
	apply_teardown();

	/* A mounted file system */
	apply_fixture(OS_DEBIAN);
	put_file(LUN7 "/block/sdb/sdb1/partition", "1\n");
	put_file("proc/self/mounts", "/dev/sdb1 /srv/backup xfs rw 0 0\n");
	expect_refused("sdb1 mounted on /srv/backup");
	apply_teardown();

	/* A remote port that can't be listed: what's behind it is unknown */
	if (geteuid() != 0) {
		apply_fixture(OS_DEBIAN);
		put_file(LUN7 "/block/.keep", "");
		snprintf(p, sizeof(p), "%s/sys/devices/pci0000:00/0000:07:00.0/host7/rport-7:0-0",
			 root);
		TEST_ASSERT(chmod(p, 0) == 0);
		expect_refused("rport-7:0-0: Permission denied, so what uses it is unknown");
		chmod(p, 0755);
		apply_teardown();
	}

	/* Any SCSI device counts: a tape, a changer, an unknown type */
	apply_fixture(OS_DEBIAN);
	put_file(LUN7 "/scsi_tape/st0/dev", "9:0\n");
	put_file(LUN7 "/scsi_tape/nst0a/dev", "9:224\n");
	put_file(LUN7 "/../7:0:0:1/scsi_changer/sch0/dev", "86:0\n");
	put_file(LUN7 "/../7:0:0:2/type", "3\n");
	expect_refused(FC_B ": in use behind host7: SCSI device 7:0:0:0 (tape st0); SCSI device 7:0:0:1 (changer sch0); SCSI device 7:0:0:2");
	/* Print mode lists them */
	TEST_CHECK(prep_run(PORTS_B, 1, &out) == 0);
	TEST_CHECK_(strstr(out, "    in use: SCSI device 7:0:0:0 (tape st0)\n") != NULL, "%s", out);
	free(out);
	apply_teardown();

	/* A port that is not Online: noted, its remote ports may be hidden */
	apply_fixture(OS_DEBIAN);
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	TEST_CHECK(prep_run(PORTS_B, 1, &out) == 0);
	TEST_CHECK_(strstr(out, "not a target\n    note: port_state Linkdown: what sits behind it is unknown\n") != NULL,
		    "%s", out);
	free(out);
	apply_teardown();
}

#define NVME0	"sys/class/nvme/nvme0"

/* An FC-NVMe controller over the port (nvme-fc's address attribute) */
static void fake_nvme(const char *transport, const char *pn)
{
	char a[256];

	put_file(NVME0 "/transport", transport);
	snprintf(a, sizeof(a), "traddr=nn-0x200000109b8a2001:pn-0x100000109b8a2001,host_traddr=nn-0x2000000000000001:pn-0x%s\n",
		 pn);
	put_file(NVME0 "/address", a);
	put_file(NVME0 "/nvme0n1/size", "0\n");
}

/* FC-NVMe behind a listed port, or behind the efct function to move */
void test_prep_apply_refused_nvme(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	fake_nvme("fc\n", "200134800d2051a9");
	put_file("proc/self/mounts", "/dev/nvme0n1 /srv xfs rw 0 0\n");
	expect_refused(FC_B ": in use behind host7: NVMe controller nvme0; disk nvme0n1; nvme0n1 mounted on /srv");
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	fake_nvme("fc\n", "10000090facc8d7c");
	expect_refused(FC_E ": in use behind host9: NVMe controller nvme0; disk nvme0n1");
	apply_teardown();

	/* Another port's controller, or NVMe/TCP: not this port's */
	apply_fixture(OS_DEBIAN);
	fake_nvme("fc\n", "2001000000000099");
	put_file("sys/class/nvme/nvme1/transport", "tcp\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(installed());
	apply_teardown();

	/* A transport that can't be read: what uses the port is unknown */
	apply_fixture(OS_DEBIAN);
	put_file(NVME0 "/address", "x\n");
	expect_refused("nvme0/transport: No such file or directory, so what uses it is unknown");
	apply_teardown();
}

/*
 * Module-wide disabled, with LIO's tcm_qla2xxx up: host8 (FC_C), not
 * listed, is in target mode; fc-prepare gets host7 (FC_B) only
 */
static void idle_sibling(void)
{
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "disabled\n");
	put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
	put_file("target/qla2xxx/" FC_B "/tpgt_1/enable", "1\n");
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
}

/* --apply for FC_B alone, a target now that --ack-dedicated accepts */
static int apply_acked(unsigned int flags, char **text)
{
	apply_flags = flags;
	n_apply_ack = 1;
	snprintf(apply_ack[0], FAB_WWN_MAX, "%s", FC_B);
	return apply_ports(PORTS_B, 1, PORTS_B, 1, text);
}

/* Ports a change would reach beyond the listed ones, other refusals */
void test_prep_apply_refused(void)
{
	int	 loaded, i;
	char	 dir[600];
	static const char listed[][FAB_WWN_MAX] = { FC_B, FC_C };
	char *out;

	/*
	 * An unlisted qla2xxx sibling stays initiator in dual mode. Not in
	 * dual mode, the per-host attribute is hidden, so its absence says
	 * nothing: Linux 4.20 and later have it
	 */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK(holds(QLA_CONF, "options qla2xxx qlini_mode=dual\noptions qla2xxx ql2xtgt_tape_enable=1\n"));
	free(out);
	apply_teardown();

	/*
	 * Before 4.20, and not in dual mode: unknown, so refused, also with
	 * no sibling: no module-wide disabled fallback
	 */
	apply_fixture(OS_DEBIAN);
	strcpy(fab_kernel_release, "4.19.0-27-amd64");
	expect_refused("whether kernel 4.19.0-27-amd64 has a per-host qlini_mode is unknown: it came in Linux 4.20 and shows only while qla2xxx runs in dual mode, which it doesn't (qlini_mode=enabled); fc-prepare makes qla2xxx target ports with dual mode and their own qlini_mode");
	apply_teardown();

	/* In dual mode a host without the attribute is proof: refused */
	apply_fixture(OS_DEBIAN);
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "dual\n");
	expect_refused("qla2xxx runs in dual mode and host7 has no qlini_mode of its own: this kernel has no per-host qlini_mode");
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/class/scsi_host/host7/qlini_mode",
		 "Supported options: enabled | disabled | dual | exclusive\n"
		 "Current selection: enabled\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK(holds(QLA_CONF, "options qla2xxx qlini_mode=dual\noptions qla2xxx ql2xtgt_tape_enable=1\n"));
	free(out);
	apply_teardown();

	/*
	 * The unlisted sibling going to dual mode has a disk: refused, unless
	 * --ack-in-use-dual, which skips only that check
	 */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/class/scsi_host/host7/qlini_mode",
		 "Supported options: enabled | disabled | dual | exclusive\n"
		 "Current selection: enabled\n");
	put_file("sys/devices/pci0000:00/0000:08:00.0/host8/rport-8:0-0/target8:0:0/8:0:0:0/block/sdc/size", "0\n");
	expect_refused(FC_C " (host8, PCI 0000:08:00.0) would change to dual mode, and disk sdc sits behind it; --ack-in-use-dual accepts that");
	apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  --ack-in-use-dual: " FC_C " (host8, PCI 0000:08:00.0) changes to dual mode with disk sdc behind it\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(QLA_CONF, "options qla2xxx qlini_mode=dual\noptions qla2xxx ql2xtgt_tape_enable=1\n"));
	apply_teardown();

	/* Already in dual mode: the sibling changes nothing, no ack needed */
	apply_fixture(OS_DEBIAN);
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "dual\n");
	put_file("sys/class/scsi_host/host7/qlini_mode", "enabled\n");
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/class/scsi_host/host8/qlini_mode", "enabled\n");
	put_file("sys/devices/pci0000:00/0000:08:00.0/host8/rport-8:0-0/target8:0:0/8:0:0:0/block/sdc/size", "0\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(!strstr(out, "--ack-in-use-dual"), "%s", out);
	free(out);
	apply_teardown();

	/* --ack-in-use-dual never covers a listed port */
	apply_fixture(OS_DEBIAN);
	apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
	put_file(LUN7 "/block/sdb/size", "0\n");
	expect_refused(FC_B ": in use behind host7: disk sdb");
	apply_teardown();

	/*
	 * A sibling in fabrics.conf FC but left out by --port stays initiator
	 * now: what's behind it counts as for any unlisted one
	 */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/devices/pci0000:00/0000:08:00.0/host8/target8:0:0/8:0:0:0/block/sdc/size", "0\n");
	TEST_CHECK(apply_ports(PORTS_B, 1, listed, 2, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) would change to dual mode, and disk sdc sits behind it") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(untouched() && holds(MANIFEST, NULL));
	apply_teardown();

	/*
	 * A sibling that is a target now, or that an earlier fc-prepare
	 * listed, would become an initiator: refused, also when the module
	 * is dual already, until --port names it too
	 */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file(PORTS_FILE, PORTS_HDR FC_C "\n");
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) is a target now and would become an initiator: name it with --port too") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(holds(PORTS_FILE, PORTS_HDR FC_C "\n") && holds(MANIFEST, NULL));
	TEST_CHECK(apply_ports(PORTS_BC, 2, PORTS_BC, 2, &out) == 0);
	TEST_CHECK(holds(PORTS_FILE, PORTS_HDR FC_B "\n" FC_C "\n"));
	free(out);
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "dual\n");
	put_file("sys/class/scsi_host/host7/qlini_mode", "enabled\n");
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/class/scsi_host/host8/qlini_mode", "disabled\n");
	put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
	expect_refused(FC_C " (host8, PCI 0000:08:00.0) is a target now and would become an initiator");
	apply_teardown();

	/*
	 * Module-wide disabled puts host8 in target mode too, but it has no
	 * target (VM 159, 2026-12-26): nothing to stop using, so
	 * --ack-in-use-dual lets it become an initiator
	 */
	apply_fixture(OS_DEBIAN);
	idle_sibling();
	TEST_CHECK(apply_acked(0, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) would change to dual mode: in target mode without a target, so what sits behind it is unknown; --ack-in-use-dual accepts that") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(untouched() && holds(MANIFEST, NULL));
	TEST_CHECK_(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  --ack-in-use-dual: " FC_C " (host8, PCI 0000:08:00.0) changes to dual mode: in target mode without a target, so what sits behind it is unknown\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(PORTS_FILE, PORTS_HDR FC_B "\n"));
	apply_teardown();

	/* It has a target, or that can't be told: refused also with the ack */
	apply_fixture(OS_DEBIAN);
	idle_sibling();
	put_file("target/qla2xxx/" FC_C "/tpgt_1/enable", "0\n");
	TEST_CHECK(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) is a target now and would become an initiator") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	idle_sibling();
	snprintf(cfs_root, sizeof(cfs_root), "%s/no-configfs", root);
	TEST_CHECK(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) is a target now") != NULL,
		    "%s", err);
	free(out);
	apply_teardown();

	/*
	 * In the FC record but left out by --port, mhvtl-fabrics stopped so no
	 * target in configfs, tcm_qla2xxx loaded or not: still a target port
	 */
	for (loaded = 0; loaded < 2; loaded++) {
		apply_fixture(OS_DEBIAN);
		idle_sibling();
		if (!loaded) {
			del_file("sys/module/tcm_qla2xxx/refcnt");
			snprintf(dir, sizeof(dir), "%s/sys/module/tcm_qla2xxx", root);
			TEST_ASSERT(rmdir(dir) == 0);
		}
		apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
		n_apply_ack = 1;
		snprintf(apply_ack[0], FAB_WWN_MAX, "%s", FC_B);
		TEST_CHECK(apply_ports(PORTS_B, 1, PORTS_BC, 2, &out) == 2);
		TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) is a target now") != NULL,
			    "loaded %d: %s", loaded, err);
		free(out);
		TEST_CHECK(untouched());
		apply_teardown();
	}

	/* In the FC record, not named, and gone for now: it was a target */
	apply_fixture(OS_DEBIAN);
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "disabled\n");
	TEST_CHECK(apply_ports(PORTS_B, 1, PORTS_BC, 2, &out) == 2);
	free(out);
	n_apply_ack = 1;
	snprintf(apply_ack[0], FAB_WWN_MAX, "%s", FC_B);
	TEST_CHECK(apply_ports(PORTS_B, 1, PORTS_BC, 2, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " is in the FC record of fabrics.conf, but no FC host has it now") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();

	/*
	 * exclusive: enabling its target makes a port a target, so one in the
	 * FC record or with a target in configfs would stop being one
	 */
	for (i = 0; i < 3; i++) {
		apply_fixture(OS_DEBIAN);
		put_file("sys/module/qla2xxx/parameters/qlini_mode", "exclusive\n");
		if (i < 2) {
			fake_fc_host("host8", FC_C, "qla2xxx");
			prep_pci_id("host8", "0x1077\n", "0x2031\n");
		}
		if (i == 1) {
			put_file("sys/module/tcm_qla2xxx/refcnt", "1\n");
			put_file("target/qla2xxx/" FC_C "/tpgt_1/enable", "1\n");
		}
		apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
		n_apply_ack = 1;
		snprintf(apply_ack[0], FAB_WWN_MAX, "%s", FC_B);
		TEST_CHECK(apply_ports(PORTS_B, 1, PORTS_BC, i == 1 ? 1 : 2,
				       &out) == 2);
		TEST_CHECK_(strstr(err, i < 2 ?
				   FC_C " (host8, PCI 0000:08:00.0) is a target now" :
				   FC_C " is in the FC record of fabrics.conf, but no FC host has it now") != NULL,
			    "%d: %s", i, err);
		free(out);
		TEST_CHECK(untouched());
		apply_teardown();
	}

	/* A modprobe.d directory that can't be listed */
	apply_fixture(OS_DEBIAN);
	put_file("run/modprobe.d", "");
	expect_refused("run/modprobe.d");
	apply_teardown();

	/* The installed kernels: a newer one may be among them */
	apply_fixture(OS_DEBIAN);
	put_file("usr/lib/modules", "");
	expect_refused("usr/lib/modules");
	apply_teardown();

	/* The mount table */
	apply_fixture(OS_DEBIAN);
	del_file("proc/self/mounts");
	put_file("proc/self/mounts/x", "");
	expect_refused("proc/self/mounts");
	apply_teardown();

	/* A modprobe.d file that can't be read may set qlini_mode too */
	apply_fixture(OS_DEBIAN);
	put_file("etc/modprobe.d/zz.conf/x", "");
	expect_refused("etc/modprobe.d/zz.conf");
	apply_teardown();

	/* and the efct rules, which would be written twice */
	apply_fixture(OS_DEBIAN);
	put_file(RULES "/x", "");
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "cannot read ") != NULL, "%s", err);
	free(out);
	apply_teardown();

	/* The ack never covers what can't be read (root reads anything) */
	if (geteuid() != 0) {
		apply_fixture(OS_DEBIAN);
		idle_sibling();
		put_file("sys/devices/pci0000:00/0000:08:00.0/host8/rport-8:0-0/.keep", "");
		snprintf(dir, sizeof(dir), "%s/sys/devices/pci0000:00/0000:08:00.0/host8/rport-8:0-0",
			 root);
		TEST_ASSERT(chmod(dir, 0) == 0);
		TEST_CHECK(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 2);
		TEST_CHECK_(strstr(err, "rport-8:0-0: Permission denied, so what uses it is unknown") != NULL,
			    "%s", err);
		free(out);
		TEST_CHECK(untouched());
		TEST_ASSERT(chmod(dir, 0755) == 0);
		apply_teardown();
	}

	/* fc-target-ports there but unreadable (a directory): not "no ports" */
	apply_fixture(OS_DEBIAN);
	idle_sibling();
	put_file(PORTS_FILE "/x", "");
	TEST_CHECK(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 2);
	TEST_CHECK_(strstr(err, "/etc/mhvtl/fc-target-ports") != NULL,
		    "%s", err);
	free(out);
	apply_teardown();

	/* Listed at an earlier --apply: refused also with the ack */
	apply_fixture(OS_DEBIAN);
	idle_sibling();
	put_file(PORTS_FILE, PORTS_HDR FC_C "\n");
	TEST_CHECK(apply_acked(FAB_PREP_ACK_IN_USE_DUAL, &out) == 2);
	TEST_CHECK_(strstr(err, FC_C " (host8, PCI 0000:08:00.0) is a target now") != NULL,
		    "%s", err);
	free(out);
	apply_teardown();

	/* An FC port no target driver takes */
	apply_fixture(OS_DEBIAN);
	prep_pci_id("host9", "0x10df\n", "0xe200\n");
	expect_refused(FC_E ": no FC target driver takes it (driver lpfc, PCI ID 10df:e200)");
	apply_teardown();

	/* No efct for the kernel: driver_override would leave it driverless */
	apply_fixture(OS_DEBIAN);
	put_file(MODDEP, "kernel/drivers/scsi/qla2xxx/tcm_qla2xxx.ko:\n");
	expect_refused("efct is not built for kernel " REL);
	apply_teardown();

	/* Which initrd tool: unknown */
	apply_fixture(NULL);
	expect_refused("unknown distribution: which initrd tool");
	apply_teardown();

	/* No initrd for the kernel */
	apply_fixture(OS_DEBIAN);
	del_file(INITRD);
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "no initrd for kernel " REL) != NULL, "%s", err);
	free(out);
	TEST_CHECK(holds(MANIFEST, NULL) && holds(QLA_CONF, NULL));
	apply_teardown();

	/* A test root never runs the real initrd tool: error, nothing written */
	apply_fixture(OS_DEBIAN);
	fab_prep_initrd_cmd[0] = '\0';
	TEST_CHECK(apply_run(&out) == 1);
	TEST_CHECK_(strstr(err, "not running the real one") != NULL, "%s", err);
	free(out);
	TEST_CHECK(untouched() && holds(MANIFEST, NULL));
	apply_teardown();
}

/* A manifest others could have written is not trusted */
void test_prep_manifest_trust(void)
{
	char p[1024], *out;

	apply_fixture(OS_DEBIAN);
	TEST_ASSERT(killed_at("after-install:1", 0));
	snprintf(p, sizeof(p), "%s/" MANIFEST, root);
	TEST_ASSERT(chmod(p, 0666) == 0);
	TEST_CHECK(recover_run(&out) == 1);
	TEST_CHECK_(strstr(err, "fc-prepare.txn is not a regular file owned by root and writable only by it") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(apply_run(&out) == 2);
	free(out);
	TEST_CHECK(holds(QLA_CONF, NEW_QLA_CONF));
	TEST_ASSERT(chmod(p, 0644) == 0);
	/* A directory others can write to: not either */
	snprintf(p, sizeof(p), "%s/var/lib/mhvtl", root);
	TEST_ASSERT(chmod(p, 0777) == 0);
	TEST_CHECK(recover_run(&out) == 1);
	TEST_CHECK_(strstr(err, "is not a directory owned by root") != NULL, "%s", err);
	free(out);
	TEST_ASSERT(chmod(p, 0755) == 0);
	TEST_CHECK(recover_run(&out) == 0);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();
}

/*
 * A file fc-prepare created was changed by someone else before the
 * rollback: kept, and the rollback incomplete (exit 6)
 */
void test_prep_recover_foreign_edit(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	TEST_ASSERT(killed_at("after-install:2", 0));
	put_file(QLA_CONF, "options qla2xxx qlini_mode=exclusive\n");
	TEST_CHECK(recover_run(&out) == 6);
	TEST_CHECK_(strstr(out, "/etc/modprobe.d/qla2xxx-target.conf changed since fc-prepare wrote it; left in place\n") &&
		    strstr(out, "rollback incomplete; by hand:\n"), "%s", out);
	free(out);
	TEST_CHECK(holds(QLA_CONF, "options qla2xxx qlini_mode=exclusive\n"));
	TEST_CHECK(holds(RULES, NULL) && holds(MODULES, OLD_MODULES) &&
		   holds(INITRD, OLD_INITRD));
	/* Still unfinished: --apply refuses */
	TEST_CHECK(apply_run(&out) == 2);
	free(out);
	apply_teardown();
}

/*
 * qla2xxx options set elsewhere would fight ours; a newer kernel would
 * boot with an initrd --apply didn't rebuild
 */
void test_prep_apply_refused_options(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	put_file("etc/modprobe.d/local.conf", "# local\noptions qla2xxx ql2xfwloadbin=2 qlini_mode=enabled\n");
	expect_refused("/etc/modprobe.d/local.conf line 2 sets qlini_mode=enabled, which conflicts with /etc/modprobe.d/qla2xxx-target.conf");
	TEST_CHECK(prep_run(PORTS_B, 1, &out) == 0);
	TEST_CHECK_(strstr(out, "  warning: /etc/modprobe.d/local.conf sets qlini_mode=enabled; it conflicts with the line below\n") != NULL,
		    "%s", out);
	free(out);
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	put_file("usr/lib/modprobe.d/qla.conf", "options  qla2xxx\tql2xtgt_tape_enable=0\n");
	expect_refused("/usr/lib/modprobe.d/qla.conf line 1 sets ql2xtgt_tape_enable=0");
	apply_teardown();

	apply_fixture(OS_DEBIAN);
	put_file("proc/cmdline", "BOOT_IMAGE=/vmlinuz root=/dev/sda1 qla2xxx.qlini_mode=exclusive quiet\n");
	expect_refused("the kernel command line sets qla2xxx.qlini_mode=exclusive");
	apply_teardown();

	/* The same value elsewhere, other modules' options: no conflict */
	apply_fixture(OS_DEBIAN);
	put_file("lib/modprobe.d/qla.conf", "options qla2xxx qlini_mode=dual\noptions qla2xxxx qlini_mode=enabled\n#options qla2xxx qlini_mode=enabled\n");
	put_file("proc/cmdline", "qla2xxx.qlini_mode=dual lpfc.qlini_mode=enabled\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(installed());
	apply_teardown();

	/* A newer kernel installed: boot it first */
	apply_fixture(OS_DEBIAN);
	put_file("lib/modules/7.3.10-1-pve/modules.dep", "\n");
	put_file("lib/modules/7.4.0-old-leftover/.keep", "");
	put_file("lib/modules/7.2.16-3-pve/modules.dep", "\n");
	expect_refused("kernel 7.3.10-1-pve is installed and newer than the running " REL);
	apply_teardown();
}

/*
 * Manifests --apply could not have written are refused, whatever their
 * phase: nothing named in them is touched (reviewer repros)
 */
void test_prep_manifest_invalid(void)
{
/* Everything else valid: each case below breaks one field */
#define HEAD(id, rec) "mhvtl-fc-prepare-txn 1\nid " id "\nphase installing\nrecovering " rec "\n"
#define TAIL(initrd, id) "initrd " initrd "\ninitrd-backup " initrd ".mhvtl-bak." id "\n" \
	"release x\ntool update-initramfs\ncontent fnv1a64:0123456789abcdef\n" \
	"initrd-mode 0600\ninitrd-owner 0 0\ninitrd-selinux -\ninitrd-new -\n"
#define FILE_(path, staged, backup, existed) "file " path "\nexisted " existed \
	"\nmode 0644\nowner 0 0\nselinux -\nbackup " backup "\nstaged " staged \
	"\nnew fnv1a64:0000000000000000\ninstalled 1\n"
	static const char *const bad[][2] = {
		/* reviewer repro: a file --apply never writes, staged /etc/fstab */
		{ HEAD("1", "0") TAIL("/boot/initrd.img-x", "1")
		  FILE_("/etc/modprobe.d/none.conf", "/etc/fstab", "-", "0") "end\n", "(file)" },
		/* a target --apply writes, staged still foreign */
		{ HEAD("1", "0") TAIL("/boot/initrd.img-x", "1")
		  FILE_("/etc/modprobe.d/qla2xxx-target.conf", "/etc/fstab", "-", "0") "end\n", "(staged)" },
		/* reviewer repro: recovering -3, and past n+1 */
		{ HEAD("1", "-3") TAIL("/boot/initrd.img-x", "1")
		  FILE_("/etc/modprobe.d/qla2xxx-target.conf",
			"/etc/modprobe.d/qla2xxx-target.conf.mhvtl-new.1", "-", "0") "end\n", "(recovering)" },
		{ HEAD("1", "3") TAIL("/boot/initrd.img-x", "1") "end\n", "(recovering)" },
		/* an id that walks out of the directory */
		{ HEAD("../../etc/x", "0") TAIL("/boot/initrd.img-x", "../../etc/x") "end\n", "(id)" },
		/* an initrd that is not the release's under /boot */
		{ HEAD("1", "0") TAIL("/etc/shadow", "1") "end\n", "(initrd)" },
		{ HEAD("1", "0") TAIL("/boot/initrd.img-y", "1") "end\n", "(initrd)" },
		/* a backup that is not the derived name */
		{ HEAD("1", "0") TAIL("/boot/initrd.img-x", "1")
		  FILE_("/etc/initramfs-tools/modules",
			"/etc/initramfs-tools/modules.mhvtl-new.1", "/etc/shadow", "1") "end\n", "(backup)" },
		/* a directory to remove that is not the drop-in's */
		{ HEAD("1", "0") TAIL("/boot/initrd.img-x", "1")
		  FILE_("/etc/mhvtl/fc-target-ports",
			"/etc/mhvtl/fc-target-ports.mhvtl-new.1", "-", "0") "made-dir 1\nend\n",
		  "(existed, installed, made-dir or mode)" },
	};
#undef HEAD
#undef TAIL
#undef FILE_
	char	*out;
	size_t	 i;

	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		TEST_CASE_("manifest %zu", i);
		apply_fixture(OS_DEBIAN);
		put_file("etc/fstab", "/dev/sda1 / ext4\n");
		put_file("etc/shadow", "root:x\n");
		put_file("boot/initrd.img-x", "x\n");
		put_file("boot/initrd.img-x.mhvtl-bak.1", "y\n");
		put_file(MANIFEST, bad[i][0]);
		TEST_CHECK(recover_run(&out) == 1);
		TEST_CHECK_(strstr(err, "fc-prepare.txn is not a record fc-prepare --apply writes ") &&
			    strstr(err, bad[i][1]), "%s", err);
		free(out);
		TEST_CHECK(apply_run(&out) == 2);
		free(out);
		TEST_CHECK(holds("etc/fstab", "/dev/sda1 / ext4\n") &&
			   holds("etc/shadow", "root:x\n") &&
			   holds("boot/initrd.img-x", "x\n") && untouched());
		apply_teardown();
	}
}

/*
 * The initrd tool outlives a killed --apply: it holds the lock, so
 * --recover waits for it instead of restoring under it
 */
void test_prep_apply_tool_holds_lock(void)
{
	char	 p[1024], *out;
	pid_t	 pid;
	int	 i, st, rc = 2;

	apply_fixture(OS_DEBIAN);
	put_file("initrd.sleep", "2\n");
	prep_fill_hosts();
	fflush(NULL);
	pid = fork();
	TEST_ASSERT(pid >= 0);
	if (!pid) {
		FILE *fp = fopen("/dev/null", "w");

		_exit(fab_fc_prepare_apply(fp, PORTS_BE, 2, PORTS_BE, 2, NULL, 0, 0, err,
					   sizeof(err)));
	}
	snprintf(p, sizeof(p), "%s/initrd.started", root);
	for (i = 0; i < 500 && access(p, F_OK); i++)
		usleep(10000);
	TEST_ASSERT(kill(pid, SIGKILL) == 0);
	TEST_ASSERT(waitpid(pid, &st, 0) == pid);
	TEST_CHECK(recover_run(&out) == 2);
	TEST_CHECK_(strstr(err, "another fc-prepare holds") != NULL, "%s", err);
	free(out);
	TEST_CHECK(apply_run(&out) == 2);
	free(out);
	for (i = 0; i < 1000 && rc == 2; i++) {
		usleep(10000);
		rc = recover_run(&out);
		free(out);
	}
	TEST_CHECK_(rc == 0, "rc %d: %s", rc, err);
	TEST_CHECK(untouched());
	apply_teardown();
}

/*
 * Mode, owner and SELinux context of a file survive install and restore;
 * fchown() before fchmod(), so set-id bits survive too
 */
void test_prep_apply_metadata(void)
{
	const char	*ctx = "system_u:object_r:etc_t:s0";
	const struct timespec old[2] = { { 1700000000, 0 }, { 1600000000, 0 } };
	char		 p[1024], q[1024], got[256], *out;
	struct stat	 st;
	ssize_t		 k;
	int		 sel;

	apply_fixture(OS_DEBIAN);
	snprintf(p, sizeof(p), "%s/" MODULES, root);
	TEST_ASSERT(chmod(p, 02640) == 0);
	TEST_ASSERT(utimensat(AT_FDCWD, p, old, 0) == 0);
	snprintf(q, sizeof(q), "%s/" INITRD, root);
	TEST_ASSERT(utimensat(AT_FDCWD, q, old, 0) == 0);
	sel = !lsetxattr(p, "security.selinux", ctx, strlen(ctx) + 1, 0);
	if (!sel)
		TEST_MSG("no security.selinux here (%s): context not checked",
			 strerror(errno));
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(installed());
	TEST_CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 02640 &&
		   st.st_uid == geteuid());
	if (sel) {
		k = lgetxattr(p, "security.selinux", got, sizeof(got));
		TEST_CHECK(k > 0 && !strcmp(got, ctx));
	}
	/* The backups keep the times, so the printed cp -p undo restores them */
	snprintf(q, sizeof(q), "%s/" MODULES ".mhvtl-bak.T1", root);
	TEST_CHECK(stat(q, &st) == 0 && st.st_mtim.tv_sec == old[1].tv_sec &&
		   (st.st_mode & 07777) == 02640);
	if (sel) {
		snprintf(q, sizeof(q), "%s/" MODULES ".mhvtl-bak.T1", root);
		k = lgetxattr(q, "security.selinux", got, sizeof(got));
		TEST_CHECK(k > 0 && !strcmp(got, ctx));
	}
	snprintf(q, sizeof(q), "%s/" INITRD ".mhvtl-bak.T1", root);
	TEST_CHECK(stat(q, &st) == 0 && st.st_mtim.tv_sec == old[1].tv_sec);
	apply_teardown();

	/* Restored by a rollback */
	apply_fixture(OS_DEBIAN);
	snprintf(p, sizeof(p), "%s/" MODULES, root);
	TEST_ASSERT(chmod(p, 0640) == 0);
	TEST_ASSERT(utimensat(AT_FDCWD, p, old, 0) == 0);
	put_file("initrd.rc", "1\n");
	TEST_CHECK(apply_run(&out) == 5);
	free(out);
	TEST_CHECK(untouched());
	TEST_CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0640 &&
		   st.st_mtim.tv_sec == old[1].tv_sec);
	apply_teardown();
}

/* Lines in initrd.log: the times the initrd tool ran */
static int tool_runs(void)
{
	char	*log = slurp_rel("initrd.log"), *c;
	int	 n = 0;

	for (c = log; c && *c; c++)
		n += *c == '\n';
	free(log);
	return n;
}

/*
 * A rollback rebuilds the initrd from the restored files with the same
 * tool; only when that fails too is the backup copied back
 */
void test_prep_apply_initrd_rollback(void)
{
	char		 p[1024], *out;
	struct stat	 st;

	apply_fixture(OS_DEBIAN);
	put_file("initrd.fail-once", "");
	TEST_CHECK(apply_run(&out) == 5);
	TEST_CHECK_(strstr(out, "/boot/initrd.img-" REL " from the restored files\n") &&
		    !strstr(out, "by copy"), "%s", out);
	free(out);
	TEST_CHECK(tool_runs() == 2 && untouched());
	apply_teardown();

	/* The tool fails both times: the copy, with its mode, and a warning */
	apply_fixture(OS_DEBIAN);
	put_file("etc/kernel/proxmox-boot-uuids", "1234-ABCD\n");
	put_file("initrd.rc", "1\n");
	snprintf(p, sizeof(p), "%s/" INITRD, root);
	TEST_ASSERT(chmod(p, 0600) == 0);
	TEST_CHECK(apply_run(&out) == 5);
	TEST_CHECK_(strstr(out, "  proxmox-boot-tool: update-initramfs runs its hook") &&
		    strstr(out, "  warning: the rebuild failed; restored ") &&
		    strstr(out, "  warning: run proxmox-boot-tool refresh"), "%s", out);
	free(out);
	TEST_CHECK(tool_runs() == 2 && untouched());
	TEST_CHECK(stat(p, &st) == 0 && (st.st_mode & 07777) == 0600);
	apply_teardown();

	/* Neither works: exit 6, and no half-written copy left */
	apply_fixture(OS_DEBIAN);
	put_file("initrd.rc", "1\n");
	strcpy(fab_prep_fail_at, "restore:initrd");
	TEST_CHECK(apply_run(&out) == 6);
	TEST_CHECK_(strstr(out, "rollback incomplete; by hand:\n") != NULL, "%s", out);
	free(out);
	apply_teardown();
	apply_fixture(OS_DEBIAN);
	put_file("initrd.rc", "1\n");
	strcpy(fab_prep_fail_at, "restore-copy:initrd=ENOSPC");
	TEST_CHECK(apply_run(&out) == 6);
	free(out);
	TEST_CHECK(count_named(".mhvtl-restore.") == 0);
	apply_teardown();

	/*
	 * A real tool's rebuild differs from the backup: killed after it, the
	 * rollback resumes and rebuilds again instead of calling it foreign
	 */
	apply_fixture(OS_DEBIAN);
	TEST_CHECK(killed_at("rebuilt", 0));
	put_file("initrd.stamp", "again");
	TEST_CHECK(killed_at("recovering:6", 1));
	TEST_CHECK(holds(INITRD, "old initrd again\n"));
	TEST_CHECK_(recover_run(&out) == 0, "%s", out);
	free(out);
	TEST_CHECK(holds(INITRD, "old initrd again\n") && holds(MODULES, OLD_MODULES) &&
		   holds(QLA_CONF, NULL) && tool_runs() == 3);
	apply_teardown();
}

/* An edit made after --apply is never overwritten by a rollback */
void test_prep_recover_foreign_existing(void)
{
	char *out;

	/* /etc/initramfs-tools/modules existed before and was edited since */
	apply_fixture(OS_DEBIAN);
	TEST_CHECK(killed_at("rebuilt", 0));
	put_file(MODULES, "edited\n");
	TEST_CHECK(recover_run(&out) == 6);
	TEST_CHECK_(strstr(out, MODULES " holds neither what fc-prepare wrote nor ") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(MODULES, "edited\n"));
	apply_teardown();

	/* The initrd was rebuilt by someone else since */
	apply_fixture(OS_DEBIAN);
	TEST_CHECK(killed_at("rebuilt", 0));
	put_file(INITRD, "other initrd\n");
	TEST_CHECK(recover_run(&out) == 6);
	TEST_CHECK_(strstr(out, INITRD " holds neither the image fc-prepare built nor ") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(INITRD, "other initrd\n") && holds(MODULES, OLD_MODULES));
	TEST_CHECK(tool_runs() == 1);
	apply_teardown();
}

/* Failures before anything is installed: exit 1, nothing left */
void test_prep_apply_error_before_install(void)
{
	static const char *const at[] = {
		"backup:1=ENOSPC", "backup:2=ENOSPC", "stage:1=ENOSPC", "stage:3",
	};
	char		 p[1024], *out;
	struct statvfs	 vfs;
	size_t		 i;
	int		 fd;

	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		TEST_CASE(at[i]);
		apply_fixture(OS_DEBIAN);
		strcpy(fab_prep_fail_at, at[i]);
		TEST_CHECK(apply_run(&out) == 1);
		TEST_CHECK_(strstr(err, i < 3 ? "No space left on device" : "Input/output error") != NULL,
			    "%s", err);
		free(out);
		TEST_CHECK(untouched() && holds(MANIFEST, NULL) &&
			   count_named(".mhvtl-bak.") == 0);
		apply_teardown();
	}

	/* fc-prepare creates no directories */
	TEST_CASE("no rules.d");
	apply_fixture(OS_DEBIAN);
	del_file("etc/udev/rules.d/.keep");
	snprintf(p, sizeof(p), "%s/etc/udev/rules.d", root);
	TEST_ASSERT(rmdir(p) == 0);
	TEST_CHECK(apply_run(&out) == 1);
	TEST_CHECK_(strstr(err, "/etc/udev/rules.d: no such directory") != NULL, "%s", err);
	free(out);
	TEST_CHECK(untouched() && holds(MANIFEST, NULL) && tool_runs() == 0);
	apply_teardown();

	/* /boot can't hold the backup, the new image and a restore copy */
	TEST_CASE("no room");
	apply_fixture(OS_DEBIAN);
	snprintf(p, sizeof(p), "%s/" INITRD, root);
	TEST_ASSERT(statvfs(p, &vfs) == 0);
	TEST_ASSERT(truncate(p, (off_t)(vfs.f_bavail * vfs.f_frsize / 5 * 2)) == 0);
	TEST_CHECK(apply_run(&out) == 1);
	TEST_CHECK_(strstr(err, "less room than 3 times its size") != NULL, "%s", err);
	free(out);
	TEST_CHECK(holds(MANIFEST, NULL) && tool_runs() == 0 &&
		   count_named(".mhvtl-bak.") == 0);
	apply_teardown();

	/* Another fc-prepare holds the lock */
	TEST_CASE("lock");
	apply_fixture(OS_DEBIAN);
	put_file("var/lib/mhvtl/fc-prepare.lock", "");
	snprintf(p, sizeof(p), "%s/var/lib/mhvtl/fc-prepare.lock", root);
	fd = open(p, O_RDWR);
	TEST_ASSERT(fd >= 0 && flock(fd, LOCK_EX) == 0);
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "another fc-prepare holds") != NULL, "%s", err);
	free(out);
	TEST_CHECK(recover_run(&out) == 2);
	free(out);
	close(fd);
	TEST_CHECK(untouched() && holds(MANIFEST, NULL));
	apply_teardown();
}

/* Run again with nothing changed: no second backup, no second rebuild */
void test_prep_apply_again(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(installed() && tool_runs() == 1);
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "nothing to install") != NULL, "%s", out);
	free(out);
	TEST_CHECK(tool_runs() == 1 && count_named(".mhvtl-bak.") == 2);

	/* The initrd changed since (a kernel update rebuilt it): rebuild */
	put_file(INITRD, "rebuilt elsewhere\n");
	strcpy(fab_prep_txn_id, "T2");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "nothing to install") == NULL, "%s", out);
	free(out);
	TEST_CHECK(tool_runs() == 2 && holds(INITRD, "new initrd\n"));
	TEST_CHECK(holds(INITRD ".mhvtl-bak.T2", "rebuilt elsewhere\n"));
	apply_teardown();

	/* A rebuild that changes nothing is worth a warning */
	apply_fixture(OS_DEBIAN);
	put_file(INITRD, "new initrd\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "/boot/initrd.img-" REL " is the same as before the rebuild\n") != NULL,
		    "%s", out);
	free(out);
	apply_teardown();
}

#define OS_SUSE	"NAME=\"openSUSE Tumbleweed\"\nID=\"opensuse-tumbleweed\"\nID_LIKE=\"opensuse suse\"\n"

/* SUSE's dracut names the image /boot/initrd-<release> */
void test_prep_apply_suse_initrd(void)
{
	char *out, *log;

	apply_fixture(OS_SUSE);
	del_file("boot/initramfs-" REL ".img");
	put_file("boot/initrd-" REL, OLD_INITRD);
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(holds("boot/initrd-" REL, "new initrd\n") &&
		   holds("boot/initrd-" REL ".mhvtl-bak.T1", OLD_INITRD));
	log = slurp_rel("initrd.log");
	TEST_CHECK_(log && strstr(log, "-f ") && strstr(log, "/boot/initrd-" REL " " REL "\n"),
		    "%s", log);
	free(log);
	apply_teardown();

	/* Both names: which one dracut rebuilds is unclear */
	apply_fixture(OS_SUSE);
	put_file("boot/initrd-" REL, OLD_INITRD);
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "/boot/initrd-" REL ": which initrd the tool rebuilds is unclear") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(holds(QLA_CONF, NULL) && holds(MANIFEST, NULL) &&
		   count_named(".mhvtl-bak.") == 0 && tool_runs() == 0);
	apply_teardown();
}

/* A commented-out rule doesn't count as set */
void test_prep_apply_commented_rule(void)
{
	char *out, *rules;

	apply_fixture(OS_DEBIAN);
	put_file(RULES, "# " NEW_RULES);
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	rules = slurp_rel(RULES);
	TEST_CHECK_(rules && !strcmp(rules, "# " NEW_RULES NEW_RULES), "%s", rules);
	free(rules);
	apply_teardown();
}

/*
 * A changed port whose use can't be seen (link not Online, no remote
 * ports) is refused unless --ack-dedicated names it; the acknowledgement
 * never covers what is seen in use or what can't be read
 */
void test_prep_apply_unknown(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	expect_refused(FC_B " (host7, PCI 0000:07:00.0): port_state Linkdown, so what sits behind it is unknown; --ack-dedicated " FC_B " accepts it as dedicated to the target");
	strcpy(apply_ack[0], FC_C);
	n_apply_ack = 1;
	expect_refused("--ack-dedicated " FC_B " accepts");
	strcpy(apply_ack[1], FC_B);
	n_apply_ack = 2;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "    note: port_state Linkdown: what sits behind it is unknown\n"
			   "    --ack-dedicated: " FC_B " (host7, PCI 0000:07:00.0): port_state Linkdown; accepted as dedicated\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(installed());
	apply_teardown();

	/* Online, but no remote port: also unknown; print mode notes it */
	apply_fixture(OS_DEBIAN);
	raw_hosts = 1;
	put_file("sys/class/fc_host/host7/port_state", "Online\n");
	put_file("sys/class/fc_host/host9/port_state", "Online\n");
	put_file("sys/devices/pci0000:00/0000:09:00.0/host9/rport-9:0-0/.keep", "");
	TEST_CHECK(prep_run(PORTS_B, 1, &out) == 0);
	TEST_CHECK_(strstr(out, "not a target\n    note: no remote ports: what sits behind it is unknown\n") != NULL,
		    "%s", out);
	free(out);
	expect_refused(FC_B " (host7, PCI 0000:07:00.0): no remote ports, so what sits behind it is unknown");
	strcpy(apply_ack[0], FC_B);
	n_apply_ack = 1;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	apply_teardown();

	/* The lpfc function moving to efct, too */
	apply_fixture(OS_DEBIAN);
	put_file("sys/class/fc_host/host9/port_state", "Linkdown\n");
	expect_refused(FC_E " (host9, PCI 0000:09:00.0): port_state Linkdown");
	strcpy(apply_ack[0], FC_E);
	n_apply_ack = 1;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	apply_teardown();

	/* Acknowledged, but a disk is seen behind it: still refused */
	apply_fixture(OS_DEBIAN);
	put_file("sys/class/fc_host/host7/port_state", "Linkdown\n");
	put_file(LUN7 "/block/sdb/size", "0\n");
	strcpy(apply_ack[0], FC_B);
	n_apply_ack = 1;
	expect_refused(FC_B ": in use behind host7: disk sdb");
	apply_teardown();

	/* Acknowledged, but its state can't be read: discovery is incomplete */
	apply_fixture(OS_DEBIAN);
	raw_hosts = 1;
	strcpy(apply_ack[0], FC_B);
	strcpy(apply_ack[1], FC_E);
	n_apply_ack = 2;
	expect_refused(FC_E ": cannot read ");
	TEST_CHECK_(strstr(err, "sys/class/fc_host/host9/port_state, so what uses it is unknown") != NULL,
		    "%s", err);
	apply_teardown();

	/* An unlisted sibling going to dual mode with unknown use */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	put_file("sys/class/fc_host/host8/port_state", "Linkdown\n");
	expect_refused(FC_C " (host8, PCI 0000:08:00.0) would change to dual mode: port_state Linkdown, so what sits behind it is unknown; --ack-in-use-dual accepts that");
	strcpy(apply_ack[0], FC_C);
	n_apply_ack = 1;
	expect_refused("--ack-in-use-dual accepts that");
	apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  --ack-in-use-dual: " FC_C " (host8, PCI 0000:08:00.0) changes to dual mode: port_state Linkdown, so what sits behind it is unknown\n") != NULL,
		    "%s", out);
	free(out);
	apply_teardown();

	/* --ack-in-use-dual doesn't cover an unreadable sibling */
	apply_fixture(OS_DEBIAN);
	fake_fc_host("host8", FC_C, "qla2xxx");
	prep_pci_id("host8", "0x1077\n", "0x2031\n");
	raw_hosts = 1;
	put_file("sys/class/fc_host/host7/port_state", "Online\n");
	put_file("sys/class/fc_host/host9/port_state", "Online\n");
	put_file("sys/devices/pci0000:00/0000:07:00.0/host7/rport-7:0-0/.keep", "");
	put_file("sys/devices/pci0000:00/0000:09:00.0/host9/rport-9:0-0/.keep", "");
	apply_flags = FAB_PREP_ACK_IN_USE_DUAL;
	expect_refused(FC_C ": cannot read ");
	apply_teardown();
}

/* A disk appears behind host7 after the backups */
static void add_disk_hook(const char *at)
{
	if (!strcmp(at, "backed-up"))
		put_file(LUN7 "/block/sdb/size", "0\n");
}

static void edit_modules_hook(const char *at)
{
	if (!strcmp(at, "backed-up"))
		put_file(MODULES, OLD_MODULES "\nlocal\n");
}

/* Topology or files changed between planning and installing: aborted */
void test_prep_apply_revalidate(void)
{
	char *out;

	apply_fixture(OS_DEBIAN);
	fab_prep_hook = add_disk_hook;
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "in use behind host7: disk sdb") != NULL, "%s", err);
	free(out);
	TEST_CHECK(untouched());
	TEST_CHECK(holds(MANIFEST, NULL) && count_named(".mhvtl-bak.") == 0);
	apply_teardown();

	/* The file to append to was edited meanwhile */
	apply_fixture(OS_DEBIAN);
	fab_prep_hook = edit_modules_hook;
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "changed while fc-prepare ran") != NULL, "%s", err);
	free(out);
	TEST_CHECK(holds(MODULES, OLD_MODULES "\nlocal\n") && holds(QLA_CONF, NULL) &&
		   holds(INITRD, OLD_INITRD));
	TEST_CHECK(holds(MANIFEST, NULL) && count_named(".mhvtl-") == 0);
	apply_teardown();
}

/*
 * The drop-in directory: made and removed again when fc-prepare made it,
 * left with what else is in it when it existed; an earlier fc-prepare's
 * module-wide disabled moves to dual; no unit, no install
 */
void test_prep_apply_dropin_dir(void)
{
	char p[1024], *out, *m;

	/*
	 * Made by it: in the manifest, removed by --recover; killed after the
	 * rename, before the manifest says installed
	 */
	apply_fixture(OS_DEBIAN);
	TEST_ASSERT(killed_at("after-install:3", 0));
	m = slurp_rel(MANIFEST);
	TEST_CHECK_(m && strstr(m, "file /etc/systemd/system/sysinit.target.d/mhvtl-fc-target-mode.conf\n"
				   "existed 0\n") &&
		    strstr(m, "made-dir 1\nfile /etc/udev/rules.d/70-mhvtl-efct.rules\n"),
		    "%s", m ? m : "");
	free(m);
	TEST_CHECK(holds(DROPIN, NEW_DROPIN));
	TEST_CHECK_(recover_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "  removed " ) && strstr(out, "/" DROPIN_D "\n"), "%s", out);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();

	/* Made by it, but someone added a drop-in since: the directory stays */
	apply_fixture(OS_DEBIAN);
	TEST_ASSERT(killed_at("rebuilt", 0));
	put_file(DROPIN_D "/other.conf", "[Unit]\n");
	TEST_CHECK_(recover_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(holds(DROPIN, NULL) && holds(DROPIN_D "/other.conf", "[Unit]\n"));
	apply_teardown();

	/* There already, with another drop-in: kept */
	apply_fixture(OS_DEBIAN);
	put_file(DROPIN_D "/other.conf", "[Unit]\n");
	TEST_ASSERT(killed_at("rebuilt", 0));
	m = slurp_rel(MANIFEST);
	TEST_CHECK_(m && !strstr(m, "made-dir 1\n"), "%s", m ? m : "");
	free(m);
	TEST_CHECK_(recover_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(holds(DROPIN, NULL) && holds(DROPIN_D "/other.conf", "[Unit]\n"));
	apply_teardown();

	/* There already, empty: not made, so not removed */
	apply_fixture(OS_DEBIAN);
	snprintf(p, sizeof(p), "%s/" DROPIN_D, root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	TEST_ASSERT(apply_run(&out) == 0);
	TEST_CHECK_(!strstr(out, "rmdir"), "%s", out);
	free(out);
	apply_teardown();

	/*
	 * An earlier fc-prepare's qlini_mode=disabled: replaced by dual. The
	 * target port then is an initiator at each boot until its target is
	 * enabled: --ack-dedicated once
	 */
	apply_fixture(OS_DEBIAN);
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "disabled\n");
	put_file(QLA_CONF, "options qla2xxx qlini_mode=disabled\noptions qla2xxx ql2xtgt_tape_enable=1\n");
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, FC_B " (host7, PCI 0000:07:00.0) is a target now, and with qla2xxx in dual mode it is an initiator at each boot until mhvtl-fabrics enables its target; --ack-dedicated " FC_B " accepts that") != NULL,
		    "%s", err);
	free(out);
	TEST_CHECK(holds(MANIFEST, NULL) && count_named(".mhvtl-bak.") == 0);
	strcpy(apply_ack[0], FC_B);
	n_apply_ack = 1;
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	TEST_CHECK_(strstr(out, "    --ack-dedicated: " FC_B " (host7, PCI 0000:07:00.0): an initiator at each boot until its target is enabled; accepted\n") &&
		    strstr(out, "  changed ") && strstr(out, "/etc/modprobe.d/qla2xxx-target.conf\n"),
		    "%s", out);
	free(out);
	TEST_CHECK(installed());
	TEST_CHECK(holds(QLA_CONF ".mhvtl-bak.T1", "options qla2xxx qlini_mode=disabled\noptions qla2xxx ql2xtgt_tape_enable=1\n"));
	apply_teardown();

	/* mhvtl-fc-target-mode.service not installed: nothing would start it */
	apply_fixture(OS_DEBIAN);
	del_file(TMODE_UNIT_F);
	expect_refused("mhvtl-fc-target-mode.service is not installed");
	put_file("lib/systemd/system/mhvtl-fc-target-mode.service", "[Unit]\n");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	apply_teardown();
}

/* A failed rename, a failed rebuild, a failed restore: rolled back */
void test_prep_apply_rollback(void)
{
	char *out, *m;

	/* Rename of the second file fails: the first (new) one is removed */
	apply_fixture(OS_DEBIAN);
	strcpy(fab_prep_fail_at, "rename:2");
	TEST_CHECK(apply_run(&out) == 5);
	TEST_CHECK_(strstr(out, "rolling back: cannot rename ") &&
		    strstr(out, "  removed ") && strstr(out, "/etc/modprobe.d/qla2xxx-target.conf\n"),
		    "%s", out);
	free(out);
	TEST_CHECK(untouched());
	m = slurp_rel(MANIFEST);
	TEST_CHECK_(m && strstr(m, "phase done\noutcome rolled-back\n"), "%s", m ? m : "");
	free(m);
	/* Rolled back is finished: the next --apply runs */
	fab_prep_fail_at[0] = '\0';
	strcpy(fab_prep_txn_id, "T2");
	TEST_CHECK_(apply_run(&out) == 0, "%s", err);
	free(out);
	TEST_CHECK(installed());
	apply_teardown();

	/* The initrd tool fails after writing half an image */
	apply_fixture(OS_DEBIAN);
	put_file("initrd.rc", "1\n");
	TEST_CHECK(apply_run(&out) == 5);
	TEST_CHECK_(strstr(out, "update-initramfs failed (exit 1)") &&
		    strstr(out, "/boot/initrd.img-" REL " from "), "%s", out);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();

	/*
	 * The rollback can't restore a file: exit 6, the manual steps, and
	 * the manifest still pending; --recover finishes it later
	 */
	apply_fixture(OS_DEBIAN);
	put_file("initrd.rc", "1\n");
	strcpy(fab_prep_fail_at, "restore:5");
	TEST_CHECK(apply_run(&out) == 6);
	TEST_CHECK_(strstr(out, "rollback incomplete; by hand:\n") &&
		    strstr(out, "/etc/initramfs-tools/modules.mhvtl-bak.T1 ") &&
		    strstr(out, "    rm -f ") && strstr(out, "/fc-prepare.txn\n"), "%s", out);
	free(out);
	TEST_CHECK(apply_run(&out) == 2);
	TEST_CHECK_(strstr(err, "--recover") != NULL, "%s", err);
	free(out);
	fab_prep_fail_at[0] = '\0';
	TEST_CHECK(recover_run(&out) == 0);
	free(out);
	TEST_CHECK(untouched());
	apply_teardown();
}

/*
 * Killed at each boundary: the next --apply refuses, print mode warns,
 * --recover gives back the original files and initrd (planned and
 * backed-up: and no manifest), and a second --recover does nothing
 */
void test_prep_apply_killed(void)
{
	static const char *const at[] = {
		"planned", "backup:1", "backup:2", "backed-up",
		"before-install:1", "after-install:1", "before-install:2",
		"after-install:2", "before-install:3", "after-install:3",
		"before-install:4", "after-install:4", "before-install:5",
		"after-install:5", "before-rebuild", "after-rebuild", "rebuilt",
		"torn:backed-up", "torn:installing", "torn:installed",
		"torn:rebuilt", "torn:done",
	};
	char	*out, *m1, *m2;
	size_t	 i;
	int	 planned, early;

	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		TEST_CASE(at[i]);
		apply_fixture(OS_DEBIAN);
		if (!killed_at(at[i], 0)) {
			apply_teardown();
			continue;
		}
		TEST_CHECK(apply_run(&out) == 2);
		TEST_CHECK_(strstr(err, "fc-prepare.txn: an fc-prepare --apply stopped in phase ") &&
			    strstr(err, "run mhvtl-fabrics fc-prepare --recover first"),
			    "%s", err);
		free(out);
		TEST_CHECK(prep_run(PORTS_BE, 2, &out) == 0);
		TEST_CHECK_(!strncmp(out, "warning: ", 9) && strstr(out, "--recover\n"),
			    "%s", out);
		free(out);
		/* A torn write leaves the previous manifest whole */
		if (!strncmp(at[i], "torn:", 5))
			TEST_CHECK(count_named("fc-prepare.txn.tmp") == 1);

		TEST_CHECK_(recover_run(&out) == 0, "%s", err);
		TEST_MSG("%s", out);
		free(out);
		TEST_CHECK(untouched());
		/* The manifest says planned: backups dropped with it */
		planned = !strcmp(at[i], "planned") || !strncmp(at[i], "backup:", 7) ||
			  !strcmp(at[i], "torn:backed-up");
		/* backed-up (torn:installing leaves that): backups kept */
		early = planned || !strcmp(at[i], "backed-up") ||
			!strcmp(at[i], "torn:installing");
		if (planned)
			TEST_CHECK(count_named(".mhvtl-bak.") == 0);
		else if (early)
			TEST_CHECK(count_named(".mhvtl-bak.") == 2);
		if (early) {
			TEST_CHECK(holds(MANIFEST, NULL));
		} else {
			m1 = slurp_rel(MANIFEST);
			TEST_CHECK_(m1 && strstr(m1, "phase done\noutcome rolled-back\n"), "%s", m1 ? m1 : "");
			free(m1);
		}

		m1 = slurp_rel(MANIFEST);
		TEST_CHECK(recover_run(&out) == 0);
		TEST_CHECK_(!strncmp(out, "nothing to recover", 18), "%s", out);
		free(out);
		m2 = slurp_rel(MANIFEST);
		TEST_CHECK(untouched() && (m1 ? m2 && !strcmp(m1, m2) : !m2));
		free(m1);
		free(m2);
		TEST_CHECK(count_named("fc-prepare.txn.tmp") == 0);
		apply_teardown();
	}
}

/*
 * Killed during the rollback of a finished install, at each step: a
 * second --recover ends the same, a third does nothing
 */
void test_prep_recover_killed(void)
{
	static const char *const at[] = {
		"recovering:1", "recovering:2", "recovering:3", "recovering:4",
		"recovering:5", "recovering:6",
		"torn:recovering", "torn:done",
	};
	char	*out, *m1, *m2;
	size_t	 i;

	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		TEST_CASE(at[i]);
		apply_fixture(OS_DEBIAN);
		if (!killed_at("rebuilt", 0) || !killed_at(at[i], 1)) {
			apply_teardown();
			continue;
		}
		/* Steps before the one killed are recorded, so they aren't redone */
		if (!strncmp(at[i], "recovering:", 11)) {
			char want[32];

			snprintf(want, sizeof(want), "recovering %d\n",
				 atoi(at[i] + 11) - 1);
			m1 = slurp_rel(MANIFEST);
			TEST_CHECK_(m1 && strstr(m1, want), "%s", m1 ? m1 : "");
			free(m1);
		}
		TEST_CHECK(apply_run(&out) == 2);
		free(out);
		TEST_CHECK_(recover_run(&out) == 0, "%s", err);
		free(out);
		TEST_CHECK(untouched());
		m1 = slurp_rel(MANIFEST);
		TEST_CHECK_(m1 && strstr(m1, "phase done\noutcome rolled-back\n"), "%s", m1 ? m1 : "");
		TEST_CHECK(recover_run(&out) == 0);
		TEST_CHECK_(!strncmp(out, "nothing to recover", 18), "%s", out);
		free(out);
		m2 = slurp_rel(MANIFEST);
		TEST_CHECK(m1 && m2 && !strcmp(m1, m2) && untouched());
		free(m1);
		free(m2);
		apply_teardown();
	}
}

/* ---- status schema 2 (tests/test_fabrics_status_schema.sh) ---- */

static int starts(const char *s, const char *prefix)
{
	return !strncmp(s, prefix, strlen(prefix));
}

/* Write the status to $MHVTL_STATUS_DUMP/name.json when set */
static void dump_status(const char *name, const char *st)
{
	const char	*dir = getenv("MHVTL_STATUS_DUMP");
	char		 p[1024];
	FILE		*fp;

	if (!dir)
		return;
	snprintf(p, sizeof(p), "%s/%s.json", dir, name);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs(st, fp);
	fclose(fp);
}

/*
 * FC on top of whatever conf holds: library 10 on qla2xxx port FC_B with
 * I2 revoked while logged in, port FC_C bound to lpfc (degraded), the
 * library also on efct port FC_E, a stale owned port, kernel 6.12 (a
 * warning)
 */
static void status_fc_fixture(void)
{
	struct fab_fc_target	*r;
	FILE			*fp;

	fake_fc_host("host8", FC_C, "lpfc");
	efct_ports();
	fab_fc_fabrics[1] = &fabric_efct;
	fab_fc_fabrics[2] = NULL;
	strcpy(fab_kernel_release, "6.12.118+deb13-amd64");
	r = fc_lib(&conf, 10, 2, 0, FC_B, FC_I1);
	strcpy(r->initiators[r->n_initiators++], FC_I2);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	efct_tpg("1\n");
	r->n_initiators = 1;
	r->n_ports = 0;			/* every port: FC_B, FC_C, FC_E */
	fc_port(&conf, FC_C);
	fc_port(&conf, FC_E);
	tgt_sess("01:03:00  " FC_I2 "  2\n");
	fab_fence_timeout = 0;
	TEST_ASSERT(fab_apply_all(&conf, err, sizeof(err)) == 1);
	put_file("target/" QTPG "/rtpi", "0x1\n");
	fp = fopen(state, "a");
	TEST_ASSERT(fp != NULL);
	fputs("qla2xxx 20:01:34:80:0d:20:51:ff\n", fp);
	fclose(fp);
}

void test_status_schema(void)
{
	const char *st;

	/* iSCSI only: schema 1, unchanged */
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply_all(&conf, err, sizeof(err)) == 0, "%s", err);
	st = status_all_text();
	TEST_CHECK_(starts(st, "{\"fabric\":\"iscsi\",\"targets\":[{") &&
		    !strstr(st, "\"schema\""), "status: %s", st);
	dump_status("iscsi", st);
	fake_teardown();

	/* FC only */
	qla_setup("disabled", NULL);
	status_fc_fixture();
	st = status_all_text();
	TEST_CHECK_(starts(st, "{\"schema\":2,\"targets\":[],"), "status: %s", st);
	TEST_CHECK_(strstr(st, "\"rtpi\":1,") &&
		    strstr(st, "\"acl_retained\":\"session active\"") &&
		    strstr(st, "\"degraded_reason\":\"host8: driver lpfc is not a target driver mhvtl-fabrics supports\"") &&
		    strstr(st, "\"fc_stale\":[{\"fabric\":\"qla2xxx\",\"wwpn\":\"20:01:34:80:0d:20:51:ff\"}]") &&
		    strstr(st, "\"warnings\":[\"tcm_qla2xxx on kernel 6.12"),
		    "status: %s", st);
	dump_status("fc", st);
	qla_teardown();

	/* Both */
	qla_setup("disabled", NULL);
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	status_fc_fixture();
	st = status_all_text();
	TEST_CHECK_(starts(st, "{\"schema\":2,\"targets\":[{\"id\":10,") &&
		    strstr(st, "\"ports\":[{\"wwpn\":\"" FC_B "\""), "status: %s", st);
	dump_status("mixed", st);
	qla_teardown();
}

/* ---- fc-target-mode ---- */

#define HOST7_MODE	"sys/class/scsi_host/host7/qlini_mode"
#define HOST8_MODE	"sys/class/scsi_host/host8/qlini_mode"
#define HOST7_NAME	"sys/class/fc_host/host7/port_name"

#define HOST7_ACTIVE	"sys/class/scsi_host/host7/active_mode"
#define HOST7_ABORTS	"sys/class/scsi_host/host7/total_isp_aborts"
#define HOST7_STATE	"sys/class/fc_host/host7/port_state"

static int	 tmode_waits, tmode_settles, tmode_writes;
static char	 tmode_after_write[256];	/* host7 reads this after a write */
static int	 tmode_name_after;		/* host7's port name after waits */
static int	 tmode_reset;		/* the write resets host7's ISP: */
static int	 tmode_abort_after;	/* reset counted, Offline after settles */
static int	 tmode_online_after;	/* reset over (Linkdown) after settles */
static int	 tmode_written_at;	/* tmode_waits when host7 was written */
static int	 tmode_late_after;	/* host9 (FC_I1) shows after waits */
static int	 tmode_retry_after;	/* a failed abort retried after settles */
static size_t	 tmode_len;	/* flushed output: a memstream sets it then */
static size_t	 tmode_logged;	/* of that, at the first wait */

static void tmode_hook(const char *at)
{
	if (!strcmp(at, "wait") && !tmode_waits)
		tmode_logged = tmode_len;
	if (!strcmp(at, "wait") && ++tmode_waits == tmode_name_after)
		put_file(HOST7_NAME, "0x200134800d2051a9\n");
	if (!strcmp(at, "wait") && tmode_waits == tmode_late_after) {
		fake_fc_host("host9", FC_I1, "qla2xxx");
		put_file("sys/class/scsi_host/host9/qlini_mode",
			 "Supported options: enabled | disabled | dual | exclusive\n"
			 "Current selection: dual\n");
		put_file("sys/class/scsi_host/host9/active_mode", "Initiator\n");
	}
	if (!strcmp(at, "written:host7")) {
		tmode_written_at = tmode_waits;
		if (tmode_reset)	/* as qla_set_ini_mode() and qlt_set_mode() */
			put_file(HOST7_ACTIVE, "Target\n");
	}
	if (!strncmp(at, "written:", 8)) {
		tmode_writes++;
		if (tmode_after_write[0])
			put_file(HOST7_MODE, tmode_after_write);
	}
	if (strcmp(at, "settle:host7"))
		return;
	if (!tmode_settles)
		tmode_logged = tmode_len;
	++tmode_settles;
	if (tmode_settles == tmode_abort_after) {
		put_file(HOST7_ABORTS, "1\n");
		put_file(HOST7_STATE, "Offline\n");
	}
	if (tmode_settles == tmode_online_after)
		put_file(HOST7_STATE, "Linkdown\n");
	if (tmode_settles == tmode_retry_after) {	/* the DPC retries */
		put_file(HOST7_ABORTS, "2\n");
		put_file(HOST7_STATE, "Offline\n");
	}
	if (tmode_retry_after && tmode_settles == tmode_retry_after + 3)
		put_file(HOST7_STATE, "Linkdown\n");
}

/*
 * qla2xxx in dual mode: host7 (FC_B) listed, initiator; host8 (FC_C)
 * not listed, initiator
 */
static void tmode_fixture(void)
{
	prep_qla("dual\n", "dual", OS_DEBIAN);
	put_file(HOST7_ACTIVE, "Initiator\n");
	put_file(HOST7_ABORTS, "0\n");
	fake_fc_host("host8", FC_C, "qla2xxx");
	put_file(HOST8_MODE, "Supported options: enabled | disabled | dual | exclusive\n"
		 "Current selection: enabled\n");
	put_file(PORTS_FILE, NEW_PORTS);
	fab_tmode_hook = tmode_hook;
	tmode_waits = tmode_settles = tmode_writes = 0;
	tmode_after_write[0] = '\0';
	tmode_name_after = tmode_reset = tmode_abort_after = 0;
	tmode_online_after = tmode_late_after = tmode_retry_after = 0;
	tmode_written_at = -1;
}

static void tmode_teardown(void)
{
	fab_tmode_hook = NULL;
	prep_teardown();
}

static int tmode_run(int wait_ms, char **out)
{
	FILE	*fp = open_memstream(out, &tmode_len);
	int	 ret;

	TEST_ASSERT(fp != NULL);
	tmode_len = tmode_logged = 0;
	ret = fab_fc_target_mode(fp, wait_ms);
	fclose(fp);
	return ret;
}

/*
 * A listed port goes to disabled, read back; the unlisted one untouched.
 * Initiator only (the first qla2xxx host at boot): qla2xxx records the
 * mode and resets nothing, so nothing to wait for (VM 159, 2026-12-26:
 * "Mode is set. No action taken. From dual to disabled")
 */
void test_tmode_set(void)
{
	char *out;

	tmode_fixture();
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_CHECK_(strstr(out, "fc-target-mode: " FC_B " (host7): qlini_mode dual -> disabled; no ISP reset now (active_mode Initiator): initiator mode ends when mhvtl-fabrics enables its target\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(HOST7_MODE, "disabled\n"));
	TEST_CHECK(holds(HOST8_MODE, "Supported options: enabled | disabled | dual | exclusive\n"
			 "Current selection: enabled\n"));
	TEST_CHECK(tmode_writes == 1 && tmode_settles == 0);

	/* Again: already disabled, no write, so no ISP reset */
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_CHECK_(strstr(out, FC_B " (host7): already a target (qlini_mode disabled)\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(tmode_writes == 1);
	tmode_teardown();
}

/*
 * active_mode with Target: the write resets the ISP later (DPC thread).
 * port_state still reads the old Online right after the write, as on VM
 * 159: not taken as done. Waited for until total_isp_aborts went up and
 * the host stayed back from Offline for 2 s, Linkdown being fine (no link
 * until the target is enabled).
 */
void test_tmode_reset(void)
{
	char *out, *line;

	tmode_fixture();
	put_file(HOST7_ACTIVE, "Initiator, Target\n");
	tmode_reset = 1;
	tmode_abort_after = 3;
	tmode_online_after = 6;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_CHECK_(strstr(out, "fc-target-mode: " FC_B " (host7): qlini_mode dual -> disabled; ISP reset done after ") &&
		    strstr(out, " s (total_isp_aborts 0 -> 1, port_state Linkdown)\n"),
		    "%s", out);
	free(out);
	/* Counted at 3, Offline until 6, then 2 s quiet */
	TEST_CHECK_(tmode_settles > 6 + 15, "settles %d", tmode_settles);
	tmode_teardown();

	/* The port before it is logged before the wait for the reset */
	tmode_fixture();
	put_file(HOST8_MODE, "disabled\n");
	put_file(PORTS_FILE, PORTS_HDR FC_C "\n" FC_B "\n");
	tmode_reset = 1;
	tmode_abort_after = 1;
	tmode_online_after = 2;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	/* its whole line was in what had been flushed at the first settle */
	line = strstr(out, FC_C " (host8): already a target");
	TEST_CHECK_(line && strchr(line, '\n') &&
		    (size_t)(strchr(line, '\n') - out) < tmode_logged, "%s", out);
	free(out);
	tmode_teardown();

	/*
	 * From enabled the write resets although active_mode stays
	 * Initiator (qla_set_ini_mode(): enabled -> disabled, no set_mode)
	 */
	tmode_fixture();
	put_file(HOST7_MODE, "Supported options: enabled | disabled | dual | exclusive\n"
		 "Current selection: enabled\n");
	tmode_abort_after = 2;
	tmode_online_after = 3;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_CHECK_(strstr(out, FC_B " (host7): qlini_mode enabled -> disabled; ISP reset done after ") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(HOST7_ACTIVE, "Initiator\n"));
	tmode_teardown();

	/*
	 * The first abort fails: the host is online again (Linkdown) while
	 * the DPC retries a second later; not done until the retry is over
	 */
	tmode_fixture();
	tmode_reset = 1;
	tmode_abort_after = 2;
	tmode_online_after = 3;
	tmode_retry_after = 10;
	TEST_CHECK(tmode_run(8000, &out) == 0);
	TEST_CHECK_(strstr(out, " s (total_isp_aborts 0 -> 2, port_state Linkdown)\n") != NULL,
		    "%s", out);
	free(out);
	tmode_teardown();

	/* The reset never starts: exit 1 after the wait */
	tmode_fixture();
	tmode_reset = 1;
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, FC_B " (host7): qlini_mode dual -> disabled, but the ISP reset did not start after 0 s (total_isp_aborts 0 -> 0, port_state Online)\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(holds(HOST7_MODE, "disabled\n"));
	tmode_teardown();

	/* It starts but the host never comes back: exit 1 */
	tmode_fixture();
	tmode_reset = 1;
	tmode_abort_after = 1;
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, FC_B " (host7): qlini_mode dual -> disabled, but the ISP reset did not finish after 0 s (total_isp_aborts 0 -> 1, port_state Offline)\n") != NULL,
		    "%s", out);
	free(out);
	tmode_teardown();

	/* active_mode unreadable: waited for as a reset */
	tmode_fixture();
	del_file(HOST7_ACTIVE);
	tmode_abort_after = 1;
	tmode_online_after = 2;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_CHECK_(strstr(out, "ISP reset done after ") != NULL, "%s", out);
	free(out);
	tmode_teardown();

	/* No counter to see it by: exit 1 */
	tmode_fixture();
	tmode_reset = 1;
	del_file(HOST7_ABORTS);
	TEST_CHECK(tmode_run(5000, &out) == 1);
	TEST_CHECK_(strstr(out, "total_isp_aborts can't be read, so the end of the ISP reset can't be seen\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(tmode_settles == 0);
	tmode_teardown();
}

/* host7's port name reads 0 until qla2xxx sets it: waited for */
void test_tmode_wait_name(void)
{
	char *out;

	tmode_fixture();
	put_file(HOST7_NAME, "0x0\n");
	tmode_name_after = 3;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_MSG("%s", out);
	free(out);
	TEST_CHECK(tmode_waits == 3 && holds(HOST7_MODE, "disabled\n"));
	tmode_teardown();

	/*
	 * The unlisted host8's name still 0 after the listed ports show:
	 * waited for too (it might be a listed one), then on
	 */
	tmode_fixture();
	put_file("sys/class/fc_host/host8/port_name", "0x0\n");
	TEST_CHECK(tmode_run(300, &out) == 0);
	free(out);
	TEST_CHECK(tmode_waits > 0 && holds(HOST7_MODE, "disabled\n"));
	tmode_teardown();

	/* Another driver's port without a name: not waited for */
	tmode_fixture();
	fake_fc_host("host9", FC_E, "lpfc");
	put_file("sys/class/fc_host/host9/port_name", "0x0\n");
	TEST_CHECK(tmode_run(5000, &out) == 0);
	free(out);
	TEST_CHECK(tmode_waits == 0 && holds(HOST7_MODE, "disabled\n"));
	tmode_teardown();

	/* A listed port that never shows: exit 1 after the wait, others set */
	tmode_fixture();
	put_file(PORTS_FILE, PORTS_HDR FC_I1 "\n" FC_B "\n");
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, "fc-target-mode: " FC_I1 ": no FC host has this port name after 0 s\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(tmode_waits > 0 && holds(HOST7_MODE, "disabled\n"));
	TEST_CHECK_(tmode_written_at == 0, "host7 written after %d waits",
		    tmode_written_at);
	tmode_teardown();

	/*
	 * One listed port shows late: the present one is switched before
	 * any wait, not after the late one (VM 159: 60 s as an initiator)
	 */
	tmode_fixture();
	put_file(PORTS_FILE, PORTS_HDR FC_I1 "\n" FC_B "\n");
	tmode_late_after = 5;
	TEST_CHECK(tmode_run(5000, &out) == 0);
	TEST_MSG("%s", out);
	free(out);
	TEST_CHECK_(tmode_written_at == 0, "host7 written after %d waits",
		    tmode_written_at);
	/* and logged then, not at exit (VM 159: 60 s late in the journal) */
	TEST_CHECK(tmode_logged > 0);
	TEST_CHECK(tmode_waits == 5 && tmode_writes == 2 &&
		   holds("sys/class/scsi_host/host9/qlini_mode", "disabled\n"));
	tmode_teardown();

	/* qla2xxx never loads */
	tmode_fixture();
	del_file("sys/module/qla2xxx/parameters/qlini_mode");
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, "fc-target-mode: qla2xxx is not loaded after 0 s\n") != NULL,
		    "%s", out);
	free(out);
	tmode_teardown();
}

/* What it refuses: exit 1, the attribute left as it was */
void test_tmode_errors(void)
{
	char p[1024], *out;

	/* Reads back something else */
	tmode_fixture();
	strcpy(tmode_after_write, "Current selection: enabled\n");
	TEST_CHECK(tmode_run(5000, &out) == 1);
	TEST_CHECK_(strstr(out, FC_B " (host7): wrote disabled to ") &&
		    strstr(out, "/qlini_mode, but it reads enabled\n"), "%s", out);
	free(out);
	tmode_teardown();

	/* No per-host attribute although dual */
	tmode_fixture();
	del_file(HOST7_MODE);
	TEST_CHECK(tmode_run(5000, &out) == 1);
	TEST_CHECK_(strstr(out, "although qla2xxx runs in dual mode: this kernel has no per-host qlini_mode\n") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(tmode_writes == 0);
	tmode_teardown();

	/* Not dual: the per-host mode isn't there to set */
	tmode_fixture();
	put_file("sys/module/qla2xxx/parameters/qlini_mode", "enabled\n");
	TEST_CHECK(tmode_run(5000, &out) == 1);
	TEST_CHECK_(strstr(out, "qla2xxx runs with qlini_mode=enabled: a port's own mode needs dual") != NULL,
		    "%s", out);
	free(out);
	TEST_CHECK(tmode_writes == 0 && !holds(HOST7_MODE, "disabled\n"));
	tmode_teardown();

	/* Can't write it (root writes anyway) */
	tmode_fixture();
	snprintf(p, sizeof(p), "%s/" HOST7_MODE, root);
	TEST_ASSERT(chmod(p, 0444) == 0);
	if (geteuid()) {
		TEST_CHECK(tmode_run(5000, &out) == 1);
		TEST_CHECK_(strstr(out, FC_B " (host7): cannot write disabled to ") &&
			    strstr(out, "Permission denied\n"), "%s", out);
		free(out);
	}
	tmode_teardown();

	/* No file, a bad line */
	tmode_fixture();
	del_file(PORTS_FILE);
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, "fc-target-mode: cannot read ") != NULL, "%s", out);
	free(out);
	put_file(PORTS_FILE "/x", "");
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, "fc-target-ports to its end: ") != NULL, "%s", out);
	free(out);
	del_file(PORTS_FILE "/x");
	snprintf(p, sizeof(p), "%s/" PORTS_FILE, root);
	TEST_ASSERT(rmdir(p) == 0);
	put_file(PORTS_FILE, PORTS_HDR "  # comment\n\nnot-a-wwpn\n");
	TEST_CHECK(tmode_run(300, &out) == 1);
	TEST_CHECK_(strstr(out, "fc-target-ports line 4: not a WWPN\n") != NULL, "%s", out);
	free(out);
	TEST_CHECK(tmode_writes == 0);
	/* Blanks, CRLF, a trailing comment: the first word is the WWPN */
	put_file(PORTS_FILE, PORTS_HDR "  " FC_B "\t# QLE p1\r\n");
	TEST_CHECK(tmode_run(300, &out) == 0);
	free(out);
	TEST_CHECK(tmode_writes == 1 && holds(HOST7_MODE, "disabled\n"));
	/* Only comments: nothing to do */
	put_file(PORTS_FILE, PORTS_HDR);
	TEST_CHECK(tmode_run(300, &out) == 0);
	TEST_CHECK_(strstr(out, "no ports listed") != NULL, "%s", out);
	free(out);
	tmode_teardown();
}

TEST_LIST = {
	{ "parse_full", test_parse_full },
	{ "parse_field_names_are_loose", test_parse_field_names_are_loose },
	{ "parse_errors", test_parse_errors },
	{ "iscsi_names", test_iscsi_names },
	{ "base_name_must_be_iqn", test_base_name_must_be_iqn },
	{ "parse_portals_that_coexist", test_parse_portals_that_coexist },
	{ "parse_allowed_networks", test_parse_allowed_networks },
	{ "nft_ruleset", test_nft_ruleset },
	{ "secret_never_in_error", test_secret_never_in_error },
	{ "chap_secret_length", test_chap_secret_length },
	{ "chap_secret_one_direction", test_chap_secret_one_direction },
	{ "warn_short_secret", test_warn_short_secret },
	{ "warn_allowed_network", test_warn_allowed_network },
	{ "per_initiator_chap", test_per_initiator_chap },
	{ "per_initiator_chap_errors", test_per_initiator_chap_errors },
	{ "demo_mode_chap", test_demo_mode_chap },
	{ "warn_no_chap", test_warn_no_chap },
	{ "warn_shared_secret", test_warn_shared_secret },
	{ "plan_library", test_plan_library },
	{ "plan_errors", test_plan_errors },
	{ "plan_base_name_required", test_plan_base_name_required },
	{ "device_lun", test_device_lun },
	{ "apply_builds_tree", test_apply_builds_tree },
	{ "apply_builds_tree_demo", test_apply_builds_tree_demo },
	{ "apply_demo_initiator_chap", test_apply_demo_initiator_chap },
	{ "apply_per_initiator_chap", test_apply_per_initiator_chap },
	{ "apply_reconciles", test_apply_reconciles },
	{ "apply_prunes_lun", test_apply_prunes_lun },
	{ "apply_lun_moves_backstore", test_apply_lun_moves_backstore },
	{ "apply_drops_mapped_lun_by_link", test_apply_drops_mapped_lun_by_link },
	{ "apply_pr_slot_swap", test_apply_pr_slot_swap },
	{ "apply_pr_move_to_free_lun", test_apply_pr_move_to_free_lun },
	{ "apply_pr_removed_lun", test_apply_pr_removed_lun },
	{ "apply_pr_others_not_protected", test_apply_pr_others_not_protected },
	{ "apply_pr_target_renamed", test_apply_pr_target_renamed },
	{ "apply_pr_unreadable", test_apply_pr_unreadable },
	{ "apply_pr_listing_full", test_apply_pr_listing_full },
	{ "apply_keeps_unremovable_stale_target", test_apply_keeps_unremovable_stale_target },
	{ "remove_finds_target_with_old_name", test_remove_finds_target_with_old_name },
	{ "remove_skips_empty_state_name", test_remove_skips_empty_state_name },
	{ "apply_waits_for_backstore", test_apply_waits_for_backstore },
	{ "status_json", test_status_json },
	{ "apply_firewall", test_apply_firewall },
	{ "remove_keeps_firewall_for_stuck_target", test_remove_keeps_firewall_for_stuck_target },
	{ "apply_fails_without_firewall", test_apply_fails_without_firewall },
	{ "no_networks_no_nft", test_no_networks_no_nft },
	{ "state_records_firewall_first", test_state_records_firewall_first },
	{ "state_keeps_other_fabrics", test_state_keeps_other_fabrics },
	{ "state_owns_only_created_targets", test_state_owns_only_created_targets },
	{ "apply_skips_foreign_target", test_apply_skips_foreign_target },
	{ "apply_skips_late_foreign_target", test_apply_skips_late_foreign_target },
	{ "state_skips_malformed_line", test_state_skips_malformed_line },
	{ "unreadable_state_is_kept", test_unreadable_state_is_kept },
	{ "state_overflow_changes_nothing", test_state_overflow_changes_nothing },
	{ "state_duplicate_lines", test_state_duplicate_lines },
	{ "state_write_overflow", test_state_write_overflow },
	{ "unrecorded_target_is_removed", test_unrecorded_target_is_removed },
	{ "other_fabric_leaves_firewall", test_other_fabric_leaves_firewall },
	{ "compile_shared_port", test_compile_shared_port },
	{ "apply_shared_port_drive_add", test_apply_shared_port_drive_add },
	{ "apply_fc_port_state", test_apply_fc_port_state },
	{ "apply_all_mixed", test_apply_all_mixed },
	{ "parse_fc", test_parse_fc },
	{ "parse_fc_errors", test_parse_fc_errors },
	{ "plan_fc_no_overlap", test_plan_fc_no_overlap },
	{ "apply_fc_lun_base", test_apply_fc_lun_base },
	{ "check_fc_lun_base_change", test_check_fc_lun_base_change },
	{ "warn_fc_no_lun0", test_warn_fc_no_lun0 },
	{ "degraded_port", test_degraded_port },
	{ "foreign_target_adopt", test_foreign_target_adopt },
	{ "driver_swap", test_driver_swap },
	{ "fence_session_present", test_fence_session_present },
	{ "fence_session_unknown", test_fence_session_unknown },
	{ "fence_reversal", test_fence_reversal },
	{ "fence_revoke_one_library", test_fence_revoke_one_library },
	{ "remove_live_session", test_remove_live_session },
	{ "fence_marker", test_fence_marker },
	{ "remove_marker_retry", test_remove_marker_retry },
	{ "exit_precedence", test_exit_precedence },
	{ "qla_valid_wwn", test_qla_valid_wwn },
	{ "qla_modes", test_qla_modes },
	{ "qla_link", test_qla_link },
	{ "qla_link_down_after_enable", test_qla_link_down_after_enable },
	{ "late_foreign_target_link_down", test_late_foreign_target_link_down },
	{ "qla_apply_tpg", test_qla_apply_tpg },
	{ "qla_session_present", test_qla_session_present },
	{ "qla_enable_policy", test_qla_enable_policy },
	{ "qla_fence", test_qla_fence },
	{ "qla_live_mappings", test_qla_live_mappings },
	{ "qla_link_down_retires_acl", test_qla_link_down_retires_acl },
	{ "qla_degraded_keeps_acl", test_qla_degraded_keeps_acl },
	{ "qla_remove_link_down", test_qla_remove_link_down },
	{ "efct_apply_tpg", test_efct_apply_tpg },
	{ "efct_link_down_after_enable", test_efct_link_down_after_enable },
	{ "efct_attrs_unverifiable", test_efct_attrs_unverifiable },
	{ "efct_attrs_mismatch", test_efct_attrs_mismatch },
	{ "efct_second_tpg", test_efct_second_tpg },
	{ "efct_enable", test_efct_enable },
	{ "efct_fence", test_efct_fence },
	{ "efct_firmware_warning", test_efct_firmware_warning },
	{ "efct_mixed_qla", test_efct_mixed_qla },
	{ "prep_qla_disabled", test_prep_qla_disabled },
	{ "prep_qla_dual", test_prep_qla_dual },
	{ "prep_qla_ready", test_prep_qla_ready },
	{ "prep_efct_lpfc", test_prep_efct_lpfc },
	{ "prep_efct_ready", test_prep_efct_ready },
	{ "prep_efct_updates", test_prep_efct_updates },
	{ "prep_efct_already_set", test_prep_efct_already_set },
	{ "prep_efct_firmware", test_prep_efct_firmware },
	{ "prep_refused", test_prep_refused },
	{ "prep_holders", test_prep_holders },
	{ "prep_apply", test_prep_apply },
	{ "prep_apply_golden", test_prep_apply_golden },
	{ "prep_absent_listed", test_prep_absent_listed },
	{ "prep_apply_refused_in_use", test_prep_apply_refused_in_use },
	{ "prep_apply_refused", test_prep_apply_refused },
	{ "prep_apply_refused_nvme", test_prep_apply_refused_nvme },
	{ "prep_apply_refused_options", test_prep_apply_refused_options },
	{ "prep_apply_unknown", test_prep_apply_unknown },
	{ "prep_apply_revalidate", test_prep_apply_revalidate },
	{ "prep_apply_rollback", test_prep_apply_rollback },
	{ "prep_apply_killed", test_prep_apply_killed },
	{ "prep_recover_killed", test_prep_recover_killed },
	{ "prep_manifest_trust", test_prep_manifest_trust },
	{ "prep_recover_foreign_edit", test_prep_recover_foreign_edit },
	{ "prep_manifest_invalid", test_prep_manifest_invalid },
	{ "prep_apply_tool_holds_lock", test_prep_apply_tool_holds_lock },
	{ "prep_apply_metadata", test_prep_apply_metadata },
	{ "prep_apply_initrd_rollback", test_prep_apply_initrd_rollback },
	{ "prep_recover_foreign_existing", test_prep_recover_foreign_existing },
	{ "prep_apply_error_before_install", test_prep_apply_error_before_install },
	{ "prep_apply_again", test_prep_apply_again },
	{ "prep_apply_suse_initrd", test_prep_apply_suse_initrd },
	{ "prep_apply_commented_rule", test_prep_apply_commented_rule },
	{ "prep_apply_dropin_dir", test_prep_apply_dropin_dir },
	{ "tmode_set", test_tmode_set },
	{ "tmode_reset", test_tmode_reset },
	{ "tmode_wait_name", test_tmode_wait_name },
	{ "tmode_errors", test_tmode_errors },
	{ "status_schema", test_status_schema },
	{ NULL, NULL }
};
