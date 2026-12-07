#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/version.h>
#include <zephyr/irq.h>
#include <zephyr/cache.h>
#include "reg_top_dig.h"
#include "reg_cpu0_sys.h"
#include "reg_cpu1_sys.h"
#include "field_manipulate.h"
#include "reg_ssiv2_type.h"
#include "reg_dmacv3_type.h"
#include "reg_base_addr.h"
#include "raptor.h"
#include "ls_hal_iwdgv2.h"
#include <libfdt.h>
#include <string.h>
#include "fit_verify.h"
#include "core_rv32.h"
#include "reg_ddr_sys.h"
/*
 * C908 启动镜像包（FIT/ITB），放在 flash 128 KiB 处，由外部工具烧录，
 * e906 只负责解析并把各 image 搬到 load 地址。
 *
 * ITB 内包含（每个 image 节点必须带 load 属性）：
 *   opensbi      -> 0xc0000000
 *   u-boot.dtb   -> 0xc0300000   （zsb jump.c: _load_start - 0xF8000）
 *   zsb          -> 0xc03f8000   （节点名须以 "zsb" 开头，e906 用它作为 C908 复位向量）
 *   u-boot-nodtb -> 0xc0400000   （U-Boot CONFIG_TEXT_BASE）
 *
 * ITB 必须用 mkimage -E（数据放在 FIT 结构之外，不加 -B）生成：元数据约 2KB，
 * 直接读进 SRAM 解析；不带 -E 的内联数据 ITB 元数据会超过 SRAM 缓冲区，直接报错。
 */
#define ITB_FLASH_OFFSET    (0x20000U - 0x2000U)     /* 128 KiB，e906 固件之前 */
#define ITB_META_BUF_SIZE   0xC00U       /* 3KB：签名后的 FIT 元数据约 0x7C0 */
#define ITB_MAX_SIZE        0x01000000U  /* 16 MiB 合理性上限 */
/* 双缓冲暂存区：0x00610000 起的 64KB，两块各 32KB
   （0x600000-0x608000 是 ROM 的 RAM/SHARE，不能覆盖） */
#define ITB_STAGE_ADDR       0x00610000U
#define ITB_STAGE_BLOCK_SIZE 0x8000U

typedef struct boot_media_env{
    uint32_t reg;
    uint32_t base_offset;
    uint8_t cs;
    void (*init)(struct boot_media_env *env, uint8_t flow, uint32_t base_offset);
    void (*read)(struct boot_media_env *env, uint32_t offset, uint8_t *buf, uint32_t size);
} boot_media_env_t;
extern boot_media_env_t g_boot_media_env;
/* 来自常驻 boot_ram 的 .bss，地址见 boot_ram_syms.ld */
extern bool ali_mode;
extern bool secure_mode;

/* 常驻 boot_ram 导出的异步 SSI 读触发（地址见 boot_ram_syms.ld） */
extern void ssi_flash_quad_read_internal_async(reg_axi_ssi_t *reg,
                                               uint8_t slave_select,
                                               uint32_t offset, void *data,
                                               uint16_t length_minus_1);

extern void sdram_init();

K_MSGQ_DEFINE(rst_notify_msgq, sizeof(uint32_t), 8, 4);

void pll_clk_cfg()
{
    TOP_DIG_CFG -> APLL_CTL0 = 0x81aa0412;
    TOP_DIG_CFG -> BPLL_CTL0 = 0x82820414;
    TOP_DIG_CFG -> CPLL_CTL0 = 0x81820412;
    TOP_DIG_CFG -> DPLL_CTL0 = 0x81aa0412;
    TOP_DIG_CFG -> VPLL_CTL0 = 0x894a1452;
}

    // #define FPGA_DDR32(off) (*(volatile uint32_t *)(0xa4010000u + (off)))
    // void fpga_ddr_init(void)
    // {
    //     /* 8 组 DDRPHY 时序初值（每组 3 个寄存器） */
    //     FPGA_DDR32(0x000) = 0x01000202;
    //     FPGA_DDR32(0x004) = 0x00000000;
    //     FPGA_DDR32(0x008) = 0x00000000;
    //     FPGA_DDR32(0x010) = 0x01000202;
    //     FPGA_DDR32(0x014) = 0x00000000;
    //     FPGA_DDR32(0x018) = 0x00000000;
    //     FPGA_DDR32(0x020) = 0x01000202;
    //     FPGA_DDR32(0x024) = 0x00000000;
    //     FPGA_DDR32(0x028) = 0x00000000;
    //     FPGA_DDR32(0x030) = 0x01000202;
    //     FPGA_DDR32(0x034) = 0x00000000;
    //     FPGA_DDR32(0x038) = 0x00000000;
    //     FPGA_DDR32(0x040) = 0x01000202;
    //     FPGA_DDR32(0x044) = 0x00000000;
    //     FPGA_DDR32(0x048) = 0x00000000;
    //     FPGA_DDR32(0x050) = 0x01000202;
    //     FPGA_DDR32(0x054) = 0x00000000;
    //     FPGA_DDR32(0x058) = 0x00000000;
    //     FPGA_DDR32(0x060) = 0x01000202;
    //     FPGA_DDR32(0x064) = 0x00000000;
    //     FPGA_DDR32(0x068) = 0x00000000;
    //     FPGA_DDR32(0x070) = 0x01000202;
    //     FPGA_DDR32(0x074) = 0x00000000;
    //     FPGA_DDR32(0x078) = 0x00000000;

    //     /* 控制器 / PHY 基础配置 */
    //     FPGA_DDR32(0x080) = 0x00030200;
    //     FPGA_DDR32(0x084) = 0x00201010;
    //     FPGA_DDR32(0x088) = 0x11301522;
    //     FPGA_DDR32(0x08c) = 0x00000000;
    //     FPGA_DDR32(0x090) = 0x00000000;
    //     FPGA_DDR32(0x094) = 0x00000000;
    //     FPGA_DDR32(0x098) = 0x00000000;
    //     FPGA_DDR32(0x09c) = 0x04000000;
    //     FPGA_DDR32(0x0a0) = 0x00000000;
    //     FPGA_DDR32(0x0a4) = 0x00000800;
    //     FPGA_DDR32(0x0a8) = 0x00000000;
    //     FPGA_DDR32(0x0ac) = 0x00000000;
    //     FPGA_DDR32(0x0b0) = 0x00000000;
    //     FPGA_DDR32(0x0b4) = 0x00000000;
    //     FPGA_DDR32(0x0b8) = 0x00000000;
    //     FPGA_DDR32(0x0bc) = 0x0F00F040;
    //     FPGA_DDR32(0x0c0) = 0x00FF0000;
    //     FPGA_DDR32(0x0c4) = 0xFFFFFFFF;
    //     FPGA_DDR32(0x0c8) = 0xFFFFFFFF;
    //     FPGA_DDR32(0x0cc) = 0x00000000;
    //     FPGA_DDR32(0x0d4) = 0x00C90000;
    //     FPGA_DDR32(0x0d8) = 0x0000F800;
    //     FPGA_DDR32(0x0dc) = 0x3F3F3F3F;
    //     FPGA_DDR32(0x0e0) = 0x3F3F3F3F;
    //     FPGA_DDR32(0x0e4) = 0x00000000;
    //     FPGA_DDR32(0x0e8) = 0x00000000;
    //     FPGA_DDR32(0x0ec) = 0x00000000;
    //     FPGA_DDR32(0x0f0) = 0x00000000;
    //     FPGA_DDR32(0x0f4) = 0x00000000;

    //     /* 时序 / 训练参数 */
    //     FPGA_DDR32(0x180) = 0x000A000A;
    //     FPGA_DDR32(0x184) = 0x030B120A;
    //     FPGA_DDR32(0x188) = 0x00060507;
    //     FPGA_DDR32(0x18c) = 0x00010000;
    //     FPGA_DDR32(0x190) = 0x000A0402;
    //     FPGA_DDR32(0x194) = 0x000F0504;
    //     FPGA_DDR32(0x198) = 0x000000EA;
    //     FPGA_DDR32(0x19c) = 0x000000F0;
    //     FPGA_DDR32(0x1a0) = 0x0A0A020A;
    //     FPGA_DDR32(0x1a4) = 0x06B01416;
    //     FPGA_DDR32(0x1a8) = 0x01030202;
    //     FPGA_DDR32(0x1ac) = 0x06060505;
    //     FPGA_DDR32(0x1b0) = 0x00000008;
    //     FPGA_DDR32(0x1b4) = 0x00000000;
    //     FPGA_DDR32(0x1b8) = 0x00000000;
    //     FPGA_DDR32(0x1bc) = 0x0001F000;
    //     FPGA_DDR32(0x1c0) = 0x07010000;
    //     FPGA_DDR32(0x1c4) = 0x000FFF00;
    //     FPGA_DDR32(0x1c8) = 0x0003FF00;
    //     FPGA_DDR32(0x1cc) = 0x00000000;
    //     FPGA_DDR32(0x1d0) = 0x00000022;

    //     /* 训练：触发 DFI 训练，再按状态机逐级推进 */
    //     FPGA_DDR32(0x088) = 0x01301522;
    //     FPGA_DDR32(0x080) = 0x00330001;
    //     FPGA_DDR32(0x080) = 0x00330100;
    //     FPGA_DDR32(0x0d8) = 0x0000F800;
    //     FPGA_DDR32(0x0d8) = 0x0020f800;
    //     FPGA_DDR32(0x0d8) = 0x0020f802;
    //     FPGA_DDR32(0x0d8) = 0x0030f802;

    //     FPGA_DDR32(0x0fc) = 0x03000000;
    //     FPGA_DDR32(0x0f8) = 0x01000000;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x06000000;
    //     FPGA_DDR32(0x0f8) = 0x01000C00;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x05000000;
    //     FPGA_DDR32(0x0f8) = 0x01000400;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x04000000;
    //     FPGA_DDR32(0x0f8) = 0x01000000;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x02000000;
    //     FPGA_DDR32(0x0f8) = 0x01000020;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x01000000;
    //     FPGA_DDR32(0x0f8) = 0x01000001;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x0fc) = 0x00000000;
    //     FPGA_DDR32(0x0f8) = 0x01000A44;
    //     FPGA_DDR32(0x100) = 0x01000002;

    //     FPGA_DDR32(0x124) = 0x0000007F;
    //     FPGA_DDR32(0x0f8) = 0x01000E44;
    //     FPGA_DDR32(0x100) = 0x01000010;

    //     FPGA_DDR32(0x1cc) = 0x00001000;
    //     FPGA_DDR32(0x1b4) = 0x00000000;
    //     FPGA_DDR32(0x1c0) = 0x07010050;
    //     FPGA_DDR32(0x1bc) = 0x8001F000;
    //     FPGA_DDR32(0x0f4) = 0x00000080;
    //     FPGA_DDR32(0x084) = 0x00221010;
    //     FPGA_DDR32(0x084) = 0x00021010;
    //     FPGA_DDR32(0x088) = 0x00311642;
    //     FPGA_DDR32(0x098) = 0x00000000;
    //     FPGA_DDR32(0x09c) = 0x00200000;
    //     FPGA_DDR32(0x0a0) = 0x00000000;
    //     FPGA_DDR32(0x0a4) = 0x00000080;
    //     FPGA_DDR32(0x104) = 0x00000000;
    //     FPGA_DDR32(0x108) = 0x00000000;
    //     FPGA_DDR32(0x0c0) = 0x00FF0001;

    //     FPGA_DDR32(0x000) = 0x01000002;
    //     FPGA_DDR32(0x010) = 0x01000002;
    //     FPGA_DDR32(0x020) = 0x01000002;
    //     FPGA_DDR32(0x030) = 0x01000002;

    //     /* 关 PCIe2（与 DDR 共用 AXI，清掉避免抢带宽） */
    //     *(volatile uint32_t *)0x605005ccu = 0;
    //     *(volatile uint32_t *)0x605005d0u = 0;
    // }
enum BOOT_ECC_CURVE_TYPE
{
    BOOT_ECC_Curve_P256 = 3,
    BOOT_ECC_Curve_P384 = 4,
    BOOT_ECC_Curve_SM2 = 6,
};

bool boot_ecc_verify(enum BOOT_ECC_CURVE_TYPE curve, uint8_t *pubkey_x, uint8_t *pubkey_y, uint8_t *msg, uint8_t *sign);

/*
 * ---------------------------- ITB (FIT) 解析 ----------------------------
 * ITB 由 mkimage -E 生成（数据在 FIT 结构之外）：FIT 头部 totalsize 约 2KB
 * （签名后的结构和字符串，约 0x7C0），整块读进 SRAM；image 用
 * data-offset/data-position + data-size 描述，按偏移直接从 flash 搬到目的地址。
 */

/* flash 读走 SSI 的 AXI 内部 DMA，不经过 CPU cache；而 e906 的 D-cache 在
 * boot_ram 跳转前就已打开（MHCR.DE=1，32 字节 line）。DMA 前后各作废一次
 * cache line：DMA 前防止 CPU 脏行回写覆盖 DMA 结果，DMA 后保证 CPU 读到
 * DMA 新写入的数据（否则可能读到旧值，表现为 bad magic 0x0）。
 *
 * 必须 32 字节对齐：sys_cache_data_invd_range() 以 line 为单位作废，4 字节
 * 对齐时首尾行会与相邻变量共享（实测 itb_meta 与 slice_timeouts 同处一条
 * line，作废掉内核超时队列后定时器中断报 store access fault）。本缓冲大小
 * 0xC00 是 32 的整数倍，对齐后作废范围正好落在自己范围内。
 * 放进 .noinit 则启动不用清零，CPU 不会先产生脏行。 */
static uint8_t itb_meta[ITB_META_BUF_SIZE] __aligned(32) __noinit;

/* 读 flash：走 secure boot 镜像的媒体读回调（g_boot_media_env 见 secureboot_syms.ld）；
   回调内部会加上 env->base_offset（A/B 分区基准） */
static void flash_read(uint32_t flash_offset, void *dst, uint32_t size_bytes)
{
    g_boot_media_env.read(&g_boot_media_env, flash_offset, dst, size_bytes);
}

/* 把 ITB 的 FDT 部分读进可解析的内存，返回 FDT 指针 */
static const void *itb_get_blob(void)
{
    uint32_t totalsize;
    uint32_t read_size;

    sys_cache_data_invd_range((unsigned long *)itb_meta, sizeof(struct fdt_header));
    flash_read(ITB_FLASH_OFFSET, itb_meta, sizeof(struct fdt_header));
    sys_cache_data_invd_range((unsigned long *)itb_meta, sizeof(struct fdt_header));
    if (fdt_magic(itb_meta) != FDT_MAGIC) {
        printk("itb: bad magic 0x%x at flash 0x%x\n",
               (uint32_t)fdt_magic(itb_meta),
               (uint32_t)(ITB_FLASH_OFFSET + g_boot_media_env.base_offset));
        return NULL;
    }

    totalsize = fdt_totalsize(itb_meta);
    if (totalsize < sizeof(struct fdt_header) || totalsize > ITB_MAX_SIZE) {
        printk("itb: bad totalsize %u\n", totalsize);
        return NULL;
    }

    /* 只支持 mkimage -E：数据在 FIT 结构外，元数据能放进 SRAM。
       内联数据 ITB 的 totalsize 约 630KB，直接拒绝。 */
    read_size = (totalsize + 3U) & ~3U;   /* quad read 按 4 字节为单位 */
    if (read_size > ITB_META_BUF_SIZE) {
        printk("itb: totalsize %u > %u, build ITB with mkimage -E\n",
               totalsize, ITB_META_BUF_SIZE);
        return NULL;
    }

    sys_cache_data_invd_range((unsigned long *)itb_meta, read_size);
    flash_read(ITB_FLASH_OFFSET, itb_meta, read_size);
    sys_cache_data_invd_range((unsigned long *)itb_meta, read_size);
    return itb_meta;
}

/*
 * ------------------------------- 验签 -------------------------------
 * FIT 只对整个 configuration（conf-1）签一个名，不对单个 image 签名。
 * signature-1 覆盖根节点、conf-1 以及它引用的各 image 节点和这些节点的
 * hash-N 子节点；image 数据本身不在签名区域里，靠受签名保护的
 * hash-N.value 来校验。
 *
 * 流程：
 *   1. itb_verify_config()：校验 configuration 签名（算法见 fit_verify.c，
 *      取自 U-Boot image-fit-sig.c/fdt_region.c；支持 SM3+SM2、SHA-384+ECDSA）；
 *   2. itb_read_image()：从 flash 分块搬到 DDR，搬运过程中更新哈希；
 *   3. fit_check_image_hash()：把 digest 与该 image 的 hash-N.value 比对。
 *
 * secure_mode=0 时整体不验签；secure_mode=1 时强制校验。
 * 公钥由 FIT 签名节点的 pubkey_slot 指定：fit_verify.c 按槽位从
 * otp_cfg.key_header 取 type/length/offset，再从 OTP 读出公钥，
 * 槽位无效/类型不符/没有公钥时直接失败（fail-closed）。
 */

static bool itb_verify_config(const void *fit)
{
    int ret;

    if (!secure_mode) {
        printk("itb: secure_mode=0, skip config signature check\n");
        return true;
    }

    ret = fit_verify_config(fit);
    if (ret != 0) {
        printk("itb: config signature verify failed (%d), refuse to boot\n",
               ret);
        return false;
    }

    return true;
}

/*
 * 异步 flash 读：从 flash_off 读 size 字节到 dst，函数返回时读还在后台进行，
 * 由 itb_flash_read_wait() 等待完成。size 已按 4 字节取整，且不超过 64 KiB
 * （boot_ram quad read 的单次上限，CTRLR1 为 16 位）。
 */
static void itb_flash_read_async(uint32_t flash_off, void *dst, uint32_t size)
{
    ssi_flash_quad_read_internal_async(
        (reg_axi_ssi_t *)(uintptr_t)g_boot_media_env.reg,
        g_boot_media_env.cs,
        g_boot_media_env.base_offset + flash_off, dst,
        (uint16_t)(size - 1U));
}

/* 等待当前（及之前）发起的异步 flash 读全部完成 */
static void itb_flash_read_wait(void)
{
    reg_axi_ssi_t *reg = (reg_axi_ssi_t *)(uintptr_t)g_boot_media_env.reg;

    /* 与 boot_ram 的同步实现一致：传输完成时 SSIENR 自动清零 */
    while (reg->ddress_block.SSIENR != 0U) {
    }
}

/*
 * 异步 DMA：直接配置 CPU0 AHB 上的 DMA0（DW AXI DMA）做 M2M 拷贝，
 * 不链接 dmacv3 HAL。32 位传输时 block_ts 只有 12 位（最多 4095 项 =
 * 16380 B），一个 32 KiB 的 staging 块拆成多个 block 用 LLI 串起来，
 * 由硬件自动续传；
 * itb_dma_wait() 只等整条链完成（TFR 在最后一个 block 后置位）。
 * 目的地址按 4 字节向上取整，和 quad read 的约定一致。
 */
#define ITB_DMA_CH            0U
#define ITB_DMA_MAX_ITEMS     2047U
#define ITB_DMA_BLOCK_BYTES   (ITB_DMA_MAX_ITEMS * 4U)
#define ITB_DMA_MAX_BLOCKS    ((ITB_STAGE_BLOCK_SIZE + ITB_DMA_BLOCK_BYTES - 1U) / \
                               ITB_DMA_BLOCK_BYTES)
/* CTL0：M2M、32 位、地址自增、1 项突发（与 HAL 的 M2M 默认一致）；
 * LLP 位让硬件从 LLI 里取下一块的 SAR/DAR/CTL */
#define ITB_DMA_CTL0          ((2U << DMAC_DST_TR_WIDTH_POS) | \
                               (2U << DMAC_SRC_TR_WIDTH_POS))
#define ITB_DMA_LLP_BITS      (DMAC_LLP_DST_EN_MASK | DMAC_LLP_SRC_EN_MASK)
/* CFG1：fifo_mode=1、protctl=1 */
#define ITB_DMA_CFG1          ((1U << DMAC_FIFO_MODE_POS) | \
                               (1U << DMAC_PROTCTL_POS))

/* 硬件 LLI 格式：SAR/DAR/LLP/CTL[0]/CTL[1]/SSTAT/DSTAT，共 28 B */
struct itb_dma_lli {
    uint32_t sar;
    uint32_t dar;
    uint32_t llp;
    uint32_t ctl;
    uint32_t ctl_hi;
    uint32_t sstat;
    uint32_t dstat;
};

/* 第一块写通道寄存器，后续块放这里；LLP 低 2 位是 LMS，要求 4 字节对齐 */
static struct itb_dma_lli itb_dma_chain[ITB_DMA_MAX_BLOCKS - 1U] __aligned(4);

static void itb_dma_start(const void *src, void *dst, uint32_t items, uint32_t llp)
{
    reg_dmac_t *dma = (reg_dmac_t *)(uintptr_t)REG_DMA0_BASE;
    dw_dmac_ch_reg_t *ch = &dma->CH[ITB_DMA_CH];

    ch->SAR = (uint32_t)(uintptr_t)src;
    ch->DAR = (uint32_t)(uintptr_t)dst;
    ch->LLP = llp;
    ch->CTL[0] = ITB_DMA_CTL0 | (llp != 0U ? ITB_DMA_LLP_BITS : 0U);
    ch->CTL[1] = items;
    ch->CFG[0] = 0;
    ch->CFG[1] = ITB_DMA_CFG1;
    ch->SGR = 0;
    ch->DSR = 0;
    dma->EN = 1U;
    dma->CLEARTFR = 1U << ITB_DMA_CH;
    dma->CHEN = (1U << (8U + ITB_DMA_CH)) | (1U << ITB_DMA_CH);
}

static void itb_dma_copy_async(const void *src, void *dst, uint32_t size)
{
    const uint8_t *s = src;
    uint8_t *d = dst;
    uint32_t off, bytes, i;

    size = (size + 3U) & ~3U;

    bytes = MIN(size, ITB_DMA_BLOCK_BYTES);
    off = bytes;
    for (i = 0; off < size; i++) {
        uint32_t n = MIN(size - off, ITB_DMA_BLOCK_BYTES);
        bool more = (off + n) < size;

        itb_dma_chain[i].sar = (uint32_t)(uintptr_t)(s + off);
        itb_dma_chain[i].dar = (uint32_t)(uintptr_t)(d + off);
        itb_dma_chain[i].llp = more ?
            (uint32_t)(uintptr_t)&itb_dma_chain[i + 1] : 0U;
        itb_dma_chain[i].ctl = ITB_DMA_CTL0 |
            (more ? ITB_DMA_LLP_BITS : 0U);
        itb_dma_chain[i].ctl_hi = n / 4U;
        itb_dma_chain[i].sstat = 0;
        itb_dma_chain[i].dstat = 0;
        off += n;
    }

    // /* 描述符在可 cache 的 SRAM（.bss）里：CPU 刚写入的是脏 cache 行，必须先
    //  * 写回物理内存，否则 DMA 取 LLI 时读到全 0（现象：通道使能后 SAR/DAR/
    //  * LLP/CTL 全为 0、CHEN 一直为 1、RAWTFR 不置位）。__sync_synchronize()
    //  * 只是内存序屏障，不刷 cache。 */
    csi_dcache_clean_range((unsigned long *)itb_dma_chain,
                           sizeof(itb_dma_chain));
    __sync_synchronize();
    itb_dma_start(src, dst, bytes / 4U,
                  (size > bytes) ? (uint32_t)(uintptr_t)&itb_dma_chain[0] : 0U);
}

/* 等待已发起的异步 DMA 全部完成 */
static void itb_dma_wait(void)
{
    reg_dmac_t *dma = (reg_dmac_t *)(uintptr_t)REG_DMA0_BASE;

    /* DW DMA 的 TFR 在整条 LLI 链完成后置位 */
    while ((dma->RAWTFR & (1U << ITB_DMA_CH)) == 0U) {
    }
    /* 兜底：确认通道已自动关闭（整条链结束） */
    while ((dma->CHEN & (1U << ITB_DMA_CH)) != 0U) {
    }
    dma->CLEARTFR = 1U << ITB_DMA_CH;
}

static uint8_t *itb_stage_block(uint32_t index)
{
    return (uint8_t *)(uintptr_t)(ITB_STAGE_ADDR +
                                  index * ITB_STAGE_BLOCK_SIZE);
}

/*
 * 从 flash 分块搬到 dst，双缓冲流水：
 *   1. 先把第一块读到暂存区 0；
 *   2. 块读完成后对块做 hash、用 DMA 搬到目标地址，同时 flash 继续读下一块；
 *   3. 下一块读完成后同样 hash + DMA，同时 flash 读回第一块，如此往复。
 * hash_algo 非 NULL 时对每块做哈希（按块顺序），为 NULL 时只搬运。
 * 目的地址需预留 round_up(size, 4) 字节（quad read 按 4 字节为单位）。
 */
static void itb_read_image(uint32_t flash_off, void *dst, uint32_t size,
                          const char *hash_algo, uint8_t *digest)
{
    uint32_t done = 0;
    uint32_t chunk = MIN(size, ITB_STAGE_BLOCK_SIZE);
    uint32_t block = 0;

    if (hash_algo != NULL) {
        fit_hash_init(hash_algo);
    }

    /* 1. 先把第一块读到暂存区 */
    itb_flash_read_async(flash_off, itb_stage_block(0), (chunk + 3U) & ~3U);

    while (done < size) {
        uint8_t *stage = itb_stage_block(block);
        uint32_t next_done = done + chunk;
        uint32_t next_chunk = MIN(size - next_done, ITB_STAGE_BLOCK_SIZE);

        /* 等当前块读完成 */
        itb_flash_read_wait();
        /* 2/3. 启动下一块读（另一块暂存区），与 hash/DMA 并行 */
        if (next_chunk != 0U) {
            itb_flash_read_async(flash_off + next_done,
                                 itb_stage_block(block ^ 1U),
                                 (next_chunk + 3U) & ~3U);
        }

        /* 当前块 DMA 到目标地址，与 hash 并行 */
        itb_dma_copy_async(stage, (uint8_t *)dst + done, chunk);

        sys_cache_data_invd_range(stage, ITB_STAGE_BLOCK_SIZE);

        /* 当前块 hash（同步接口，按块顺序） */
        if (hash_algo != NULL) {
            fit_hash_update(stage, chunk);
        }

        /* 复用当前块前必须等 DMA 完成；下一块 flash 读在此期间继续 */
        itb_dma_wait();

        done = next_done;
        chunk = next_chunk;
        block ^= 1U;
    }

    if (hash_algo != NULL) {
        fit_hash_final(digest);
    }
}

/* 节点名是否表示 zsb（"zsb" / "zsb@1" / "zsb-1" ...） */
static bool itb_is_zsb_node(const char *name)
{
    return name != NULL && name[0] == 'z' && name[1] == 's' && name[2] == 'b';
}

/* 解析 /images 下所有子节点，按 load 地址把镜像从 flash 搬到 DDR。
   *zsb_addr 返回 zsb 节点的 load 地址（用作 C908 复位向量）。
   返回成功搬运的镜像个数，负数表示失败。 */
static int itb_load_images(uint32_t *zsb_addr)
{
    const void *fit = itb_get_blob();
    uint32_t data_base;
    int images, node, loaded = 0;
    bool zsb_found = false;
    uint8_t digest[48];   /* 最长 SHA-384 */
    int err;

    if (fit == NULL) {
        return -1;
    }

    err = fdt_check_header(fit);
    if (err) {
        printk("itb: bad header: %s\n", fdt_strerror(err));
        return err;
    }
    err = fdt_check_full(fit, (size_t)fdt_totalsize(fit));
    if (err) {
        printk("itb: invalid fit: %s\n", fdt_strerror(err));
        return err;
    }

    images = fdt_path_offset(fit, "/images");
    if (images < 0) {
        printk("itb: /images not found: %s\n", fdt_strerror(images));
        return images;
    }

    /* configuration 签名：secure_mode=1 时强制（没有公钥直接失败），
       secure_mode=0 时跳过 */
    if (!itb_verify_config(fit)) {
        printk("itb: configuration signature verify failed\n");
        return -FDT_ERR_BADVALUE;
    }

    /* 外部数据模式的 data-offset 以 4 字节对齐的 totalsize 为基准 */
    data_base = (fdt_totalsize(fit) + 3U) & ~3U;

    fdt_for_each_subnode(node, fit, images) {
        const char *name = fdt_get_name(fit, node, NULL);
        const fdt32_t *load, *dsize, *doff, *dpos;
        const char *hash_algo;
        uint64_t dst, flash_off64;
        uint32_t size, flash_off;
        int len;

        load = fdt_getprop(fit, node, "load", &len);
        if (load == NULL || (len != 4 && len != 8)) {
            printk("itb: %s: missing/invalid load property\n", name);
            return -FDT_ERR_NOTFOUND;
        }
        dst = (len == 8) ? fdt64_ld((const fdt64_t *)load) : fdt32_ld(load);
        /* boot_ram 的 quad read 走 AXI 内部 DMA，目的地址必须 4 字节对齐 */
        if (dst == 0 || dst > 0xffffffffULL || (dst & 3U) != 0U) {
            printk("itb: %s: bad load address 0x%x\n", name, (uint32_t)dst);
            return -FDT_ERR_BADVALUE;
        }

        dsize = fdt_getprop(fit, node, "data-size", &len);
        doff = fdt_getprop(fit, node, "data-offset", NULL);
        dpos = fdt_getprop(fit, node, "data-position", NULL);

        if (dsize == NULL || len != 4) {
            printk("itb: %s: no data-size (ITB must be built with mkimage -E)\n",
                   name);
            return -FDT_ERR_NOTFOUND;
        }
        size = fdt32_ld(dsize);
        if (doff != NULL) {
            flash_off64 = (uint64_t)ITB_FLASH_OFFSET + data_base + fdt32_ld(doff);
        } else if (dpos != NULL) {
            flash_off64 = (uint64_t)ITB_FLASH_OFFSET + fdt32_ld(dpos);
        } else {
            printk("itb: %s: no data-offset/data-position\n", name);
            return -FDT_ERR_NOTFOUND;
        }

        if (size == 0 || size > ITB_MAX_SIZE ||
            flash_off64 < ITB_FLASH_OFFSET ||
            flash_off64 + size > (uint64_t)ITB_FLASH_OFFSET + ITB_MAX_SIZE) {
            printk("itb: %s: bad data range (flash 0x%x, size %u)\n",
                   name, (uint32_t)flash_off64, size);
            return -FDT_ERR_BADVALUE;
        }
        flash_off = (uint32_t)flash_off64;

        /* image hash：只要存在 hash-N 就搬运时计算并比对，
           与公钥 / secure_mode 无关；没有 hash-N 则跳过 */
        hash_algo = fit_get_image_hash_algo(fit, node);

        printk("itb: %s: %u B, hash %s, flash 0x%x -> 0x%x\n",
               name, size, hash_algo != NULL ? hash_algo : "skipped",
               (uint32_t)(flash_off + g_boot_media_env.base_offset),
               (uint32_t)dst);
        itb_read_image(flash_off, (void *)(uintptr_t)dst, size, hash_algo,
                           digest);
        if (hash_algo != NULL && !fit_check_image_hash(fit, node, digest)) {
            printk("itb: %s: hash check failed\n", name);
            return -FDT_ERR_BADVALUE;
        }
        if (itb_is_zsb_node(name)) {
            *zsb_addr = (uint32_t)dst;
            zsb_found = true;
        }
        loaded++;
    }

    if (loaded == 0) {
        printk("itb: no image loaded\n");
        return -FDT_ERR_NOTFOUND;
    }
    if (!zsb_found) {
        printk("itb: no zsb image (node name must start with \"zsb\")\n");
        return -FDT_ERR_NOTFOUND;
    }

    return loaded;
}

void boot_c908(void)
{
    int loaded;
    uint32_t zsb_addr = 0;

    // 3. 解析 ITB（flash 0x20000），验 configuration 签名，再把
    //    opensbi/u-boot.dtb/zsb/u-boot-nodtb 搬到各自 load 地址；
    //    搬运过程中计算 SM3/SHA-384 并与各 image 的 hash-N 比对。
    //    Linux Image/busybox 由 U-Boot 自己从 flash 加载。
    printk("step3 itb parse+verify @0x%x\n",
           (uint32_t)(ITB_FLASH_OFFSET + g_boot_media_env.base_offset));
    loaded = itb_load_images(&zsb_addr);
    if (loaded < 0) {
        printk("itb load/verify failed (%d), c908 not released\n", loaded);
        return;
    }
    printk("itb: %d images loaded, zsb 0x%x\n", loaded, zsb_addr);

    // 4. 校验已并入 itb_load_images()：secure_mode=1 且有公钥时校验
    //    configuration 签名和 image hash，否则跳过
    printk("step4 verify handled in itb_load_images()\n");


    // 5. 释放C908复位；启动地址取 ITB 里 zsb 节点的 load；
    //    4个核的复位要一起释放，启动地址一样
    CPU0_SYS_CFG -> CPU_SYS_SOFT_CORE0_RVBA_L = zsb_addr;
    CPU0_SYS_CFG -> CPU_SYS_SOFT_CORE1_RVBA_L = zsb_addr;
    CPU0_SYS_CFG -> CPU_SYS_SOFT_CORE2_RVBA_L = zsb_addr;
    CPU0_SYS_CFG -> CPU_SYS_SOFT_CORE3_RVBA_L = zsb_addr;

    CPU0_SYS_CFG -> CPU_SYS_SOFT_APB_BASE_L = 0x0;
    CPU0_SYS_CFG -> CPU_SYS_SOFT_APB_BASE_H = 0x40;

    CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_PLL_CPU_CLK_TOP_RST_N_REG0 =  CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_PLL_CPU_CLK_TOP_RST_N_REG0 | (0x1 << 0);
    printk("C908 BOOT: axi_rst/culster rst release\n");  

    //PIC clk  400Mhz
    REG_FIELD_WR(CPU0_SYS_CFG -> CPU1_SYS_PIC_CLK_REG0, CPU0_SYS_CPU1_SYS_PIC_CLK_REG0, 0x1);
    //PIC rst_n
    CPU0_SYS_CFG -> CPU1_SYS_CRG_PIC_CLK_TOP_RST_N_REG0 = CPU0_SYS_CFG -> CPU1_SYS_CRG_PIC_CLK_TOP_RST_N_REG0 | (0x1 << 0);
    printk("C908 BOOT: pic rst_n release\n");  

    /** SETP5: <devif_rst_b> release */
    //devif clk: this clk is cpu1_sys apb_clk
    REG_FIELD_WR(CPU0_SYS_CFG -> CPU1_SYS_CFG_REG3 ,CPU1_CFG_C908_CACHE_APB_CLK_CLK_CG0_18, 0x1);

    CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_APB_CLK_TOP_RST_N_REG0 = CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_APB_CLK_TOP_RST_N_REG0 | (0x1 << 18);
    printk("C908 BOOT: devif rst_n release\n");

    CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0  = CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0 | (0x1 << 0);
    printk("C908 BOOT: pad rst_n release\n");

    CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0  = CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0 | (0x1 << 1) | (0x1 << 2) | (0x1 << 3) | (0x1 << 4);
    printk("C908 BOOT: core0~3 rst_n release\n");
}

static void c908_notify_rst_isr()
{
    uint32_t token = 1;
    printk("[irq] C908 关 notif 中断\n");
    CPU1_SYS_CFG -> CPU_SOFT1_C908_INTR = CPU1_SYS_CPU_SOFT1_C908_INTR_POS;
    printk("e906复位c908\n");
    CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_PLL_CPU_CLK_TOP_RST_N_REG0_CLR = 0x1;
    //PIC rst_n	
    CPU0_SYS_CFG -> CPU1_SYS_CRG_PIC_CLK_TOP_RST_N_REG0_CLR = 0x1;
    //devif_rst_n
    CPU0_SYS_CFG -> CPU1_SYS_CRG_CPU1_SYS_APB_CLK_TOP_RST_N_REG0_CLR = (0x1 << 18);
    //PAD RST + CORE0~3 RST_N（与 boot_c908 释放时的 |= 0x1f 对称，4 个核都要拉低复位）
    CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0_CLR  = 0x1f;
    (void)k_msgq_put(&rst_notify_msgq, &token, K_NO_WAIT);
}

static void c908_rst_irq_config(void)
{
    IRQ_CONNECT(CPU_SOFT1_C908_IRQn, 3, c908_notify_rst_isr, NULL, 0);
    irq_enable(CPU_SOFT1_C908_IRQn);
}

int main(void)
{
    uint32_t token;
    HAL_IWDG_DeInit(IWDT0);

    c908_rst_irq_config();
    /* 1. PLL 1G时钟 SRAM 400M*/
    printk("step1 pll clk cfg\n");
    // pll_clk_cfg();  //fpga 不生效

    // ddr选择600M时钟
    DDR_SYS_CFG->CLK_DDRMC_CLK_DEGLITCH_SW4_REG      = 0x2;
    DDR_SYS_CFG->CLK_DDRMC_D2_CLK_DEGLITCH_SW4_REG   = 0x2;
    DDR_SYS_CFG->CLK_DDRMC_REF_CLK_DEGLITCH_SW2_REG  = 0x2;
    // DDRPHY
    DDR_SYS_CFG->CLK_DDRPHY_1X_IN_CLK_DEGLITCH_SW4_REG = 0x2;

    DDR_SYS_CFG->CLK_DDRMC_CLK_CG0_REG        = 0x1;
    DDR_SYS_CFG->CLK_DDRMC_D2_CLK_CG0_REG     = 0x1;
    DDR_SYS_CFG->CLK_DDRMC_REF_CLK_CG0_REG    = 0x1;
    DDR_SYS_CFG->CLK_DDRPHY_1X_IN_CLK_CG0_REG = 0x1;

    // 开 DDR 时钟
    REG_FIELD_WR(CPU1_SYS_CFG -> DDR_SYS_CFG_REG1, DDR_SYS_APB_CLK_CLK_CG0_0, 0x1);
    REG_FIELD_WR(CPU1_SYS_CFG -> DDR_SYS_CFG_REG1, DDR_SYS_DDRPHY_PCLK_CLK_CG0_1, 0x1);
    REG_FIELD_WR(CPU1_SYS_CFG -> DDR_SYS_CFG_REG1, DDR_SYS_DDR_CFG_CLK_CLK_CG0_2, 0x1);
    REG_FIELD_WR(CPU1_SYS_CFG -> DDR_SYS_CFG_REG2, DDR_SYS_AXI_CLK_CLK_CG0_0, 0x1);
    REG_FIELD_WR(CPU1_SYS_CFG -> DDR_SYS_CFG_REG2, DDR_SYS_AXI_DMC_CLK_CLK_CG0_1, 0x1);

    // 开 DMA0 时钟（ITB 搬运）
    REG_FIELD_WR(CPU0_SYS_CFG -> CPU0_SYS_CFG_REG1, CPU0_SYS_DMA0_AHB_CLK_CLK_CG0_1, 0x1);
    //2. 初始化和训练
    printk("step2 ddr init\n");
    sdram_init();
    // fpga_ddr_init();

    token = 1;
    k_msgq_put(&rst_notify_msgq, &token, K_NO_WAIT);
    while (1) {
        printk("=== wait rst token ===\n");
        k_msgq_get(&rst_notify_msgq, &token, K_FOREVER);
        boot_c908();
        printk("boot done, back to wait\n");
    }
}