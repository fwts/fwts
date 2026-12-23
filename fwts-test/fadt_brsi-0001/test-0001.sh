#!/bin/bash
#
TEST="Test acpitables against FADT BRS-I"
NAME=test-0001.sh
TMPLOG=$TMP/fadt_brsi.log.$$

$FWTS --show-tests | grep fadt_brsi > /dev/null
if [ $? -eq 1 ]; then
	echo SKIP: $TEST, $NAME
	exit 77
fi

$FWTS --log-format="%line %owner " -w 80 --dumpfile=$FWTSTESTDIR/fadt_brsi-0001/acpidump-0001.log fadt_brsi - | cut -c7- | grep "^fadt_brsi" > $TMPLOG
diff $TMPLOG $FWTSTESTDIR/fadt_brsi-0001/fadt_brsi-0001.log >> $FAILURE_LOG
ret=$?
if [ $ret -eq 0 ]; then
	echo PASSED: $TEST, $NAME
else
	echo FAILED: $TEST, $NAME
fi

rm $TMPLOG
exit $ret
