// One renderer thread. The budget limits further work; it cannot interrupt a
// readback or a command buffer that is already in flight.
#include "host/time.h"
typedef struct {
    uint64_t cpu_ns;
    unsigned submitted, replaced, mirrored, assisted;
    unsigned unknown, unsupported, rejected, throttled;
} RT32PassStats;

static RT32PassStats stats;
static unsigned cpu_budget_us;
static BOOL report_frames;
static BOOL metrics_configured;

static void configure_metrics(void) {
    if (metrics_configured)
        return;
    metrics_configured = YES;
#ifdef RT32_METAL_GROUPS
    cpu_budget_us = live_option("RT32_METAL_BUDGET_US", 0, 100000);
    report_frames = live_option("RT32_METAL_STATS", 0, 1) == 1;
#endif
}

static uint64_t begin_pass_clock(void) {
    return (report_frames || cpu_budget_us) ? host_uptime_ns() : 0;
}

static void end_pass_clock(uint64_t start) {
    if (start)
        stats.cpu_ns += host_uptime_ns() - start;
}

void rt32_pass_frame(unsigned frame, unsigned draws, int direct, int spatial) {
    static uint64_t previous;
    configure_metrics();
    if (report_frames) {
        uint64_t now = host_uptime_ns();
        unsigned long long dt = previous && now >= previous ? (now - previous) / 1000 : 0;
        previous = now;
        fprintf(stderr, "[metal-frame] frame=%u interval_us=%llu draws=%u submitted=%u replaced=%u "
                "mirrored=%u assisted=%u unknown=%u unsupported=%u rejected=%u throttled=%u "
                "pass_us=%llu direct=%d fx=%d\n",
                frame, dt, draws, stats.submitted, stats.replaced, stats.mirrored, stats.assisted,
                stats.unknown, stats.unsupported, stats.rejected, stats.throttled,
                (unsigned long long)(stats.cpu_ns / 1000), direct, spatial);
    }
    stats = (RT32PassStats){0};
}
