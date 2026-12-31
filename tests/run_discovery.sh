#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_discovery.sh -- host/port discovery bench for mib3_host.py + mib3_env.sh.
#
# Uses a fake /proc tree and real local HTTP servers to reproduce the unit's
# multiport service topology (navigation helper ports before the maprenderer
# port, mcu-interpreter beside rsi-display-management, grep processes whose
# argv contains the service name, ambiguous UDP sockets).
#
# Usage: bash tests/run_discovery.sh
# ============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
PY="${PY:-python3}"

echo "############ syntax ############"
"$PY" -m py_compile "$REPO/src/control/mib3_host.py" || exit 1
sh -n "$REPO/src/control/mib3_env.sh" || exit 1
echo "  ok   py_compile + sh -n"

echo
echo "############ fixture tests ############"
"$PY" "$HERE/test_discovery.py"
RC=$?
if [ "$RC" = 0 ]; then
  echo "DISCOVERY BENCH: PASS"
else
  echo "DISCOVERY BENCH: FAIL (rc=$RC)"
fi
exit "$RC"
