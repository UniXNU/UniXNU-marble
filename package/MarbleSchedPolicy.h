/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Freestanding SM7475 (marble) CPU/L3/DDR/thermal policy aligned with UniXNU-fuxi
 * (CpuFreqSnapshot.h + ThermalPolicy.h) and marble_live.dts sensor/trip limits. */
#ifndef MARBLE_SCHED_POLICY_H
#define MARBLE_SCHED_POLICY_H

#include <stdint.h>

enum {
    MARBLE_THERM_NONE = (-2147483647 - 1),
    MARBLE_THERM_DDR_TRIP_MC = 90000,   /* marble_live.dts ddr zone */
    MARBLE_THERM_DDR_CLEAR_MC = 85000,  /* 5 C hysteresis */
    MARBLE_THERM_GPU_CRIT_MC = 95000,   /* marble_live.dts gpuss-0 */
    MARBLE_PANEL_OFF_D0_MAX_KHZ = 1132800u,
    MARBLE_PANEL_OFF_D1_MAX_KHZ = 1400000u,
    MARBLE_PANEL_OFF_D2_MAX_KHZ = 1500000u,
    MARBLE_L3_MIN = 0u,
    MARBLE_L3_ADAPTIVE = 1u,
    MARBLE_L3_MAX = 2u,
    MARBLE_QUIET_HOLD_NS = 200000000ull,
    MARBLE_P_QUIET_HOLD_NS = 192000000ull,
    MARBLE_MEM_HOLD_GAME_NS = 960000000ull,
    MARBLE_MEM_HOLD_DESK_NS = 240000000ull,
    MARBLE_DOWN_HOLD_NS = 64000000ull,
    MARBLE_DOWN_HOLD_D2_NS = 160000000ull,
    MARBLE_DEFAULT_E_FLOOR_KHZ = 768000u,
    MARBLE_DDR_MID_KBPS = 25600000u,  /* MC0 (unit=3.2MB/s, 16B): 25.6 GB/s -> 8000 */
    MARBLE_DDR_MAX_KBPS = 51200000u,  /* MC0 (unit=3.2MB/s, 16B): 51.2 GB/s (3196 MHz) -> 16000 */
    MARBLE_SH0_MID_KBPS = 34400000u,  /* SH0 (unit=4.2MB/s, 64B): 34.4 GB/s -> 8191 */
    MARBLE_SH0_MAX_KBPS = 68800000u,  /* SH0 (unit=4.2MB/s, 64B): 68.8 GB/s (1066 MHz) -> 16381 */
};

struct marble_quiet_state {
    uint64_t quiet_ns;
    uint8_t burst_count;
};

struct marble_mem_state {
    uint8_t hi_streak;
    uint8_t hot_latch;
    int mem_thermal_active;
};

static inline void marble_thermal_mem_update(int *active, int32_t mem_mc)
{
    if (!active) return;
    if (mem_mc == MARBLE_THERM_NONE) *active = 0;
    else if (mem_mc >= MARBLE_THERM_DDR_TRIP_MC) *active = 1;
    else if (mem_mc < MARBLE_THERM_DDR_CLEAR_MC) *active = 0;
}

/* Bright-screen desktop quiet detector (fuxi CpuFreqSnapshot.h parity):
 * enters quiet after 200 ms of light load; tolerates a single SPI burst. */
static inline int marble_bright_quiet_step(
    struct marble_quiet_state *st,
    uint64_t dt_ns,
    int display_on,
    int active_burst,
    uint32_t gpu_busy_pm,
    uint32_t max_busy_pm,
    uint32_t sum_busy_pm)
{
    if (!st) return 0;
    if (!display_on || active_burst || gpu_busy_pm >= 50u ||
        max_busy_pm >= 500u || sum_busy_pm >= 550u) {
        st->quiet_ns = 0ull;
        st->burst_count = 0u;
        return 0;
    }
    if (max_busy_pm >= 250u || sum_busy_pm >= 400u) {
        if (st->burst_count == 0u) {
            st->burst_count = 1u;
            return st->quiet_ns >= MARBLE_QUIET_HOLD_NS ? 1 : 0;
        }
        st->quiet_ns = 0ull;
        st->burst_count = 0u;
        return 0;
    }
    st->burst_count = 0u;
    if (st->quiet_ns < MARBLE_QUIET_HOLD_NS) st->quiet_ns += dt_ns;
    return st->quiet_ns >= MARBLE_QUIET_HOLD_NS ? 1 : 0;
}

static inline uint32_t marble_effective_e_floor_khz(
    uint32_t base_e_floor_khz,
    int display_on,
    int bright_quiet)
{
    if (!display_on || bright_quiet) return 0u;
    return base_e_floor_khz;
}

/* Suppress P-domain 50% quiet floor on light idle (busy < 15% or quiet >= 192 ms). */
static inline int marble_use_p_quiet_floor(
    int display_on,
    int heavy_burst,
    int active_gpu_load,
    uint32_t domain_busy_pm,
    uint64_t quiet_ns)
{
    if (!display_on || quiet_ns >= MARBLE_P_QUIET_HOLD_NS) return 0;
    return (heavy_burst || active_gpu_load || domain_busy_pm >= 150u) ? 1 : 0;
}

/* L3 2-window SPI-burst quiet tracker (fuxi parity). */
static inline int marble_l3_idle_step(
    struct marble_quiet_state *st,
    uint64_t dt_ns,
    int display_on,
    int heavy_burst,
    int active_gpu_load,
    uint32_t gpu_busy_pm,
    uint32_t max_busy_pm,
    uint32_t sum_busy_pm)
{
    if (!st) return 0;
    if (!display_on || heavy_burst || active_gpu_load ||
        gpu_busy_pm >= 50u || max_busy_pm >= 500u || sum_busy_pm >= 600u) {
        st->quiet_ns = 0ull;
        st->burst_count = 0u;
        return 0;
    }
    if (max_busy_pm >= 300u) {
        if (st->burst_count == 0u) {
            st->burst_count = 1u;
            return st->quiet_ns >= MARBLE_QUIET_HOLD_NS ? 1 : 0;
        }
        st->quiet_ns = 0ull;
        st->burst_count = 0u;
        return 0;
    }
    st->burst_count = 0u;
    if (st->quiet_ns < MARBLE_QUIET_HOLD_NS) st->quiet_ns += dt_ns;
    return st->quiet_ns >= MARBLE_QUIET_HOLD_NS ? 1 : 0;
}

static inline unsigned marble_l3_target_index(
    unsigned l3_count,
    uint8_t l3_mode,
    uint32_t max_busy_pm,
    int heavy_burst,
    uint32_t gpu_busy_pm,
    int l3_quiet)
{
    if (!l3_count) return 0u;
    const unsigned top = l3_count - 1u;
    if (l3_mode == MARBLE_L3_MIN) return 0u;
    if (l3_mode == MARBLE_L3_ADAPTIVE) {
        if (max_busy_pm >= 700u) return (top * 2u) / 3u;
        if (max_busy_pm >= 350u || heavy_burst) return top / 2u;
        return 0u;
    }
    if (heavy_burst || gpu_busy_pm >= 80u || max_busy_pm >= 500u) {
        return top;
    }
    if (!l3_quiet) {
        if (max_busy_pm >= 300u) return (top * 2u) / 3u;
        if (max_busy_pm >= 150u || gpu_busy_pm >= 30u) return top / 2u;
        return top / 3u;
    }
    if (max_busy_pm < 150u && gpu_busy_pm < 30u) return 0u;
    return top / 3u;
}

/* Compute RPMh BCM peak vote from cmd-db unit (matches fuxi computeBcmVote()). */
static inline uint32_t marble_mem_bcm_compute_vote(uint64_t kbps, uint32_t unit)
{
    if (!kbps) return 0u;
    const uint64_t u = unit ? (uint64_t)unit : 1000ull;
    const uint64_t num = u >= 100000ull ? kbps * 1000ull : kbps;
    uint64_t v = (num + u - 1ull) / u;
    if (v < 1u) v = 1u;
    if (v > 0x3fffu) v = 0x3fffu;
    return (uint32_t)v;
}

/* DDR/LLCC memBcm tier with 2-window desktop debounce and fast desktop release
 * (fuxi CpuFreqSnapshot.h sheng_mem_bcm_want_tier_ex parity). */
static inline uint32_t marble_mem_bcm_want_tier(
    struct marble_mem_state *st,
    int display_on,
    int heavy_load,
    uint32_t busy1_pm,
    uint32_t busy2_pm,
    uint32_t sum_busy_pm,
    uint64_t *down_hold_ns_out)
{
    if (down_hold_ns_out) {
        *down_hold_ns_out = heavy_load ? MARBLE_MEM_HOLD_GAME_NS : MARBLE_MEM_HOLD_DESK_NS;
    }
    if (!display_on) {
        if (st) st->hi_streak = 0u;
        return 0u;
    }
    const int high = (busy2_pm >= 550u) || (busy1_pm >= 550u) || (sum_busy_pm >= 2400u);
    const int mid  = (busy2_pm >= 350u) || (busy1_pm >= 350u) || (sum_busy_pm >= 1200u);
    if (heavy_load) {
        if (st) st->hi_streak = high ? 2u : 0u;
        return high ? 2u : (mid ? 1u : 0u);
    }
    if (high) {
        uint8_t s = st ? st->hi_streak : 0u;
        if (s < 4u) ++s;
        if (st) st->hi_streak = s;
        return s >= 2u ? 2u : 1u;
    }
    if (st) st->hi_streak = 0u;
    return mid ? 1u : 0u;
}

static inline uint32_t marble_mem_bcm_max_tier(
    struct marble_mem_state *st,
    int display_on,
    int active_gpu_load,
    uint32_t gpu_busy_pm,
    int32_t p_hot_mc,
    int mem_thermal_active)
{
    uint8_t hot = st ? st->hot_latch : 0u;
    if (p_hot_mc == MARBLE_THERM_NONE) hot = 0u;
    else if (p_hot_mc >= 84000) hot = 1u;
    else if (p_hot_mc < 80000) hot = 0u;
    if (st) st->hot_latch = hot;
    if (!display_on) return 0u;
    if (mem_thermal_active) return 1u;
    if (active_gpu_load && gpu_busy_pm >= 500u && hot) return 1u;
    return 2u;
}

/* Domain-aware SM7475 thermal ceiling (% of non-turbo max), aligned with fuxi
 * ThermalPolicy.h and marble_live.dts limits (d0: 90/94/98 C, d1: 98..106 C, d2: 100..107 C,
 * DDR thermal >= 90 C clamps d0<=66%, d1/d2<=85%). */
static inline uint32_t marble_thermal_domain_cap_pct(
    unsigned domain,
    int32_t domain_mc,
    int32_t p_hot_mc,
    int mem_thermal_active)
{
    uint32_t pct = 100u;
    if (domain == 0u) {
        if ((domain_mc != MARBLE_THERM_NONE && domain_mc >= 98000) ||
            (p_hot_mc != MARBLE_THERM_NONE && p_hot_mc >= 102000)) {
            pct = 73u;
        } else if ((domain_mc != MARBLE_THERM_NONE && domain_mc >= 94000) ||
                   (p_hot_mc != MARBLE_THERM_NONE && p_hot_mc >= 98000)) {
            pct = 83u;
        } else if ((domain_mc != MARBLE_THERM_NONE && domain_mc >= 90000) ||
                   (p_hot_mc != MARBLE_THERM_NONE && p_hot_mc >= 95000)) {
            pct = 89u;
        }
        if (mem_thermal_active && pct > 66u) pct = 66u;
        return pct;
    }
    if (domain == 1u) {
        if (domain_mc != MARBLE_THERM_NONE && domain_mc >= 98000) {
            if (domain_mc >= 106000) pct = 65u;
            else pct = 100u - (uint32_t)(((uint64_t)(domain_mc - 98000) * 35ull) / 8000ull);
        }
    } else {
        if (domain_mc != MARBLE_THERM_NONE && domain_mc >= 100000) {
            if (domain_mc >= 107000) pct = 65u;
            else pct = 100u - (uint32_t)(((uint64_t)(domain_mc - 100000) * 35ull) / 7000ull);
        }
    }
    if (mem_thermal_active && pct > 85u) pct = 85u;
    return pct;
}

static inline uint32_t marble_thermal_domain_cap_khz(
    unsigned domain,
    uint32_t non_turbo_max_khz,
    uint32_t e_floor_khz,
    int32_t domain_mc,
    int32_t p_hot_mc,
    int mem_thermal_active,
    int display_on)
{
    const uint32_t pct = marble_thermal_domain_cap_pct(domain, domain_mc, p_hot_mc, mem_thermal_active);
    uint64_t cap = ((uint64_t)non_turbo_max_khz * (uint64_t)pct) / 100ull;
    if (!display_on) {
        if (domain == 0u && cap > MARBLE_PANEL_OFF_D0_MAX_KHZ) cap = MARBLE_PANEL_OFF_D0_MAX_KHZ;
        if (domain == 1u && cap > MARBLE_PANEL_OFF_D1_MAX_KHZ) cap = MARBLE_PANEL_OFF_D1_MAX_KHZ;
        if (domain == 2u && cap > MARBLE_PANEL_OFF_D2_MAX_KHZ) cap = MARBLE_PANEL_OFF_D2_MAX_KHZ;
    }
    if (domain == 0u && e_floor_khz && non_turbo_max_khz >= 1500000u && cap < e_floor_khz) {
        cap = e_floor_khz;
    }
    if (cap > non_turbo_max_khz) cap = non_turbo_max_khz;
    return (uint32_t)cap;
}

/* Highest non-turbo index <= cap_khz, preserving d0 E-floor when set. */
static inline unsigned marble_effective_max_index(
    const uint32_t *khz,
    unsigned count,
    unsigned domain,
    uint32_t cap_khz,
    uint32_t e_floor_khz)
{
    if (!count || !khz) return 0u;
    const unsigned top = count - 1u;
    unsigned min_idx = 0u;
    if (domain == 0u && e_floor_khz > 0u && khz[top] >= 1500000u) {
        while (min_idx < top && khz[min_idx] < e_floor_khz) ++min_idx;
    }
    uint32_t eff_cap = khz[top];
    if (cap_khz > 0u && cap_khz < eff_cap) eff_cap = cap_khz;
    unsigned best = min_idx;
    for (unsigned i = min_idx; i <= top; ++i) {
        if (khz[i] <= eff_cap) best = i;
    }
    return best;
}

#endif /* MARBLE_SCHED_POLICY_H */
