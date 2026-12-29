#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/version.h>
#include <zephyr/irq.h>
#include <zephyr/cache.h>
#include "reg_top_dig.h"
#include "reg_cpu0_sys.h"
#include "reg_cpu1_sys.h"
#include "reg_pipe_sys.h"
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
#include "reg_sysc_awo.h"
#include "reg_ana_periph_sys.h"
#include "pcie.h"
#include "usb.h"
#include "main_msg.h"
#include "dp.h"

/* reg_ana_periph_sys.h 未提供 CFG 指针宏，与 soc_clk.c 保持一致本地定义 */
#ifndef ANA_PERIPH_SYS_CFG
#define ANA_PERIPH_SYS_CFG ((reg_ana_periph_sys_t *)(REG_TOP_SYS_CFG1_ANA_PERIPH_BASE))
#endif
/*
 * C908 启动镜像包（FIT/ITB），放在 flash 128 KiB 处，由外部工具烧录，
 * e906 只负责解析并把各 image 搬到 load 地址。
 *
 * ITB 内包含（每个 image 节点必须带 load 属性）：
 *   gop          -> 0xc4000000   （LinkedsemiGopDxe.rom，PCIe EP 的 option ROM）
 *   opensbi      -> 0xc4100000   （zsb jump.c: _load_start - 0x3F8000）
 *   u-boot.dtb   -> 0xc4400000   （zsb jump.c: _load_start - 0xF8000）
 *   zsb          -> 0xc44f8000   （节点名须以 "zsb" 开头，e906 用它作为 C908 复位向量）
 *   u-boot-nodtb -> 0xc4500000   （U-Boot CONFIG_TEXT_BASE）
 *
 * ITB 必须用 mkimage -E（数据放在 FIT 结构之外，不加 -B）生成：元数据约 2.4KB，
 * 直接读进 SRAM 解析；不带 -E 的内联数据 ITB 元数据会超过 SRAM 缓冲区，直接报错。
 */
#define ITB_FLASH_OFFSET    (0x20000U - 0x3000U)     /* 128 KiB，e906 固件之前 */
#define ITB_META_BUF_SIZE   0xC00U       /* 3KB：签名后的 FIT 元数据约 0x968 */
#define ITB_MAX_SIZE        0x01000000U  /* 16 MiB 合理性上限 */
/* 双缓冲暂存区：0x00610000 起的 64KB，两块各 32KB
   （0x600000-0x608000 是 ROM 的 RAM/SHARE，不能覆盖） */
#define ITB_STAGE_ADDR       0x00610000U
#define ITB_STAGE_BLOCK_SIZE 0x8000U

/* C908 零级启动 feature.c: setup_boot_flag() 从 zsb 镜像
 * _load_start + 0x8000 - 0x100（即 zsb 基址 + 0x7F00）读取 boot_flag：
 * bit2 (FLAG_XTINSTEE) 置位时打开 MXSTATUS.XTINSTEE。须在释放复位前写入。 */
#define ZSB_BOOT_FLAG_OFFSET 0x7f00U
#define FLAG_XTINSTEE        0x4U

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
extern void (*ssi_read_init)(reg_axi_ssi_t *reg);
extern void (*ssi_read_deinit)(reg_axi_ssi_t *reg);
extern void (*ssi_read_async)(reg_axi_ssi_t *reg, uint8_t slave_select, uint32_t offset, void *data, uint16_t length_minus_1);

extern void sdram_init();

K_MSGQ_DEFINE(main_msgq, sizeof(struct main_msg), 8, 4);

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
static uint8_t itb_meta[ITB_META_BUF_SIZE] __aligned(CONFIG_DCACHE_LINE_SIZE) __noinit;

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
    ssi_read_async(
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
 * 异步 DMA：直接配置 CPU0 AHB 上的 DMA0（DW AHB DMAC，即 dmacv3）做 M2M
 * 拷贝，不链接 dmacv3 HAL。32 位传输时 BLOCK_TS 的位宽由 RTL 的
 * DMAH_CHx_MAX_BLK_SIZE 决定，本实例是 11 位（最多 2047 项 = 8188 B），
 * 一个 32 KiB 的 staging 块需要拆成多个 block。
 *
 * 多块传输按 databook（DW_ahb_dmac）：
 *   - LLPx.LOC != 0 且 CTL.LLP_SRC_EN/LLP_DST_EN = 1 时启用链式；
 *   - LLPx 指向第一个 LLI，硬件在每块开始前从 LLI 取 SAR/DAR/LLP/CTL，
 *     覆盖通道寄存器，所以第一块也在 LLI 里（从 +0 开始）；
 *   - 最后一个 LLI 的 LLP=0、LLP 位清零，链结束；
 *   - 通道寄存器里的 SAR/DAR/CTL[1] 只在单块模式（LLPx=0）使用。
 * itb_dma_wait() 只等整条链完成（TFR 在最后一个 block 后置位）。
 * 目的地址按 4 字节向上取整，和 quad read 的约定一致。
 */
#define ITB_DMA_CH            0U
#define ITB_DMA_MAX_ITEMS     2047U     /* 本 RTL BLOCK_TS 为 11 位 */
#define ITB_DMA_BLOCK_BYTES   (ITB_DMA_MAX_ITEMS * 4U)
#define ITB_DMA_MAX_BLOCKS    ((ITB_STAGE_BLOCK_SIZE + ITB_DMA_BLOCK_BYTES - 1U) / \
                               ITB_DMA_BLOCK_BYTES)
/* CTL0：M2M、32 位、地址自增、1 项突发（与 HAL 的 M2M 默认一致）；
 * 多块模式还要带 LLP 位，databook 要求 LLPx.LOC != 0 且
 * LLP_SRC_EN/LLP_DST_EN 为高才启用链式 */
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

/*
 * 多块模式下的全部块描述符（包括第一块）。LLPx 指向 chain[0]，由硬件
 * 依次取用；LLP 低 2 位是 LMS，要求 4 字节对齐。单块模式不使用本数组。
 */
static struct itb_dma_lli itb_dma_chain[ITB_DMA_MAX_BLOCKS] __aligned(CONFIG_DCACHE_LINE_SIZE);

/*
 * 单块模式：items 为块大小（32 位项数），llp=0，通道寄存器描述唯一块。
 * 多块模式：llp=&itb_dma_chain[0]，CTL0 带 LLP 位；硬件会先从 LLPx 取
 * 第一个 LLI 并覆盖 SAR/DAR/CTL，这里的 src/dst/items 只是占位。
 */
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
    uint32_t off = 0;
    uint32_t i = 0;

    size = (size + 3U) & ~3U;
    if (size == 0U) {
        return;
    }

    /* 单块：LLPx=0，通道寄存器就是这一块的描述符 */
    if (size <= ITB_DMA_BLOCK_BYTES) {
        itb_dma_start(src, dst, size / 4U, 0U);
        return;
    }

    /* 多块：第一块也放进 LLI；LLPx 指向 chain[0]，从 src/dst+0 开始 */
    while (off < size) {
        uint32_t n = MIN(size - off, ITB_DMA_BLOCK_BYTES);
        bool more = (off + n) < size;

        itb_dma_chain[i].sar = (uint32_t)(uintptr_t)(s + off);
        itb_dma_chain[i].dar = (uint32_t)(uintptr_t)(d + off);
        itb_dma_chain[i].llp = more ?
            (uint32_t)(uintptr_t)&itb_dma_chain[i + 1] : 0U;
        itb_dma_chain[i].ctl = ITB_DMA_CTL0 |
            (more ? ITB_DMA_LLP_BITS : 0U);
        itb_dma_chain[i].ctl_hi = n / 4U;
        itb_dma_chain[i].sstat = 0U;
        itb_dma_chain[i].dstat = 0U;
        off += n;
        i++;
    }

    sys_cache_data_flush_range((unsigned long *)itb_dma_chain,
                               sizeof(itb_dma_chain));

    /* 通道 SAR/DAR/CTL 会在取 LLP(0) 时被第一个 LLI 覆盖；这里仍传
     * 第一块的值，保证单块/多块模式下的初始化一致。 */
    itb_dma_start(src, dst, ITB_DMA_BLOCK_BYTES / 4U,
                  (uint32_t)(uintptr_t)&itb_dma_chain[0]);
}

/* 等待已发起的异步 DMA 全部完成 */
static void itb_dma_wait(void)
{
    reg_dmac_t *dma = (reg_dmac_t *)(uintptr_t)REG_DMA0_BASE;

    /* DW AHB DMAC 的 TFR 在整条 LLI 链完成后置位 */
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

    sys_cache_data_invd_range(itb_stage_block(0), ITB_STAGE_BLOCK_SIZE);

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

static void cpu1_mem_ema_cfg(void)
{
    CPU1_SYS_CFG->CORE0_EMA0 = 0x12492492U;
    CPU1_SYS_CFG->CORE0_EMA1 = 0x12492492U;
    CPU1_SYS_CFG->CORE0_EMA2 = 0x492U;
    CPU1_SYS_CFG->CORE1_EMA0 = 0x12492492U;
    CPU1_SYS_CFG->CORE1_EMA1 = 0x12492492U;
    CPU1_SYS_CFG->CORE1_EMA2 = 0x492U;
    CPU1_SYS_CFG->CORE2_EMA0 = 0x12492492U;
    CPU1_SYS_CFG->CORE2_EMA1 = 0x12492492U;
    CPU1_SYS_CFG->CORE2_EMA2 = 0x492U;
    CPU1_SYS_CFG->CORE3_EMA0 = 0x12492492U;
    CPU1_SYS_CFG->CORE3_EMA1 = 0x12492492U;
    CPU1_SYS_CFG->CORE3_EMA2 = 0x492U;
}

static bool cpu1_pll_src_is_1g(void)
{
    enum { CPU1_PLL_SRC_1G = 3 };

    return REG_FIELD_RD(CPU0_SYS_CFG->CPU1_SYS_CFG_REG2,
                        CPU1_SYS_PLL_CPU_CLK_CLK_DEGLITCH_SW4) ==
           (1U << (CPU1_PLL_SRC_1G - 1U));
}

static void cpu1_ip_clk_source_cfg(void)
{
    CPU1_SYS_CFG->PCIE2_PCLK_CLK_DEGLITCH_SW2_REG = 0x12;
    CPU1_SYS_CFG->WDT1_LRC_CLK_CLK_DEGLITCH_SW2_REG = 0x12;
    CPU1_SYS_CFG->WDT7_LRC_CLK_CLK_DEGLITCH_SW2_REG = 0x12;
    CPU1_SYS_CFG->CLK_SGETH0_TX_CLK_DEGLITCH_SW3_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_RX_CLK_DEGLITCH_SW3_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_125_TX_CLK_DEGLITCH_SW3_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_125_RX_CLK_DEGLITCH_SW3_REG = 0x2;
    CPU1_SYS_CFG->FWSPI_SSI_CLK_CLK_DEGLITCH_SW3_REG = 0x4;
    CPU1_SYS_CFG->SPI0_SSI_CLK_CLK_DEGLITCH_SW3_REG = 0x4;
    CPU1_SYS_CFG->SPI1_SSI_CLK_CLK_DEGLITCH_SW3_REG = 0x4;
    CPU1_SYS_CFG->SPI2_SSI_CLK_CLK_DEGLITCH_SW3_REG = 0x4;
    CPU1_SYS_CFG->PCIE2_AUXCLK_CLK_DEGLITCH_SW4_REG = 0x1;
    CPU1_SYS_CFG->CLK_SGETH0_TX_CLK_DIV0_DIV6_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_RX_CLK_DIV0_DIV6_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_125_TX_CLK_DIV0_DIV6_REG = 0x2;
    CPU1_SYS_CFG->CLK_SGETH0_125_RX_CLK_DIV0_DIV6_REG = 0x2;
}

static void cpu1_ip_clk_gate_cfg(void)
{
    CPU1_SYS_CFG->CLK_SGETH0_TX_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->CLK_SGETH0_RX_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->CLK_SGETH0_125_TX_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->CLK_SGETH0_125_RX_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->PCIE2_PCLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->PCIE2_AUXCLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->WDT1_LRC_CLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->FWSPI_SSI_CLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->SPI0_SSI_CLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->SPI1_SSI_CLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->SPI2_SSI_CLK_CLK_CG0_REG = 0x1;
    CPU1_SYS_CFG->WDT7_LRC_CLK_CLK_CG0_REG = 0x1;
}

static void cpu1_adjust_bus_enable(void)
{
    CPU1_SYS_CFG->CPU1_SYS_ADJUST_BUS_EN =
        CPU1_SYS_ADJUST_ADB400_SLV_CPU_M16_DDR_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_SLV_CPU_DDR_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_SLV_CPU_PIPE_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_SLV_CPU_PERIPH_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_SLV_CPU_ANA_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_MST_PIPE_CPU_EN_MASK |
        CPU1_SYS_ADJUST_ADB400_MST_PERIPH_CPU_EN_MASK |
        CPU1_SYS_ADJUST_CPU0_CPU1_H2X_AXI_EN_MASK |
        CPU1_SYS_ADJUST_CPU1_CPU0_X2H_AXI_EN_MASK;
}

static void cpu1_x2h_adjust_axi_enable(void)
{
    MODIFY_REG(CPU1_SYS_CFG->X2H_ADJUST_AXI_EN,
               CPU1_SYS_X2H_ADJUST_AXI_EN_MASK,
               CPU1_SYS_X2H_ADJUST_AXI_EN_MASK);
}

static void cpu1_h2x_adjust_axi_enable(void)
{
    MODIFY_REG(CPU1_SYS_CFG->H2X_ADJUST_AXI_EN,
               CPU1_SYS_H2X_ADJUST_AXI_EN_MASK,
               CPU1_SYS_H2X_ADJUST_AXI_EN_MASK);
}

static void spi_ss_in_init(void)
{
    /*
     * Override the SSI master core's SS_IN_N input in CPU1_SYS_CFG.
     * A low SS_IN_N is treated as master contention and transfers never
     * start, so select the software value 1 (deasserted, hardware CS) for
     * all controllers.  SPI2 has an extra mux: SOFT_SPI2_SS_IN_SEL bit2
     * must select SOFT_SPI2_SS_IN_N instead of the pad.
     */
    CPU1_SYS_CFG->SOFT_FWSPI_SS_IN_N |= 1u;
    CPU1_SYS_CFG->SOFT_SPI0_SS_IN_N |= 1u;
    CPU1_SYS_CFG->SOFT_SPI1_SS_IN_N |= 1u;
    CPU1_SYS_CFG->SOFT_SPI2_SS_IN_N |= 1u;
    CPU1_SYS_CFG->SOFT_SPI2_SS_IN_SEL |= 0x4u;
}

static void cpu1_sys_cfg_init(void)
{
    if (cpu1_pll_src_is_1g()) {
        cpu1_mem_ema_cfg();
    }
    cpu1_ip_clk_source_cfg();
    cpu1_ip_clk_gate_cfg();
    cpu1_adjust_bus_enable();
    cpu1_x2h_adjust_axi_enable();
    cpu1_h2x_adjust_axi_enable();
    spi_ss_in_init();
}

void boot_c908(void)
{
    int loaded;
    uint32_t zsb_addr = 0;
    cpu1_sys_cfg_init();

    ssi_read_init((reg_axi_ssi_t *)(uintptr_t)g_boot_media_env.reg);
    // 3. 解析 ITB（flash 0x20000），验 configuration 签名，再把
    //    opensbi/u-boot.dtb/zsb/u-boot-nodtb 搬到各自 load 地址；
    //    搬运过程中计算 SM3/SHA-384 并与各 image 的 hash-N 比对。
    //    Linux Image/busybox 由 U-Boot 自己从 flash 加载。
    printk("itb parse+verify @0x%x\n",
           (uint32_t)(ITB_FLASH_OFFSET + g_boot_media_env.base_offset));
    loaded = itb_load_images(&zsb_addr);
    if (loaded < 0) {
        printk("itb load/verify failed (%d), c908 not released\n", loaded);
        return;
    }
    ssi_read_deinit((reg_axi_ssi_t *)(uintptr_t)g_boot_media_env.reg);

    printk("itb: %d images loaded, zsb 0x%x\n", loaded, zsb_addr);

    // 释放复位前写 zsb 的 boot_flag：setup_boot_flag() 据此打开
    // MXSTATUS.XTINSTEE。e906 D-cache 已打开，写完 clean cache line，
    // 保证 C908 复位后从 DDR 读到。
    *(volatile uint32_t *)(uintptr_t)(zsb_addr + ZSB_BOOT_FLAG_OFFSET) =
        FLAG_XTINSTEE;
    sys_cache_data_flush_range(
        (void *)(uintptr_t)(zsb_addr + ZSB_BOOT_FLAG_OFFSET),
        sizeof(uint32_t));
    printk("zsb boot_flag = 0x%x @0x%x\n", FLAG_XTINSTEE,
           zsb_addr + ZSB_BOOT_FLAG_OFFSET);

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
    REG_FIELD_WR(CPU0_SYS_CFG -> CPU1_SYS_PIC_CLK_REG0, CPU0_SYS_CPU1_SYS_PIC_CLK_DEGLITCH_SW2, 0x2);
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

    /* 放核前仅将 L2MCR 的 NCWN[28:24] 设为 3，保留 NCRN 原值。 */
    sys_write32((sys_read32(REG_CPU1_CACHE_BASE + 0x10U) & ~0x1F000000U) | (3U << 24), REG_CPU1_CACHE_BASE + 0x10U);

    CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0  = CPU0_SYS_CFG -> IP_SOFT_RST_N_REG0 | (0x1 << 1) | (0x1 << 2) | (0x1 << 3) | (0x1 << 4);
    printk("C908 BOOT: core0~3 rst_n release\n");
}

static void cpu1_sys_rst_isr()
{
    struct main_msg msg = {
        .type = MAIN_MSG_RST_C908,
    };
    // 清中断
    CPU0_SYS_CFG->CPU1_SYS_RST_INTR_CLR = CPU0_SYS_CPU1_SYS_RST_INTR_CLR_MASK;
    // 恢复cpu0控制cpu1_sys相关clk
    CPU0_SYS_CFG->CPU1_SYS_CRG_CPU1_SYS_PLL_CPU_CLK_TOP_RST_N_REG0_CLR = 0x1;
    REG_FIELD_WR(CPU0_SYS_CFG->CPU1_SYS_PIC_CLK_REG0, CPU0_SYS_CPU1_SYS_PIC_CLK_REG0, 0x0);
    CPU0_SYS_CFG->CPU1_SYS_CRG_PIC_CLK_TOP_RST_N_REG0_CLR = 0x1;
    CPU0_SYS_CFG->CPU1_SYS_CRG_CPU1_SYS_APB_CLK_TOP_RST_N_REG0_CLR = (0x1 << 18);
    /* 默认 0x10000003（bit29 CG0_18 = 0） */
    CPU0_SYS_CFG->CPU1_SYS_CFG_REG3 = 0x10000003;
    // 释放 cpu1_sys 软复位
    CPU0_SYS_CFG->IP_SOFT_RST_N_REG0_CLR = 0x1f;

    k_busy_wait(1000);
    // 释放 cpu1_sys 之前不能使用uart12(uart12依赖cpu1_sys正常工作)
    CPU0_SYS_CFG->SYS_SOFT_RST_N = 0x7F;
    // 保证cpu1_sys 复位成功
    while(!(CPU0_SYS_CFG -> CPU1_SYS_RST_N_FLAG));

    printk("退出 cpu1 sys reset 中断处理函数\n");
    (void)k_msgq_put(&main_msgq, &msg, K_NO_WAIT);
}

static void cpu1_sys_rst_irq_config(void)
{
    IRQ_CONNECT(CPU_CPU1_SYS_RST_INTR_IRQn, 3, cpu1_sys_rst_isr, NULL, 0);
    CPU0_SYS_CFG->CPU1_SYS_RST_INTR_MASK = CPU0_SYS_CPU1_SYS_RST_INTR_MASK_MASK;
    irq_enable(CPU_CPU1_SYS_RST_INTR_IRQn);
}

/*
 * VGA(VP0) 初始化，对应以下 devmem 序列：
 *   0xa0003030  PAD CFG VS/HS：FUNC1_QRST_EN |= 0xc00000（读改写，bit22/23）
 *   0xa0010058  VDAC_REG = 0xd0（打开 VDAC）
 * 注：0x90928028/34/40（VP0 INT/VDAC/OUT CLK DEGLITCH）已由 boot_ram 的
 *     soc_clk 在 soc_clk_bringup_lock() 中配置（0x12），此处不再重复配置。
 */
static void vga_init(uint8_t vpn)
{
    /* PAD CFG VS HS：FUNC1 QRST 组（0xa0003030 = IO_FUNC1_EN[4]），读改写 */
    SYSC_AWO_CFG->IO_FUNC1_EN[4] |= 0xc00000;
    //SELECT MODE
    MODIFY_REG(PIPE_SYS_CFG->VPN_SEL, PIPE_SYS_VPN_VDAC_SEL_MASK | PIPE_SYS_VPN_SYNC_SEL_MASK, 
        vpn<<PIPE_SYS_VPN_VDAC_SEL_POS | vpn<<PIPE_SYS_VPN_SYNC_SEL_POS);
    /* 打开 VDAC：VDAC_REG0 = 0xd0 */
    ANA_PERIPH_SYS_CFG->VDAC_REG = 0xd0;
}

/*
 * DP HPD uses GPIO DD0. AABBCCDD is the seventh IO group:
 * DD0 is bit24; select FUNC1 and enable the digital input.
 */
static void dp_hpd_init(void)
{
    /* Board-level DP signal/connector controls from the verified EVB setup. */
    MODIFY_REG(SYSC_AWO_CFG->IO_VAL[6], 1u << 23, 0u);
    MODIFY_REG(SYSC_AWO_CFG->OE[6], 1u << 23, 1u << 23);
    MODIFY_REG(SYSC_AWO_CFG->GPEYZ_AE, 1u << 20, 0u);
    MODIFY_REG(SYSC_AWO_CFG->GPJTAGMS_O, 1u << 9, 1u << 9);
    MODIFY_REG(SYSC_AWO_CFG->GPJTAGMS_OE, 1u << 9, 1u << 9);

    MODIFY_REG(SYSC_AWO_CFG->IE[7], 1u << 24, 1u << 24);
    MODIFY_REG(SYSC_AWO_CFG->IO_FUNC1_EN[7], 1u << 24, 1u << 24);
}

#define DP_HPD_DEBOUNCE_MS 300
#define DP_LINK_RETRY_MS   300
#define DP_LINK_MAX_TRIES  5

static bool dp_link_up;
static uint8_t dp_link_tries;

static void dp_hpd_debounce_expiry(struct k_timer *timer)
{
    struct main_msg msg;

    (void)timer;
    msg.type = MAIN_MSG_DP_HPD;
    msg.param.dp_hpd.connected = dp_hpd_present() > 0;
    (void)k_msgq_put(&main_msgq, &msg, K_NO_WAIT);
}

K_TIMER_DEFINE(dp_hpd_debounce_timer, dp_hpd_debounce_expiry, NULL);

static void dp_hpd_debounce_restart(void)
{
    k_timer_stop(&dp_hpd_debounce_timer);
    k_timer_start(&dp_hpd_debounce_timer, K_MSEC(DP_HPD_DEBOUNCE_MS),
                  K_NO_WAIT);
}

static void dp_link_retry_expiry(struct k_timer *timer)
{
    struct main_msg msg = {
        .type = MAIN_MSG_DP_TRAIN_RETRY,
    };

    (void)timer;
    (void)k_msgq_put(&main_msgq, &msg, K_NO_WAIT);
}

K_TIMER_DEFINE(dp_link_retry_timer, dp_link_retry_expiry, NULL);

static void dp_link_try_start(void)
{
    int link_ret;

    if (!dp_hpd_present()) {
        dp_link_tries = 0;
        printk("DP HPD disappeared before training\n");
        return;
    }

    link_ret = dp_link_start();
    printk("dp link start try=%u ret=%d\n", dp_link_tries, link_ret);
    if (link_ret == 0) {
        dp_link_up = true;
        dp_link_tries = 0;
        return;
    }

    dp_link_up = false;
    dp_link_tries++;
    if (dp_link_tries < DP_LINK_MAX_TRIES) {
        k_timer_stop(&dp_link_retry_timer);
        k_timer_start(&dp_link_retry_timer, K_MSEC(DP_LINK_RETRY_MS),
                      K_NO_WAIT);
    } else {
        dp_link_tries = 0;
        printk("DP link start failed after retries\n");
    }
}

static void dp_hpd_irq_handler(void)
{
    int connected = dp_hpd_event_ack();

    if (connected < 0)
        return;

    dp_hpd_debounce_restart();
}

static void dp_hpd_irq_config(void)
{
    IRQ_CONNECT(PIPE_DPTX_IRQn, 3, dp_hpd_irq_handler, NULL, 0);
    irq_enable(PIPE_DPTX_IRQn);
}

/*
 * 每个 I3C IO 的驱动能力由 4 个 bit 组成（分别对应 IO_DS0~IO_DS3 寄存器，
 * bit0~bit3），理论共 16 档。默认 0x2 = bit1（IO_DS1）置位，即上板验证过的 DS1。
 */
#define I3C_IO_DS_LEVEL    0x2U

/*
 * 所有 I3C IO（GPIOI/J/K/L，bank 2 全部 32 个 pin 承载 I3C0..15 的 SCL/SDA）
 * 驱动能力统一按 ds 的 4 个 bit 配置：bit0->IO_DS0、bit1->IO_DS1、
 * bit2->IO_DS2、bit3->IO_DS3（取值 0~15）。
 * 默认对整组 GPIO 的驱动能力统一修改；这些 IO 不用于 I3C 功能时不改变
 * pinmux/功能选择，仅调整驱动档位，不会产生影响。
 */
static void i3c_io_ds_init(uint32_t ds)
{
    ds &= 0xFU;
    SYSC_AWO_CFG->IO_DS0[2] = (ds & 0x1U) ? 0xffffffffU : 0;
    SYSC_AWO_CFG->IO_DS1[2] = (ds & 0x2U) ? 0xffffffffU : 0;
    SYSC_AWO_CFG->IO_DS2[2] = (ds & 0x4U) ? 0xffffffffU : 0;
    SYSC_AWO_CFG->IO_DS3[2] = (ds & 0x8U) ? 0xffffffffU : 0;
}


#define ESPI0_GPM_ALL_MASK    0xFFU   /* GPM0..7: D0..3, CLK, CS#, ALERT#, RST# */
#define ESPI0_GPM_PULLUP_MASK 0xEFU   /* pull-up all except GPM4 (CLK) */
static void espi0_pinmux_init(void)
{
	/* Temporary pinmux until lsraptor Zephyr pinctrl driver is available */
	SYSC_AWO_CFG->FUNC0_MNOP_EN &= ~ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IO_FUNC2_EN[3] &= ~ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IO_FUNC3_EN[3] &= ~ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IO_FUNC1_EN[3] |= ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IE[3] |= ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IO_SCHMITT_TRIG[3] |= ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->IO_PULL_DOWN[3] &= ~ESPI0_GPM_ALL_MASK;
	SYSC_AWO_CFG->GPM_DD_PU[0] =
		(SYSC_AWO_CFG->GPM_DD_PU[0] & ~ESPI0_GPM_ALL_MASK) | ESPI0_GPM_PULLUP_MASK;
}

#define PECI0_GPCC0_MASK 0x00010000U
static void peci0_pinmux_init(void)
{
	/* Enable the GPCC0 input receiver before selecting PECI0 on AD24. */
	SYSC_AWO_CFG->IE[7] |= PECI0_GPCC0_MASK;
	SYSC_AWO_CFG->IO_FUNC1_EN[7] |= PECI0_GPCC0_MASK;
}

#define ADC_PINMUX_MASK 0x000FFFFFU
static void adc_pinmux_init(void)
{
	/* Route GPY0..7, GPZ0..7 and GPAIO0..3 to ADC, preserving GPAIO4..7 and VBG. */
	SYSC_AWO_CFG->GPEYZ_AE |= ADC_PINMUX_MASK;
}

#define SGPIO_MUX_SEL_REG      0xa00032c8U
#define SGPIO1_MST11_SELECT   (1U << 30)
#define SGPIO0_GPAA_PINS      0x1bU       /* GPAA0/1/3/4 */
#define SGPIO0_GPAA_DATA      0x18U       /* GPAA3/4 */
#define SGPIO1_GPAA_CLK_LOAD  0x60U       /* GPAA5/6 */
#define SGPIO1_GPH_DATA       0x0c000000U /* GPH2/3 in the EFGH group */

static void sgpio_pinmux_init(void)
{
	/* Route SGPIO1 to the EVB J63 pads before enabling their muxes. */
	sys_write32(sys_read32(SGPIO_MUX_SEL_REG) & ~SGPIO1_MST11_SELECT,
		    SGPIO_MUX_SEL_REG);

	/* The master needs the DOUT receiver for READ_DATA as well as DIN. */
	SYSC_AWO_CFG->IE[7] |= SGPIO0_GPAA_DATA;
	SYSC_AWO_CFG->IE[1] |= SGPIO1_GPH_DATA;

	/* Select FUNC1 for J62 and the non-RGMII J63 route. */
	SYSC_AWO_CFG->IO_FUNC1_EN[7] |= SGPIO0_GPAA_PINS | SGPIO1_GPAA_CLK_LOAD;
	SYSC_AWO_CFG->IO_FUNC1_EN[1] |= SGPIO1_GPH_DATA;
}

static void sram_ecc_isr_report(const char *name, uint32_t error,
                                volatile uint32_t *intr_clr, uint32_t clr_mask,
                                volatile uint32_t *intr_raw,
                                volatile uint32_t *error_addr,
                                volatile uint32_t *addr_clr,
                                uint32_t addr_clr_mask)
{
    uint32_t raw = *intr_raw;
    uint32_t addr = *error_addr;

    printk("%s ECC error%u: raw=0x%08x addr=0x%08x\n",
           name, error, raw, addr);
    *intr_clr = clr_mask;
    *addr_clr = addr_clr_mask;
}

static void cpu_sram0_error1_isr(void)
{
    sram_ecc_isr_report("SRAM0", 1U,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_INTR_CLR,
                        (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR1_INTR_CLR_MASK,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_INTR_RAW,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_ADDR,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_ADDR_CLR,
                        (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR1_ADDR_CLR_MASK);
}

static void cpu_sram0_error2_isr(void)
{
    sram_ecc_isr_report("SRAM0", 2U,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_INTR_CLR,
                        (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR2_INTR_CLR_MASK,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_INTR_RAW,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_ADDR,
                        &CPU0_SYS_CFG->SRAM0_ECC_ERROR_ADDR_CLR,
                        (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR2_ADDR_CLR_MASK);
}

static void cpu_sram2_error1_isr(void)
{
    sram_ecc_isr_report("SRAM2", 1U,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_INTR_CLR,
                        (uint32_t)CPU0_SYS_SRAM2_MEM_ERROR1_INTR_CLR_MASK,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_INTR_RAW,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_ADDR,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_ADDR_CLR,
                        (uint32_t)CPU0_SYS_SRAM2_MEM_ERROR1_ADDR_CLR_MASK);
}

static void cpu_sram2_error2_isr(void)
{
    sram_ecc_isr_report("SRAM2", 2U,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_INTR_CLR,
                        (uint32_t)CPU0_SYS_SRAM2_MEM_ERROR2_INTR_CLR_MASK,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_INTR_RAW,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_ADDR,
                        &CPU0_SYS_CFG->SRAM2_ECC_ERROR_ADDR_CLR,
                        (uint32_t)CPU0_SYS_SRAM2_MEM_ERROR2_ADDR_CLR_MASK);
}

static void ddr_axisram1_error1_isr(void)
{
    sram_ecc_isr_report("AXISRAM1", 1U,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_INTR_CLR,
                        (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR1_INTR_CLR_MASK,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_INTR_RAW,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_ADDR,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_ADDR_CLR,
                        (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR1_ADDR_CLR_MASK);
}

static void ddr_axisram1_error2_isr(void)
{
    sram_ecc_isr_report("AXISRAM1", 2U,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_INTR_CLR,
                        (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR2_INTR_CLR_MASK,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_INTR_RAW,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_ADDR,
                        &DDR_SYS_CFG->AXISRAM1_ECC_ERROR_ADDR_CLR,
                        (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR2_ADDR_CLR_MASK);
}

static void sram_ecc_init(void)
{
    uint32_t sram_clr = (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR1_INTR_CLR_MASK |
                        (uint32_t)CPU0_SYS_SRAM0_MEM_ERROR2_INTR_CLR_MASK;
    uint32_t axisram_clr = (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR1_INTR_CLR_MASK |
                           (uint32_t)DDR_SYS_AXISRAM1_MEM_ERROR2_INTR_CLR_MASK;

    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_ECC_BYPASS_EN, 0x1U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_MEM_ERROR1_INTR_MASK, 0x7FU);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_MEM_ERROR2_INTR_MASK, 0x7FU);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_ECC_BYPASS_EN, 0x1U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_MEM_ERROR1_INTR_MASK, 0x7FU);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_MEM_ERROR2_INTR_MASK, 0x7FU);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_ECC_BYPASS_EN, 0x1U);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_MEM_ERROR1_INTR_MASK, 0xFU);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_MEM_ERROR2_INTR_MASK, 0xFU);

    CPU0_SYS_CFG->SRAM0_ECC_ERROR_INTR_CLR = sram_clr;
    CPU0_SYS_CFG->SRAM0_ECC_ERROR_ADDR_CLR = 0x3U;
    CPU0_SYS_CFG->SRAM2_ECC_ERROR_INTR_CLR = sram_clr;
    CPU0_SYS_CFG->SRAM2_ECC_ERROR_ADDR_CLR = 0x3U;
    DDR_SYS_CFG->AXISRAM1_ECC_ERROR_INTR_CLR = axisram_clr;
    DDR_SYS_CFG->AXISRAM1_ECC_ERROR_ADDR_CLR = 0x3U;

    IRQ_CONNECT(DDR_AXISRAM1_MEM_ERROR2_IRQn, 3, ddr_axisram1_error2_isr, NULL, 0);
    irq_enable(DDR_AXISRAM1_MEM_ERROR2_IRQn);
    IRQ_CONNECT(DDR_AXISRAM1_MEM_ERROR1_IRQn, 3, ddr_axisram1_error1_isr, NULL, 0);
    irq_enable(DDR_AXISRAM1_MEM_ERROR1_IRQn);
    IRQ_CONNECT(CPU_SRAM2_MEM_ERROR2_IRQn, 3, cpu_sram2_error2_isr, NULL, 0);
    irq_enable(CPU_SRAM2_MEM_ERROR2_IRQn);
    IRQ_CONNECT(CPU_SRAM2_MEM_ERROR1_IRQn, 3, cpu_sram2_error1_isr, NULL, 0);
    irq_enable(CPU_SRAM2_MEM_ERROR1_IRQn);
    IRQ_CONNECT(CPU_SRAM0_MEM_ERROR2_IRQn, 3, cpu_sram0_error2_isr, NULL, 0);
    irq_enable(CPU_SRAM0_MEM_ERROR2_IRQn);
    IRQ_CONNECT(CPU_SRAM0_MEM_ERROR1_IRQn, 3, cpu_sram0_error1_isr, NULL, 0);
    irq_enable(CPU_SRAM0_MEM_ERROR1_IRQn);

    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_ECC_BYPASS_EN, 0x0U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_ECC_BYPASS_EN, 0x0U);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_ECC_BYPASS_EN, 0x0U);

    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_MEM_ERROR1_INTR_MASK, 0x0U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM0_ECC_RW, CPU0_SYS_SRAM0_MEM_ERROR2_INTR_MASK, 0x0U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_MEM_ERROR1_INTR_MASK, 0x0U);
    REG_FIELD_WR(CPU0_SYS_CFG->SRAM2_ECC_RW, CPU0_SYS_SRAM2_MEM_ERROR2_INTR_MASK, 0x0U);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_MEM_ERROR1_INTR_MASK, 0x0U);
    REG_FIELD_WR(DDR_SYS_CFG->AXISRAM1_ECC_RW, DDR_SYS_AXISRAM1_MEM_ERROR2_INTR_MASK, 0x0U);
    printk("SRAM ECC enabled\n");
}

int main(void)
{
    struct main_msg msg = {
        .type = MAIN_MSG_RST_C908,
    };
    bool dp_initial_hpd = false;
    HAL_IWDG_DeInit(IWDT0);

    //pad_ex_rst reset cpu1_sys
    CPU0_SYS_CFG->CTRL_WDT_CPU1_SYS_I_RSTN_EN |= 0x100;

    sram_ecc_init();

    cpu1_sys_rst_irq_config();
    pcie_misc_irq_config();
    espi0_pinmux_init();
    peci0_pinmux_init();
    adc_pinmux_init();
    sgpio_pinmux_init();

    // 开 DMA0 时钟（ITB 搬运）
    REG_FIELD_WR(CPU0_SYS_CFG -> CPU0_SYS_CFG_REG1, CPU0_SYS_DMA0_AHB_CLK_CLK_CG0_1, 0x1);

    // VGA(VP0)：PAD CFG VS/HS、VDAC 使能（VP0 时钟 DEGLITCH 已由 boot_ram 配置）
    vga_init(0);

    // 所有 I3C IO 驱动能力统一配置（默认 DS1，与是否启用 I3C 功能无关）
    i3c_io_ds_init(I3C_IO_DS_LEVEL);

    // 初始化和训练
    printk("ddr init\n");
    sdram_init();
    printk("\nddr init done\n");

    dp_hpd_init();
    int ret = dp_prepare(0);
    printk("dp prepare ret=%d\n", ret);
    if (ret == 0) {
        dp_hpd_irq_config();
        dp_initial_hpd = dp_hpd_present();
        printk("dp hpd=%d\n", dp_initial_hpd ? 1 : 0);
    }

    (void)k_msgq_put(&main_msgq, &msg, K_NO_WAIT);

    if (ret == 0 && dp_initial_hpd)
        dp_hpd_debounce_restart();

    while (1) {
        printk("=== wait main msg ===\n");
        k_msgq_get(&main_msgq, &msg, K_FOREVER);
        switch (msg.type) {
        case MAIN_MSG_RST_C908:
            boot_c908();
            printk("boot done, back to wait\n");
            break;
        case MAIN_MSG_PCIE_MSI_EN:
            pcie_msi_en_process(msg.param.pcie_msi.pcie_id,
                                msg.param.pcie_msi.function,
                                msg.param.pcie_msi.enable);
            break;
        case MAIN_MSG_DP_HPD:
            if (msg.param.dp_hpd.connected) {
                if (!dp_link_up) {
                    k_timer_stop(&dp_link_retry_timer);
                    dp_link_tries = 0;
                    dp_link_try_start();
                }
            } else {
                k_timer_stop(&dp_link_retry_timer);
                dp_link_tries = 0;
                if (dp_link_up)
                    dp_link_stop();
                dp_link_up = false;
                printk("DP disconnected\n");
            }
            break;
        case MAIN_MSG_DP_TRAIN_RETRY:
            if (!dp_link_up && dp_hpd_present())
                dp_link_try_start();
            break;
        default:
            printk("unknown main msg type %u\n", msg.type);
            break;
        }
    }
}
