#!/bin/sh
# capture utopia ioctl payloads of the HDMI Monitor thread at syscall entry
OUT=/tmp/ucap.done
echo start > $OUT
TVPID=$(ps 2>/dev/null | grep '/applications/bin/tvos' | grep -v grep | awk '{print $1}' | head -1)
echo "tvos pid=$TVPID" >> $OUT
[ -z "$TVPID" ] && echo NO-TVOS >> $OUT && exit 1
TID=""
for t in /proc/$TVPID/task/*; do
  c=$(cat $t/comm 2>/dev/null)
  if [ "$c" = "HDMI Monitor Ta" ]; then TID=$(basename $t); fi
done
echo "TID=$TID" >> $OUT
[ -z "$TID" ] && echo NO-THREAD >> $OUT && exit 1
/home/chiq/utrace $TID 12 > /tmp/ucap.txt 2>/tmp/ucap.err
echo "lines=$(wc -l < /tmp/ucap.txt)" >> $OUT
echo done >> $OUT
