# 02 · MTK GNSS 私有 ABI（自己写 HAL 必看）

这些数字全部来自**真机反汇编** `/vendor/lib64/hw/android.hardware.gnss@2.1-impl-mediatek.so`
（`tools/disasm.py`、`tools/dis1.py`、`tools/syms.py`，用 capstone 读 dynsym 后定点反汇编）。
AOSP 的 `gps.h` 结构体在 MTK 这里被**扩展过**，照 AOSP 布局填会得到垃圾数据（但不崩，很难查）。

## 1. GpsCallbacks：size=112，前缀 96 兼容

AOSP android-12 的 `GpsCallbacks` 是 96 字节（12 个指针）。MTK 传 `size=112`，末尾多 2 个指针。

实测结论：**前缀完全一致**，只要 `size >= 96` 就把前 96 字节原样拷走，尾部忽略即可。

| 偏移 | 字段 | 备注 |
|---|---|---|
| 0x00 | `size_t size` | 112 |
| 0x08 | `gps_location_callback location_cb` | |
| 0x10 | `gps_status_callback status_cb` | |
| 0x18 | `gps_sv_status_callback sv_status_cb` | **MTK 里是空实现**（4 字节 `ret`） |
| 0x20 | `gps_nmea_callback nmea_cb` | |
| 0x28 | `gps_set_capabilities set_capabilities_cb` | 实测被调用 |
| 0x30 | `acquire_wakelock_cb` | |
| 0x38 | `release_wakelock_cb` | |
| 0x40 | `gps_create_thread create_thread_cb` | |
| 0x48 | `request_utc_time_cb` | |
| 0x50 | `set_system_info_cb` | 实测被调用（yearOfHw） |
| 0x58 | `gnss_sv_status_callback gnss_sv_status_cb` | **卫星走这里** |
| 0x60 | MTK 扩展 1 | 忽略 |
| 0x68 | MTK 扩展 2 | 忽略 |

## 2. GpsLocation_ext：hAcc 在 0x40

反汇编 `convertToGnssLocation1_0(GpsLocation_ext*)` 得到（总长 0x50）：

```
0x00  size_t  size
0x08  uint16  flags
0x10  double  latitude
0x18  double  longitude
0x20  double  altitude
0x28  float   speed
0x2c  float   bearing
0x30  float   accuracy        ← AOSP 的"精度"，MTK 只当 legacy
0x34  float   （保留）
0x38  int64   timestamp
0x40  float   horizontal_accuracy   ← 框架真正用的 hAcc
0x44  float   vertical_accuracy
0x48  float   speed_accuracy
0x4c  float   bearing_accuracy
```

用 AOSP 布局（结构体在 0x30 的 accuracy 结束）上报时，框架拿到的 `hAcc` 会是 `1.5e-19` 这种值，
而 lat/lon/alt/speed 全对——这个现象很有辨识度。

对应的 C 结构体（`hal/gps_hal.c` 里的 `struct gps_loc_ext`）：

```c
struct gps_loc_ext {
    unsigned long size;
    unsigned short flags, pad0;
    unsigned int pad1;
    double lat, lon, alt;
    float speed, bearing, acc, acc2;
    long long timestamp;
    float hacc, vacc, sacc, bacc;
};
```

`flags` 用 `GPS_LOCATION_HAS_LAT_LONG | ALTITUDE | SPEED | BEARING | ACCURACY`。

## 3. GnssSvStatus_ext：头部 0x18，每颗 0x30

反汇编 `Gnss::gnssSvStatusCb(GnssSvStatus_ext*)`（有两个内部分支，读的是同一批偏移）：

```
0x00  size_t size
0x08  int    num_svs          ← ldrsw x21,[x19,#8]，注意是 +8 不是 +0x10
0x18  星表起始
```

每颗卫星 48 字节（`add x19,x19,#0x30`）：

```
+0x00  uint16  svid
+0x02  uint8   constellation     (1=GPS 3=GLO 4=QZSS 5=BDS 6=GAL)
+0x04  float   c_n0_dbhz
+0x08  float   elevation
+0x0c  float   azimuth
+0x10  uint8   flags             (1=有星历 2=有历书 4=参与解算)
+0x14  uint32  （MTK 扩展，置 0）
+0x18  uint32  （MTK 扩展，置 0）
+0x20  uint64  （MTK 扩展，置 0）
```

`size` 建议填 `0x18 + 64 * 0x30`（64 是上限）。`num_svs` 超过 64 会被截断。

反汇编里能看到的读法（便于交叉验证）：

```
ldrsw x21,[x19,#8]     ; num_svs
add   x19,x19,#0x1c    ; 指向 first_entry + 0x1c
ldurh w10,[x19,#-4]    ; svid（= entry+0x00）
ldurb w11,[x19,#-2]    ; constellation（= entry+0x02）
ldr   x12,[x19]        ; cn0 + elev（= entry+0x04，一次读 8 字节）
ldr   w13,[x19,#8]     ; azimuth（= entry+0x0c）
ldrb  w14,[x19,#0xc]   ; flags（= entry+0x10）
```

## 4. 复核方法

拉取自己设备上的 impl，然后：

```sh
# 找符号
python tools/syms.py <impl.so> Sv
# 定点反汇编（参数支持 0x 前缀）
python tools/dis1.py <impl.so> 0x1ebe8 0x43c
python tools/disasm.py <impl.so> _ZN7android8hardware4gnss4V2_014implementation24convertToGnssLocation1_0EP15GpsLocation_ext
```

不同 MTK 固件版本，函数地址会变，但**结构体布局在这个平台上很稳定**（都源自同一套 `GpsLocation_ext`）。
换了机型请先自己反汇编核对一遍，别直接信本文。