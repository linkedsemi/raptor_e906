# raptor_e906

## 依赖

通过 west 清单拉取（见 `west.yml`）：

- `zephyr` —— linkedsemi fork，含 `lsraptor_evb` 板级与 `lsraptor` SoC
- `LS_SDK` —— `modules/hal/linkedsemi`，SSIv2 flash / IWDG 等 HAL

## 构建

```bash
west init -m http://10.10.20.8:8000/sw/raptor_e906.git raptor_c908_boot
cd raptor_c908_boot
west update
west build -b lsraptor_evb raptor_c908_boot
```

## C908 启动镜像包（ITB）

e906 在 `boot_c908()` 里用 libfdt 解析 flash **0x20000（128 KiB）** 处的 FIT/ITB，
把 `/images` 下每个带 `load` 属性的镜像搬到对应目的地址（ITB 由外部工具生成/烧录，
`ITB_FLASH_OFFSET` 见 `src/main.c`）：

| image 节点 | load 地址 | 文件 |
|---|---|---|
| opensbi | `0xc0000000` | `opensbi/build/platform/generic/firmware/fw_dynamic.bin` |
| u-boot.dtb | `0xc0300000` | zsb `jump.c`: `_load_start - 0xF8000` |
| zsb | 取 ITB 的 `load`（示例 `0xc03f8000`） | `zero_stage_boot/zero_stage_boot.bin`；节点名须以 `zsb` 开头，e906 用它设置 C908 复位向量 |
| u-boot-nodtb | `0xc0400000` | U-Boot `CONFIG_TEXT_BASE` |

参考 ITS（仓库根目录的 `boot.its` 是可直接使用的完整示例，其中 `/incbin/`
路径按本机 SDK `/home/wsl/c908` 书写）：

```dts
/dts-v1/;
/ {
    description = "LS2010 C908 boot FIT";
    #address-cells = <1>;

    images {
        opensbi@1 {
            data = /incbin/("fw_dynamic.bin");
            type = "firmware"; arch = "riscv";
            compression = "none"; load = <0xc0000000>; entry = <0xc0000000>;
        };
        uboot@1 {
            data = /incbin/("u-boot-nodtb.bin");
            type = "firmware"; arch = "riscv";
            compression = "none"; load = <0xc0400000>; entry = <0xc0400000>;
        };
        zsb@1 {
            data = /incbin/("zero_stage_boot.bin");
            type = "firmware"; arch = "riscv";
            compression = "none"; load = <0xc03f8000>; entry = <0xc03f8000>;
        };
        fdt@1 {
            data = /incbin/("u-boot.dtb");
            type = "flat_dt"; arch = "riscv";
            compression = "none"; load = <0xc0300000>;
        };
    };
};
```

> 上面是精简版；完整示例 `boot.its` 还包含每个 image 的 `hash-1` 和
> `conf-1` 的 `signature-1`（见下方“ITB 签名”）。

生成并烧录：

```bash
# -E：数据放在 FIT 结构外，metadata ~2KB，e906 直接读进 SRAM 解析（不要加 -B）
mkimage -f boot.its -E boot.itb
# boot.itb 由外部烧录器/JTAG 写入 flash 0x20000
# 本机 mkimage 路径：/home/wsl/c908/u-boot/tools/mkimage
```

ITB 必须用 `-E` 生成：e906 只把 FIT 元数据读进 SRAM，不带 `-E` 的内联数据
ITB 元数据约 630KB，超过 SRAM 缓冲会直接报错拒绝。Linux `Image`/`busybox`
不再由 e906 搬运，由 U-Boot 从 flash 自行加载。

## ITB 签名

ITB 使用 FIT configuration 签名：每个 image 带 `hash-1`，`conf-1` 带
`signature-1`，`sign-images = "firmware", "loadables", "fdt"` 指定纳入签名的
配置属性（不写默认只有 kernel/fdt/script）。mkimage 会签根节点、`conf-1`
以及这些 image 节点和它们的 `hash` 子节点。

`signature-1` 里的 `pubkey_slot` 指定验证时使用的 OTP 公钥槽位
（`otp_cfg.key_header[slot]`，示例见 `boot.its`）；固件也接受连字符写法
`pubkey-slot`。mkimage 忽略该属性，它也不在签名区域内。

固件支持两种算法对：

| `signature-1.algo` | `hash-N.algo` | digest / sig / 公钥 | 说明 |
|---|---|---|---|
| `sha384,ecdsa384` | `sha384` | 48 / 96 / 96 B | mkimage 可直接签名（示例 `boot.its` 用这个） |
| `sm3,sm2` | `sm3` | 32 / 64 / 64 B | 国密；mkimage 不支持，需要支持 SM3/SM2 的签名工具 |

两种的 FIT 结构和签名区域算法完全一致，只换 `algo` 字符串、长度和签名工具。

签名命令（sha384,ecdsa384）：

```bash
mkdir -p keys
# ECDSA 私钥：mkimage 按 <keydir>/<key-name-hint>.pem 查找（这里 key-name-hint = dev）
openssl ecparam -name secp384r1 -genkey -noout -out keys/dev.pem

mkimage -f boot.its -E -k keys -r boot.itb
# 可选 -K <dtb>：把公钥（ecdsa,curve/x-point/y-point）写入控制 dtb
```

> ECDSA 私钥文件后缀是 `.pem`（RSA 才是 `.key`/`.crt`）；
> `sha384,ecdsa384` 的公钥 x/y 各 48 字节，签名 `r||s` 共 96 字节。

> configuration 签名不直接 hash 镜像数据，验证时需重算各 image 的
> SM3/SHA-384 并与 `hash-1` 的 `value` 比对。

## 启动时验签

FIT 只对整个 configuration（`conf-1`）签**一个**名，不对单个 image 单独签名。
`signature-1` 覆盖根节点、`conf-1` 以及它引用的各 image 节点和这些节点的
`hash-N` 子节点；image 数据本身不在签名区域里，靠受签名保护的
`hash-N.value` 来校验。

校验策略分两部分：

- **configuration 签名**：`secure_mode`（来自常驻 boot_ram 的
  `0x00500e48`，由 boot_ram 按 pin/OTP 设置）为 1 时强制校验；
  公钥由签名节点的 `pubkey_slot` 指定，从 OTP 的 `otp_cfg.key_header[slot]`
  读取；槽位无效、类型与 `algo` 不符、没有公钥都**直接失败**；为 0 时跳过
- **image hash**：**只要 image 带 `hash-N` 就比对**，与公钥和 `secure_mode`
  无关；没有 `hash-N` 则跳过

任何一步失败都不释放 C908。

流程：

1. `itb_verify_config()`：校验 configuration 签名。算法取自 U-Boot
   `boot/image-fit-sig.c` + `boot/fdt_region.c`（vendored 在 `uboot_fit/`）：
   `fdt_find_regions()` 取出被签名区域，补上 `hashed-strings` 的字符串表，
   做哈希后调用 secure boot 镜像的 `boot_ecc_verify`。签名节点 `algo` 支持：
   - `sm3,sm2`：SM3 + SM2（国密）
   - `sha384,ecdsa384`：SHA-384 + ECDSA P-384

   公钥按签名节点的 `pubkey_slot` 从 OTP 读取（见下方实现说明）。
2. `itb_read_image()`：每个 image 从 flash 分块搬到目的地址；image 带
   `hash-N` 时按 `hash-N.algo` 同步更新 SM3/SHA-384
3. `itb_check_image_hash()`：有 `hash-N` 时把计算出的 digest 与
   `hash-N.value` 比对（这是 hash 校验，不是验签）

**实现说明**（`src/fit_verify.c`）：

- `fit_hash_init/update/final()`：调用常驻 secure boot 镜像（0x0040xxxx 区）里的
  OTBN 实现 `HAL_OTBN_SM3/SHA384_Init/Update/Final`，绝对地址在
  `secureboot_syms.ld`（取自 `raptor_secureboot.map`）；哈希失败时输出全 0
  （fail-closed）。这些接口只传整数/指针，secureboot 镜像的 ilp32f 与应用
  的 ilp32d ABI 兼容
- `fit_sig_verify()`：调用 secure boot 镜像的 `boot_ecc_verify`
  （`secureboot_syms.ld` 中 `0x0040b0aa`）
  - `sha384,ecdsa384`：普通 SHA-384 + ECDSA P-384
  - `sm3,sm2`：按 `boot_sm3_ecdsa` 的要求，先算
    `ZA = SM3(ENTL || ID || a || b || Gx || Gy || Px || Py)`
    （ID=`1234567812345678`，predata 直接用 secure boot 镜像里的
    `sm2_with_sm3_predata`，地址 `0x0040b6e8`），再算
    `e = SM3(ZA || M)`，M 为被签名的区域字节流；
    签名/公钥均为大端 `r||s` / `x||y`
- 公钥槽位：`fit_get_otp_pubkey()` 读签名节点的 `pubkey_slot`（也接受
  `pubkey-slot`），据此取常驻 secure boot 镜像里的 `otp_cfg.key_header[slot]`
  （`struct boot_otp` 内偏移 `0xc8`，`otp_cfg` 地址 `0x00600e5c`，见
  `secureboot_syms.ld`）。每项 16 位：`type[3:0]` / `length[7:4]` /
  `offset[15:8]`，`length` 和 `offset` 单位都是 16 字节；`type` 必须与
  `algo` 匹配（`sm3,sm2`→SM2 公钥 7，`sha384,ecdsa384`→ECDSA 公钥 5），
  密钥数据在 OTP 偏移 `0xe8`（`sizeof(struct boot_otp)`）+ `offset*0x10`
  处，用 secure boot 的 `boot_otpv2_read`（`0x0040a8de`）按字读出。
  槽位未定义、类型/长度不符、越界（系统侧 OTP 共 2048 字节）都直接失败
- `secure_mode` 直接读常驻 boot_ram 的全局变量（`boot_ram_syms.ld` 中
  `0x00500e48`），由 boot_ram 启动时设置

注意 mkimage 不支持 `sm3,sm2` 签名（实测报
`Unsupported hash algorithm (sm3)`），国密 ITB 需要用支持 SM3/SM2 的
签名工具生成（FIT 结构、区域算法、签名长度都不变）。
