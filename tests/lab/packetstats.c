/* Single-threaded regression for renjfk/hotaru-webos#55. Link the actual packetstats.c.
 * See docs/lab-x.md for a run against both the pinned and patched trees. */
#include <chiaki/packetstats.h>
#include <assert.h>
#include <stdio.h>

#ifdef NDEBUG
#error "The packet feedback regression needs assertions enabled"
#endif

static ChiakiMutex *held;

ChiakiErrorCode chiaki_mutex_init(ChiakiMutex *m, bool recursive) {
    (void)m;
    (void)recursive;
    return CHIAKI_ERR_SUCCESS;
}

ChiakiErrorCode chiaki_mutex_fini(ChiakiMutex *m) {
    (void)m;
    assert(!held);
    return CHIAKI_ERR_SUCCESS;
}

ChiakiErrorCode chiaki_mutex_lock(ChiakiMutex *m) {
    assert(!held);
    held = m;
    return CHIAKI_ERR_SUCCESS;
}

ChiakiErrorCode chiaki_mutex_unlock(ChiakiMutex *m) {
    assert(held == m);
    held = NULL;
    return CHIAKI_ERR_SUCCESS;
}

static void begin(ChiakiPacketStats *s, uint16_t first) {
    uint64_t rx, lost;
    assert(chiaki_packet_stats_init(s) == CHIAKI_ERR_SUCCESS);
    chiaki_packet_stats_push_seq(s, first);
    chiaki_packet_stats_get(s, true, &rx, &lost);
}

#ifdef HOTARU_FIX_STATS
static void expect_window(ChiakiPacketStats *s, uint64_t expected_rx, uint64_t expected_lost) {
    uint64_t rx, lost;
    chiaki_packet_stats_get(s, true, &rx, &lost);
    assert(rx == expected_rx && lost == expected_lost);
}

static void gap(bool delayed) {
    ChiakiPacketStats s;
    begin(&s, 100);
    chiaki_packet_stats_push_seq(&s, 101);
    chiaki_packet_stats_push_seq(&s, 103);
    chiaki_packet_stats_push_seq(&s, 103);
    expect_window(&s, 2, 0); /* 102 has one more window to arrive. */
    if (delayed) chiaki_packet_stats_push_seq(&s, 102);
    chiaki_packet_stats_push_seq(&s, 104);
    expect_window(&s, delayed ? 2 : 1, delayed ? 0 : 1);
    chiaki_packet_stats_push_seq(&s, 105);
    expect_window(&s, 1, 0); /* A true gap is charged exactly once. */
    chiaki_packet_stats_fini(&s);
}
#endif

int main(void) {
    ChiakiPacketStats s;
    uint64_t rx, lost;
    begin(&s, 100);
    for (int i = 101; i <= 120; i++) chiaki_packet_stats_push_seq(&s, i);
    chiaki_packet_stats_push_seq(&s, 120);
    chiaki_packet_stats_get(&s, true, &rx, &lost);
    printf("received=%llu lost=%llu\n", (unsigned long long)rx, (unsigned long long)lost);
    chiaki_packet_stats_fini(&s);

#ifdef HOTARU_FIX_STATS
    assert(rx == 20 && lost == 0);
    gap(false);
    gap(true);
    begin(&s, 65534);
    chiaki_packet_stats_push_seq(&s, 65535);
    chiaki_packet_stats_push_seq(&s, 0);
    chiaki_packet_stats_push_seq(&s, 0);
    chiaki_packet_stats_push_seq(&s, 1);
    expect_window(&s, 3, 0);
    expect_window(&s, 0, 0);
    chiaki_packet_stats_fini(&s);
    puts("PASS duplicate, gap, delayed arrival and wrap");
#else
    /* Verify that the unmodified pin still reproduces the reported bug. */
    assert(rx == 21 && lost == 20);
    puts("Reproduced the upstream bug");
#endif
    return 0;
}
