/* CMU910 / LS2010 C908 bare-metal DP transmitter only.
 * Call once with J22 in DP position and both shared PHYs reserved for DP.
 * Board code must clock and release common APB, TOP_CFG, PIPE_CFG and
 * ANA_PIPE_CFG before entry. TOP/PIPE lock registers must be accessible.
 * Board code must also provide UART printf, connector power/pins and an
 * active RGB888 input matching the MSA below.
 * No VPN registers, DMA, DDR, VPLL, VGA routing or board GPIO programming.
 * dp_prepare() initializes the DPTX/PHY and arms the HPD interrupt.
 * dp_link_start() must be called after HPD is detected to train the link.
 * dp_link_stop() disables the stream when HPD is removed.
 * Uses Zephyr busy-wait and direct MMIO access.
 * Return 0 on success, negative source line on error.
 * Serialize with other SYS/PIPE writers. Shared bus dividers are preserved.
 * HPD event handling and retry scheduling are supplied by the caller.
 */
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#ifndef DP_PRINTF
#include <stdio.h>
#define DP_PRINTF printf
#endif

/* Fixed 1080p60 RGB888 at HBR over two lanes. */
#define LANES 2u
#define TU_SYMBOLS 64u
#define LINK_BW 0x0au
#define NVID 270000u
#define MVID 148333u
#define SINK_LANES 0x82u
#define DATA_PER_LANE 0xb3eu
#define DP_TPS2_SETTLE_US 2000000u
#define DP_LINK_EARLY_CHECK_US 500000u
#define DP_LINK_VERIFY_US 5000000u
#define R(a) mmio_read(a)
#define W(a,d) mmio_write((a),(d))
#define T(o,d) W(TX + (o),(d))
#define ITEMS(a) (sizeof(a) / sizeof((a)[0]))
#define CHECK(x) do { if (!(x)) { if (!fault) fault = -__LINE__; return 0; } } while (0)

static int fault;
static bool stream_configured;
static bool link_configured;

static inline void barrier(void)
{
#ifdef __riscv
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

static uint32_t mmio_read(uint32_t addr)
{
    uint32_t value = *(volatile uint32_t *)(uintptr_t)addr;
    barrier();
    return value;
}

static void mmio_write(uint32_t addr, uint32_t value)
{
    barrier();
    *(volatile uint32_t *)(uintptr_t)addr = value;
    barrier();
}

static void wait_us(unsigned us)
{
    k_busy_wait(us);
}

#define TX 0x9092a000u
#define PIPE 0x90928000u
#define ANA 0xa0000020u
#define DPSG(n) (0xa0007000u + 0x1000u * (n))

static void modify(uint32_t address, uint32_t mask, uint32_t value)
{
    uint32_t old = R(address);

    if ((old & mask) != (value & mask))
        W(address, (old & ~mask) | (value & mask));
}

static int poll_reg(uint32_t address, uint32_t mask, uint32_t value,
                    unsigned tries, unsigned delay)
{
    while (tries--) {
        if ((R(address) & mask) == value)
            return 1;
        wait_us(delay);
    }
    return 0;
}

/* Use the monitor's real native AUX replies, including DEFER and lengths. */
static int aux(unsigned address, uint8_t *data, unsigned count, int read)
{
    CHECK(count > 0 && count <= 16 && address <= 0xfffff);
    for (unsigned attempt = 0; attempt < 7; attempt++) {
        unsigned reply, tries;

        CHECK(poll_reg(TX + 0x14c, 6, 0, 500, 20));
        T(0x108, address);
        if (!read)
            for (unsigned i = 0; i < count; i++)
                T(0x104, data[i]);
        T(0x100, (read ? 0x900u : 0x800u) | (count - 1));
        for (tries = 0; tries < 4096; tries++) {
            unsigned status = R(TX + 0x14c);

            CHECK(!(status & 8u));
            if (status & 1u)
                break;
            wait_us(10);
        }
        if (tries == 4096)
            DP_PRINTF("DP AUX timeout addr=0x%05x read=%u count=%u "
                      "state=0x%08x cmd=0x%08x status=0x%08x "
                      "reply=0x%08x data_count=0x%08x phy=0x%08x "
                      "aux_phy0=0x%08x aux_phy1=0x%08x "
                      "tx10c=0x%08x hpd_input=0x%08x\r\n",
                      address, read, count, (unsigned)R(TX + 0x130),
                      (unsigned)R(TX + 0x100), (unsigned)R(TX + 0x14c),
                      (unsigned)R(TX + 0x138), (unsigned)R(TX + 0x148),
                      (unsigned)R(TX + 0x280), (unsigned)R(ANA + 12),
                      (unsigned)R(ANA + 16), (unsigned)R(TX + 0x10c),
                      (unsigned)R(TX + 0x128));
        CHECK(tries < 4096);
        reply = R(TX + 0x138) & 15u;
        if (reply == 2) {
            wait_us(500);
            continue;
        }
        CHECK(reply == 0);
        CHECK((R(TX + 0x148) & 31u) == (read ? count : 0u));
        if (read)
            for (unsigned i = 0; i < count; i++)
                data[i] = (uint8_t)R(TX + 0x134);
        return 1;
    }
    return 0;
}

static int dpcd_write(unsigned address, uint8_t value)
{
    return aux(address, &value, 1, 0);
}

#define CPU_SYS 0x60500000u
#define TOP_SYS 0xa0014000u
#define DP_BIT(n) (1u << (n))
#define DP_APB_EN DP_BIT(20)
#define DP_APB_RST_N DP_BIT(9)
#define LINK_RST_N DP_BIT(22)

/* Never replace whole shared words. Only enable gates and release reset lines. */
static int enable_fields(uint32_t addr, uint32_t mask)
{
    modify(addr, mask, mask);
    if (poll_reg(addr, mask, mask, 50, 2))
        return 1;
    DP_PRINTF("DP clock/reset failed addr=0x%08x mask=0x%08x read=0x%08x\r\n",
              (unsigned)addr, (unsigned)mask, (unsigned)R(addr));
    return 0;
}

/* No writes to shared APB gates or resets. The BSP must provide access
 * to both owner selectors; W1S reset aliases are not status registers. */
static int require_gates(uint32_t addr, uint32_t mask)
{
    uint32_t value = R(addr);

    if ((value & mask) == mask)
        return 1;
    DP_PRINTF("DP prerequisite clock off addr=0x%08x need=0x%08x read=0x%08x\r\n",
              (unsigned)addr, (unsigned)mask, (unsigned)value);
    return 0;
}

static int dp_bus_prepare(void)
{
    /* Read the active owner only. Do not bootstrap or switch shared buses. */
    uint32_t top_local = R(TOP_SYS + 0x2c) & 1u;
    uint32_t pipe_local = R(PIPE + 0x188) & 1u;
    uint32_t top_gate = top_local ? TOP_SYS + 0x20 : CPU_SYS + 0x29c;
    uint32_t pipe_gate = pipe_local ? PIPE + 0x180 : CPU_SYS + 0x284;

    /* Require SYS0, ANA_PIPE_CFG, TOP_CFG and PIPE APB/CFG gates. */
    CHECK(require_gates(top_gate, DP_BIT(0) | DP_BIT(12) | DP_BIT(13)));
    CHECK(require_gates(pipe_gate, DP_BIT(0) | DP_BIT(14)));
    if (pipe_local) {
        /* Only the local PIPE reset register has documented RW readback. */
        CHECK((R(PIPE + 0x16c) & 0x9u) == 0x9u);
    }
    CHECK(!((R(ANA) | R(ANA + 20)) & DP_BIT(1)));

    /* DPTX is APB slot 9. Local PIPE reset control is RW, CPU1 is W1S. */
    CHECK(enable_fields(pipe_gate, DP_APB_EN));
    if (pipe_local)
        CHECK(enable_fields(PIPE + 0x16c, DP_APB_RST_N));
    else
        W(CPU_SYS + 0xb4, DP_APB_RST_N);
    wait_us(2);
    /* Match the working EVB reset-n state. Do not pulse this shared word. */
    CHECK(enable_fields(PIPE + 0x15c, DP_BIT(0)));
    /* Use the board HPD input rather than forcing HPD high in the core. */
    modify(PIPE + 0x15c, DP_BIT(5), 0u);
    CHECK(poll_reg(TX + 0xfc, 0xffffffffu, 0x000a0500u, 50, 2));
    CHECK(!((R(TX + 0x84) | R(TX + 0x80)) & 1u));

    /* APB access to both PHYs is needed for the failure snapshot, including
     * x1. PHY1's analog TX remains powered down in single-lane mode. */
    CHECK(enable_fields(top_gate, DP_BIT(19) | DP_BIT(20)));
    W(top_local ? TOP_SYS + 8 : CPU_SYS + 0xc4, DP_BIT(8) | DP_BIT(9));
    wait_us(2);
    return 1;
}

static void dump_pll_timeout(unsigned lane)
{
    /* Read every value before printf or cleanup can alter the observation. */
    static const uint32_t addresses[] = {
        DPSG(0) + 0x400, DPSG(1) + 0x400,
        ANA, ANA + 4, ANA + 8, DPSG(0) + 0x104,
        ANA + 20, ANA + 24, ANA + 28, DPSG(1) + 0x104,
        ANA + 12, ANA + 16,
        CPU_SYS + 0x29c, CPU_SYS + 0x284, TOP_SYS + 0x2c, TOP_SYS + 0x20,
        PIPE + 0x188, PIPE + 0x180, PIPE + 0x15c,
        PIPE + 0x108, PIPE + 0x10c, PIPE + 0x110
    };
    uint32_t values[ITEMS(addresses)];

    for (unsigned i = 0; i < ITEMS(addresses); i++)
        values[i] = R(addresses[i]);
    DP_PRINTF("DP PLL TIMEOUT PHY%u rate=0x%02x lanes=%u "
              "lock0=%u lock1=%u\r\n", lane, LINK_BW, (unsigned)LANES,
              (unsigned)(values[0] & 1u),
              (unsigned)(values[1] & 1u));
    for (unsigned i = 0; i < ITEMS(addresses); i++)
        DP_PRINTF("DP 0x%08x=0x%08x\r\n",
                  (unsigned)addresses[i], (unsigned)values[i]);
    DP_PRINTF("DP PLL SNAPSHOT END\r\n");
}

static int serializer(void)
{
    /* HBR uses 0x7080 and the extra DPSG+0x10c divider word. */
    const unsigned ctl = 0x20cbc255u;
    const unsigned ctl1_lane0 = 0x04405000u;
    const unsigned ctl1_lane1 = 0x00405000u;
    const uint32_t released = ctl | 0x100u;
    for (unsigned i = 0; i < 2; i++)
        W(ANA + 20 * i, ctl);
    for (unsigned i = 0; i < LANES; i++) {
        W(ANA + 20 * i + 4, i ? ctl1_lane1 : ctl1_lane0);
        W(DPSG(i) + 0x104, 0x7080u);
        W(DPSG(i) + 0x10c, 0x01410810u);
    }
    W(ANA + 12, 0x208b0010);
    W(ANA + 16, 0x859);

    /* PHY link clock/reset must be active before the analog PHY leaves reset. */
    modify(PIPE + 0x108, 127, 4);
    CHECK(poll_reg(PIPE + 0x108, 127, 4, 50, 2));
    CHECK(enable_fields(PIPE + 0x10c, 1u));
    CHECK(enable_fields(PIPE + 0x110, LINK_RST_N));
    wait_us(20);
    for (unsigned i = 0; i < LANES; i++)
        W(ANA + 20 * i, released);
    wait_us(20);
    modify(PIPE + 0x198, 127, LANES == 1 ? 0x7d : 0x7f);
    return 1;
}

static uint32_t tu_config(void)
{
    unsigned denominator = NVID * LANES;
    unsigned valid = (MVID * 3u * TU_SYMBOLS * 16u + denominator / 2u) / denominator;

    return ((valid & 15u) << 24) | ((valid >> 4) << 16) | TU_SYMBOLS;
}

static int setup_tx(void)
{
    T(0x84, 0);
    T(0x80, 0);
    T(0x90, 0);
    /* PIPE APB stays on its original 400 MHz source (divider 0). */
    T(0x10c, 0x182);
    T(0x200, 0);
    T(0x250, 0x11);
    T(0x28, 1);
    T(0x500, 0);
    T(0, LINK_BW);
    T(4, LANES);
    T(0x80, 1);
    wait_us(100);
    /* The analog PLL can lock only after link clock and TX core are enabled. */
    for (unsigned i = 0; i < LANES; i++) {
        if (!poll_reg(DPSG(i) + 0x400, 1, 1, 334, 3000)) {
            fault = -__LINE__;
            dump_pll_timeout(i);
            return 0;
        }
    }
    if (!poll_reg(TX + 0x280, 0x10u, 0x10u, 250, 2)) {
        fault = -__LINE__;
        dump_pll_timeout(LANES - 1u);
        return 0;
    }

    /*
     * Unmask HPD_EVENT (bit 1) and clear any pending status by reading the
     * clear-on-read interrupt register. HPD_IRQ/AUX interrupts stay masked.
     */
    T(0x144, 0x0du);
    (void)R(TX + 0x140);
    return 1;
}

static int configure_stream(uint8_t caps[16])
{
    static const unsigned msa[] = {
        2200, 1125, 3, 44, 5, 1920, 1080, 192, 41, 0x21, 0, MVID
    };

    CHECK(R(TX + 0x130) & 1u);
    /* Validate native AUX with single-byte requests before burst reads. */
    for (unsigned i = 0; i < 16u; i++)
        CHECK(aux(i, &caps[i], 1, 1));
    CHECK(caps[0] >= 0x11 && caps[1] >= LINK_BW && (caps[2] & 31) >= LANES);
    CHECK((caps[2] & 128) && (caps[14] & 127) <= 4);
    if (stream_configured)
        return 1;

    /* Program stream timing and transfer units only after DPCD is reachable. */
    for (unsigned i = 0; i < ITEMS(msa); i++)
        T(0x180 + 4 * i, msa[i]);
    T(0x1b4, NVID);
    T(0x1b0, tu_config());
    /* 1080p RGB888 uses 2880 word units per line minus one per lane: 0xb3e. */
    T(0x1bc, DATA_PER_LANE);
    T(0x1b8, 1);
    T(0x1c0, 0);
    T(0x1c4, 15);
    T(0xc8, 0x20082008u);
    T(0x238, LANES == 1 ? 14 : 12);
    (void)R(TX + 0x238);
    T(8, 1); /* Enhanced-frame enable is write-only. */
    stream_configured = true;
    return 1;
}

static bool link_status_eq(const uint8_t status[6])
{
    return (status[0] & 0x77u) == 0x77u;
}

static int train_stage(unsigned pattern, unsigned interval, uint8_t drive[2])
{
    const unsigned cr = 0x11u;
    const unsigned stable_target = pattern == 2 ? 5u : 3u;
    unsigned stable = 0;
    uint8_t status[6];

    CHECK(dpcd_write(0x102, (uint8_t)(0x20u | pattern)));
    T(0xc, pattern);
    for (unsigned attempt = 0; attempt < 20; attempt++) {
        wait_us(interval ? interval * 4000 : 20000);
        CHECK(aux(0x202, status, 6, 1));
        DP_PRINTF("DP TPS%u try=%u status=%02x %02x %02x %02x %02x %02x "
                  "drive=%02x/%02x\n", pattern, attempt,
                  status[0], status[1], status[2], status[3],
                  status[4], status[5], drive[0], drive[1]);
        if ((pattern == 1 && (status[0] & cr) == cr) ||
            (pattern == 2 && link_status_eq(status) && (status[2] & 1u))) {
            if (++stable < stable_target)
                continue;
            if (pattern == 2) {
                wait_us(DP_TPS2_SETTLE_US);
                CHECK(aux(0x202, status, 6, 1));
                DP_PRINTF("DP TPS2 settled status=%02x %02x %02x\r\n",
                          status[0], status[1], status[2]);
                return link_status_eq(status) && (status[2] & 1u);
            }
            return 1;
        }
        stable = 0;
        for (unsigned lane = 0; lane < LANES; lane++) {
            unsigned request = (status[4] >> (4 * lane)) & 15;
            unsigned swing = request & 3;
            unsigned pre = request >> 2;
            unsigned setting;

            if (swing + pre > 3)
                pre = 3 - swing;
            setting = swing | (pre << 3) |
                      (swing == 3 ? 0x04u : 0u) |
                      (pre == 3 ? 0x20u : 0u);
            if (drive[lane] == setting)
                continue;
            modify(ANA + 20 * lane + 4, 0x003b8000,
                   (swing << 19) | (pre << 15));
            CHECK(dpcd_write(0x103 + lane, (uint8_t)setting));
            drive[lane] = (uint8_t)setting;
        }
    }
    return 0;
}

static int verify_main_stream(void)
{
    uint8_t status[6];

    wait_us(DP_LINK_EARLY_CHECK_US);
    CHECK(aux(0x202, status, 6, 1));
    if (!link_status_eq(status)) {
        DP_PRINTF("DP link verify failed status=%02x %02x %02x\r\n",
                  status[0], status[1], status[2]);
        fault = -__LINE__;
        return 0;
    }
    wait_us(DP_LINK_VERIFY_US - DP_LINK_EARLY_CHECK_US);
    CHECK(aux(0x202, status, 6, 1));
    if (!link_status_eq(status)) {
        DP_PRINTF("DP link late verify failed status=%02x %02x %02x\r\n",
                  status[0], status[1], status[2]);
        fault = -__LINE__;
        return 0;
    }
    return 1;
}

static int start_main_stream(const uint8_t caps[16])
{
    uint8_t drive[2] = { 0 };
    int trained, sink_idle;

    T(0x14, 1);
    T(0x88, 0);
    if (!link_configured) {
        CHECK(dpcd_write(0x600, 1));
        wait_us(1000);
        CHECK(dpcd_write(0x107, 0) && dpcd_write(0x108, 1));
        for (unsigned lane = 0; lane < 2; lane++) {
            CHECK(dpcd_write(0x103 + lane, 0));
            modify(ANA + 20 * lane + 4, 0x003b8000, 0);
        }
        CHECK(dpcd_write(0x100, LINK_BW) && dpcd_write(0x101, SINK_LANES));
        link_configured = true;
    }
    trained = train_stage(1, caps[14] & 127, drive);
    if (trained) {
        trained = train_stage(2, caps[14] & 127, drive);
    }
    /* Exit training on both sides before enabling scrambler and video. */
    T(0xc, 0);
    sink_idle = dpcd_write(0x102, 0);
    if (!trained) {
        fault = -__LINE__;
        DP_PRINTF("DP link training failed BW=0x%02x lanes=%u\n",
                  (unsigned)LINK_BW, (unsigned)LANES);
        return 0;
    }
    if (!sink_idle) {
        fault = -__LINE__;
        DP_PRINTF("DP sink training exit failed\n");
        return 0;
    }
    /* Let the sink settle out of TPS2 before enabling scrambling/video. */
    wait_us(100000);
    T(0x14, 0);
    T(0xc0, 1);
    /* Arm the user-data FIFO only after link training has fully completed. */
    T(0x1c8, 1);
    T(0x84, 1);
    CHECK((R(TX + 0x84) & 1) && R(TX + 0x1b0) == tu_config() &&
          R(TX + 0x1bc) == DATA_PER_LANE && R(TX + 0xc8) == 0x20082008u);
    return verify_main_stream();
}

#define DP_ROUTE (PIPE + 0x19cu)
#define DP_INPUT_MASK (1u << 1)

static void disable_stream(void)
{
    T(0x84, 0);
    T(0x0c, 0);
}

int dp_prepare(unsigned vpn)
{
    uint32_t previous, selected;

    /* Reject an invalid source before any hardware access. */
    if (vpn > 1u)
        return -__LINE__;
    fault = 0;
    stream_configured = false;
    link_configured = false;
    if (!dp_bus_prepare())
        return fault;
    previous = R(DP_ROUTE) & DP_INPUT_MASK;
    /* VPN_SEL bit 1 is inverted. Preserve VGA data and sync bits 0 and 2. */
    selected = vpn == 0 ? DP_INPUT_MASK : 0u;
    modify(DP_ROUTE, DP_INPUT_MASK, selected);
    if ((R(DP_ROUTE) & DP_INPUT_MASK) != selected) {
        modify(DP_ROUTE, DP_INPUT_MASK, previous);
        return -__LINE__;
    }

    if (serializer() && setup_tx() && !(R(PIPE + 0x15c) & 0x18u))
        return 0;

    /* Hardware preparation failed; stop DPTX and restore the route. */
    T(0x144, 15);
    disable_stream();
    T(0x80, 0);
    for (unsigned i = 0; i < 2; i++)
        W(ANA + 20 * i, 0x2fcbc015u);
    modify(DP_ROUTE, DP_INPUT_MASK, previous);
    return fault ? fault : -__LINE__;
}

int dp_hpd_present(void)
{
    return (R(TX + 0x130) & 1u) != 0u;
}

int dp_hpd_event_ack(void)
{
    uint32_t status = R(TX + 0x140);

    if ((status & (1u << 1)) == 0u)
        return -1;

    return dp_hpd_present();
}

int dp_link_start(void)
{
    uint8_t caps[16];

    fault = 0;
    if (!dp_hpd_present())
        return -__LINE__;

    if (!configure_stream(caps) || !start_main_stream(caps)) {
        disable_stream();
        link_configured = false;
        return fault ? fault : -__LINE__;
    }
    return 0;
}

void dp_link_stop(void)
{
    disable_stream();
    (void)R(TX + 0x84);
    link_configured = false;
}
