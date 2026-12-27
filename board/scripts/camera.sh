# Runs the camera, and does what the console says: "unplug" and "plug" pull the camera out of the board, "off" ends it all,
# "stress on" and "stress off" keep both processors busy, and anything else goes to the program itself.
driver=/sys/bus/platform/drivers/firstlight; device=c000000.camera
mkfifo /tmp/commands
/share/camera --address 10.0.2.15 --realtime < /tmp/commands &
exec 3> /tmp/commands
ping -c 1 -W 1 10.0.2.2 > /dev/null 2>&1 &  # says hello to the network, so that others need not search for us
stty -echo 2>/dev/null
echo '{"event":"board ready"}'
while read -r line; do
  case $line in
    unplug) [ -e $driver/$device ] && echo $device > $driver/unbind; echo '{"event":"unplugged"}' ;;
    plug) [ -e $driver/$device ] || echo $device > $driver/bind; echo '{"event":"plugged in"}' ;;
    "stress on") for i in 1 2 3 4; do (while :; do :; done) & busy="$busy $!"; done ;;
    "stress off") kill $busy; busy= ;;
    off) break ;;
    *) echo "$line" >&3 ;;
  esac
done
