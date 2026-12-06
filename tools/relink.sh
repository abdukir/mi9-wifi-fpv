# relink: wlan0 down/up (re-creates the monitor vdev) and tune (vdev start) to the saved channel centre (fpv.freq:
# "<fpv MHz> <centre MHz>", written by fpvrx; default 5745 = ch149). Run only with the firmware's own table 3 in
# place (fpvrx restores it on exit / before its own relinks), else vdev start fails and the fw asserts.
F=$(cut -d' ' -f2 /data/local/tmp/fpv.freq 2>/dev/null); [ -n "$F" ] || F=5745
ip link set wlan0 down; sleep 1; ip link set wlan0 up; sleep 2
iw dev wlan0 set freq $F || { sleep 3; iw dev wlan0 set freq $F; }
cut -d. -f1 /proc/uptime > /data/local/tmp/.lastact
