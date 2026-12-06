#!/system/bin/sh
# Restores p2p_disabled=1 for the STA supplicant iface (the stock overlay on /vendor
# lost this line; without it wlan0 becomes the P2P init iface and STA addIface fails).
D=/data/adb/wifi_fix
mount --bind $D/wpa_supplicant_overlay.conf /vendor/etc/wifi/wpa_supplicant_overlay.conf
C=/data/vendor/wifi/wpa/wpa_supplicant.conf
[ -f $C ] && ! grep -q '^p2p_disabled=1' $C && sed -i '2i p2p_disabled=1' $C
