#!/bin/bash
#
TEST="Test acpitables against method BRS-I"
NAME=test-0001.sh
TMPLOG=$TMP/method_brsi.log.$$

$FWTS --show-tests | grep method_brsi > /dev/null
if [ $? -eq 1 ]; then
	echo SKIP: $TEST, $NAME
	exit 77
fi

$FWTS --log-format="%line %owner " -w 80 --dumpfile=$FWTSTESTDIR/method_brsi-0001/acpidump-0001.log --brs-i-no-os-perf-ctrl --brs-i-no-os-idle-states --brs-i-no-osbus-rtc method_brsi - | cut -c7- | grep "^method_brsi" > $TMPLOG
diff $TMPLOG $FWTSTESTDIR/method_brsi-0001/method_brsi-0001.log >> $FAILURE_LOG
ret=$?
if [ $ret -eq 0 ]; then
	echo PASSED: $TEST, $NAME
else
	echo FAILED: $TEST, $NAME
fi

rm $TMPLOG
exit $ret
