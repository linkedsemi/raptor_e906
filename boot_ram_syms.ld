/*
 * Raptor boot_ram 常驻在 SRAM 0x500000..0x500FFF
 * （Zephyr 的 lsraptor.dtsi 已把 sram0 移到 0x501000）。
 *
 * 符号地址取自 boot_ram 的构建结果
 * （LS_SDK bootloader/boot_ram/raptor/build/raptor/boot_ram.map）。
 * 应用通过绝对符号访问，不链接第二份实现。
 */
 
/* boot_ram 的状态标志（.bss）：由 boot_ram 启动时按 pin/OTP 设置 */
secure_mode              = 0x00500e6c;
ali_mode                 = 0x00500e6d;

/* 异步 SSI 读触发：itb_flash_read_async() 调用，等待由 SSIENR 轮询完成 */
ssi_flash_quad_read_internal_async = 0x00500230;
