#!/system/bin/sh
# 查看 usbgps 运行状态
CONFDIR=/data/adb/usbgps

echo "===== 进程 ====="
pidof usbgpsd || echo "usbgpsd 未运行"

echo "===== HAL 替换 ====="
if grep -q "gps.default.so" /proc/mounts 2>/dev/null; then
    echo "已 bind：$(grep gps.default /proc/mounts | head -1)"
else
    echo "未 bind（用的是原厂 gps.default.so）"
fi
ls -l /vendor/lib64/hw/gps.default.so 2>/dev/null
getprop init.svc.gnss_service | sed 's/^/gnss_service: /'

echo "===== USB 设备 ====="
for d in /sys/bus/usb/devices/*; do
    [ -f $d/idVendor ] || continue
    echo "$(basename $d)  $(cat $d/idVendor):$(cat $d/idProduct)  $(cat $d/product 2>/dev/null)"
done

echo "===== 数据镜像 ====="
for f in /data/vendor/gps/usbgps_loc /data/vendor/gps/usbgps_sats; do
    if [ -f "$f" ]; then
        echo "$f  ($(ls -l $f | awk '{print $6,$7,$8}'))"
        head -1 "$f"
    else
        echo "$f  不存在（守护进程还没拿到有效定位）"
    fi
done

echo "===== 框架定位 ====="
dumpsys location 2>/dev/null | sed -n '/gps provider:/,/mBatchSize/p' | grep -E "last location|mStarted"

echo "===== HAL 日志 ====="
tail -n 8 /data/vendor/gps/usbgps_hal.log 2>/dev/null || echo "暂无"

echo "===== 守护进程日志 ====="
tail -n 8 $CONFDIR/usbgps.log 2>/dev/null || echo "暂无"