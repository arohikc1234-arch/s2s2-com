#ifndef DIGI_DRIVER_H
#define DIGI_DRIVER_H

/*
 * Digipeater driver -- the runtime layer between the radio and the digipeater engine (digipeater.c) and the store-and-forward
 * memory (saf.c). No hardware access: everything that touches the radio, the clock or the console comes in through DigiDrvOps_t,
 * so the same code runs on the satellite (cpu2/satellite/app/satellite_digi.c) and in the host tests (tests/host/test_digi_driver.c).
 *
 *   radio frame ----> DigiDrv_RxFrame -----> [framing + FCS check]
 *                                             |  no digipeater path    -> DIGIDRV_NOT_DIGI  (the caller goes on with its telecommand logic)
 *                                             |  digipeater path       -> DIGIDRV_CONSUMED  (never reaches telecommand execution)
 *                                             v
 *                                       Digi_Process (rules, H bit, loop, duplicates, rates)
 *                                             v
 *                                  accepted? -> store (SAF) -> send now if the schedule allows it, else leave it to DigiDrv_Service
 *   every loop pass ----> DigiDrv_Service -> expire old messages, send the next stored message when the schedule allows it
 *
 * Isolation: a frame that carries a digipeater path is traffic of other stations. It is judged here and is NEVER handed back to the caller,
 * so a telecommand pattern inside the information field of a relayed frame cannot be executed. Frames without a path are not touched.
 *
 * Schedule (set by the main loop before every pass, DigiDrv_SetSchedule): the satellite has one radio and one job at a time. A repeat or
 * a stored forward is only transmitted when
 *   - no telecommand is being served (cmd_busy: ACK, housekeeping, files, camera, the hold time that follows),
 *   - no OBC data session is streaming (transfer_busy: image / file chunks from CPU1),
 *   - the stored messages are not being restored from the journal,
 *   - and the next CW beacon is far enough away (beacon_guard_ms: the repeat finishes well before the beacon is due).
 * A frame that is accepted while the schedule says no is kept in the store and sent later (with the store disabled it is dropped and
 * counted in busy_dropped, before the engine's duplicate / rate state changes, so a later copy is judged afresh).
 */

#include <stdint.h>
#include <stdbool.h>
#include "digipeater.h"
#include "saf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool (*tx)(const uint8_t *body, uint16_t len);        /* send one frame body (destination .. info, no flags, no FCS); true = sent */
    bool (*fcs_ok)(const uint8_t *frame, uint16_t len);   /* frame = flag | body | FCS(2) | flag: true when the FCS is correct */
    void (*delay_ms)(uint32_t ms);                        /* guard time before a transmission; may be NULL */
    void (*logf)(const char *fmt, ...);                   /* console line; may be NULL */
    /* optional: change the copy that is sent right now (test option); returns the new length. The store keeps the original. */
    uint16_t (*decorate)(uint8_t *body, uint16_t len, int slot, uint32_t now_ms);
} DigiDrvOps_t;

typedef struct {
    bool     store_enable;         /* keep accepted frames and send them again (store and forward) */
    bool     immediate;            /* with the store: also repeat right away, not only from the store */
    uint32_t tx_guard_ms;          /* wait before a transmission (sender finishes, our PA settles, the ground station finishes its report) */
    uint32_t forward_gap_ms;       /* minimum time between two stored messages going out */
    uint32_t first_forward_ms;     /* a message that was not repeated right away goes out this soon */
    uint32_t beacon_guard_ms;      /* no transmission when the next beacon is due within this time (covers the guard + the packet) */
} DigiDrvConfig_t;

typedef struct {
    bool     cmd_busy;             /* a telecommand is being served, or its hold time has not run out */
    bool     transfer_busy;        /* an OBC session is streaming image / file chunks */
    bool     restoring;            /* the store is being restored from the journal */
    uint32_t beacon_start_ms;      /* when the last CW beacon started (0 with beacon_period_ms 0 = no beacon schedule) */
    uint32_t beacon_period_ms;     /* the beacon starts every beacon_period_ms from the start of the previous one; 0 = no beacon */
} DigiSchedule_t;

typedef enum {
    DIGIDRV_NOT_DIGI = 0,          /* no digipeater path (or not a frame): the caller continues with its own logic */
    DIGIDRV_CONSUMED               /* digipeater traffic: judged here, repeated or not, never given to telecommand execution */
} DigiDrvRx_t;

typedef struct {
    uint32_t frames;               /* frames offered to DigiDrv_RxFrame */
    uint32_t not_digi;             /* returned to the caller (no path / malformed framing) */
    uint32_t consumed;             /* digipeater candidates */
    uint32_t bad_fcs;              /* with a path but a wrong FCS: ignored */
    uint32_t sent_now;             /* repeated right away */
    uint32_t deferred;             /* accepted, left to the store because the schedule said no */
    uint32_t busy_dropped;         /* store off and the schedule said no: dropped before the engine saw it */
    uint32_t forwarded;            /* stored messages sent again */
    uint32_t forward_blocked;      /* a stored message was due but the schedule said no (counted once per pass) */
    uint32_t tx_failed;
    uint32_t reason[DIGI_REASON_COUNT];   /* verdicts of the engine for consumed frames */
} DigiDrvStats_t;

typedef struct {
    Digi_t *digi;
    Saf_t  *saf;
    DigiDrvConfig_t cfg;
    DigiDrvOps_t    ops;
    DigiSchedule_t  sched;
    DigiDrvStats_t  stats;
    uint32_t        next_forward_ms;
    uint8_t         out[DIGI_MAX_BODY];
} DigiDrv_t;

/* defaults: store on, immediate repeat, 300 ms guard, 5 s between stored sends, first stored send after 3 s, 4 s beacon guard */
void DigiDrv_DefaultConfig(DigiDrvConfig_t *c);
void DigiDrv_Init(DigiDrv_t *d, Digi_t *digi, Saf_t *saf, const DigiDrvConfig_t *cfg, const DigiDrvOps_t *ops);
void DigiDrv_SetSchedule(DigiDrv_t *d, const DigiSchedule_t *s);

/* true when a transmission may start now (the schedule rules in the header comment) */
bool DigiDrv_TxWindow(const DigiDrv_t *d, uint32_t now_ms);

/* one frame from the air: 0x7E | body | FCS(2) | 0x7E */
DigiDrvRx_t DigiDrv_RxFrame(DigiDrv_t *d, const uint8_t *frame, uint16_t len, uint32_t now_ms);

/* result of DigiDrv_RxBody when the schedule said no and the store is off: dropped before the engine judged it */
#define DIGIDRV_BUSY ((int)DIGI_REASON_COUNT)      /* one past the engine's reasons, so the VCP status of the test command stays in the table (+0x20) */

/* one frame body that did not come from the air (injected over the VCP for tests); same decision, *sent says whether it went out.
 * Returns a DigiResult_t, or DIGIDRV_BUSY. */
int DigiDrv_RxBody(DigiDrv_t *d, const uint8_t *body, uint16_t len, uint32_t now_ms, bool *sent);

/* every pass of the main loop: expire old messages, send the next stored message when the schedule allows; true when one was sent */
bool DigiDrv_Service(DigiDrv_t *d, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* DIGI_DRIVER_H */
