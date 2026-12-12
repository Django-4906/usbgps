#!/system/bin/sh
# USB GPS 注入模块 —— late_start 服务脚本
# HAL 替换在 post-fs-data.sh 里做（早于 gnss_service 启动）；
# 这里负责：拉起 usbgpsd 守护进程、准备数据目录、掉线自动重启

MODDIR=${0%/*}
CONFDIR=/data/adb/usbgps
BIN=$MODDIR/usbgpsd
LOG=$CONFDIR/usbgps.log
export TZ=CST-8

mkdir -p $CONFDIR
[ -f $CONFDIR/usbgps.conf ] || cp $MODDIR/config.conf $CONFDIR/usbgps.conf 2>/dev/null
chmod 0755 $BIN 2>/dev/null

# 等系统起来
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ $i -lt 180 ]; do
    sleep 2
    i=$((i + 1))
done
sleep 3

# 数据中转目录（usbgpsd 写，HAL 读）
mkdir -p /data/system/usbgps 2>/dev/null
chmod 0755 /data/system/usbgps 2>/dev/null
chcon u:object_r:system_data_file:s0 /data/system/usbgps 2>/dev/null

# 老通路（LSPosed / app 内伪造）用到的目录，保留兼容，默认不启用
if grep -q '^lsp=1' $CONFDIR/usbgps.conf 2>/dev/null; then
    cmd appops set --uid 0 android:mock_location allow 2>/dev/null
    APK=$MODDIR/UsbGpsSatInject.apk
    if [ -f "$APK" ]; then
        WANT=$(md5sum "$APK" 2>/dev/null | cut -d' ' -f1)
        HAVE=$(cat $CONFDIR/apk.md5 2>/dev/null)
        if [ -n "$WANT" ] && [ "$WANT" != "$HAVE" ]; then
            pm install -r -g "$APK" >> $LOG 2>&1
            echo "$WANT" > $CONFDIR/apk.md5
        fi
    fi
    mkdir -p /data/data/com.autonavi.amapautp/files 2>/dev/null
    chown $(stat -c %u /data/data/com.autonavi.amapautp 2>/dev/null) /data/data/com.autonavi.amapautp/files 2>/dev/null
    mkdir -p /data/data/com.mr.ou.gnss/files 2>/dev/null
    chown $(stat -c %u /data/data/com.mr.ou.gnss 2>/dev/null) /data/data/com.mr.ou.gnss/files 2>/dev/null
fi

# 后台守护：进程没了就重拉
(
while true; do
    if ! pidof usbgpsd >/dev/null 2>&1; then
        echo "[$(date '+%m-%d %H:%M:%S')] 启动 usbgpsd" >> $LOG
        $BIN --log $LOG >/dev/null 2>&1 &
        sleep 6
    fi
    sleep 20
done
) &

exit 0