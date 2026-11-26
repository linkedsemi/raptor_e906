/*
 * Raptor secure boot 镜像（常驻 0x00400000 区）里的 OTBN 哈希实现。
 * 地址取自 /mnt/d/Downloads/raptor_secureboot.map（2026-06-04 构建）。
 */
HAL_OTBN_SM3_Init      = 0x0040403a;
HAL_OTBN_SM3_Update    = 0x0040408e;
HAL_OTBN_SM3_Final     = 0x00404132;

HAL_OTBN_SHA384_Init   = 0x0040494e;
HAL_OTBN_SHA384_Update = 0x004049dc;
HAL_OTBN_SHA384_Final  = 0x00404a6c;

/* ECDSA P-384 / SM2 验签入口 */
boot_ecc_verify         = 0x0040b0aa;

/* SM2 ZA 预置数据：ID "1234567812345678" + a + b + Gx + Gy（144 字节） */
sm2_with_sm3_predata    = 0x0040b6e8;

/* secure boot 的媒体读环境（.bss，read 回调由前一阶段设置） */
g_boot_media_env        = 0x00601050;

/* OTP 配置的 RAM 副本（boot.c: struct boot_otp otp_cfg，.bss 0xe8 字节） */
otp_cfg                 = 0x00600e5c;

/* 读系统侧 OTP 字（boot.c 的包装，length 单位为 32 位字） */
boot_otpv2_read         = 0x0040a8de;
