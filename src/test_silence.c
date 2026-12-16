/* The remote's silence, tick by tick (silence_tick).
 *
 * A server that shares its UDP port with a website, or a DPI box that answers
 * with its own datagrams, keeps sending a client things that are not
 * AmneziaWG. Those datagrams must not count as the remote answering, or a
 * client the server turned away never reconnects, never hops to the next port
 * and never tries the next profile of its chain. Every tick below is what the
 * main loop saw in 5 s. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "proxy.h"
#include "transform.h"

#define TIMEOUT_TICKS 36     /* AWG_TIMEOUT 180 s */

static silence_cfg_t cfg_of(int hop, int chain) {
    silence_cfg_t c = { .checks_needed = TIMEOUT_TICKS, .hop_checks = hop ? 3 : 0, .fb_checks = chain ? 4 : 0 };
    return c;
}

/* Runs ticks of the same observations; returns the tick (1-based) at which one
 * of the flags in `want` first came, 0 if none did within n ticks. */
static int first_tick(silence_t *s, const silence_in_t *in, const silence_cfg_t *c, int n, unsigned want) {
    for (int t = 1; t <= n; t++)
        if (silence_tick(s, in, c) & want) return t;
    return 0;
}

/* Silence is not a fault: an idle tunnel, or one that only carries traffic,
 * never costs the run what it learned. */
static void test_an_established_tunnel_is_left_alone(void) {
    silence_cfg_t c = cfg_of(1, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t busy = { .active = 1, .rx = 1 };        /* transport both ways, no handshake */
    ASSERT_EQ(first_tick(&s, &busy, &c, 500, ~0u), 0);
    silence_in_t idle = { 0 };                            /* nothing at all */
    ASSERT_EQ(first_tick(&s, &idle, &c, 500, ~0u), 0);
    silence_in_t sending = { .active = 1 };               /* the client sends, no handshake: keepalives draw no reply */
    memset(&s, 0, sizeof(s));
    ASSERT_EQ(first_tick(&s, &sending, &c, 500, SIL_RECONNECT | SIL_HOP), 0);
}

/* The server speaks another profile, so it turns the client's initiations
 * away, and a website on the same port answers the client's decoys; with wide H
 * ranges some of those answers parse as transport. The remote "answers" every
 * tick and answers nothing: the next profile must come after fb_checks ticks all
 * the same. */
static void test_a_site_cannot_keep_a_rejected_profile_alive(void) {
    silence_cfg_t c = cfg_of(0, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t site = { .active = 1, .init = 1, .rx = 1, .resp = 0 };
    ASSERT_EQ(first_tick(&s, &site, &c, 50, SIL_SWITCH_PROFILE), 4);

    /* The same ticks without the site's chatter: the same verdict at the same time. */
    memset(&s, 0, sizeof(s));
    silence_in_t quiet = { .active = 1, .init = 1 };
    ASSERT_EQ(first_tick(&s, &quiet, &c, 50, SIL_SWITCH_PROFILE), 4);
}

/* ...and the whole timeout: the reconnect for a remote that never answers the
 * handshake comes when it came before, whatever the website sends meanwhile. */
static void test_site_chatter_does_not_postpone_the_reconnect(void) {
    silence_cfg_t c = cfg_of(0, 0);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t site = { .active = 1, .init = 1, .rx = 1 };
    unsigned flags = 0;
    int at = 0;
    for (int t = 1; t <= 100 && !at; t++)
        if ((flags = silence_tick(&s, &site, &c)) & SIL_RECONNECT) at = t;
    ASSERT_EQ(at, TIMEOUT_TICKS);
    ASSERT(flags & SIL_HE_RESET);   /* the family settled on may be the dead one */

    memset(&s, 0, sizeof(s));
    silence_in_t none = { .active = 1, .init = 1 };
    ASSERT_EQ(first_tick(&s, &none, &c, 100, SIL_RECONNECT), TIMEOUT_TICKS);
}

/* A port that does not answer gives way after three ticks, with the site's
 * chatter or without. */
static void test_a_closed_port_gives_way_whatever_the_site_says(void) {
    silence_cfg_t c = cfg_of(1, 0);
    silence_in_t site = { .active = 1, .init = 1, .rx = 1 };
    silence_in_t none = { .active = 1, .init = 1 };
    const silence_in_t *seen[2] = { &site, &none };
    for (int k = 0; k < 2; k++) {
        silence_t s;
        memset(&s, 0, sizeof(s));
        int hops = 0, reset_at = 0;
        for (int t = 1; t <= TIMEOUT_TICKS; t++) {
            unsigned a = silence_tick(&s, seen[k], &c);
            if (a & SIL_HOP) {
                hops++;
                ASSERT_EQ(t % 3, 0);          /* every third tick */
                if (a & SIL_HE_RESET) reset_at = t;
            }
            ASSERT(!(a & SIL_RECONNECT));      /* the hop clock is the faster one */
        }
        ASSERT_EQ(hops, 12);
        ASSERT_EQ(reset_at, TIMEOUT_TICKS);    /* he_reset once per AWG_TIMEOUT worth of hops */
    }
}

/* A handshake response is the answer: nothing fires while the remote keeps
 * answering, however often the client asks. */
static void test_a_response_answers_the_initiation(void) {
    silence_cfg_t c = cfg_of(1, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t asked_and_answered = { .active = 1, .init = 1, .rx = 1, .resp = 1 };
    ASSERT_EQ(first_tick(&s, &asked_and_answered, &c, 300, ~0u), 0);

    /* A response a tick late: the initiation is unanswered for one tick, no more. */
    memset(&s, 0, sizeof(s));
    silence_in_t ask = { .active = 1, .init = 1, .rx = 1 };
    silence_in_t answer = { .active = 1, .rx = 1, .resp = 1 };
    silence_in_t traffic = { .active = 1, .rx = 1 };
    for (int round = 0; round < 50; round++) {
        ASSERT_EQ(silence_tick(&s, &ask, &c), 0u);
        ASSERT_EQ(silence_tick(&s, &answer, &c), 0u);
        for (int i = 0; i < 20; i++) ASSERT_EQ(silence_tick(&s, &traffic, &c), 0u);
    }

    /* Transport after the response is proof of life again, with no handshake to wait for. */
    memset(&s, 0, sizeof(s));
    ASSERT_EQ(silence_tick(&s, &ask, &c), 0u);
    ASSERT_EQ(silence_tick(&s, &answer, &c), 0u);
    ASSERT_EQ(first_tick(&s, &traffic, &c, 500, ~0u), 0);
}

/* An answer found late still counts: the counters start over. */
static void test_an_answer_clears_what_was_counted(void) {
    silence_cfg_t c = cfg_of(1, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t ask = { .active = 1, .init = 1 };
    silence_in_t answer = { .active = 1, .rx = 1, .resp = 1 };
    for (int round = 0; round < 20; round++) {
        /* two unanswered ticks (a hop and a profile switch need three and four) */
        ASSERT_EQ(silence_tick(&s, &ask, &c), 0u);
        ASSERT_EQ(silence_tick(&s, &ask, &c), 0u);
        ASSERT_EQ(silence_tick(&s, &answer, &c), 0u);
    }
}

/* After the next profile has been tried, it gets its full time. */
static void test_a_profile_switch_starts_a_new_count(void) {
    silence_cfg_t c = cfg_of(0, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t ask = { .active = 1, .init = 1 };
    ASSERT_EQ(first_tick(&s, &ask, &c, 20, SIL_SWITCH_PROFILE), 4);
    ASSERT_EQ(first_tick(&s, &ask, &c, 20, SIL_SWITCH_PROFILE), 4);
    ASSERT_EQ(first_tick(&s, &ask, &c, 20, SIL_SWITCH_PROFILE), 4);
}

/* Not sending, not trying: nothing to probe. */
static void test_a_silent_client_does_not_switch_profiles(void) {
    silence_cfg_t c = cfg_of(0, 1);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t nothing = { 0 };
    ASSERT_EQ(first_tick(&s, &nothing, &c, 200, ~0u), 0);
}

/* Reverse and server mode have no client initiation to wait on: silence there
 * never triggers anything, as before. */
static void test_reverse_and_server_mode_keep_their_behaviour(void) {
    silence_cfg_t c = cfg_of(1, 0);
    silence_t s;
    memset(&s, 0, sizeof(s));
    silence_in_t nothing = { 0 };
    ASSERT_EQ(first_tick(&s, &nothing, &c, 300, ~0u), 0);
    silence_in_t heard = { .active = 1, .rx = 1 };
    ASSERT_EQ(first_tick(&s, &heard, &c, 300, ~0u), 0);
}

/* ---- which response is the answer ---- */

static void resp_with(uint8_t *resp, uint32_t sender, uint32_t receiver) {
    memset(resp, 0xC3, WG_RESP_SIZE);
    memcpy(resp, &(uint32_t){ WG_HANDSHAKE_RESPONSE }, 4);
    memcpy(resp + 4, &sender, 4);
    memcpy(resp + 8, &receiver, 4);
}

/* The server answers the initiation it got, and says whose it is: the
 * response's receiver index is the sender index of that initiation, which the
 * client's proxy read in the clear when it went out. MAC1 may be unprovable (a
 * hub that does not rewrite it for this client: its key is not in
 * AWG_CLIENT_PUBS, or it holds someone else's AWG_CLIENT_PUB and H2 is not 2):
 * the response is the answer all the same. */
static void test_a_response_that_names_one_of_the_recent_initiations_answers(void) {
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    uint8_t resp[WG_RESP_SIZE];
    init_idx_note(p, 0x11110001u);
    init_idx_note(p, 0x22220002u);                         /* WireGuard retried: the first one may still be answered */
    resp_with(resp, 0x77, 0x11110001u);
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE), 1);
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE), 0);   /* answered once: the index is spent */
    resp_with(resp, 0x77, 0x22220002u);
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE), 1);
    resp_with(resp, 0x77, 0x33330003u);                    /* nobody asked */
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE), 0);
    ASSERT_EQ(response_answers_init(p, 1, resp, WG_RESP_SIZE), 1);   /* MAC1 verified is the other proof */
    resp_with(resp, 0x77, 0);                              /* no index is not an index */
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE), 0);
    resp_with(resp, 0x77, 0x11110001u);
    ASSERT_EQ(response_answers_init(p, 0, resp, WG_RESP_SIZE - 1), 0);   /* not a response */
    ASSERT_EQ(response_answers_init(p, 1, resp, WG_RESP_SIZE + 1), 0);
    free(p);
}

int main(void) {
    printf("=== silence watchdog tests ===\n");
    RUN_TEST(an_established_tunnel_is_left_alone);
    RUN_TEST(a_site_cannot_keep_a_rejected_profile_alive);
    RUN_TEST(site_chatter_does_not_postpone_the_reconnect);
    RUN_TEST(a_closed_port_gives_way_whatever_the_site_says);
    RUN_TEST(a_response_answers_the_initiation);
    RUN_TEST(an_answer_clears_what_was_counted);
    RUN_TEST(a_profile_switch_starts_a_new_count);
    RUN_TEST(a_silent_client_does_not_switch_profiles);
    RUN_TEST(reverse_and_server_mode_keep_their_behaviour);
    RUN_TEST(a_response_that_names_one_of_the_recent_initiations_answers);
    TEST_MAIN_END();
}
