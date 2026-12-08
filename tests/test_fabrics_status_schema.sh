#!/bin/bash
#
# mhvtl-fabrics status against fabrics-status.schema.json: test_fabrics's
# status_schema test writes the status of an iSCSI-only, an FC-only and a
# mixed configuration (cfs_fake, fake sysfs) into a directory, which
# fabrics_status_schema.py then validates. Needs test_fabrics built.
#
# Usage: tests/test_fabrics_status_schema.sh

set -u

here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

[[ -x $here/test_fabrics ]] || { echo "missing $here/test_fabrics; run make first"; exit 2; }

MHVTL_STATUS_DUMP=$tmp "$here/test_fabrics" status_schema || exit 1
for f in iscsi fc mixed; do
	[[ -s $tmp/$f.json ]] || { echo "FAIL no $f.json"; exit 1; }
done
python3 "$here/fabrics_status_schema.py" "$here/fabrics-status.schema.json" \
	"$tmp/iscsi.json" "$tmp/fc.json" "$tmp/mixed.json"
