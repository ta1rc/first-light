# Everything that tends to break camera drivers, on a kernel that reports memory and locking mistakes.
stats() { tr '\n' ' ' < /sys/kernel/debug/firstlight/stats; echo; }
stream() { v4l2-ctl --stream-mmap=4 --stream-count=$1 2>&1 | grep -c '<'; }
v4l2-compliance -d /dev/video0 -s 2>&1 | grep -E "fail|Total"
echo "start and stop, 30 times"; for i in $(seq 30); do v4l2-ctl --stream-mmap=3 --stream-count=2 >/dev/null 2>&1; done; stats
echo "killed while streaming, 10 times"; for i in $(seq 10); do v4l2-ctl --stream-mmap=4 >/dev/null 2>&1 & sleep 0.3; kill -9 $!; wait $! 2>/dev/null; done; stats
echo "unplugged while streaming, 5 times"
for i in $(seq 5); do
  v4l2-ctl --stream-mmap=4 >/tmp/un 2>&1 & p=$!; sleep 0.5
  echo c000000.camera > /sys/bus/platform/drivers/firstlight/unbind; wait $p; echo "  program ended with $?"
  echo c000000.camera > /sys/bus/platform/drivers/firstlight/bind; sleep 0.2
done
echo "driver removed and loaded again"; rmmod firstlight; insmod /share/$(sed -n 's/.*fl.kernel=\([a-z]*\).*/\1/p' /proc/cmdline)/firstlight.ko; sleep 0.2
v4l2-ctl --stream-mmap=4 --stream-count=30 2>&1 | tail -1; stats
echo "suspend while streaming"; v4l2-ctl --stream-mmap=4 --stream-count=90 >/tmp/s 2>&1 & p=$!; sleep 1
rtcwake -m freeze -s 2 2>&1 | tail -1; echo "  back"; wait $p; echo "  program ended with $?"; stats
echo "--- complaints from the kernel"; dmesg | grep -v "DMA-API: \(preallocated\|debugging\)" | grep -E "BUG|WARNING|KASAN|UBSAN|possible recursive|circular|DMA-API|sleeping function|Call trace" | sort | uniq -c
echo "--- end"; dmesg | tail -5
