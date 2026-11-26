#include "digi_driver.h"

#include <string.h>

#define FLAG 0x7EU

static bool reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }      /* safe across the 32-bit ms wrap */

#define LOG(...) do { if (d->ops.logf) d->ops.logf(__VA_ARGS__); } while (0)

void DigiDrv_DefaultConfig(DigiDrvConfig_t *c)
{
    c->store_enable = true;
    c->immediate = true;
    c->tx_guard_ms = 300UL;
    c->forward_gap_ms = 5000UL;
    c->first_forward_ms = 3000UL;
    c->beacon_guard_ms = 4000UL;
}

void DigiDrv_Init(DigiDrv_t *d, Digi_t *digi, Saf_t *saf, const DigiDrvConfig_t *cfg, const DigiDrvOps_t *ops)
{
    memset(d, 0, sizeof(*d));
    d->digi = digi;
    d->saf = saf;
    d->cfg = *cfg;
    d->ops = *ops;
}

void DigiDrv_SetSchedule(DigiDrv_t *d, const DigiSchedule_t *s) { d->sched = *s; }

bool DigiDrv_TxWindow(const DigiDrv_t *d, uint32_t now_ms)
{
    const DigiSchedule_t *s = &d->sched;
    if (s->cmd_busy || s->transfer_busy || s->restoring) return false;
    if (s->beacon_period_ms != 0) {
        uint32_t since = (uint32_t)(now_ms - s->beacon_start_ms);
        if (since >= s->beacon_period_ms || since + d->cfg.beacon_guard_ms >= s->beacon_period_ms) return false;      /* the beacon is due, or too close */
    }
    return true;
}

static void text_of(const uint8_t *body, uint16_t len, char *txt, size_t max)
{
    DigiFrame_t f;
    if (Digi_ParseFrame(body, len, &f)) Digi_FormatFrame(&f, txt, max); else txt[0] = '\0';
}

static bool send_body(DigiDrv_t *d, const uint8_t *body, uint16_t len)
{
    if (d->ops.delay_ms && d->cfg.tx_guard_ms) d->ops.delay_ms(d->cfg.tx_guard_ms);
    bool ok = d->ops.tx ? d->ops.tx(body, len) : false;
    if (!ok) { d->stats.tx_failed++; LOG("[DIGI] transmit failed\r\n"); }
    return ok;
}

int DigiDrv_RxBody(DigiDrv_t *d, const uint8_t *body, uint16_t blen, uint32_t now_ms, bool *sent)
{
    char txt[DIGI_MAX_BODY + 40];
    uint16_t olen = 0;
    bool window = DigiDrv_TxWindow(d, now_ms);
    *sent = false;
    text_of(body, blen, txt, sizeof(txt));

    if (!d->cfg.store_enable && !window) {                 /* nothing could be kept for later: do not let the engine spend its duplicate / rate state */
        d->stats.busy_dropped++;
        LOG("[DIGI] schedule busy, not repeated: %s\r\n", txt);
        return DIGIDRV_BUSY;
    }

    DigiResult_t r = Digi_Process(d->digi, body, blen, now_ms, d->out, sizeof(d->out), &olen);
    d->stats.reason[r]++;
    if (r != DIGI_REPEAT) {
        LOG("[DIGI] not repeated (%s): %s\r\n", Digi_ReasonName(r), txt);
        return (int)r;
    }
    text_of(d->out, olen, txt, sizeof(txt));

    bool now_tx = (!d->cfg.store_enable || d->cfg.immediate) && window;
    int slot = -2;
    if (d->cfg.store_enable) {
        uint8_t hops = Digi_HopsLeft(d->out, olen);
        slot = Saf_Store(d->saf, d->out, olen, hops, now_ms, now_tx ? d->saf->cfg.forward_interval_ms : d->cfg.first_forward_ms);
        if (slot == -1 && d->ops.decorate) {                /* already stored: report that copy */
            for (uint8_t i = 0; i < SAF_SLOTS; i++)
                if (d->saf->slot[i].used && d->saf->slot[i].len == olen && memcmp(d->saf->slot[i].body, d->out, olen) == 0) { slot = i; break; }
        }
        LOG("[SAF] %s (hops left %u, %u stored)\r\n", (slot >= 0) ? "stored" : ((slot == -1) ? "already stored" : "not stored"),
            (unsigned)hops, (unsigned)Saf_Count(d->saf));
    }

    if (now_tx) {
        if (d->ops.decorate) olen = d->ops.decorate(d->out, olen, slot, now_ms);      /* only the copy sent now; the store keeps the original */
        LOG("[DIGI] REPEAT (%u B): %s\r\n", olen, txt);
        *sent = send_body(d, d->out, olen);
        if (*sent) d->stats.sent_now++;
        else if (slot >= 0) d->saf->slot[slot].next_fwd_ms = now_ms + d->cfg.first_forward_ms;    /* the repeat did not go out: try again from the store soon, not after the full interval */
    } else {
        if ((!d->cfg.store_enable || d->cfg.immediate) && !window) d->stats.deferred++;
        LOG("[DIGI] accepted, will be sent from the store (%u B): %s\r\n", olen, txt);
    }
    return (int)r;
}

DigiDrvRx_t DigiDrv_RxFrame(DigiDrv_t *d, const uint8_t *frame, uint16_t len, uint32_t now_ms)
{
    DigiFrame_t f;
    d->stats.frames++;
    /* frame = 0x7E | body | FCS(2) | 0x7E ; only a frame with a digipeater address is ours to judge */
    if (frame == NULL || len < 4U + 16U || frame[0] != FLAG || frame[len - 1U] != FLAG ||
        !Digi_ParseFrame(&frame[1], (uint16_t)(len - 4U), &f) || f.nvia == 0) {
        d->stats.not_digi++;
        return DIGIDRV_NOT_DIGI;
    }
    d->stats.consumed++;
    if (d->ops.fcs_ok == NULL || !d->ops.fcs_ok(frame, len)) {
        d->stats.bad_fcs++;
        LOG("[DIGI] frame with a digipeater path but a bad FCS: ignored\r\n");
        return DIGIDRV_CONSUMED;
    }
    bool sent;
    (void)DigiDrv_RxBody(d, &frame[1], (uint16_t)(len - 4U), now_ms, &sent);
    return DIGIDRV_CONSUMED;
}

bool DigiDrv_Service(DigiDrv_t *d, uint32_t now_ms)
{
    if (!d->cfg.store_enable) return false;
    Saf_Expire(d->saf, now_ms);
    if (!reached(now_ms, d->next_forward_ms)) return false;
    int i = Saf_NextDue(d->saf, now_ms);
    if (i < 0) return false;
    if (!DigiDrv_TxWindow(d, now_ms)) { d->stats.forward_blocked++; return false; }

    char txt[DIGI_MAX_BODY + 40];
    text_of(d->saf->slot[i].body, d->saf->slot[i].len, txt, sizeof(txt));
    LOG("[SAF] forward %u/%u (hops left %u): %s\r\n", (unsigned)(d->saf->slot[i].fwd_count + 1U), (unsigned)d->saf->cfg.max_forwards,
        (unsigned)d->saf->slot[i].hops_left, txt);
    send_body(d, d->saf->slot[i].body, d->saf->slot[i].len);
    Saf_Forwarded(d->saf, i, now_ms);                     /* counted even when the transmission failed: no endless retries */
    d->stats.forwarded++;
    d->next_forward_ms = now_ms + d->cfg.forward_gap_ms;
    return true;
}
