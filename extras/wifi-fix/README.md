# Wi-Fi fix (troubleshooting extra, only if your Wi-Fi never starts)

On the test phone an earlier experiment had rewritten `/vendor/etc/wifi/wpa_supplicant_overlay.conf` and lost
the line `p2p_disabled=1`. Without it wpa_supplicant initialises P2P on `wlan0`, the Android Wi-Fi HAL registers
`wlan0` as the P2P interface, and every Wi-Fi start fails (`CMD_STA_START_FAILURE`,
`ISupplicantStaIface.addIface ... (code 1)`; later "ctrl_iface exists and seems to be in use").

This is not needed for the receiver. It is here because the symptom is confusing. The fix is systemless
(`/vendor` was full and is dm-verity protected, so it is not edited):

```sh
# as root on the phone
mkdir -p /data/adb/wifi_fix /data/adb/post-fs-data.d
cp wpa_supplicant_overlay.conf /data/adb/wifi_fix/
chcon u:object_r:vendor_configs_file:s0 /data/adb/wifi_fix/wpa_supplicant_overlay.conf
cp wifi_fix.sh /data/adb/post-fs-data.d/ && chmod 755 /data/adb/post-fs-data.d/wifi_fix.sh
# reboot
```

`wifi_fix.sh` bind-mounts the overlay over the vendor file at boot and makes sure the supplicant's own config
in `/data/vendor/wifi/wpa/` has `p2p_disabled=1`. Compare with your ROM's stock overlay first: if yours
already has `p2p_disabled=1`, this is not your problem.
