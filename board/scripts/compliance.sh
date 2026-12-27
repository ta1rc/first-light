v4l2-compliance -d /dev/video0 -s 2>&1 | tail -90
echo "--- log"; dmesg | grep -v "loglevel" | tail -30
