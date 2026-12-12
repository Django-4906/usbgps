#!/system/bin/sh
# Magisk post-fs-data：在 gnss_service 启动前把自写 GPS HAL 塞进 /vendor/lib64/hw/
MODDIR=${0%/*}
SO=$MODDIR/gps.default.so
DST=/vendor/lib64/hw/gps.default.so
LOG=/data/adb/usbgps/hal.log

mkdir -p /data/adb/usbgps 2>/dev/null
[ -f "$SO" ] || exit 0

# 文件必须带 vendor_file 标签，否则 mtk_hal_gnss 域 dlopen 被拒（hw_get_module 返回 -2）
chmod 0755 "$SO" 2>/dev/null
chcon u:object_r:vendor_file:s0 "$SO" 2>/dev/null

BB=/data/adb/magisk/busybox
[ -x "$BB" ] || BB=busybox

# 清掉可能残留的旧 bind
i=0
while grep -q "gps.default.so" /proc/mounts 2>/dev/null && [ $i -lt 3 ]; do
    $BB umount "$DST" 2>/dev/null
    i=$((i + 1))
done

# sepolicy.rule 有时不生效（换行/时机），这里再直接打一次策略
MP=/data/adb/magisk/magiskpolicy
[ -x "$MP" ] || MP=/sbin/magiskpolicy
$MP --live "allow mtk_hal_gnss gps_data_file dir { search open read getattr write add_name remove_name create rename }" 2>>$LOG
$MP --live "allow mtk_hal_gnss gps_data_file file { read write open create getattr setattr append rename unlink map }" 2>>$LOG

$BB mount -o bind "$SO" "$DST" 2>>$LOG
echo "[$(date '+%m-%d %H:%M:%S')] post-fs-data: bind $SO -> $DST" >> $LOG
if grep -q "gps.default.so" /proc/mounts; then
    echo "[$(date '+%m-%d %H:%M:%S')] bind 成功" >> $LOG
else
    echo "[$(date '+%m-%d %H:%M:%S')] bind 失败！" >> $LOG
fi