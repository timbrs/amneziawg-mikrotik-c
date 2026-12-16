/* Normal mode: a handshake response is told by the initiation it answers.
 *
 * The server's response carries, as its receiver index, the sender index that
 * WireGuard put in the client's initiation, and the client's proxy reads that
 * index in the clear as the initiation goes out. A hub that cannot make the
 * response's MAC1 verify for this client (its key is not in AWG_CLIENT_PUBS, or
 * it holds someone else's AWG_CLIENT_PUB and H2 is not 2) still answers with it,
 * and with wide H ranges and trailers a third of such responses passed for a
 * cookie reply or transport data, so the handshake was repeated 5 s later. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "test.h"
#include "proxy.h"
#include "transform.h"
#include "blake2s.h"

/* The sender indexes of the last initiations are kept, and an index that
 * answered is spent. */
static void test_an_index_of_a_recent_initiation_is_taken_once(void) {
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    init_idx_note(p, 0x11110001u);
    init_idx_note(p, 0x22220002u);                         /* WireGuard retried: the first one may still be answered */
    ASSERT_EQ(init_idx_take(p, 0x11110001u), 1);
    ASSERT_EQ(init_idx_take(p, 0x11110001u), 0);           /* answered once: the index is spent */
    ASSERT_EQ(init_idx_take(p, 0x22220002u), 1);
    ASSERT_EQ(init_idx_take(p, 0x33330003u), 0);           /* nobody asked */
    ASSERT_EQ(init_idx_take(p, 0), 0);                     /* no index is not an index */
    init_idx_note(p, 0);                                   /* and none is kept */
    ASSERT_EQ(init_idx_take(p, 0), 0);
    free(p);
}

/* WireGuard picks a new index for every initiation: the last few are kept. */
static void test_the_last_initiations_are_remembered(void) {
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    for (uint32_t i = 1; i <= 7; i++) init_idx_note(p, 0x1000u + i);
    for (uint32_t i = 1; i <= 7; i++)
        ASSERT_EQ(init_idx_take(p, 0x1000u + i), i > 7 - AWG_INIT_IDX_N);
    free(p);
}

/* Spending is of the index that answered only: another initiation's index stays,
 * and a slot that was freed is used again. */
static void test_an_answer_spends_its_own_index_only(void) {
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    init_idx_note(p, 0xAAAA0001u);
    init_idx_note(p, 0xAAAA0002u);
    init_idx_note(p, 0xAAAA0003u);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0002u), 1);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0001u), 1);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0003u), 1);
    init_idx_note(p, 0xAAAA0004u);
    init_idx_note(p, 0xAAAA0005u);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0004u), 1);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0005u), 1);
    ASSERT_EQ(init_idx_take(p, 0xAAAA0005u), 0);

    /* The same index seen twice (a retransmitted copy of the initiation) is spent from both slots at once. */
    init_idx_note(p, 0xBBBB0001u);
    init_idx_note(p, 0xBBBB0001u);
    ASSERT_EQ(init_idx_take(p, 0xBBBB0001u), 1);
    ASSERT_EQ(init_idx_take(p, 0xBBBB0001u), 0);
    free(p);
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* The client's own profile as the lab runs it: wide H ranges, header protection,
 * trailers, and a key the hub cannot make MAC1 verify with. */
static void wide_client(awg_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = AWG_MODE_NORMAL;
    cfg->jc = 3; cfg->jmin = 50; cfg->jmax = 300;
    cfg->s1 = 113; cfg->s2 = 57; cfg->s3 = 33; cfg->s4 = 23;
    cfg->h1 = (hrange_t){1000000000u, 1500000000u};
    cfg->h2 = (hrange_t){1600000000u, 2100000000u};
    cfg->h3 = (hrange_t){2200000000u, 2700000000u};
    cfg->h4 = (hrange_t){2800000000u, 4000000000u};
    for (int i = 0; i < 32; i++) cfg->hp_key[i] = (uint8_t)(i * 7 + 1);
    cfg->hp_on = 1;
    cfg->rt = 1;
    for (int i = 0; i < 32; i++) cfg->client_pub[i] = (uint8_t)(i * 3 + 5);
    config_compute(cfg);
}

/* A response as a hub puts it on the wire when it holds someone else's key for
 * this client: the MAC1 does not verify, the receiver index is as WireGuard wrote it. */
static int hub_response(awg_config_t *cfg, uint8_t *wire, uint32_t receiver, uint64_t seed) {
    uint8_t buf[2048], other[32], other_key[32];   /* room for the longest tail the window allows */
    memset(buf, 0, sizeof(buf));
    uint8_t *d = buf + 256;
    memset(d, 0x5C, WG_RESP_SIZE);
    put32(d, WG_HANDSHAKE_RESPONSE);
    put32(d + 8, receiver);
    for (int i = 0; i < 32; i++) other[i] = (uint8_t)(i * 11 + 1);
    compute_mac1_key(other, other_key);
    awg_window_note(cfg, 1200);
    int out_len, junk;
    uint8_t *w = transform_outbound_profile(buf, 256, WG_RESP_SIZE, cfg, config_active_profile(cfg), other_key,
                                            seed, &out_len, &junk);
    memcpy(wire, w, (size_t)out_len);
    return out_len;
}

/* The response of a hub that cannot make MAC1 verify names the client's
 * initiation, and that is read off the wire, before the datagram is taken for the
 * cookie reply or transport data that wide H ranges make of a third of them. */
static void test_a_response_is_known_on_the_wire_by_the_initiation_it_names(void) {
    static awg_config_t cfg;
    wide_client(&cfg);
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    p->cfg = &cfg;
    const awg_profile_t *pr = config_active_profile(&cfg);
    init_idx_note(p, 0xA1B2C3D4u);
    uint8_t wire[2048];
    int named = 0, other = 0, as_response = 0, as_response_unproved = 0;
    for (uint64_t i = 1; i <= 3000; i++) {
        awg_hp_ks_t ks = { .valid = 0 };
        int n = hub_response(&cfg, wire, 0xA1B2C3D4u, i * 0x9E3779B97F4A7C15ull);
        named += response_names_init(p, pr, wire, n, &ks);
        for (int proved = 0; proved < 2; proved++) {
            uint8_t copy[2048];
            memcpy(copy, wire, (size_t)n);
            int out_len;
            uint8_t *res = transform_inbound_profile(copy, n, &cfg, pr, &ks, proved, &out_len);
            uint32_t type = 0;
            if (res) memcpy(&type, res, 4);
            const int is_resp = res && type == WG_HANDSHAKE_RESPONSE && out_len == WG_RESP_SIZE;
            if (proved) as_response += is_resp;
            else as_response_unproved += is_resp;
        }
        n = hub_response(&cfg, wire, 0x01020304u, i * 0x9E3779B97F4A7C15ull);   /* names nothing of ours */
        awg_hp_ks_t ks2 = { .valid = 0 };
        other += response_names_init(p, pr, wire, n, &ks2);
    }
    ASSERT_EQ(named, 3000);
    ASSERT_EQ(as_response, 3000);                          /* none of them lost to a lookalike */
    ASSERT(as_response_unproved < 2400);                   /* without the proof about a third are (the fault this fixes) */
    ASSERT_EQ(other, 0);
    free(p);
}

/* What a stranger's datagram says does not name an initiation. */
static void test_what_is_not_an_answer_names_no_initiation(void) {
    static awg_config_t cfg;
    wide_client(&cfg);
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    p->cfg = &cfg;
    const awg_profile_t *pr = config_active_profile(&cfg);
    init_idx_note(p, 0xDEADBEEFu);
    uint8_t wire[2048];
    uint32_t seed = 0x1234567u;
    int hits = 0;
    for (int i = 0; i < 200000; i++) {
        const int n = pr->resp_total + (i % 3) * 200;
        for (int k = 0; k < n; k++) wire[k] = (uint8_t)((seed = seed * 1664525u + 1013904223u) >> 24);
        awg_hp_ks_t ks = { .valid = 0 };
        hits += response_names_init(p, pr, wire, n, &ks);
    }
    ASSERT_EQ(hits, 0);
    free(p);
}

/* ---- an index that answered is spent ---- */

/* A client profile with header protection off and trailers on, where the 4 bytes
 * the "response" reading takes for its type (at s2) are the tail of the padding
 * of what it looks at, and the 4 it takes for the receiver index (s2 + 8) are the
 * receiver index of that packet: S2 = S4 - 4 for transport, S2 = S3 - 4 for a
 * cookie reply. The receiver index of both is the client's own sender index, the
 * one its initiation carried. */
static void spent_client(awg_config_t *cfg, int s3, int s4) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = AWG_MODE_NORMAL;
    cfg->jc = 3; cfg->jmin = 50; cfg->jmax = 300;
    cfg->s1 = 20; cfg->s2 = 24; cfg->s3 = s3; cfg->s4 = s4;
    cfg->h1 = (hrange_t){1000000000u, 1500000000u};
    cfg->h2 = (hrange_t){1600000000u, 2100000000u};
    cfg->h3 = (hrange_t){2200000000u, 2700000000u};
    cfg->h4 = (hrange_t){2800000000u, 4000000000u};
    cfg->rt = 1;
    for (int i = 0; i < 32; i++) cfg->client_pub[i] = (uint8_t)(i * 3 + 5);
    config_compute(cfg);
}

/* A transport packet to the client as the hub puts it on the wire: the S4
 * padding, then type, receiver index, counter, ciphertext. */
static int transport_to_client(const awg_config_t *cfg, uint8_t *wire, uint32_t receiver, uint32_t pad_tail) {
    const int n = cfg->s4 + 200;
    memset(wire, 0x5A, (size_t)n);
    put32(wire + cfg->s4 - 4, pad_tail);
    put32(wire + cfg->s4, 3000000000u);                    /* in H4 */
    put32(wire + cfg->s4 + 4, receiver);
    return n;
}

/* A cookie reply (type, receiver index, nonce, cookie) behind its S3 padding, with
 * a trailer that makes it longer than a response. */
static int cookie_to_client(const awg_config_t *cfg, uint8_t *wire, uint32_t receiver, uint32_t pad_tail) {
    const int n = cfg->s3 + WG_COOKIE_SIZE + 40;
    memset(wire, 0x6B, (size_t)n);
    put32(wire + cfg->s3 - 4, pad_tail);
    put32(wire + cfg->s3, 2400000000u);                    /* in H3 */
    put32(wire + cfg->s3 + 4, receiver);
    return n;
}

/* The accepted response, as process_s2c_pkt_normal takes it: told by the index it
 * names, handed to WireGuard as plain, and its index spent. */
static int accept_response(proxy_t *p, awg_config_t *cfg, const uint8_t *wire, int n) {
    uint8_t copy[2048];
    awg_hp_ks_t ks = { .valid = 0 };
    const awg_profile_t *pr = config_active_profile(cfg);
    const int named = response_names_init(p, pr, wire, n, &ks);
    memcpy(copy, wire, (size_t)n);
    int out_len = 0;
    uint8_t *res = transform_inbound_profile(copy, n, cfg, pr, &ks, named, &out_len);
    uint32_t type = 0;
    if (res) memcpy(&type, res, 4);
    if (!res || type != WG_HANDSHAKE_RESPONSE || out_len != WG_RESP_SIZE) return 0;
    uint32_t rcv;
    memcpy(&rcv, res + 8, 4);
    return init_idx_take(p, rcv);
}

/* Until its response came, the index of the client's initiation names the packets
 * of the session it makes, because the bytes of a response and of a transport
 * packet overlap in this layout, and the share of the downstream whose padding
 * looks like a type (|H2| / 2^32) would be taken for responses.
 * The response spends the index; nothing of the session names it afterwards. */
static void test_the_packets_of_a_session_are_not_responses_once_its_response_came(void) {
    static awg_config_t cfg;
    spent_client(&cfg, 18, 28);                            /* S2 = 24 = S4 - 4 */
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    p->cfg = &cfg;
    const awg_profile_t *pr = config_active_profile(&cfg);
    const uint32_t X = 0x51515151u;
    init_idx_note(p, X);
    uint8_t t[2048], r[2048];
    int tn = transport_to_client(&cfg, t, X, 1700000000u);   /* the padding's tail is a type in H2 */
    awg_hp_ks_t ks = { .valid = 0 };
    ASSERT_EQ(response_names_init(p, pr, t, tn, &ks), 1);    /* the layout does take it for one while X is open */

    int rn = hub_response(&cfg, r, X, 7);
    ASSERT_EQ(accept_response(p, &cfg, r, rn), 1);
    for (uint32_t pad = 1600000000u; pad < 2100000000u; pad += 25000000u) {   /* every tail in H2 */
        tn = transport_to_client(&cfg, t, X, pad);
        ks.valid = 0;
        ASSERT_EQ(response_names_init(p, pr, t, tn, &ks), 0);
    }
    ks.valid = 0;
    ASSERT_EQ(response_names_init(p, pr, r, rn, &ks), 0);    /* nor does a second copy of the response */

    /* The next initiation opens its own index. */
    const uint32_t Y = 0x52525252u;
    init_idx_note(p, Y);
    tn = transport_to_client(&cfg, t, Y, 1700000000u);
    ks.valid = 0;
    ASSERT_EQ(response_names_init(p, pr, t, tn, &ks), 1);
    tn = transport_to_client(&cfg, t, X, 1700000000u);       /* and X, spent, is still spent */
    ks.valid = 0;
    ASSERT_EQ(response_names_init(p, pr, t, tn, &ks), 0);
    free(p);
}

/* The same with a cookie reply of the session (S2 = S3 - 4). */
static void test_a_cookie_reply_is_not_a_response_once_the_response_came(void) {
    static awg_config_t cfg;
    spent_client(&cfg, 28, 40);                            /* S2 = 24 = S3 - 4 */
    proxy_t *p = (proxy_t *)calloc(1, sizeof(proxy_t));
    p->cfg = &cfg;
    const awg_profile_t *pr = config_active_profile(&cfg);
    const uint32_t X = 0x61616161u;
    init_idx_note(p, X);
    uint8_t c[2048], r[2048];
    int cn = cookie_to_client(&cfg, c, X, 1700000000u);
    awg_hp_ks_t ks = { .valid = 0 };
    ASSERT_EQ(response_names_init(p, pr, c, cn, &ks), 1);
    int rn = hub_response(&cfg, r, X, 9);
    ASSERT_EQ(accept_response(p, &cfg, r, rn), 1);
    ks.valid = 0;
    ASSERT_EQ(response_names_init(p, pr, c, cn, &ks), 0);
    free(p);
}

int main(void) {
    printf("=== response tests ===\n");
    RUN_TEST(an_index_of_a_recent_initiation_is_taken_once);
    RUN_TEST(the_last_initiations_are_remembered);
    RUN_TEST(an_answer_spends_its_own_index_only);
    RUN_TEST(a_response_is_known_on_the_wire_by_the_initiation_it_names);
    RUN_TEST(what_is_not_an_answer_names_no_initiation);
    RUN_TEST(the_packets_of_a_session_are_not_responses_once_its_response_came);
    RUN_TEST(a_cookie_reply_is_not_a_response_once_the_response_came);
    TEST_MAIN_END();
}
