/* 只为让最终 .so 带上 DT_NEEDED=libc.so，符号在运行时由 bionic 解析 */
int __usbgps_stub_anchor;
int __usbgps_stub_fn(void) { return 0; }