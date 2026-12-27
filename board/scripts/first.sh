v4l2-ctl --all | head -60; echo "--- stream"
(v4l2-ctl --stream-mmap=4 --stream-count=60 --stream-to=/tmp/f.nv12 2>&1 | tail -3) & sleep 6; cat /sys/kernel/debug/firstlight/stats; grep camera /proc/interrupts
dmesg | tail -5; cat /proc/$(pidof v4l2-ctl)/stack
dd if=/tmp/f.nv12 of=/share/first.nv12 bs=460800 skip=40 count=1 2>/dev/null
