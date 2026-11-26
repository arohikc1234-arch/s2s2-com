#include "satellite_digi.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "Mission/config.h"
#include "Mission/radio_app.h"
#include "protocol/ax25/ax25.h"
#include "satellite_app.h"
#include "uart/uart_debug.h"
#include "ipc/saf_shared.h"

#ifndef S2S2_SAT_CALLSIGN
#define S2S2_SAT_CALLSIGN        DEFAULT_SOURCE_CALLSIGN
#endif
#ifndef S2S2_SAT_SSID
#define S2S2_SAT_SSID            DEFAULT_SOURCE_SSID
#endif
#ifndef S2S2_DIGI_ENABLE
#define S2S2_DIGI_ENABLE         1
#endif
#ifndef S2S2_DIGI_ALIAS
#define S2S2_DIGI_ALIAS          "APNDIG"
#endif
#ifndef S2S2_DIGI_WIDE
#define S2S2_DIGI_WIDE           1
#endif
#ifndef S2S2_DIGI_MAX_N
#define S2S2_DIGI_MAX_N          2
#endif
#ifndef S2S2_DIGI_TRACE
#define S2S2_DIGI_TRACE          1
#endif
#ifndef S2S2_DIGI_DEDUPE_MS
#define S2S2_DIGI_DEDUPE_MS      30000UL
#endif
#ifndef S2S2_DIGI_RATE_PER_MIN
#define S2S2_DIGI_RATE_PER_MIN   6
#endif
#ifndef S2S2_DIGI_BURST
#define S2S2_DIGI_BURST          2
#endif
#ifndef S2S2_DIGI_SRC_MIN_MS
#define S2S2_DIGI_SRC_MIN_MS     10000UL
#endif
#ifndef S2S2_SAF_ENABLE
#define S2S2_SAF_ENABLE          1
#endif
#ifndef S2S2_SAF_IMMEDIATE
#define S2S2_SAF_IMMEDIATE       1
#endif
#ifndef S2S2_SAF_APPEND_STATS
#define S2S2_SAF_APPEND_STATS    0
#endif
#ifndef S2S2_SAF_MAX_FORWARDS
#define S2S2_SAF_MAX_FORWARDS    3
#endif
#ifndef S2S2_SAF_INTERVAL_MS
#define S2S2_SAF_INTERVAL_MS     900000UL
#endif
#ifndef S2S2_SAF_TTL_MS
#define S2S2_SAF_TTL_MS          (360UL * 60000UL)
#endif

#ifndef SAT_DIGI_TX_GUARD_MS
#define SAT_DIGI_TX_GUARD_MS 300U     /* give the sender time to finish and our PA time to settle */
#endif
#define SAT_SAF_TX_GAP_MS    5000UL   /* minimum time between two stored messages going out */
#define SAT_SAF_FIRST_MS     3000UL   /* a message that was not repeated right away goes out this soon */
#define SAT_SAF_RESTORE_MS   30000UL  /* give CPU1 this long to play the journal back */
#define SAT_DIGI_BEACON_GUARD_MS 4000UL   /* no digipeater transmission when the next CW beacon is due within this time */

Digi_t g_digi;
Saf_t  g_saf;
DigiDrv_t g_digiDrv;                       /* the driver (digipeater/digi_driver.c): framing check, schedule, store and forward */
volatile uint32_t g_digiSelfTest = 0;
volatile uint32_t g_digiSelfStep = 0;      /* number of the check that failed (0 = none), for SWD */

static bool s_restoring;
static uint32_t s_restoreT0, s_restored;

#if S2S2_SAF_ENABLE && S2S2_SAF_APPEND_STATS
static uint16_t sat_decorate(uint8_t *body, uint16_t len, int slot, uint32_t now_ms)
{
    char sfx[120];
    uint32_t bytes = 0;
    uint8_t n = 0;
    for (uint8_t i = 0; i < SAF_SLOTS; i++)
        if (g_saf.slot[i].used) { n++; bytes += g_saf.slot[i].len; }
    int k = 0;
    if (slot >= 0 && g_saf.slot[slot].used) {
        const SafSlot_t *m = &g_saf.slot[slot];
        k = snprintf(sfx, sizeof(sfx), " | MEMORY OBJECTS: #%u id=%u len=%u hops_left=%u forwarded=%u ttl_left=%lus",
                     (unsigned)(slot + 1), (unsigned)m->id, (unsigned)m->len, (unsigned)m->hops_left, (unsigned)m->fwd_count,
                     (unsigned long)(Saf_TtlLeftMs(&g_saf, slot, now_ms) / 1000UL));
    }
    if (k < 0) k = 0;
    int j = snprintf(sfx + k, sizeof(sfx) - (size_t)k, " | STORED %u msg, %lu B", (unsigned)n, (unsigned long)bytes);
    if (j < 0) j = 0;
    size_t total = (size_t)k + (size_t)j;
    if (total >= sizeof(sfx)) total = sizeof(sfx) - 1U;
    if ((uint32_t)len + total > DIGI_MAX_BODY) total = (DIGI_MAX_BODY > len) ? (size_t)(DIGI_MAX_BODY - len) : 0U;
    memcpy(body + len, sfx, total);
    return (uint16_t)(len + total);
}
#endif

static void build_config(DigiConfig_t *c)
{
    Digi_DefaultConfig(c, S2S2_SAT_CALLSIGN, S2S2_SAT_SSID);
    c->enabled = (S2S2_DIGI_ENABLE != 0);
    if (S2S2_DIGI_ALIAS[0] != '\0') {
        strncpy(c->alias[0], S2S2_DIGI_ALIAS, DIGI_CALL_LEN);
        c->nAlias = 1;
    }
    c->wide_enable = (S2S2_DIGI_WIDE != 0);
    c->wide_max_ssid = S2S2_DIGI_MAX_N;
    c->trace = (S2S2_DIGI_TRACE != 0);
    c->dedupe_ms = S2S2_DIGI_DEDUPE_MS;
    c->rate_per_min = S2S2_DIGI_RATE_PER_MIN;
    c->burst = S2S2_DIGI_BURST;
    c->src_min_interval_ms = S2S2_DIGI_SRC_MIN_MS;
}

/* rules checked on the chip itself with a fixed configuration, independent of the mission settings */
static bool self_test(void)
{
    static Digi_t t;
    static Saf_t sf;
    static uint8_t in[DIGI_MAX_BODY], out[DIGI_MAX_BODY], rep[DIGI_MAX_BODY];
    static char txt[96];
    DigiConfig_t c;
    DigiFrame_t f;
    uint16_t n, ol = 0;

    Digi_DefaultConfig(&c, "TESTDG", 1);
    strcpy(c.alias[0], "ARISS"); c.nAlias = 1;
    c.rate_per_min = 0; c.src_min_interval_ms = 0;
    Digi_Init(&t, &c);

    n = Digi_FromTnc2("A1ABC>APRS,WIDE2-2:hello", in, sizeof(in));
    if (n == 0 || Digi_Process(&t, in, n, 1000, out, sizeof(out), &ol) != DIGI_REPEAT) return (g_digiSelfStep = 1, false);
    if (!Digi_ParseFrame(out, ol, &f)) return (g_digiSelfStep = 2, false);
    memcpy(rep, out, ol);
    uint16_t rl = ol;
    Digi_FormatFrame(&f, txt, sizeof(txt));
    if (strcmp(txt, "A1ABC>APRS,TESTDG-1*,WIDE2-1:hello") != 0) return (g_digiSelfStep = 3, false);
    if (Digi_HopsLeft(rep, rl) != 1) return (g_digiSelfStep = 10, false);
    if (Digi_Process(&t, in, n, 2000, out, sizeof(out), &ol) != DIGI_DROP_DUPLICATE) return (g_digiSelfStep = 4, false);
    if (Digi_Process(&t, rep, rl, 40000, out, sizeof(out), &ol) != DIGI_DROP_LOOP) return (g_digiSelfStep = 5, false);

    n = Digi_FromTnc2("B2BBB>APRS,ARISS:x", in, sizeof(in));
    if (n == 0 || Digi_Process(&t, in, n, 3000, out, sizeof(out), &ol) != DIGI_REPEAT) return (g_digiSelfStep = 6, false);
    if (!Digi_ParseFrame(out, ol, &f)) return (g_digiSelfStep = 7, false);
    Digi_FormatFrame(&f, txt, sizeof(txt));
    if (strcmp(txt, "B2BBB>APRS,TESTDG-1*:x") != 0) return (g_digiSelfStep = 8, false);

    n = Digi_FromTnc2("C3CCC>APRS,WIDE1-1:x", in, sizeof(in));
    if (n == 0 || Digi_Process(&t, in, n, 4000, out, sizeof(out), &ol) != DIGI_DROP_NOT_FOR_US) return (g_digiSelfStep = 9, false);
    n = Digi_FromTnc2("TESTDG-1>APRS,WIDE2-2:x", in, sizeof(in));
    if (n == 0 || Digi_Process(&t, in, n, 5000, out, sizeof(out), &ol) != DIGI_DROP_OWN_SOURCE) return (g_digiSelfStep = 11, false);

    /* store and forward: priority by hop budget, forward interval, last send frees the slot, journal bookkeeping */
    SafConfig_t sc = { 2, 1000, 100000 };
    Saf_Init(&sf, &sc);
    int a = Saf_Store(&sf, rep, rl, 1, 0, 0);
    uint16_t l2 = Digi_FromTnc2("D4DDD>APRS,TESTDG-1*:y", in, sizeof(in));
    int b = Saf_Store(&sf, in, l2, 0, 0, 0);
    if (a < 0 || b < 0 || Saf_Store(&sf, rep, rl, 1, 1, 0) != -1) return (g_digiSelfStep = 12, false);
    if (Saf_NextDue(&sf, 0) != a) return (g_digiSelfStep = 13, false);
    Saf_Forwarded(&sf, a, 0);
    if (Saf_NextDue(&sf, 500) != b) return (g_digiSelfStep = 14, false);
    Saf_Forwarded(&sf, a, 1000);
    uint16_t gid;
    if (Saf_Count(&sf) != 1 || !Saf_PopGone(&sf, &gid) || gid != sf.slot[a].id) return (g_digiSelfStep = 15, false);
    Saf_Expire(&sf, 100000);
    if (Saf_Count(&sf) != 0) return (g_digiSelfStep = 16, false);
    return true;
}

/* ------------------------------------------------------------------------------------------------------------------
 * mailbox to CPU1 (journal in flash) -- see ipc/saf_shared.h
 * ------------------------------------------------------------------------------------------------------------------ */
#if S2S2_SAF_ENABLE
static bool cpu1_ready(void) { return SAF_MBOX->cpu1_ready == SAF_CPU1_READY; }

static void mbox_init(uint32_t now_ms)
{
    struct saf_mbox_s *m = SAF_MBOX;
    m->put_seq = m->put_ack;
    m->rst_ack = m->rst_seq;
    m->inject_ack = m->inject_seq;
    m->restore_req = m->restore_ack + 1U;
    SAF_BARRIER();
    m->cpu2_magic = SAF_MBOX_MAGIC;
    s_restoring = cpu1_ready();
    s_restoreT0 = now_ms;
    s_restored = 0;
}

static void mbox_persist(uint32_t now_ms)
{
    struct saf_mbox_s *m = SAF_MBOX;
    if (!cpu1_ready() || m->put_seq != m->put_ack) return;
    uint16_t id;
    if (Saf_PopGone(&g_saf, &id)) {
        memset((void *)&m->put, 0, offsetof(struct saf_wire_s, body));
        m->put.id = id;
        m->put.op = SAF_OP_DELETE;
    } else {
        int i = Saf_NextDirty(&g_saf);
        if (i < 0) return;
        const SafSlot_t *s = &g_saf.slot[i];
        m->put.id = s->id;
        m->put.op = SAF_OP_STORE;
        m->put.len = s->len;
        m->put.hops_left = s->hops_left;
        m->put.fwd_count = s->fwd_count;
        m->put.reserved = 0;
        m->put.ttl_left_s = Saf_TtlLeftMs(&g_saf, i, now_ms) / 1000UL;
        memcpy((void *)m->put.body, s->body, s->len);
        Saf_ClearDirty(&g_saf, i);
    }
    SAF_BARRIER();
    m->put_seq++;
}

static void mbox_restore(uint32_t now_ms)
{
    struct saf_mbox_s *m = SAF_MBOX;
    if (m->rst_seq != m->rst_ack) {
        SAF_BARRIER();
        if (m->rst.op == SAF_OP_STORE && m->rst.len >= 16U && m->rst.len <= SAF_BODY_MAX) {
            uint8_t body[SAF_BODY_MAX];
            memcpy(body, (const void *)m->rst.body, m->rst.len);
            if (Saf_Restore(&g_saf, m->rst.id, body, m->rst.len, m->rst.hops_left, m->rst.fwd_count,
                            m->rst.ttl_left_s * 1000UL, now_ms)) s_restored++;
        } else if (m->rst.op == SAF_OP_END) {
            s_restoring = false;
            uart1_printf("[SAF] restored %lu stored message(s) from the journal\r\n", (unsigned long)s_restored);
        }
        m->rst_ack = m->rst_seq;
    }
    if (s_restoring && (uint32_t)(now_ms - s_restoreT0) > SAT_SAF_RESTORE_MS) {
        s_restoring = false;
        uart1_puts("[SAF] no journal answer: starting with an empty store\r\n");
    }
}
#endif

/* ------------------------------------------------------------------------------------------------------------------
 * platform side of the driver (digipeater/digi_driver.c): radio, FCS, clock, console
 * ------------------------------------------------------------------------------------------------------------------ */
static bool sat_tx(const uint8_t *body, uint16_t len)
{
    bool ok = Satellite_Send_Raw_Frame(body, len);
    RadioApp_StartRx();
    return ok;
}
static bool sat_fcs_ok(const uint8_t *frame, uint16_t len) { return AX25_VerifyCRC_Method1(frame, len); }
static void sat_delay(uint32_t ms) { CPU2_Delay_Ms(ms); }
static void sat_log(const char *fmt, ...)
{
#ifndef SAT_LOG_QUIET
    char buf[DIGI_MAX_BODY + 96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    uart1_puts(buf);
#else
    (void)fmt;
#endif
}

bool Sat_Digi_Init(void)
{
    DigiConfig_t c;
    build_config(&c);
    Digi_Init(&g_digi, &c);
    SafConfig_t sc = { S2S2_SAF_MAX_FORWARDS, S2S2_SAF_INTERVAL_MS, S2S2_SAF_TTL_MS };
    Saf_Init(&g_saf, &sc);
    DigiDrvConfig_t dc;
    DigiDrv_DefaultConfig(&dc);
    dc.store_enable = (S2S2_SAF_ENABLE != 0);
    dc.immediate = (S2S2_SAF_IMMEDIATE != 0);
    dc.tx_guard_ms = SAT_DIGI_TX_GUARD_MS;
    dc.forward_gap_ms = SAT_SAF_TX_GAP_MS;
    dc.first_forward_ms = SAT_SAF_FIRST_MS;
    dc.beacon_guard_ms = SAT_DIGI_BEACON_GUARD_MS;
    DigiDrvOps_t ops = { sat_tx, sat_fcs_ok, sat_delay, sat_log,
#if S2S2_SAF_ENABLE && S2S2_SAF_APPEND_STATS
                         sat_decorate
#else
                         NULL
#endif
    };
    DigiDrv_Init(&g_digiDrv, &g_digi, &g_saf, &dc, &ops);
    bool ok = self_test();
    g_digiSelfTest = ok ? 0xA5A50002UL : 0xDEAD0002UL;
    uart1_printf("[DIGI] %s: %s-%u, alias %s, WIDE2-N<=%d, dedupe %lu s, %d repeats/min\r\n",
                 c.enabled ? "ON" : "OFF", S2S2_SAT_CALLSIGN, (unsigned)S2S2_SAT_SSID,
                 S2S2_DIGI_ALIAS[0] ? S2S2_DIGI_ALIAS : "(none)",
                 (int)S2S2_DIGI_MAX_N, (unsigned long)(S2S2_DIGI_DEDUPE_MS / 1000UL), (int)S2S2_DIGI_RATE_PER_MIN);
#if S2S2_SAF_ENABLE
    uart1_printf("[SAF] store and forward ON: %d sends per message, every %lu s, lifetime %lu min, %s\r\n",
                 (int)S2S2_SAF_MAX_FORWARDS, (unsigned long)(S2S2_SAF_INTERVAL_MS / 1000UL), (unsigned long)(S2S2_SAF_TTL_MS / 60000UL),
                 S2S2_SAF_IMMEDIATE ? "repeat right away too" : "only from the store");
    mbox_init(HAL_GetTick());
#endif
    uart1_printf("[DIGI] rule self-test: %s\r\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool Sat_Digi_Handle(const uint8_t *frame, uint16_t len, uint32_t now_ms)
{
    return DigiDrv_RxFrame(&g_digiDrv, frame, len, now_ms) == DIGIDRV_CONSUMED;
}

void Sat_Digi_SetSchedule(bool cmd_busy, bool transfer_busy, uint32_t beacon_start_ms, uint32_t beacon_period_ms)
{
    DigiSchedule_t sch;
    sch.cmd_busy = cmd_busy;
    sch.transfer_busy = transfer_busy;
#if S2S2_SAF_ENABLE
    sch.restoring = s_restoring;
#else
    sch.restoring = false;
#endif
    sch.beacon_start_ms = beacon_start_ms;
    sch.beacon_period_ms = beacon_period_ms;
    DigiDrv_SetSchedule(&g_digiDrv, &sch);
}

void Sat_Digi_Service(uint32_t now_ms)
{
#if S2S2_SAF_ENABLE
    mbox_restore(now_ms);
    mbox_persist(now_ms);

    /* a frame handed over by CPU1 (if SAF mailbox is active): treated like one heard on the radio */
    struct saf_mbox_s *m = SAF_MBOX;
    if (cpu1_ready() && m->inject_seq != m->inject_ack) {
        SAF_BARRIER();
        uint8_t body[SAF_BODY_MAX];
        uint8_t n = m->inject.len;
        uint32_t res = 0x1FFU;
        if (n >= 16U && n <= SAF_BODY_MAX) {
            memcpy(body, (const void *)m->inject.body, n);
            bool sent = false;
            res = (uint32_t)DigiDrv_RxBody(&g_digiDrv, body, n, now_ms, &sent) | (sent ? 0x100UL : 0UL);
        }
        m->inject_result = res;
        SAF_BARRIER();
        m->inject_ack = m->inject_seq;
    }
#endif
    (void)DigiDrv_Service(&g_digiDrv, now_ms);
}
