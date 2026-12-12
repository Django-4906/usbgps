# usbgps —— 给没有 GPS 硬件的安卓设备加一个"原生"GPS

把一个 **USB GPS 模块**（默认适配 PL2303 HXD + 和芯星通 UM621N）变成系统级定位：
不用 LSPosed、不用 mock location、不碰 system_server，**所有 App 看到的就是普通 GPS**——
高德能导航、能显示卫星数和载噪比，星迹 GNSS 能画星空图。

适用场景：无 GPS 芯片的平板 / 车机 / 电视盒子（尤其是 MTK 机型），只要**已 root + Magisk**。

> 已在 MT6771 平板（Phh-Treble GSI，Android 12，Magisk 26.4）实测通过：
> `Location[gps 43.91…,125.34… hAcc=41.0 alt=215.4 vel=0.631 {satellites=11, maxCn0=27}]`，
> 高德卫星页 41 总数 / 14 可用，重启后自动生效。

---

## 它到底做了什么

```
UM621N ──USB(PL2303)──> usbgpsd（用户态 usbfs 驱动，解析 NMEA）
     ├─> /data/vendor/gps/usbgps_loc    定位（经纬度/海拔/速度/航向/精度）
     └─> /data/vendor/gps/usbgps_sats   卫星表（星座/svid/仰角/方位/CN0/是否参与解算）
                     │
                     ▼
    gps.default.so（本项目的 legacy GPS HAL，替换 /vendor/lib64/hw/）
                     │  GpsCallbacks: location_cb / status_cb / gnss_sv_status_cb
                     ▼
    android.hardware.gnss@2.1-impl-mediatek.so  →  framework  →  App
```

两个关键点：

1. **内核侧的 usb-serial 路线通常是死的**（本项目设备 `CONFIG_USB_SERIAL` 未开，也没有 pl2303.ko）。
   所以 `usbgpsd` 直接走 **usbfs**：CLAIMINTERFACE + 移植 pl2303 TYPE_HXD 初始化 + SET_LINE + DTR/RTS，
   用户态读 bulk IN，自己解析 NMEA。不需要任何内核模块。
2. **注入点选在 legacy GPS HAL**。MTK 的 `gnss@2.1-impl` 对 gps 侧没有符号依赖，靠
   `hw_get_module("gps")` 动态 dlopen `gps.default.so` 取 `GpsInterface`，所以换掉这个 .so 就接管了整条数据链，
   框架原生收到定位与卫星，**无 mock 标记、无 App 名单限制**。

更细的原理、MTK 私有结构体 ABI、踩坑记录见 [`docs/`](docs/)。

---

## 支持情况

| 项 | 状态 |
|---|---|
| Android 版本 | Android 12 实测；Android 11/13 的 legacy HAL 接口一致，理论可用（未实测） |
| 架构 | arm64-v8a（aarch64） |
| SoC | MTK（替换 `gps.default.so` 的做法依赖 MTK 的 `gnss@2.1-impl-mediatek.so`）；高通设备需改注入点，未适配 |
| USB 转串口 | PL2303 HXD（`067b:2303`）；其他芯片需自行补初始化序列 |
| 波特率 | **115200 8N1**（UM621N 默认；`config.conf` 可改，支持 autobaud） |
| NMEA | GGA / RMC / GSA / GSV（GP/GB/GL/GN 多星座） |
| root 方案 | Magisk（依赖 `post-fs-data` + `sepolicy.rule`） |

---

## 安装

1. 下载 [`release/usbgps_pl2303_v1.3.zip`](release/)。
2. Magisk App → 模块 → 从本地安装 → 选这个 zip。
3. 重启。插上 USB GPS 模块。
4. 打开高德（或任意定位 App）——首次定位约 30–60 秒（冷启动）。

装完会多出：

```
/data/adb/modules/usbgps_pl2303/    模块本体（含 gps.default.so、usbgpsd）
/data/adb/usbgps/usbgps.conf        配置
/data/adb/usbgps/usbgps.log         守护进程日志
/data/vendor/gps/usbgps_hal.log     HAL 日志
```

## 配置

`/data/adb/usbgps/usbgps.conf`，改完执行 `sh /data/adb/modules/usbgps_pl2303/restart.sh`：

```ini
baud=115200          # 波特率；autobaud=1 时会尝试常见值
interval=1000        # 上报间隔(ms)
autobaud=1
vid=067b             # USB VID/PID
pid=2303
sysfile=/data/system/usbgps/loc     # 给老方案用的镜像（可不管）
cmdinject=0          # 1=启用 test-provider 命令注入（会带 mock 标记），默认关
halloc=/data/vendor/gps/usbgps_loc  # HAL 读的定位镜像
halsats=/data/vendor/gps/usbgps_sats# HAL 读的卫星镜像
lsp=0                # 1=启用老的 LSPosed 通路
```

## 验证

```sh
# 1) HAL 是否已被替换（大小应为你自己编译的，不是原厂 ~60KB）
grep gps.default /proc/mounts
ls -l /vendor/lib64/hw/gps.default.so

# 2) 进程与数据
pidof usbgpsd
cat /data/vendor/gps/usbgps_loc
head -3 /data/vendor/gps/usbgps_sats

# 3) HAL 日志
tail -20 /data/vendor/gps/usbgps_hal.log

# 4) 框架侧
dumpsys location | sed -n '/gps provider:/,/mBatchSize/p' | grep -E "last location|mStarted"
```

`dumpsys` 里出现 `Location[gps … {Bundle[{satellites=…, maxCn0=…}]}]` 就说明卫星也进来了。

## 排错

| 现象 | 原因 | 处理 |
|---|---|---|
| `gnss hw_get_module gps failed: -2`，服务 `restarting` | bind 源文件 SELinux 标签不是 `vendor_file` | `chcon u:object_r:vendor_file:s0 <文件>` |
| HAL 读不到数据，`avc: denied { search } … gps_data_file` | `sepolicy.rule` 没生效（常见是 CRLF 换行） | 用 LF 写；并在 `post-fs-data.sh` 里补 `magiskpolicy --live` |
| 有定位，但 `satellites=0` | 用了 legacy `sv_status_cb`（MTK 里是空实现）或结构体偏移错 | 走 `gnss_sv_status_cb`，按 `docs/02` 的布局填 |
| `hAcc=1.5e-19` 之类的垃圾精度 | `GpsLocation` 布局不对 | 按 `docs/02` 的 `GpsLocation_ext` |
| `mStarted=false`，完全没定位 | 没有 App 在请求定位，框架不会调 HAL `start()` | 打开定位 App 触发 |
| `usbgpsd` 起不来 | USB 未插 / 端口被占 / 波特率不对 | 看 `/data/adb/usbgps/usbgps.log`，试 `autobaud=1` |

## 从源码构建

依赖：[zig](https://ziglang.org/)（不需要 NDK）。

```sh
# 1) 守护进程（静态 aarch64）
zig cc -target aarch64-linux-musl -Os -static -o module/usbgpsd src/usbgpsd.c
# 或：sh build.sh（同时打包模块 zip）

# 2) HAL（-nostdlib，符号运行时由 bionic 解析）
cd hal
./build_hal.sh        # Linux/macOS
build_hal.bat         # Windows
```

HAL 的编译姿势说明：`zig cc -target aarch64-linux-android` 拿不到 libc，所以本项目用
`aarch64-linux-musl + -nostdlib -nostdinc + 自写 ABI 声明头（hal/shim）`，再链一个只有
`DT_NEEDED` 的桩 `libc.so`，运行期符号交给 bionic。细节见 `docs/03`。

## 目录

```
src/usbgpsd.c        USB GPS 守护进程（usbfs + PL2303 + NMEA 解析 + 镜像文件）
src/nmealink.c       实验工具：往某个字符设备灌 NMEA（MTK 上无效，留作参考）
hal/gps_hal.c        自写 legacy GPS HAL
hal/shim/            ABI 声明头（替代 NDK 头文件）
hal/include/         AOSP 的 gps.h / hardware.h / gnss-base.h
module/              Magisk 模块文件（post-fs-data 负责 bind，service 负责守护进程）
docs/                原理、MTK ABI、踩坑记录
tools/              HAL 反汇编辅助脚本（capstone）
```

## 已知边界

- 精度、速度、航向直接来自 NMEA（GGA 的 HDOP / RMC 的速度航向），不做额外滤波；
- 卫星表上限 64 颗，参与解算标记按 60s 过期；
- 框架只在有定位请求时调 HAL `start()`，息屏/后台会 `stop()`，HAL 内做了 stop→start 复活处理；
- 替换 `/vendor` 下的文件属于系统级改动：**升级系统、OTA、换 GSI 后需要重装模块**；
- 仅用于让没有 GPS 硬件的设备获得定位能力。请遵守当地法律法规与地图服务条款。

## 回滚

```sh
touch /data/adb/modules/usbgps_pl2303/disable   # 然后重启
# 或者完全不重启：
setprop ctl.stop gnss_service
/data/adb/magisk/busybox umount /vendor/lib64/hw/gps.default.so
setprop ctl.start gnss_service
```

原厂 `gps.default.so` 从未被修改（只是被 bind mount 覆盖），卸载即恢复。

## License

[MIT](LICENSE)