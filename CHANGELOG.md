# CHANGELOG

## v1.3 —— 纯 HAL 方案，彻底不用 LSPosed

- 新增自写 legacy GPS HAL（`hal/gps_hal.c`），替换 `/vendor/lib64/hw/gps.default.so`
- `post-fs-data.sh` 在 HAL 服务启动前完成 bind mount + SELinux 策略
- `sepolicy.rule` 补 `mtk_hal_gnss` 对 `gps_data_file` 的读写权限（并改用 LF 换行）
- 定位按 MTK 的 `GpsLocation_ext` 布局上报（hAcc 在 0x40），精度不再是垃圾值
- 卫星改走 `gnss_sv_status_cb` + `GnssSvStatus_ext`（头部 0x18 / 每颗 0x30），高德可见卫星数正常
- HAL 线程支持 stop → start 复活；数据源超过 8s 不更新自动发 `SESSION_END`
- `config.conf` 新增 `halloc` / `halsats` / `lsp`，`cmdinject` 默认 0

## v1.2 —— 卫星数量

- `usbgpsd` 解析 GSV/GSA，每秒原子写卫星表
- LSPosed 模块 hook `GnssStatus`，把 `isFromMockProvider` 之外的 mock 标记清掉
- 修 CLOCK_MONOTONIC / CLOCK_REALTIME 混用导致的卫星数恒 0
- GSV 每轮刷新会让"参与解算"标记丢失 → 改 stale 标记 + 60s 清理

## v1.1 —— system_server 直投

- 在 system_server 内反射调用 `GnssLocationProvider.onReportLocation`，绕开 mock 标记
- 数据走 `/data/system/usbgps/loc`，8 秒不新鲜停投

## v1.0 —— 第一版可用

- 用户态 usbfs 驱动 PL2303（内核无 usbserial）
- NMEA 解析 + `cmd location` test-provider 注入
- Magisk 模块开机自启