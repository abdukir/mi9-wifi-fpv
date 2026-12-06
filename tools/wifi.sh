# wifi.sh (on the phone, root): back to normal Wi-Fi. Stops the receiver (and waits: chip access with the link
# down resets the phone), leaves monitor mode, drops the forced country (GB) and the keep-awake. For FPV again
# open the app (or tools/fpv start): setup runs by itself (~30 s) and puts the chip back in monitor mode.
cd /data/local/tmp
pkill -x fpvrx 2>/dev/null
i=0; while pgrep -x fpvrx >/dev/null && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
pgrep -x fpvrx >/dev/null && { echo "the receiver did not stop: Wi-Fi left alone"; exit 1; }
ip link set wlan0 down 2>/dev/null; echo 0 > /sys/module/wlan/parameters/con_mode
svc wifi enable
i=0; while [ $i -lt 20 ] && ! cmd wifi status 2>/dev/null | grep -q "Wifi is enabled"; do sleep 1; i=$((i+1)); done
cmd wifi force-country-code disabled >/dev/null 2>&1
echo mi9cap > /sys/power/wake_unlock 2>/dev/null; svc power stayon false; settings put global stay_on_while_plugged_in 0
cmd wifi status | head -2
