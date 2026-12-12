#!/system/bin/sh
# 改完 config.conf 后重启守护进程
CONFDIR=/data/adb/usbgps
MODDIR=$(dirname "$0")

pkill -f usbgpsd 2>/dev/null
sleep 1
$MODDIR/usbgpsd --log $CONFDIR/usbgps.log >/dev/null 2>&1 &
sleep 3
echo "已重启，当前状态："
sh $MODDIR/status.sh