#include <stdint.h>
#include <zephyr/arch/riscv/sys_io.h>

#include "reg_base_addr.h"
#include "vpn.h"

/*
 * VPN0 初始化，寄存器序列与 EDK2 GOP 驱动的
 * linkedsemi_vpn_hw_init() (LinkedSemiRegs.c) 保持一致。
 *
 * EDK2 驱动的 PcdDriverDefaultDisplayMode 为 1，对应 1920x1080@60。
 */
#define VPN0_VRAM_BASE_DEFAULT 0xc0000000U

struct vpn0_display_timing {
    uint32_t h_active;
    uint32_t h_front_porch;
    uint32_t h_back_porch;
    uint32_t h_sync_len;
    uint32_t v_active;
    uint32_t v_front_porch;
    uint32_t v_back_porch;
    uint32_t v_sync_len;
};

static const struct vpn0_display_timing vpn0_default_timing = {
    .h_active = 1920,
    .h_front_porch = 88,
    .h_back_porch = 148,
    .h_sync_len = 44,
    .v_active = 1080,
    .v_front_porch = 4,
    .v_back_porch = 36,
    .v_sync_len = 5,
};

static inline void vpn0_wreg32(uint32_t offset, uint32_t value)
{
    sys_write32(value, (mm_reg_t)(REG_VPN0_BASE + offset));
}

static inline uint32_t vpn0_rreg32(uint32_t offset)
{
    return sys_read32((mm_reg_t)(REG_VPN0_BASE + offset));
}

static void vpn0_rdma_config(uint32_t width, uint32_t height,
                             uint32_t vram_base)
{
    vpn0_wreg32(0x9800, 0x00000003);
    if (width < 1024) {
        vpn0_wreg32(0x9804, 0x00000002);
    } else {
        vpn0_wreg32(0x9804, 0x00000004);
    }

    vpn0_wreg32(0x980c, vram_base);
    vpn0_wreg32(0x9818, width * 4);
    vpn0_wreg32(0x9824, width * 4);
    vpn0_wreg32(0x9830, height);
    vpn0_wreg32(0x9834, 0x00000020);
    vpn0_wreg32(0x9808, 0x00000001);
}

static void vpn0_disable_interrupts(void)
{
    uint32_t intr_status = vpn0_rreg32(0x4004);

    vpn0_wreg32(0x0c08, 0xffffffff);
    vpn0_wreg32(0x400c, 0x00ffffff);
    vpn0_wreg32(0x4004, intr_status);
}

static void vpn0_modeset(const struct vpn0_display_timing *timing,
                         uint32_t vram_base)
{
    uint32_t htotal = timing->h_active + timing->h_back_porch +
                      timing->h_front_porch + timing->h_sync_len;
    uint32_t vtotal = timing->v_active + timing->v_back_porch +
                      timing->v_front_porch + timing->v_sync_len;
    uint32_t hsync_start = 1;
    uint32_t hsync_end = hsync_start + timing->h_sync_len;
    uint32_t href_start = hsync_end + timing->h_back_porch;
    uint32_t href_end = href_start + timing->h_active;
    uint32_t vsync_start = 0;
    uint32_t vsync_end = vsync_start + timing->v_sync_len;
    uint32_t vref_start = vsync_end + timing->v_back_porch;
    uint32_t vref_end = vref_start + timing->v_active;
    uint32_t scale = ((timing->h_active - 1U) << 16) |
                     (timing->v_active - 1U);

    vpn0_wreg32(0x0c00, 0xc70400e0);
    vpn0_wreg32(0x0c04, 0x10000004);
    vpn0_wreg32(0x0c0c, (vtotal << 16) | htotal);
    vpn0_wreg32(0x0c38, (hsync_end << 16) | hsync_start);
    vpn0_wreg32(0x0c3c, (href_end << 16) | href_start);
    vpn0_wreg32(0x0c44, (vsync_end << 16) | vsync_start);
    vpn0_wreg32(0x0c4c, (vref_end << 16) | vref_start);

    vpn0_wreg32(0x0ca0, 0x00000031);
    vpn0_wreg32(0x0ca4, 0x00008000);
    vpn0_wreg32(0x0c8c, 0x80550000 |
                          (timing->h_active - 0x55U));
    vpn0_wreg32(0x0c90, 0x80010000 |
                          (timing->v_active - 0x01U));

    /* OSD */
    vpn0_wreg32(0x9c4c, 0x8fff84ff);

    /* Scaler */
    vpn0_wreg32(0x9d00, 0x00000400);
    vpn0_wreg32(0x9d04, scale);
    vpn0_wreg32(0x9d08, scale);

    /* POST / MIX control */
    vpn0_wreg32(0x08b0, 0x3ac10010);
    vpn0_wreg32(0x08b8, 0x00000001);
    vpn0_wreg32(0x0874, 0x800003ff);
    vpn0_wreg32(0x0878, 0x000082ff);
    vpn0_wreg32(0x1c1c, 0x00000008);
    vpn0_wreg32(0x1c20, 0x00000001);
    vpn0_wreg32(0x1c5c, 0xc1fff31f);
    vpn0_wreg32(0x1c34, 0xc0808080);

    vpn0_rdma_config(timing->h_active, timing->v_active, vram_base);
    vpn0_wreg32(0x0c00, 0xc70400e1);
}

void vpn0_hw_init(void)
{
    uint32_t vram_base;

    vpn0_wreg32(0x1c00, 0xffffffff);
    vpn0_wreg32(0x0c04, 0x10000001);
    vpn0_wreg32(0x0874, 0x80000000);

    vram_base = vpn0_rreg32(0x983c);
    vpn0_disable_interrupts();

    if (vram_base == 0U) {
        vram_base = VPN0_VRAM_BASE_DEFAULT;
    }

    vpn0_modeset(&vpn0_default_timing, vram_base);
}
