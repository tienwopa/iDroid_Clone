# SPDX-License-Identifier: GPL-3.0-or-later

# On the device: ikernel's own guest tests with and without a GPU's host beside them, and the
# Metal device test with no GPU and with the record.
#   scripts/test-gpu.sh --script gpu/tests/regress.sh
# (which gives T, IK, HOST, ROOT, SOCKET, host_start and host_stop, and the test programs)
host_start
mkdir -p s1
for t in foundation spawn fork xpcreply xpcburst workloops killed mementry portchurn; do
  for g in "" "--gpu $SOCKET"; do
    $IK --root $ROOT --scratch $T/s1 --panel-port 0 $g /usr/local/bin/$t > r.log 2>&1
    if grep -q '^done$' r.log; then echo "ok      $t ${g:+(gpu)}"; else echo "FAILED  $t ${g:+(gpu)}"; tail -3 r.log; fi
  done
done
$IK --root $ROOT --scratch $T/s1 --panel-port 0 /usr/local/bin/metaldev > r.log 2>&1; echo "metaldev without a GPU: exit $? ($(grep -h '^metaldev' r.log | tail -1))"
if [ "${RECORD_EXPLICIT:-0}" = 1 ] && [ -n "${RECORD_FILE:-}" ]; then
  rec=$RECORD_FILE
  $IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu-record "$rec" /usr/local/bin/metaldev > r.log 2>&1
  echo "metaldev with record $(basename "$rec"): exit $? ($(grep -h '^metaldev' r.log | head -1))"
else
  found_record=0
  for rec in "${RECORD_DIR:-$T/record}"/*.igdv; do
    [ -f "$rec" ] || continue
    found_record=1
    $IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu-record "$rec" /usr/local/bin/metaldev > r.log 2>&1
    echo "metaldev with record $(basename "$rec"): exit $? ($(grep -h '^metaldev' r.log | head -1))"
  done
  if [ "$found_record" = 0 ]; then
    rec=${RECORD_FILE:-$T/adreno840.igdv}
    $IK --root $ROOT --scratch $T/s1 --panel-port 0 --gpu-record "$rec" /usr/local/bin/metaldev > r.log 2>&1
    echo "metaldev with record $(basename "$rec"): exit $? ($(grep -h '^metaldev' r.log | head -1))"
  fi
fi
host_stop
