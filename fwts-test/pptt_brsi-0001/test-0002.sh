#!/bin/bash
#
TEST="Test acpitables against PPTT BRS-I"
NAME=test-0002.sh
TMPLOG=$TMP/pptt_brsi.log.$$

$FWTS --show-tests | grep pptt_brsi > /dev/null
if [ $? -eq 1 ]; then
	echo SKIP: $TEST, $NAME
	exit 77
fi

$FWTS --log-format="%line %owner " -w 80 --dumpfile=$FWTSTESTDIR/pptt_brsi-0001/acpidump-0002.log pptt_brsi - | cut -c7- | grep "^pptt_brsi" > $TMPLOG
diff $TMPLOG $FWTSTESTDIR/pptt_brsi-0001/pptt_brsi-0002.log >> $FAILURE_LOG
ret=$?
if [ $ret -eq 0 ]; then
	echo PASSED: $TEST, $NAME
else
	echo FAILED: $TEST, $NAME
fi

rm $TMPLOG
exit $ret
