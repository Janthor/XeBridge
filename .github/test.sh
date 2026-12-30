#!/bin/sh
# the tests that need no GPU and no game, in a throwaway container, as root: they run as a plain user, since test_prune
# needs a file it cannot write. Left out: test_hudpass.py and test_sharpen.py (Intel GPU), bench.py and latency/ (game),
# and test_remake.py, which times its waits: this machine is slow and oscillates, and it failed there by time alone
# (1051 ms and 1438 ms against a 1000 ms and 1200 ms limit). It still runs on the development machine
set -e
cd "$(dirname "$0")/.."
sh release/deps.sh xess >/dev/null
useradd -m ci
chown -R ci .
rc=0
for t in public menu order swapchain spoof play fsr hudmatch measures prune hook missing filebacked; do
  [ -f "tests/test_$t.py" ] || continue    # play and hook are not in the public tree
  echo "== test_$t.py"
  runuser -u ci -- env HOME=/home/ci CPATH="$PWD/inc" python3 "tests/test_$t.py" || { echo "FAILED: test_$t.py"; rc=1; }
done
# the installer, over the package the build job made
if [ -n "${XESSB_PACKAGE-}" ]; then
  echo "== test_install.py"
  runuser -u ci -- env HOME=/home/ci python3 tests/test_install.py $XESSB_PACKAGE || { echo "FAILED: test_install.py"; rc=1; }
else
  echo "== test_install.py skipped: XESSB_PACKAGE names no package"
fi
exit $rc
